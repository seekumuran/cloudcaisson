#include "blackbox/ledger/ledger.hpp"

#include "blackbox/wire/crc32c.hpp"

#include <algorithm>
#include <utility>

namespace blackbox::ledger {

namespace ed25519 = hitl::ed25519;

// ------------------------------------------------------------------------------------ errors

namespace {

class LedgerCategory final : public std::error_category {
public:
    const char* name() const noexcept override { return "bb-ledger"; }
    std::string message(int code) const override {
        switch (static_cast<LedgerErrc>(code)) {
            case LedgerErrc::invalid_argument: return "invalid argument";
            case LedgerErrc::storage_failure: return "the ledger could not be read or written";
            case LedgerErrc::log_corrupt: return "the ledger log is corrupt";
            case LedgerErrc::tampered: return "the ledger contradicts a signed tree head: it was tampered with";
            case LedgerErrc::bad_signature: return "a tree head signature does not verify";
            case LedgerErrc::not_consistent: return "the tree head does not extend the trusted one";
            case LedgerErrc::rollback: return "the tree head is older than the trusted one";
            case LedgerErrc::out_of_range: return "index or tree size out of range";
        }
        return "unknown bb-ledger error";
    }
};

// ------------------------------------------------------------------------------------ codec

class Writer {
public:
    explicit Writer(std::vector<std::byte>& out) noexcept : out_(out) {}
    void u8(std::uint8_t v) { out_.push_back(static_cast<std::byte>(v)); }
    void u32(std::uint32_t v) { put(v, 4); }
    void u64(std::uint64_t v) { put(v, 8); }
    void i64(std::int64_t v) { put(static_cast<std::uint64_t>(v), 8); }
    void str(std::string_view s) {
        u32(static_cast<std::uint32_t>(s.size()));
        for (const char c : s) {
            out_.push_back(static_cast<std::byte>(c));
        }
    }
    void raw(std::span<const std::byte> b) { out_.insert(out_.end(), b.begin(), b.end()); }

private:
    void put(std::uint64_t v, int width) {
        for (int i = 0; i < width; ++i) {
            out_.push_back(static_cast<std::byte>((v >> (8 * i)) & 0xFFu));
        }
    }
    std::vector<std::byte>& out_;
};

class Reader {
public:
    explicit Reader(std::span<const std::byte> in) noexcept : in_(in) {}
    std::uint8_t u8() { return static_cast<std::uint8_t>(get(1)); }
    std::uint32_t u32() { return static_cast<std::uint32_t>(get(4)); }
    std::uint64_t u64() { return get(8); }
    std::int64_t i64() { return static_cast<std::int64_t>(get(8)); }
    std::string str() {
        const std::uint32_t n = u32();
        if (!ok_ || n > remaining()) {
            ok_ = false;
            return {};
        }
        std::string s(reinterpret_cast<const char*>(in_.data() + pos_), n);
        pos_ += n;
        return s;
    }
    template <std::size_t N>
    void raw(std::array<std::byte, N>& out) {
        if (!ok_ || N > remaining()) {
            ok_ = false;
            return;
        }
        std::copy_n(in_.data() + pos_, N, out.begin());
        pos_ += N;
    }
    [[nodiscard]] bool done() const noexcept { return ok_ && pos_ == in_.size(); }
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] std::size_t remaining() const noexcept { return in_.size() - pos_; }

private:
    std::uint64_t get(std::size_t width) {
        if (!ok_ || width > remaining()) {
            ok_ = false;
            return 0;
        }
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < width; ++i) {
            v |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(in_[pos_ + i])) << (8 * i);
        }
        pos_ += width;
        return v;
    }
    std::span<const std::byte> in_;
    std::size_t pos_{0};
    bool ok_{true};
};

constexpr std::uint8_t kEntryVersion = 1;
constexpr std::string_view kTreeHeadDomain = "BLACKBOX-LEDGER-STH-v1";
enum class RecordType : std::uint8_t { entry = 1, tree_head = 2 };
constexpr std::size_t kMaxRecord = 16u << 20;

void write_head(Writer& w, const SignedTreeHead& h) {
    w.str(h.log_id);
    w.u64(h.size);
    w.raw(h.root);
    w.i64(h.timestamp_ms);
    w.raw(h.signature);
}

bool read_head(Reader& r, SignedTreeHead& h) {
    h.log_id = r.str();
    h.size = r.u64();
    r.raw(h.root);
    h.timestamp_ms = r.i64();
    r.raw(h.signature);
    return r.done();
}

