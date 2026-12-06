#pragma once

// Log-based change data capture (CDC): tails the write-ahead log and emits the row mutations
// of every committed transaction, in commit order, exactly as recovery would apply them.
//
// Isolation from the write path
// -----------------------------
// The reader only ever reads bytes below LogManager::durable_end(), straight from the
// LogStorage. Those bytes are complete, checksummed records that never change, so it takes
// no log mutex and never triggers a flush. The only cost on the OLTP side is one atomic load
// per log flush (plus a notify when a reader is parked waiting for new bytes). A slow or
// stalled consumer only grows its own lag; commits never wait on it.
//
// Semantics
// ---------
// * A transaction is emitted when its COMMIT record is durable, never earlier, so nothing a
//   crash could take back is ever published. Aborted and crash-rolled-back transactions
//   (ABORT, CLRs, END without COMMIT) are never emitted.
// * Changes inside a transaction are in log order; transactions are in commit-LSN order.
// * Positions. position() is always a record boundary from which a new reader can resume
//   without losing or repeating a transaction: everything committed before it has been
//   emitted, everything committed at or after it has not. A transaction that began before the
//   resume point is rebuilt at its COMMIT by walking its prev_lsn chain back through the
//   log, so resuming is exact even across in-flight transactions and process restarts.
// * Memory. Changes of open transactions are buffered up to max_buffered_bytes. Past that,
//   the largest open transaction drops its buffer and is rebuilt from the log at COMMIT the
//   same way, so memory stays bounded however large a transaction grows.
//
// Event encoding (encode_cdc_event), little-endian:
//   [0, 4)    magic "BBXC"
//   [4, 8)    size            whole event
//   [8, 12)   checksum        CRC-32C of bytes [12, size)
//   [12, 16)  change_count
//   [16, 24)  txn
//   [24, 32)  commit_lsn
//   [32, 40)  end_lsn
//   then change_count changes of:
//     [0]       kind (1 insert, 2 update, 3 delete)
//     [1, 4)    zero
//     [4, 8)    slot (u16) + 2 zero bytes
//     [8, 16)   lsn
//     [16, 24)  page
//     [24, 28)  before_len
//     [28, 32)  after_len
//     before bytes, after bytes

#include "blackbox/storage/log_manager.hpp"
#include "blackbox/storage/log_record.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

namespace blackbox::storage {

enum class RowChangeKind : std::uint8_t {
    insert = 1,
    update,
    erase,
};

[[nodiscard]] const char* to_string(RowChangeKind kind) noexcept;

/// One committed row mutation on a SlottedPage tuple.
struct RowChange {
    RowChangeKind kind{RowChangeKind::insert};
    Lsn lsn{kInvalidLsn};             ///< The log record that made the change.
    PageId page{kInvalidPageId};
    SlotId slot{0};
    std::vector<std::byte> before;    ///< Row image before the change (update, erase).
    std::vector<std::byte> after;     ///< Row image after the change (insert, update).
    friend bool operator==(const RowChange&, const RowChange&) = default;
};

/// A committed transaction and its row mutations, in log order.
struct CommittedTransaction {
    TxnId txn{0};
    Lsn commit_lsn{kInvalidLsn};
    /// The LSN right after the COMMIT record: a resume position once this event is handled.
    Lsn end_lsn{kInvalidLsn};
    std::vector<RowChange> changes;
    friend bool operator==(const CommittedTransaction&, const CommittedTransaction&) = default;
};

inline constexpr std::size_t kCdcEventHeaderSize = 40;
inline constexpr std::size_t kCdcChangeHeaderSize = 32;

[[nodiscard]] std::size_t cdc_event_size(const CommittedTransaction& event) noexcept;
/// Appends the event's encoding to `out`.
void encode_cdc_event(const CommittedTransaction& event, std::vector<std::byte>& out);
/// Decodes one event from the front of `bytes`; `consumed` receives its size. Fails with
/// log_corrupt on bad magic, size, checksum, kind or layout.
std::error_code decode_cdc_event(std::span<const std::byte> bytes, CommittedTransaction& out, std::size_t& consumed);

struct CdcStats {
    std::uint64_t records_scanned{0};
    std::uint64_t bytes_scanned{0};
    std::uint64_t transactions_emitted{0};
    std::uint64_t changes_emitted{0};
    std::uint64_t transactions_discarded{0};  ///< Rolled back (ABORT, or END without COMMIT).
    std::uint64_t chain_rebuilds{0};          ///< Commits rebuilt by walking prev_lsn chains.
    std::uint64_t spills{0};                  ///< Open transactions that dropped their buffer.
    std::uint64_t buffered_bytes{0};          ///< Bytes buffered for open transactions now.
    std::uint64_t open_transactions{0};
};

struct CdcReaderOptions {
    /// Where to start: a position() saved earlier (or an event's end_lsn). kInvalidLsn
    /// starts at the beginning of the log.
    Lsn start_lsn{kInvalidLsn};
    /// Start at the current durable end instead, ignoring start_lsn: only changes committed
    /// from now on.
    bool start_at_end{false};
    /// Bytes read from the storage per call.
    std::size_t read_chunk{256 * 1024};
    /// Bound on bytes buffered for open transactions before the largest one spills.
    std::size_t max_buffered_bytes{64u << 20};
};

/// Pull-based tailer. Not thread-safe: one thread drives it. It never blocks the log.
class CdcReader {
public:
    /// Opens a reader on `log` (which must outlive it). Fails with invalid_lsn if start_lsn is
    /// not a durable record boundary, invalid_argument on bad options.
    [[nodiscard]] static std::unique_ptr<CdcReader> open(LogManager& log, const CdcReaderOptions& options,
                                                         std::error_code& ec);

