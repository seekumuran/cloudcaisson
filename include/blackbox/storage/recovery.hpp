#pragma once

// ARIES crash recovery: Analysis → Redo → Undo.
//
// Analysis starts at the master checkpoint (or the start of the log). It loads the
//   checkpoint's active-transaction table (ATT) and dirty page table (DPT), then scans to the
//   end of the log. Each transaction's last LSN and status are tracked: BEGIN adds it, COMMIT
//   marks it committed, ABORT marks it aborting, END removes it. A page enters the DPT, with
//   its recLSN, at the first record that touches it.
// Redo repeats history from the smallest recLSN, for losers as well as winners, CLRs
//   included. A record is skipped if its page is not in the DPT, if its LSN is below the
//   page's recLSN, or if the page's LSN already shows the change (page LSN >= record LSN).
// Undo rolls back every loser (active or aborting at the crash), always taking the largest
//   pending LSN across all losers next. Each undone change gets a CLR. A CLR met during undo
//   jumps straight to its undo_next, so work done before the crash is not repeated. A loser
//   whose chain reaches BEGIN gets an END.
// Committed transactions without an END get one. The log is then flushed.
//
// Recovery is idempotent: crashing during it and recovering again gives the same result.

#include "blackbox/storage/buffer_pool.hpp"
#include "blackbox/storage/log_manager.hpp"
#include "blackbox/storage/log_record.hpp"

#include <cstdint>
#include <system_error>
#include <vector>

namespace blackbox::storage {

struct RecoveryReport {
    Lsn checkpoint_lsn{kInvalidLsn};  ///< Where analysis started (kInvalidLsn = log start).
    Lsn redo_start{kInvalidLsn};      ///< kInvalidLsn if there was nothing to redo.
    Lsn log_end{kInvalidLsn};
    std::uint64_t records_analyzed{0};
    std::uint64_t records_redone{0};
    std::uint64_t redo_skipped{0};    ///< Tuple records/CLRs whose effect was already on the page.
    std::uint64_t records_undone{0};  ///< CLRs written.
    std::vector<TxnId> winners;       ///< Committed transactions that still lacked an END.
    std::vector<TxnId> losers;        ///< Rolled back.
    TxnId next_txn_id{1};             ///< Pass to TransactionManager.
};

/// Recovers the database. Run it before creating a TransactionManager, with no other users of
/// `log` or `pool`. Installs `log`'s write barrier on `pool`.
std::error_code recover(LogManager& log, BufferPoolManager& pool, RecoveryReport& report);

}  // namespace blackbox::storage