/// [len][~len][type + payload][crc32c(type + payload)]
std::vector<std::byte> frame(RecordType type, const std::vector<std::byte>& payload) {
    std::vector<std::byte> body;
    body.reserve(payload.size() + 1);
    body.push_back(static_cast<std::byte>(type));
    body.insert(body.end(), payload.begin(), payload.end());
    std::vector<std::byte> out;
    Writer w(out);
    w.u32(static_cast<std::uint32_t>(body.size()));
    w.u32(~static_cast<std::uint32_t>(body.size()));
    w.raw(body);
    w.u32(wire::crc32c(body));
    return out;
}

}  // namespace

const std::error_category& ledger_category() noexcept {
    static const LedgerCategory category;
    return category;
}

std::error_code make_error_code(LedgerErrc code) noexcept { return {static_cast<int>(code), ledger_category()}; }

std::string_view to_string(EntryKind kind) noexcept {
    switch (kind) {
        case EntryKind::request: return "request";
        case EntryKind::policy_decision: return "policy_decision";
        case EntryKind::sql_query: return "sql_query";
        case EntryKind::workflow_transition: return "workflow_transition";
        case EntryKind::approval: return "approval";
        case EntryKind::custom: return "custom";
    }
    return "unknown";
}

std::vector<std::byte> encode(const Entry& e) {
    std::vector<std::byte> out;
    Writer w(out);
    w.u8(kEntryVersion);
    w.u8(static_cast<std::uint8_t>(e.kind));
    w.i64(e.timestamp_ms);
    w.str(e.source);
    w.str(e.actor);
    w.str(e.action);
    w.str(e.target);
    w.str(e.outcome);
    w.u32(static_cast<std::uint32_t>(e.details.size()));
    for (const auto& [k, v] : e.details) {
        w.str(k);
        w.str(v);
    }
    return out;
}

std::optional<Entry> decode_entry(std::span<const std::byte> bytes) {
    Reader r(bytes);
    if (r.u8() != kEntryVersion) {
        return std::nullopt;
    }
    Entry e;
    const std::uint8_t kind = r.u8();
    e.timestamp_ms = r.i64();
    e.source = r.str();
    e.actor = r.str();
    e.action = r.str();
    e.target = r.str();
    e.outcome = r.str();
    const std::uint32_t n = r.u32();
    if (!r.ok() || kind < 1 || kind > static_cast<std::uint8_t>(EntryKind::custom) || n > r.remaining() / 8) {
        return std::nullopt;
    }
    e.kind = static_cast<EntryKind>(kind);
    std::string previous;
    for (std::uint32_t i = 0; i < n; ++i) {
        std::string k = r.str();
        std::string v = r.str();
        if (!r.ok() || (i > 0 && k <= previous)) {
            return std::nullopt;  // Keys strictly ascending: the only canonical encoding.
        }
        previous = k;
        e.details.emplace(std::move(k), std::move(v));
    }
    if (!r.done()) {
        return std::nullopt;
    }
    return e;
}

Hash entry_leaf_hash(const Entry& entry) { return leaf_hash(encode(entry)); }

std::vector<std::byte> tree_head_message(const SignedTreeHead& head) {
    std::vector<std::byte> out;
    Writer w(out);
    w.str(kTreeHeadDomain);
    w.str(head.log_id);
    w.u64(head.size);
    w.raw(head.root);
    w.i64(head.timestamp_ms);
    return out;
}

bool verify_tree_head(const SignedTreeHead& head, const ed25519::PublicKey& key) {
    return ed25519::verify(key, tree_head_message(head), head.signature);
}

bool verify_entry_inclusion(const Entry& entry, std::uint64_t index, const SignedTreeHead& head,
                            std::span<const Hash> proof, const ed25519::PublicKey& key) {
    return verify_tree_head(head, key) && verify_inclusion(entry_leaf_hash(entry), index, head.size, proof, head.root);
}

// ------------------------------------------------------------------------------------ scanning

