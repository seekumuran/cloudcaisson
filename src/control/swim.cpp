#include "blackbox/control/swim.hpp"

#include "codec.hpp"

#include <algorithm>
#include <cmath>
#include <set>
#include <utility>

namespace blackbox::control {

// ----------------------------------------------------------------------------------------------
// Names and codec
// ----------------------------------------------------------------------------------------------

const char* to_string(MemberState state) noexcept {
    switch (state) {
        case MemberState::alive: return "alive";
        case MemberState::suspect: return "suspect";
        case MemberState::dead: return "dead";
        case MemberState::left: return "left";
    }
    return "unknown";
}

const char* to_string(SwimMessageType type) noexcept {
    switch (type) {
        case SwimMessageType::ping: return "ping";
        case SwimMessageType::ack: return "ack";
        case SwimMessageType::ping_req: return "ping-req";
        case SwimMessageType::push_pull: return "push-pull";
        case SwimMessageType::push_pull_reply: return "push-pull-reply";
    }
    return "unknown";
}

const char* to_string(SwimEvent::Kind kind) noexcept {
    switch (kind) {
        case SwimEvent::Kind::joined: return "joined";
        case SwimEvent::Kind::suspected: return "suspected";
        case SwimEvent::Kind::recovered: return "recovered";
        case SwimEvent::Kind::failed: return "failed";
        case SwimEvent::Kind::left: return "left";
        case SwimEvent::Kind::evicted: return "evicted";
        case SwimEvent::Kind::telemetry: return "telemetry";
    }
    return "unknown";
}

namespace {

constexpr std::uint8_t kSwimWireVersion = 1;
constexpr std::uint32_t kMaxCpuBasisPoints = 10'000;

void put_string(detail::ByteWriter& w, const std::string& text) {
    w.bytes(std::as_bytes(std::span(text.data(), text.size())));
}

std::string get_string(detail::ByteReader& r) {
    const std::vector<std::byte> bytes = r.bytes();
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

}  // namespace

std::vector<std::byte> encode_swim_message(const SwimMessage& m) {
    std::vector<std::byte> out;
    detail::ByteWriter w(out);
    w.u8(kSwimWireVersion);
    w.u8(static_cast<std::uint8_t>(m.type));
    w.u64(m.from);
    w.u64(m.to);
    put_string(w, m.from_address);
    put_string(w, m.to_address);
    w.u64(m.seq);
    w.u64(m.target);
    put_string(w, m.target_address);
    w.u32(static_cast<std::uint32_t>(m.updates.size()));
    for (const MemberUpdate& u : m.updates) {
        w.u64(u.id);
        put_string(w, u.address);
        w.u8(static_cast<std::uint8_t>(u.state));
        w.u64(u.incarnation);
    }
    w.u32(static_cast<std::uint32_t>(m.telemetry.size()));
    for (const TelemetryUpdate& t : m.telemetry) {
        w.u64(t.id);
        w.u64(t.telemetry.version);
        w.u32(t.telemetry.cpu_basis_points);
        w.u64(t.telemetry.ram_used);
        w.u64(t.telemetry.ram_total);
        w.u64(t.telemetry.vram_used);
        w.u64(t.telemetry.vram_total);
        w.u32(t.telemetry.gpus);
        w.u64(static_cast<std::uint64_t>(t.telemetry.sampled_at_ms));
    }
    return out;
}

std::error_code decode_swim_message(std::span<const std::byte> bytes, SwimMessage& out) {
    detail::ByteReader r(bytes);
    SwimMessage m;
    if (r.u8() != kSwimWireVersion) {
        return ControlErrc::invalid_argument;
    }
    const std::uint8_t type = r.u8();
    if (type > static_cast<std::uint8_t>(SwimMessageType::push_pull_reply)) {
        return ControlErrc::invalid_argument;
    }
    m.type = static_cast<SwimMessageType>(type);
    m.from = r.u64();
    m.to = r.u64();
    m.from_address = get_string(r);
    m.to_address = get_string(r);
    m.seq = r.u64();
    m.target = r.u64();
    m.target_address = get_string(r);
    const std::uint32_t updates = r.u32();
    if (!r.ok() || updates > r.remaining()) {
        return ControlErrc::invalid_argument;
    }
    for (std::uint32_t i = 0; i < updates; ++i) {
        MemberUpdate u;
        u.id = r.u64();
        u.address = get_string(r);
        const std::uint8_t state = r.u8();
        u.incarnation = r.u64();
        if (!r.ok() || u.id == kNoNode || state > static_cast<std::uint8_t>(MemberState::left)) {
            return ControlErrc::invalid_argument;
        }
        u.state = static_cast<MemberState>(state);
        m.updates.push_back(std::move(u));
    }
    const std::uint32_t telemetry = r.u32();
    if (!r.ok() || telemetry > r.remaining()) {
        return ControlErrc::invalid_argument;
    }
    for (std::uint32_t i = 0; i < telemetry; ++i) {
        TelemetryUpdate t;
        t.id = r.u64();
        t.telemetry.version = r.u64();
        t.telemetry.cpu_basis_points = r.u32();
        t.telemetry.ram_used = r.u64();
        t.telemetry.ram_total = r.u64();
        t.telemetry.vram_used = r.u64();
        t.telemetry.vram_total = r.u64();
        t.telemetry.gpus = r.u32();
        t.telemetry.sampled_at_ms = static_cast<std::int64_t>(r.u64());
        if (!r.ok() || t.id == kNoNode || t.telemetry.cpu_basis_points > kMaxCpuBasisPoints) {
            return ControlErrc::invalid_argument;
        }
        m.telemetry.push_back(t);
    }
    if (!r.ok() || !r.at_end()) {
        return ControlErrc::invalid_argument;
    }
    out = std::move(m);
    return {};
}

// ----------------------------------------------------------------------------------------------
// The protocol
// ----------------------------------------------------------------------------------------------

class SwimNode::Impl {
public:
    explicit Impl(const SwimConfig& config) : config_(config) {
        std::uint64_t seed = config.seed;
        if (seed == 0) {
            std::random_device device;
            seed = (static_cast<std::uint64_t>(device()) << 32) ^ device();
        }
        rng_.seed(seed ^ (config.id * 0x9E37'79B9'7F4A'7C15u));
    }

    struct Probe {
        bool active{false};
        NodeId target{kNoNode};
        std::uint64_t seq{0};
        std::uint64_t started{0};
        bool indirect_sent{false};
        bool acked{false};
    };
    struct Relay {
        NodeId origin{kNoNode};
        std::string origin_address;
        std::uint64_t origin_seq{0};
        NodeId target{kNoNode};
        std::uint64_t expires{0};
    };
    template <typename T>
    struct Pending {
        T item;
        int sent{0};
    };

    SwimConfig config_;
    std::mt19937_64 rng_;
    std::uint64_t now_{0};
    std::uint64_t incarnation_{0};
    bool leaving_{false};
    Telemetry telemetry_;
    std::map<NodeId, MemberInfo> members_;  // everyone but this node
    std::vector<NodeId> order_;
    std::size_t order_pos_{0};
    Probe probe_;
    std::uint64_t seq_{0};
    std::uint64_t periods_{0};
    std::map<std::uint64_t, Relay> relays_;
    std::map<NodeId, Pending<MemberUpdate>> gossip_;
    std::map<NodeId, Pending<TelemetryUpdate>> telemetry_gossip_;
    std::vector<Member> seeds_;
    std::vector<SwimMessage> outbox_;
    std::vector<SwimEvent> events_;
    SwimStats stats_;

    // --- helpers -------------------------------------------------------------------------------
    [[nodiscard]] static bool live(MemberState s) noexcept {
        return s == MemberState::alive || s == MemberState::suspect;
    }

    [[nodiscard]] std::size_t live_count() const {
        std::size_t n = leaving_ ? 0 : 1;
        for (const auto& [id, m] : members_) {
            if (live(m.state)) {
                ++n;
            }
        }
        return n;
    }

    [[nodiscard]] int retransmit_limit() const {
        const double n = static_cast<double>(live_count());
        return config_.retransmit_multiplier * std::max(1, static_cast<int>(std::ceil(std::log2(n + 1))));
    }

    [[nodiscard]] int suspicion_timeout() const {
        const double n = static_cast<double>(live_count());
        const int scale = std::max(1, static_cast<int>(std::ceil(std::log10(n + 1))));
        return config_.suspicion_multiplier * scale * config_.protocol_period_ticks;
    }

    [[nodiscard]] MemberUpdate self_update() const {
        return MemberUpdate{config_.id, config_.address, leaving_ ? MemberState::left : MemberState::alive,
                            incarnation_};
    }

    [[nodiscard]] static MemberUpdate update_of(const MemberInfo& m) {
        return MemberUpdate{m.id, m.address, m.state, m.incarnation};
    }

    void enqueue(const MemberUpdate& u) { gossip_[u.id] = Pending<MemberUpdate>{u, 0}; }
    void enqueue(const TelemetryUpdate& t) { telemetry_gossip_[t.id] = Pending<TelemetryUpdate>{t, 0}; }

    void event(SwimEvent::Kind kind, NodeId id, std::uint64_t incarnation) {
        events_.push_back(SwimEvent{kind, id, incarnation});
    }

    template <typename T, typename Out>
    void piggyback(std::map<NodeId, Pending<T>>& queue, std::vector<Out>& out, std::size_t max) {
        std::vector<typename std::map<NodeId, Pending<T>>::iterator> order;
        for (auto it = queue.begin(); it != queue.end(); ++it) {
            order.push_back(it);
        }
        std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a->second.sent < b->second.sent; });
        const int limit = retransmit_limit();
        for (auto& it : order) {
            if (out.size() >= max) {
                break;
            }
            out.push_back(it->second.item);
            if (++it->second.sent >= limit) {
                queue.erase(it);
            }
        }
    }

