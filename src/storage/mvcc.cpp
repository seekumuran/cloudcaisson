#include "blackbox/storage/mvcc.hpp"

#include "checksum.hpp"

#include <algorithm>

namespace blackbox::storage {

namespace {

constexpr std::size_t kScanBatch = 128;
constexpr std::size_t kGcBatch = 256;

std::string to_string(ByteView bytes) { return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()); }

ByteView view(const std::string& text) { return ByteView(reinterpret_cast<const std::byte*>(text.data()), text.size()); }

void put_u32(std::vector<std::byte>& out, std::uint32_t value) {
    for (std::size_t i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xFFu));
    }
}

void put_u64(std::vector<std::byte>& out, std::uint64_t value) {
    for (std::size_t i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xFFu));
    }
}

void put_string(std::vector<std::byte>& out, const std::string& text) {
    put_u32(out, static_cast<std::uint32_t>(text.size()));
    const ByteView bytes = view(text);
    out.insert(out.end(), bytes.begin(), bytes.end());
}

/// Redo record: u32 payload length, u32 CRC-32C(payload), payload = u64 commit ts,
/// u32 write count, then per write: u8 kind (1 put, 0 delete), u32 key length, key,
/// u32 value length, value.
std::vector<std::byte> encode_commit(Timestamp ts, const std::map<std::string, std::optional<std::string>>& writes) {
    std::vector<std::byte> payload;
    put_u64(payload, ts);
    put_u32(payload, static_cast<std::uint32_t>(writes.size()));
    for (const auto& [key, value] : writes) {
        payload.push_back(std::byte{static_cast<std::uint8_t>(value.has_value() ? 1 : 0)});
        put_string(payload, key);
        put_string(payload, value.value_or(std::string()));
    }
    std::vector<std::byte> record;
    put_u32(record, static_cast<std::uint32_t>(payload.size()));
    put_u32(record, detail::crc32c(payload));
    record.insert(record.end(), payload.begin(), payload.end());
    return record;
}

}  // namespace

// ----------------------------------------------------------------------------------------------
// Store: open, replay, shutdown
// ----------------------------------------------------------------------------------------------

std::error_code MvccStore::open(const MvccOptions& options, std::unique_ptr<MvccStore>& out) {
    std::unique_ptr<MvccStore> store(new MvccStore(options));
    if (options.log != nullptr) {
        if (std::error_code ec = store->replay()) {
            return ec;
        }
    }
    if (options.background_gc) {
        store->gc_thread_ = std::thread([raw = store.get()] { raw->gc_loop(); });
    }
    out = std::move(store);
    return {};
}

MvccStore::~MvccStore() {
    {
        const std::lock_guard lock(gc_mutex_);
        stopping_ = true;
    }
    gc_wake_.notify_all();
    if (gc_thread_.joinable()) {
        gc_thread_.join();
    }
}