namespace {

/// The result of reading a log from bytes and checking it against itself.
struct Scan {
    std::error_code error;
    VerificationReport report;
    MerkleTree tree;
    std::vector<Entry> entries;
    std::vector<SignedTreeHead> heads;
    std::size_t valid_bytes{0};  ///< Everything before a torn tail.
};

Scan scan(std::span<const std::byte> all, const ed25519::PublicKey& key, std::string_view log_id) {
    Scan s;
    const auto fail = [&](LedgerErrc code, std::string problem) {
        s.error = code;
        s.report.problem = std::move(problem);
        return std::move(s);
    };
    std::size_t pos = 0;
    std::uint64_t verified_size = 0;  // the largest size a verified tree head has covered
    std::int64_t last_time = 0;
    while (pos < all.size()) {
        if (all.size() - pos < 8) {
            break;  // torn header
        }
        Reader header(all.subspan(pos, 8));
        const std::uint32_t length = header.u32();
        const std::uint32_t check = header.u32();
        if (check != ~length || length == 0 || length > kMaxRecord) {
            return fail(LedgerErrc::log_corrupt, "bad record header at byte " + std::to_string(pos));
        }
        if (all.size() - pos - 8 < static_cast<std::size_t>(length) + 4) {
            break;  // torn record
        }
        const std::span<const std::byte> body = all.subspan(pos + 8, length);
        Reader crc_reader(all.subspan(pos + 8 + length, 4));
        if (crc_reader.u32() != wire::crc32c(body)) {
            return fail(LedgerErrc::log_corrupt, "checksum mismatch in the record at byte " + std::to_string(pos));
        }
        const auto type = static_cast<RecordType>(std::to_integer<std::uint8_t>(body[0]));
        const std::span<const std::byte> payload = body.subspan(1);
        if (type == RecordType::entry) {
            std::optional<Entry> entry = decode_entry(payload);
            if (!entry) {
                return fail(LedgerErrc::log_corrupt, "undecodable entry " + std::to_string(s.entries.size()));
            }
            if (entry->timestamp_ms < last_time) {
                return fail(LedgerErrc::tampered, "entry " + std::to_string(s.entries.size()) + " goes back in time");
            }
            last_time = entry->timestamp_ms;
            s.tree.append(leaf_hash(payload));
            s.entries.push_back(std::move(*entry));
        } else if (type == RecordType::tree_head) {
            SignedTreeHead head;
            Reader r(payload);
            if (!read_head(r, head)) {
                return fail(LedgerErrc::log_corrupt, "undecodable tree head");
            }
            if (head.log_id != log_id || !verify_tree_head(head, key)) {
                return fail(LedgerErrc::bad_signature,
                            "tree head for size " + std::to_string(head.size) + " is not signed by this ledger");
            }
            if (head.size > s.tree.size() || (!s.heads.empty() && head.size < s.heads.back().size)) {
                return fail(LedgerErrc::tampered, "tree head for size " + std::to_string(head.size) +
                                                       " does not match the entries before it");
            }
            if (*s.tree.root(head.size) != head.root) {
                s.report.suspect_from = verified_size;
                s.report.suspect_to = head.size;
                return fail(LedgerErrc::tampered, "entries [" + std::to_string(verified_size) + ", " +
                                                      std::to_string(head.size) +
                                                      ") no longer hash to the root signed for size " +
                                                      std::to_string(head.size));
            }
            verified_size = head.size;
            s.heads.push_back(std::move(head));
        } else {
            return fail(LedgerErrc::log_corrupt, "unknown record type at byte " + std::to_string(pos));
        }
        pos += 8 + length + 4;
    }
    s.valid_bytes = pos;
    s.report.ok = true;
    s.report.entries = s.tree.size();
    s.report.tree_heads = s.heads.size();
    s.report.root = s.tree.root();
    return s;
}

}  // namespace

// ------------------------------------------------------------------------------------ ledger

struct AuditLedger::Impl {
    LedgerOptions options;
    LedgerClock clock;
    ed25519::Seed seed{};
    ed25519::PublicKey key{};
    std::shared_ptr<storage::LogStorage> log;
    std::uint64_t offset{0};
    MerkleTree tree;
    std::vector<Entry> entries;
    std::vector<SignedTreeHead> heads;
    std::int64_t last_time{0};
    LedgerStats stats;
    mutable std::mutex mutex;

    ~Impl() { ed25519::secure_zero(seed); }

    std::int64_t now() {
        last_time = std::max(last_time, clock());
        return last_time;
    }

    std::error_code write(const std::vector<std::byte>& record) {
        if (!log) {
            return {};
        }
        if (log->write_at(offset, record) || (options.sync_every_append && log->sync())) {
            (void)log->truncate(offset);  // never leave half a record for the next append to follow
            return LedgerErrc::storage_failure;
        }
        offset += record.size();
        return {};
    }