    [[nodiscard]] std::string address_of(NodeId id) const {
        const auto it = members_.find(id);
        if (it != members_.end()) {
            return it->second.address;
        }
        for (const Member& s : seeds_) {
            if (s.id == id) {
                return s.address;
            }
        }
        return {};
    }

    void send(SwimMessage m, bool full_state = false) {
        m.from = config_.id;
        m.from_address = config_.address;
        if (m.to_address.empty()) {
            m.to_address = address_of(m.to);
        }
        if (full_state) {
            m.updates.push_back(self_update());
            for (const auto& [id, info] : members_) {
                m.updates.push_back(update_of(info));
            }
            if (telemetry_.version > 0) {
                m.telemetry.push_back(TelemetryUpdate{config_.id, telemetry_});
            }
            for (const auto& [id, info] : members_) {
                if (info.telemetry.version > 0 && live(info.state)) {
                    m.telemetry.push_back(TelemetryUpdate{id, info.telemetry});
                }
            }
        } else {
            piggyback(gossip_, m.updates, config_.max_updates_per_message);
            piggyback(telemetry_gossip_, m.telemetry, config_.max_updates_per_message);
        }
        ++stats_.messages_sent;
        outbox_.push_back(std::move(m));
    }

    [[nodiscard]] std::vector<NodeId> live_peers(NodeId except) const {
        std::vector<NodeId> out;
        for (const auto& [id, m] : members_) {
            if (id != except && m.state == MemberState::alive) {
                out.push_back(id);
            }
        }
        return out;
    }