    /// Consumes durable records and appends every transaction that committed among them to
    /// `out`, stopping right after the `max_transactions`-th commit. Never waits for new bytes.
    std::error_code poll(std::vector<CommittedTransaction>& out,
                         std::size_t max_transactions = std::numeric_limits<std::size_t>::max());
    /// Waits until the log has durable bytes past position(), `cancel` is set, or `timeout`
    /// passes. Returns whether there is something to poll.
    bool wait(const std::atomic<bool>& cancel, std::chrono::milliseconds timeout);

    /// The resume position (see the file comment).
    [[nodiscard]] Lsn position() const noexcept { return cursor_; }
    /// Durable bytes not yet consumed.
    [[nodiscard]] std::uint64_t lag_bytes() const noexcept;
    [[nodiscard]] CdcStats stats() const noexcept;

private:
    struct OpenTxn {
        bool complete{true};  ///< changes holds every change since BEGIN.
        bool aborting{false};
        std::size_t bytes{0};
        std::vector<RowChange> changes;
    };

    CdcReader(LogManager& log, const CdcReaderOptions& options, Lsn start);
    std::error_code fill(Lsn durable);
    std::error_code read_record_at(Lsn lsn, Lsn durable, LogRecord& out);
    std::error_code rebuild(const LogRecord& commit, Lsn durable, std::vector<RowChange>& out);
    std::error_code handle(LogRecord& record, Lsn durable, std::vector<CommittedTransaction>& out, bool& emitted);
    void buffer_change(TxnId txn, OpenTxn& open, LogRecord& record);
    void spill_largest();
    void forget(std::unordered_map<TxnId, OpenTxn>::iterator it);

    LogManager& log_;
    LogStorage& storage_;
    std::size_t read_chunk_;
    std::size_t max_buffered_;

    Lsn cursor_;                   ///< Next record to decode.
    std::vector<std::byte> window_;  ///< Raw bytes from window_start_ on.
    Lsn window_start_;
    std::size_t window_pos_{0};      ///< Offset of cursor_ inside window_.

    std::unordered_map<TxnId, OpenTxn> open_;
    std::size_t buffered_bytes_{0};
    CdcStats stats_;
};

/// Receives committed transactions on the engine's thread. Returning an error stops the
/// engine; the transaction is not acknowledged and is delivered again after a restart from
/// position().
using CdcSink = std::function<std::error_code(const CommittedTransaction&)>;

struct CdcEngineOptions {
    CdcReaderOptions reader;
    /// Transactions delivered per poll before the position is published.
    std::size_t batch_transactions{256};
    /// Longest the engine sleeps without re-checking the log (a safety net; flushes wake it).
    std::chrono::milliseconds idle_wait{200};
};

/// Push-based tailer: a background thread that polls a CdcReader and hands each committed
/// transaction to a sink, in order. Stop it (or destroy it) before the LogManager.
class CdcEngine {
public:
    [[nodiscard]] static std::unique_ptr<CdcEngine> start(LogManager& log, CdcSink sink,
                                                          const CdcEngineOptions& options, std::error_code& ec);
    ~CdcEngine();
    CdcEngine(const CdcEngine&) = delete;
    CdcEngine& operator=(const CdcEngine&) = delete;

    /// Stops the thread after the transaction being delivered, if any. Idempotent.
    void stop();
    /// Resume position: every transaction committed before it was acknowledged by the sink.
    [[nodiscard]] Lsn position() const;
    /// Blocks until position() >= `lsn`, the engine fails or stops, or `timeout` passes.
    /// Returns whether position() >= `lsn`.
    bool wait_for_position(Lsn lsn, std::chrono::milliseconds timeout) const;
    /// The sink's or the reader's error that stopped the engine, if any.
    [[nodiscard]] std::error_code error() const;
    [[nodiscard]] CdcStats stats() const;
    [[nodiscard]] std::uint64_t lag_bytes() const;

private:
    CdcEngine(LogManager& log, std::unique_ptr<CdcReader> reader, CdcSink sink, const CdcEngineOptions& options);
    void run();

    LogManager& log_;
    std::unique_ptr<CdcReader> reader_;  // used by the thread only
    CdcSink sink_;
    std::size_t batch_;
    std::chrono::milliseconds idle_wait_;

    std::atomic<bool> stop_{false};
    mutable std::mutex mutex_;  // guards position_, error_, stats_, running_
    mutable std::condition_variable progress_;
    Lsn position_;
    std::error_code error_;
    CdcStats stats_;
    bool running_{true};
    std::thread thread_;
};

}  // namespace blackbox::storage