    std::error_code checkpoint_locked(SignedTreeHead* out) {
        SignedTreeHead head;
        head.log_id = options.log_id;
        head.size = tree.size();
        head.root = tree.root();
        head.timestamp_ms = now();
        head.signature = ed25519::sign(seed, tree_head_message(head));
        std::vector<std::byte> payload;
        Writer w(payload);
        write_head(w, head);
        if (std::error_code ec = write(frame(RecordType::tree_head, payload))) {
            return ec;
        }
        if (log && !options.sync_every_append && log->sync()) {
            return LedgerErrc::storage_failure;
        }
        heads.push_back(head);
        ++stats.checkpoints;
        if (out != nullptr) {
            *out = std::move(head);
        }
        return {};
    }

    std::error_code read_all(std::vector<std::byte>& out) const {
        std::uint64_t size = 0;
        if (log->size(size)) {
            return LedgerErrc::storage_failure;
        }
        out.resize(static_cast<std::size_t>(size));
        std::size_t read = 0;
        if (size > 0 && (log->read_at(0, out, read) || read != out.size())) {
            return LedgerErrc::storage_failure;
        }
        return {};
    }
};

std::error_code AuditLedger::open(storage::lsm::FileSystem* fs, const ed25519::Seed& signing_key, LedgerOptions options,
                                  LedgerClock clock, std::unique_ptr<AuditLedger>& out) {
    if (!clock || options.log_id.empty()) {
        return LedgerErrc::invalid_argument;
    }
    auto impl = std::make_unique<Impl>();
    impl->options = std::move(options);
    impl->clock = std::move(clock);
    impl->seed = signing_key;
    impl->key = ed25519::public_key(signing_key);
    if (fs != nullptr) {
        if (fs->open(impl->options.log_name, true, impl->log)) {
            return LedgerErrc::storage_failure;
        }
        std::vector<std::byte> all;
        if (std::error_code ec = impl->read_all(all)) {
            return ec;
        }
        Scan s = scan(all, impl->key, impl->options.log_id);
        if (s.error) {
            return s.error;
        }
        if (s.valid_bytes != all.size()) {
            impl->stats.dropped_torn_bytes = all.size() - s.valid_bytes;
            if (impl->log->truncate(s.valid_bytes)) {
                return LedgerErrc::storage_failure;
            }
        }
        impl->offset = s.valid_bytes;
        impl->tree = std::move(s.tree);
        impl->entries = std::move(s.entries);
        impl->heads = std::move(s.heads);
        impl->stats.recovered_entries = impl->entries.size();
        for (const Entry& e : impl->entries) {
            impl->last_time = std::max(impl->last_time, e.timestamp_ms);
        }
        for (const SignedTreeHead& h : impl->heads) {
            impl->last_time = std::max(impl->last_time, h.timestamp_ms);
        }
    }
    out.reset(new AuditLedger(std::move(impl)));
    return {};
}