    // --- state transitions ---------------------------------------------------------------------
    void set_state(MemberInfo& m, MemberState state, std::uint64_t incarnation) {
        m.state = state;
        m.incarnation = incarnation;
        m.state_since_tick = now_;
    }

    void suspect(MemberInfo& m) {
        if (m.state != MemberState::alive) {
            return;
        }
        set_state(m, MemberState::suspect, m.incarnation);
        ++stats_.suspicions;
        enqueue(update_of(m));
        event(SwimEvent::Kind::suspected, m.id, m.incarnation);
    }

    /// Merges one gossiped fact. Returns whether it changed our view.
    bool apply(const MemberUpdate& u) {
        if (u.id == config_.id) {
            // Refute rumours about ourselves with a higher incarnation (SWIM §4.2).
            if (!leaving_ && u.state != MemberState::alive && u.incarnation >= incarnation_) {
                incarnation_ = u.incarnation + 1;
                ++stats_.refutations;
                enqueue(self_update());
            }
            return false;
        }
        const auto it = members_.find(u.id);
        if (it == members_.end()) {
            if (!live(u.state)) {
                // Death of a member we do not know (never met, or already evicted): ignore it.
                // Recording it as a new tombstone would let anti-entropy between nodes that
                // evicted at slightly different times bounce the tombstone back and forth,
                // restarting its timer forever.
                return false;
            }
            MemberInfo m;
            m.id = u.id;
            m.address = u.address;
            set_state(m, u.state, u.incarnation);
            members_.emplace(u.id, m);
            enqueue(u);
            event(SwimEvent::Kind::joined, u.id, u.incarnation);
            if (u.state == MemberState::suspect) {
                event(SwimEvent::Kind::suspected, u.id, u.incarnation);
            }
            return true;
        }
        MemberInfo& m = it->second;
        bool accept = false;
        switch (u.state) {
            case MemberState::alive: accept = u.incarnation > m.incarnation; break;
            case MemberState::suspect:
                accept = (m.state == MemberState::alive && u.incarnation >= m.incarnation) ||
                         (m.state == MemberState::suspect && u.incarnation > m.incarnation);
                break;
            case MemberState::dead:
            case MemberState::left: accept = live(m.state) && u.incarnation >= m.incarnation; break;
        }
        if (!accept) {
            return false;
        }
        const MemberState before = m.state;
        set_state(m, u.state, u.incarnation);
        if (!u.address.empty()) {
            m.address = u.address;
        }
        enqueue(u);
        switch (u.state) {
            case MemberState::alive:
                if (before == MemberState::suspect) {
                    event(SwimEvent::Kind::recovered, u.id, u.incarnation);
                } else if (!live(before)) {
                    m.telemetry = Telemetry{};  // a rejoined node starts its telemetry afresh
                    event(SwimEvent::Kind::joined, u.id, u.incarnation);
                }
                break;
            case MemberState::suspect:
                if (before == MemberState::alive) {
                    event(SwimEvent::Kind::suspected, u.id, u.incarnation);
                }
                break;
            case MemberState::dead: event(SwimEvent::Kind::failed, u.id, u.incarnation); break;
            case MemberState::left: event(SwimEvent::Kind::left, u.id, u.incarnation); break;
        }
        return true;
    }