std::error_code MvccStore::replay() {
    LogStorage& log = *options_.log;
    std::uint64_t size = 0;
    if (std::error_code ec = log.size(size)) {
        return ec;
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    std::size_t read = 0;
    if (std::error_code ec = log.read_at(0, bytes, read)) {
        return ec;
    }
    if (read != bytes.size()) {
        return StorageErrc::short_read;
    }
    const ByteView all(bytes);
    std::size_t pos = 0;
    while (pos + 8 <= all.size()) {
        const std::size_t length = detail::load_le32(all.subspan(pos, 4));
        if (pos + 8 + length > all.size()) {
            break;
        }
        const ByteView payload = all.subspan(pos + 8, length);
        if (detail::crc32c(payload) != detail::load_le32(all.subspan(pos + 4, 4)) || payload.size() < 12) {
            break;
        }
        const Timestamp ts = detail::load_le64(payload.first(8));
        const std::size_t count = detail::load_le32(payload.subspan(8, 4));
        std::size_t at = 12;
        bool ok = ts > last_committed_.load();
        std::vector<std::pair<std::string, std::optional<std::string>>> writes;
        const auto take = [&](std::string& out) {
            if (at + 4 > payload.size()) {
                return false;
            }
            const std::size_t n = detail::load_le32(payload.subspan(at, 4));
            if (at + 4 + n > payload.size()) {
                return false;
            }
            out = to_string(payload.subspan(at + 4, n));
            at += 4 + n;
            return true;
        };
        for (std::size_t i = 0; ok && i < count; ++i) {
            if (at >= payload.size()) {
                ok = false;
                break;
            }
            const bool is_put = payload[at] == std::byte{1};
            ++at;
            std::string key;
            std::string value;
            ok = take(key) && take(value);
            if (ok) {
                writes.emplace_back(std::move(key), is_put ? std::optional<std::string>(std::move(value)) : std::nullopt);
            }
        }
        if (!ok || at != payload.size()) {
            break;
        }
        for (auto& [key, value] : writes) {
            auto& chain = index_[key];
            if (!chain) {
                chain = std::make_unique<Chain>();
            }
            chain->versions.push_back(Version{ts, std::move(value)});
            live_versions_.fetch_add(1, std::memory_order_relaxed);
        }
        last_committed_.store(ts, std::memory_order_release);
        ++replayed_commits_;
        pos += 8 + length;
    }
    if (pos < all.size()) {  // a torn or damaged tail: cut it so new commits follow valid ones
        if (std::error_code ec = log.truncate(pos)) {
            return ec;
        }
        if (std::error_code ec = log.sync()) {
            return ec;
        }
    }
    log_end_ = pos;
    return {};
}

// ----------------------------------------------------------------------------------------------
// Store: transactions and reads
// ----------------------------------------------------------------------------------------------

std::unique_ptr<MvccTransaction> MvccStore::begin(IsolationLevel isolation) {
    const std::lock_guard lock(registry_mutex_);
    // Taking read_ts and registering happen together, so a GC pass can never compute a
    // watermark above a snapshot that is about to start.
    const Timestamp read_ts = last_committed_.load(std::memory_order_acquire);
    const std::uint64_t id = next_txn_id_++;
    active_.emplace(id, read_ts);
    return std::unique_ptr<MvccTransaction>(new MvccTransaction(*this, id, read_ts, isolation));
}

void MvccStore::unregister(std::uint64_t id) {
    const std::lock_guard lock(registry_mutex_);
    active_.erase(id);
}

Timestamp MvccStore::watermark() const {
    const std::lock_guard lock(registry_mutex_);
    Timestamp mark = last_committed_.load(std::memory_order_acquire);
    for (const auto& [id, read_ts] : active_) {
        mark = std::min(mark, read_ts);
    }
    return mark;
}

std::size_t MvccStore::active_transactions() const {
    const std::lock_guard lock(registry_mutex_);
    return active_.size();
}

MvccStore::Lookup MvccStore::read_version(const std::string& key, Timestamp at, std::string& value) const {
    const std::shared_lock index(index_mutex_);
    const auto it = index_.find(key);
    if (it == index_.end()) {
        return Lookup::absent;
    }
    const std::lock_guard chain(it->second->mutex);
    const auto& versions = it->second->versions;
    for (auto v = versions.rbegin(); v != versions.rend(); ++v) {
        if (v->ts <= at) {
            if (!v->value) {
                return Lookup::deleted;
            }
            value = *v->value;
            return Lookup::found;
        }
    }
    return Lookup::absent;
}

Timestamp MvccStore::newest_ts(const std::string& key) const {
    const auto it = index_.find(key);
    if (it == index_.end()) {
        return 0;
    }
    const std::lock_guard chain(it->second->mutex);
    return it->second->versions.empty() ? 0 : it->second->versions.back().ts;
}

std::size_t MvccStore::version_count(ByteView key) const {
    const std::shared_lock index(index_mutex_);
    const auto it = index_.find(to_string(key));
    if (it == index_.end()) {
        return 0;
    }
    const std::lock_guard chain(it->second->mutex);
    return it->second->versions.size();
}

// ----------------------------------------------------------------------------------------------
// Store: commit
// ----------------------------------------------------------------------------------------------

std::error_code MvccStore::commit(MvccTransaction& txn) {
    std::unique_lock commit_lock(commit_mutex_);
    if (log_failure_) {
        txn.finish(MvccTransaction::State::aborted);
        return log_failure_;
    }
    {
        const std::shared_lock index(index_mutex_);
        // First committer wins: anything committed to our keys after our snapshot loses us
        // the race.
        for (const auto& [key, value] : txn.write_set_) {
            if (newest_ts(key) > txn.read_ts_) {
                write_conflicts_.fetch_add(1, std::memory_order_relaxed);
                txn.finish(MvccTransaction::State::aborted);
                return StorageErrc::write_conflict;
            }
        }
        if (txn.isolation_ == IsolationLevel::serializable) {
            // Backward validation: everything we read must be unchanged since our snapshot.
            bool stale = std::any_of(txn.read_keys_.begin(), txn.read_keys_.end(),
                                     [&](const std::string& key) { return newest_ts(key) > txn.read_ts_; });
            for (const auto& [from, to] : txn.read_ranges_) {
                for (auto it = index_.lower_bound(from); !stale && it != index_.end() && it->first <= to; ++it) {
                    const std::lock_guard chain(it->second->mutex);
                    stale = !it->second->versions.empty() && it->second->versions.back().ts > txn.read_ts_;
                }
            }
            if (stale) {
                serialization_failures_.fetch_add(1, std::memory_order_relaxed);
                txn.finish(MvccTransaction::State::aborted);
                return StorageErrc::serialization_failure;
            }
        }
    }

    const Timestamp ts = last_committed_.load(std::memory_order_relaxed) + 1;
    if (options_.log != nullptr) {
        // Logged before it becomes visible: a commit nobody could see yet is the only kind
        // a crash may lose, and it was never acknowledged.
        const auto record = encode_commit(ts, txn.write_set_);
        std::error_code ec = options_.log->write_at(log_end_, record);
        if (!ec && options_.sync_commits) {
            ec = options_.log->sync();
        }
        if (ec) {
            log_failure_ = ec;
            txn.finish(MvccTransaction::State::aborted);
            return ec;
        }
        log_end_ += record.size();
    }
    {
        const std::unique_lock index(index_mutex_);
        for (const auto& [key, value] : txn.write_set_) {
            auto& chain = index_[key];
            if (!chain) {
                chain = std::make_unique<Chain>();
            }
            const std::lock_guard lock(chain->mutex);
            chain->versions.push_back(Version{ts, value});
        }
        live_versions_.fetch_add(txn.write_set_.size(), std::memory_order_relaxed);
        // Published while readers are still shut out, so a snapshot at `ts` sees all of it.
        last_committed_.store(ts, std::memory_order_release);
    }
    txn.commit_ts_ = ts;
    txn.finish(MvccTransaction::State::committed);
    commits_.fetch_add(1, std::memory_order_relaxed);
    return {};
}

// ----------------------------------------------------------------------------------------------
// Store: garbage collection
// ----------------------------------------------------------------------------------------------

void MvccStore::collect_garbage() {
    const std::lock_guard pass(gc_pass_mutex_);
    const Timestamp mark = watermark();
    std::vector<std::string> dead;
    std::string cursor;
    bool first = true;
    for (;;) {  // trim chains, a batch at a time, under the shared index lock
        const std::shared_lock index(index_mutex_);
        auto it = first ? index_.begin() : index_.upper_bound(cursor);
        for (std::size_t n = 0; it != index_.end() && n < kGcBatch; ++it, ++n) {
            Chain& chain = *it->second;
            const std::lock_guard lock(chain.mutex);
            auto& versions = chain.versions;
            // Every snapshot reads at >= mark, so nothing older than the newest version at or
            // below the mark is reachable.
            std::size_t keep_from = 0;
            for (std::size_t i = versions.size(); i-- > 0;) {
                if (versions[i].ts <= mark) {
                    keep_from = i;
                    break;
                }
            }
            if (keep_from > 0) {
                versions.erase(versions.begin(), versions.begin() + static_cast<std::ptrdiff_t>(keep_from));
                versions_reclaimed_.fetch_add(keep_from, std::memory_order_relaxed);
                live_versions_.fetch_sub(keep_from, std::memory_order_relaxed);
            }
            if (versions.size() == 1 && !versions.front().value && versions.front().ts <= mark) {
                dead.push_back(it->first);  // only an old tombstone left
            }
            cursor = it->first;
        }
        if (it == index_.end()) {
            break;
        }
        first = false;
    }
    for (std::size_t start = 0; start < dead.size(); start += kGcBatch) {
        const std::unique_lock index(index_mutex_);
        for (std::size_t i = start; i < std::min(dead.size(), start + kGcBatch); ++i) {
            const auto it = index_.find(dead[i]);
            if (it == index_.end()) {
                continue;
            }
            const auto& versions = it->second->versions;  // exclusive index lock: no other users
            if (versions.size() == 1 && !versions.front().value && versions.front().ts <= mark) {
                index_.erase(it);  // a commit since the trim pass would have added a version
                keys_removed_.fetch_add(1, std::memory_order_relaxed);
                live_versions_.fetch_sub(1, std::memory_order_relaxed);
            }
        }
    }
    gc_runs_.fetch_add(1, std::memory_order_relaxed);
}

void MvccStore::gc_loop() {
    std::unique_lock lock(gc_mutex_);
    while (!stopping_) {
        if (gc_wake_.wait_for(lock, options_.gc_interval, [this] { return stopping_; })) {
            break;
        }
        lock.unlock();
        collect_garbage();
        lock.lock();
    }
}

MvccStats MvccStore::stats() const {
    MvccStats s;
    s.commits = commits_.load();
    s.read_only_commits = read_only_commits_.load();
    s.write_conflicts = write_conflicts_.load();
    s.serialization_failures = serialization_failures_.load();
    s.user_aborts = user_aborts_.load();
    s.gc_runs = gc_runs_.load();
    s.versions_reclaimed = versions_reclaimed_.load();
    s.keys_removed = keys_removed_.load();
    s.live_versions = live_versions_.load();
    s.replayed_commits = replayed_commits_;
    const std::shared_lock index(index_mutex_);
    s.keys = index_.size();
    return s;
}

// ----------------------------------------------------------------------------------------------
// Transaction
// ----------------------------------------------------------------------------------------------

MvccTransaction::~MvccTransaction() {
    if (state_ == State::active) {
        abort();
    }
}

void MvccTransaction::finish(State state) {
    state_ = state;
    store_.unregister(id_);
}

void MvccTransaction::abort() {
    if (state_ != State::active) {
        return;
    }
    store_.user_aborts_.fetch_add(1, std::memory_order_relaxed);
    finish(State::aborted);
}

std::error_code MvccTransaction::get(ByteView key, std::vector<std::byte>& value) {
    if (state_ != State::active) {
        return StorageErrc::transaction_closed;
    }
    std::string k = to_string(key);
    if (const auto own = write_set_.find(k); own != write_set_.end()) {
        if (!own->second) {
            return StorageErrc::key_not_found;
        }
        const ByteView bytes = view(*own->second);
        value.assign(bytes.begin(), bytes.end());
        return {};
    }
    std::string found;
    const MvccStore::Lookup result = store_.read_version(k, read_ts_, found);
    read_keys_.insert(std::move(k));
    if (result != MvccStore::Lookup::found) {
        return StorageErrc::key_not_found;
    }
    const ByteView bytes = view(found);
    value.assign(bytes.begin(), bytes.end());
    return {};
}

std::error_code MvccTransaction::write(ByteView key, std::optional<std::string> value) {
    if (state_ != State::active) {
        return StorageErrc::transaction_closed;
    }
    std::string k = to_string(key);
    Timestamp newest = 0;
    {
        const std::shared_lock index(store_.index_mutex_);
        newest = store_.newest_ts(k);
    }
    if (newest > read_ts_) {
        // Doomed: someone committed this key after our snapshot. Fail now, not at commit.
        store_.write_conflicts_.fetch_add(1, std::memory_order_relaxed);
        finish(State::aborted);
        return StorageErrc::write_conflict;
    }
    write_set_[std::move(k)] = std::move(value);
    return {};
}

std::error_code MvccTransaction::put(ByteView key, ByteView value) { return write(key, to_string(value)); }

std::error_code MvccTransaction::erase(ByteView key) { return write(key, std::nullopt); }

std::error_code MvccTransaction::scan(ByteView from_bytes, ByteView to_bytes,
                                      const std::function<bool(ByteView, ByteView)>& visit) {
    if (state_ != State::active) {
        return StorageErrc::transaction_closed;
    }
    const std::string from = to_string(from_bytes);
    const std::string to = to_string(to_bytes);
    read_ranges_.emplace_back(from, to);
    // Snapshot the write set's range: `visit` may write through this transaction.
    const std::map<std::string, std::optional<std::string>> own(write_set_.lower_bound(from), write_set_.upper_bound(to));
    auto mine = own.begin();
    const auto emit_own_before = [&](const std::string* limit) {
        for (; mine != own.end() && (limit == nullptr || mine->first < *limit); ++mine) {
            if (mine->second && !visit(view(mine->first), view(*mine->second))) {
                return false;
            }
        }
        return true;
    };

    std::string cursor;
    bool first = true;
    for (;;) {
        std::vector<std::pair<std::string, std::string>> batch;  // visible committed entries
        std::string last_examined;
        bool more = false;
        {
            const std::shared_lock index(store_.index_mutex_);
            auto it = first ? store_.index_.lower_bound(from) : store_.index_.upper_bound(cursor);
            std::size_t n = 0;
            for (; it != store_.index_.end() && it->first <= to && n < kScanBatch; ++it, ++n) {
                last_examined = it->first;
                const std::lock_guard chain(it->second->mutex);
                const auto& versions = it->second->versions;
                for (auto v = versions.rbegin(); v != versions.rend(); ++v) {
                    if (v->ts <= read_ts_) {
                        if (v->value) {
                            batch.emplace_back(it->first, *v->value);
                        }
                        break;
                    }
                }
            }
            more = n == kScanBatch && it != store_.index_.end() && it->first <= to;
        }
        // Merge with our own writes, outside the lock (visit may call back into us).
        for (const auto& [key, value] : batch) {
            if (!emit_own_before(&key)) {
                return {};
            }
            if (mine != own.end() && mine->first == key) {
                const bool keep_going = !mine->second || visit(view(key), view(*mine->second));
                ++mine;
                if (!keep_going) {
                    return {};
                }
                continue;
            }
            if (!visit(view(key), view(value))) {
                return {};
            }
        }
        if (!more) {
            break;
        }
        cursor = last_examined;
        first = false;
    }
    emit_own_before(nullptr);
    return {};
}

std::error_code MvccTransaction::commit() {
    if (state_ != State::active) {
        return StorageErrc::transaction_closed;
    }
    if (write_set_.empty()) {
        // Read-only: it serialises at its snapshot and cannot conflict.
        store_.read_only_commits_.fetch_add(1, std::memory_order_relaxed);
        finish(State::committed);
        return {};
    }
    return store_.commit(*this);
}

}  // namespace blackbox::storage