AuditLedger::AuditLedger(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
AuditLedger::~AuditLedger() = default;

std::error_code AuditLedger::append(Entry entry, std::uint64_t* index) {
    const std::lock_guard lock(impl_->mutex);
    entry.timestamp_ms = impl_->now();
    std::vector<std::byte> leaf = encode(entry);
    if (std::error_code ec = impl_->write(frame(RecordType::entry, leaf))) {
        ++impl_->stats.append_failures;
        return ec;
    }
    const std::uint64_t at = impl_->tree.append(leaf_hash(leaf));
    impl_->entries.push_back(std::move(entry));
    ++impl_->stats.appended;
    if (index != nullptr) {
        *index = at;
    }
    if (impl_->options.checkpoint_every != 0 && impl_->tree.size() % impl_->options.checkpoint_every == 0) {
        return impl_->checkpoint_locked(nullptr);
    }
    return {};
}

std::error_code AuditLedger::checkpoint(SignedTreeHead* out) {
    const std::lock_guard lock(impl_->mutex);
    return impl_->checkpoint_locked(out);
}

std::uint64_t AuditLedger::size() const {
    const std::lock_guard lock(impl_->mutex);
    return impl_->tree.size();
}

Hash AuditLedger::root() const {
    const std::lock_guard lock(impl_->mutex);
    return impl_->tree.root();
}

std::optional<Entry> AuditLedger::entry(std::uint64_t index) const {
    const std::lock_guard lock(impl_->mutex);
    return index < impl_->entries.size() ? std::optional<Entry>(impl_->entries[index]) : std::nullopt;
}

std::vector<Entry> AuditLedger::entries(std::uint64_t from, std::uint64_t to) const {
    const std::lock_guard lock(impl_->mutex);
    to = std::min<std::uint64_t>(to, impl_->entries.size());
    std::vector<Entry> out;
    for (std::uint64_t i = from; i < to; ++i) {
        out.push_back(impl_->entries[i]);
    }
    return out;
}

SignedTreeHead AuditLedger::latest_tree_head() const {
    const std::lock_guard lock(impl_->mutex);
    if (impl_->heads.empty()) {
        SignedTreeHead empty;
        empty.log_id = impl_->options.log_id;
        empty.root = empty_root();
        return empty;
    }
    return impl_->heads.back();
}

std::vector<SignedTreeHead> AuditLedger::tree_heads() const {
    const std::lock_guard lock(impl_->mutex);
    return impl_->heads;
}

std::error_code AuditLedger::inclusion_proof(std::uint64_t index, std::uint64_t tree_size, std::vector<Hash>& out) const {
    const std::lock_guard lock(impl_->mutex);
    std::optional<std::vector<Hash>> proof = impl_->tree.inclusion_proof(index, tree_size);
    if (!proof) {
        return LedgerErrc::out_of_range;
    }
    out = std::move(*proof);
    return {};
}

std::error_code AuditLedger::consistency_proof(std::uint64_t first, std::uint64_t second, std::vector<Hash>& out) const {
    const std::lock_guard lock(impl_->mutex);
    if (first == 0 && second <= impl_->tree.size()) {
        out.clear();
        return {};
    }
    std::optional<std::vector<Hash>> proof = impl_->tree.consistency_proof(first, second);
    if (!proof) {
        return LedgerErrc::out_of_range;
    }
    out = std::move(*proof);
    return {};
}

VerificationReport AuditLedger::verify() const {
    const std::lock_guard lock(impl_->mutex);
    VerificationReport report;
    if (!impl_->log) {
        // Memory only: re-derive every leaf from the entries and re-check every tree head.
        MerkleTree rebuilt;
        for (const Entry& e : impl_->entries) {
            rebuilt.append(entry_leaf_hash(e));
        }
        report.entries = rebuilt.size();
        report.tree_heads = impl_->heads.size();
        report.root = rebuilt.root();
        std::uint64_t verified = 0;
        for (const SignedTreeHead& h : impl_->heads) {
            if (!verify_tree_head(h, impl_->key) || h.size > rebuilt.size() || *rebuilt.root(h.size) != h.root) {
                report.problem = "tree head for size " + std::to_string(h.size) + " is contradicted";
                report.suspect_from = verified;
                report.suspect_to = h.size;
                return report;
            }
            verified = h.size;
        }
        report.ok = rebuilt.root() == impl_->tree.root();
        if (!report.ok) {
            report.problem = "the in-memory tree does not match the entries";
        }
        return report;
    }
    std::vector<std::byte> all;
    if (impl_->read_all(all)) {
        report.problem = "the log could not be read";
        return report;
    }
    Scan s = scan(all, impl_->key, impl_->options.log_id);
    if (s.error) {
        return std::move(s.report);
    }
    report = std::move(s.report);
    report.ok = false;
    if (s.valid_bytes < impl_->offset || s.tree.size() < impl_->tree.size()) {
        report.problem = "the log on storage lost entries the ledger had committed (" +
                         std::to_string(s.tree.size()) + " of " + std::to_string(impl_->tree.size()) + ")";
        report.suspect_from = s.tree.size();
        report.suspect_to = impl_->tree.size();
        return report;
    }
    if (s.tree.root(impl_->tree.size()) != impl_->tree.root() || s.heads.size() < impl_->heads.size()) {
        report.problem = "the log on storage no longer matches what the ledger committed";
        report.suspect_from = impl_->heads.empty() ? 0 : impl_->heads.back().size;
        report.suspect_to = impl_->tree.size();
        return report;
    }
    report.ok = true;
    return report;
}

const ed25519::PublicKey& AuditLedger::public_key() const noexcept { return impl_->key; }

LedgerStats AuditLedger::stats() const {
    const std::lock_guard lock(impl_->mutex);
    return impl_->stats;
}

// ------------------------------------------------------------------------------------ monitor

std::error_code LedgerMonitor::observe(const SignedTreeHead& head, std::span<const Hash> proof) {
    if (!verify_tree_head(head, key_)) {
        return LedgerErrc::bad_signature;
    }
    if (trusted_) {
        if (head.log_id != trusted_->log_id) {
            return LedgerErrc::not_consistent;
        }
        if (head.size < trusted_->size) {
            return LedgerErrc::rollback;
        }
        if (!verify_consistency(trusted_->size, head.size, trusted_->root, head.root, proof)) {
            return LedgerErrc::not_consistent;
        }
    }
    trusted_ = head;
    return {};
}

}  // namespace blackbox::ledger