    void apply(const TelemetryUpdate& t) {
        if (t.id == config_.id) {
            return;
        }
        const auto it = members_.find(t.id);
        if (it == members_.end() || !live(it->second.state) || t.telemetry.version <= it->second.telemetry.version) {
            return;
        }
        it->second.telemetry = t.telemetry;
        enqueue(t);
        event(SwimEvent::Kind::telemetry, t.id, t.telemetry.version);
    }

    // --- probing -------------------------------------------------------------------------------
    std::optional<NodeId> next_target() {
        for (int pass = 0; pass < 2; ++pass) {
            while (order_pos_ < order_.size()) {
                const NodeId id = order_[order_pos_++];
                const auto it = members_.find(id);
                if (it != members_.end() && live(it->second.state)) {
                    return id;
                }
            }
            // A pass is complete: reshuffle (new members join the next pass).
            order_.clear();
            for (const auto& [id, m] : members_) {
                if (live(m.state)) {
                    order_.push_back(id);
                }
            }
            std::shuffle(order_.begin(), order_.end(), rng_);
            order_pos_ = 0;
        }
        return std::nullopt;
    }

    void start_period() {
        ++periods_;
        // Close the previous probe: no direct or indirect ack means suspicion.
        if (probe_.active && !probe_.acked) {
            const auto it = members_.find(probe_.target);
            if (it != members_.end()) {
                suspect(it->second);
            }
        }
        probe_.active = false;
        if (leaving_) {
            return;
        }
        if (const auto target = next_target()) {
            probe_ = Probe{true, *target, ++seq_, now_, false, false};
            SwimMessage ping;
            ping.type = SwimMessageType::ping;
            ping.to = *target;
            ping.seq = probe_.seq;
            send(std::move(ping));
            ++stats_.probes;
        }
        if (config_.push_pull_periods > 0 && periods_ % static_cast<std::uint64_t>(config_.push_pull_periods) == 0) {
            const auto peers = live_peers(kNoNode);
            if (!peers.empty()) {
                push_pull(peers[rng_() % peers.size()], {});
            }
        }
        if (config_.seed_retry_periods > 0 && periods_ % static_cast<std::uint64_t>(config_.seed_retry_periods) == 0) {
            for (const Member& seed : seeds_) {
                const auto it = members_.find(seed.id);
                if (it == members_.end() || !live(it->second.state)) {
                    push_pull(seed.id, seed.address);
                }
            }
        }
    }

    void push_pull(NodeId to, const std::string& address, SwimMessageType type = SwimMessageType::push_pull) {
        SwimMessage m;
        m.type = type;
        m.to = to;
        m.to_address = address;
        ++stats_.push_pulls;
        send(std::move(m), /*full_state=*/true);
    }

    void tick() {
        ++now_;
        if (now_ % static_cast<std::uint64_t>(config_.protocol_period_ticks) == 0) {
            start_period();
        } else if (probe_.active && !probe_.acked && !probe_.indirect_sent &&
                   now_ - probe_.started >= static_cast<std::uint64_t>(config_.ack_timeout_ticks)) {
            // Indirect probe through k other members.
            probe_.indirect_sent = true;
            auto peers = live_peers(probe_.target);
            std::shuffle(peers.begin(), peers.end(), rng_);
            peers.resize(std::min(peers.size(), config_.indirect_checks));
            const std::string address = address_of(probe_.target);
            for (const NodeId relay : peers) {
                SwimMessage req;
                req.type = SwimMessageType::ping_req;
                req.to = relay;
                req.seq = probe_.seq;
                req.target = probe_.target;
                req.target_address = address;
                send(std::move(req));
                ++stats_.indirect_probes;
            }
        }
        // Suspicion timeouts and tombstone eviction.
        const auto timeout = static_cast<std::uint64_t>(suspicion_timeout());
        const auto tombstone = static_cast<std::uint64_t>(config_.tombstone_ticks);
        for (auto it = members_.begin(); it != members_.end();) {
            MemberInfo& m = it->second;
            if (m.state == MemberState::suspect && now_ - m.state_since_tick >= timeout) {
                set_state(m, MemberState::dead, m.incarnation);
                enqueue(update_of(m));
                event(SwimEvent::Kind::failed, m.id, m.incarnation);
            } else if (!live(m.state) && now_ - m.state_since_tick >= tombstone) {
                event(SwimEvent::Kind::evicted, m.id, m.incarnation);
                gossip_.erase(m.id);
                telemetry_gossip_.erase(m.id);
                it = members_.erase(it);
                continue;
            }
            ++it;
        }
        std::erase_if(relays_, [&](const auto& entry) { return entry.second.expires <= now_; });
    }

    std::error_code step(const SwimMessage& m) {
        if (m.to != config_.id || m.from == config_.id || m.from == kNoNode) {
            return ControlErrc::invalid_argument;
        }
        for (const MemberUpdate& u : m.updates) {
            apply(u);
        }
        for (const TelemetryUpdate& t : m.telemetry) {
            apply(t);
        }
        switch (m.type) {
            case SwimMessageType::ping: {
                SwimMessage ack;
                ack.type = SwimMessageType::ack;
                ack.to = m.from;
                ack.to_address = m.from_address;
                ack.seq = m.seq;
                ack.target = config_.id;
                send(std::move(ack));
                break;
            }
            case SwimMessageType::ack:
                if (probe_.active && m.seq == probe_.seq && m.target == probe_.target) {
                    probe_.acked = true;
                } else if (const auto it = relays_.find(m.seq); it != relays_.end() && it->second.target == m.from) {
                    SwimMessage forward;
                    forward.type = SwimMessageType::ack;
                    forward.to = it->second.origin;
                    forward.to_address = it->second.origin_address;
                    forward.seq = it->second.origin_seq;
                    forward.target = it->second.target;
                    send(std::move(forward));
                    relays_.erase(it);
                }
                break;
            case SwimMessageType::ping_req: {
                const std::uint64_t seq = ++seq_;
                relays_[seq] = Relay{m.from, m.from_address, m.seq, m.target,
                                     now_ + static_cast<std::uint64_t>(config_.protocol_period_ticks)};
                SwimMessage ping;
                ping.type = SwimMessageType::ping;
                ping.to = m.target;
                ping.to_address = m.target_address;
                ping.seq = seq;
                send(std::move(ping));
                break;
            }
            case SwimMessageType::push_pull: push_pull(m.from, m.from_address, SwimMessageType::push_pull_reply); break;
            case SwimMessageType::push_pull_reply: break;
        }
        return {};
    }
};

// ----------------------------------------------------------------------------------------------
// SwimNode
// ----------------------------------------------------------------------------------------------

SwimNode::SwimNode(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SwimNode::~SwimNode() = default;

std::error_code SwimNode::create(const SwimConfig& config, std::unique_ptr<SwimNode>& out) {
    if (config.id == kNoNode || config.protocol_period_ticks < 2 || config.ack_timeout_ticks < 1 ||
        config.ack_timeout_ticks >= config.protocol_period_ticks || config.suspicion_multiplier < 1 ||
        config.tombstone_ticks < 1 || config.retransmit_multiplier < 1 || config.max_updates_per_message == 0) {
        return ControlErrc::invalid_argument;
    }
    out.reset(new SwimNode(std::make_unique<Impl>(config)));
    return {};
}

void SwimNode::join(std::span<const Member> seeds) {
    Impl& s = *impl_;
    for (const Member& seed : seeds) {
        if (seed.id != s.config_.id && std::none_of(s.seeds_.begin(), s.seeds_.end(),
                                                    [&](const Member& m) { return m.id == seed.id; })) {
            s.seeds_.push_back(seed);
        }
    }
    for (const Member& seed : s.seeds_) {
        s.push_pull(seed.id, seed.address);
    }
}

void SwimNode::leave() {
    Impl& s = *impl_;
    if (s.leaving_) {
        return;
    }
    s.leaving_ = true;
    ++s.incarnation_;
    s.enqueue(s.self_update());
    // Tell a few members right away, so the departure does not wait for the next probe.
    auto peers = s.live_peers(kNoNode);
    std::shuffle(peers.begin(), peers.end(), s.rng_);
    peers.resize(std::min<std::size_t>(peers.size(), s.config_.indirect_checks));
    for (const NodeId peer : peers) {
        s.push_pull(peer, {});
    }
}

void SwimNode::tick() { impl_->tick(); }
std::error_code SwimNode::step(const SwimMessage& message) { return impl_->step(message); }

void SwimNode::set_telemetry(Telemetry telemetry) {
    Impl& s = *impl_;
    telemetry.version = s.telemetry_.version + 1;
    s.telemetry_ = telemetry;
    s.enqueue(TelemetryUpdate{s.config_.id, telemetry});
}

std::vector<SwimMessage> SwimNode::take_messages() { return std::exchange(impl_->outbox_, {}); }
std::vector<SwimEvent> SwimNode::take_events() { return std::exchange(impl_->events_, {}); }

std::vector<MemberInfo> SwimNode::members() const {
    const Impl& s = *impl_;
    std::vector<MemberInfo> out;
    MemberInfo self;
    self.id = s.config_.id;
    self.address = s.config_.address;
    self.state = s.leaving_ ? MemberState::left : MemberState::alive;
    self.incarnation = s.incarnation_;
    self.telemetry = s.telemetry_;
    out.push_back(self);
    for (const auto& [id, m] : s.members_) {
        out.push_back(m);
    }
    return out;
}

std::optional<MemberInfo> SwimNode::member(NodeId id) const {
    for (MemberInfo& m : members()) {
        if (m.id == id) {
            return m;
        }
    }
    return std::nullopt;
}

std::size_t SwimNode::live_count() const { return impl_->live_count(); }
std::uint64_t SwimNode::incarnation() const noexcept { return impl_->incarnation_; }
std::uint64_t SwimNode::now() const noexcept { return impl_->now_; }
SwimStats SwimNode::stats() const noexcept { return impl_->stats_; }
int SwimNode::suspicion_timeout_ticks() const { return impl_->suspicion_timeout(); }

}  // namespace blackbox::control
