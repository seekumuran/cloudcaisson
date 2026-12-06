#pragma once

// Internal: the redo and undo steps shared by TransactionManager (rollback) and recovery.

#include "blackbox/storage/buffer_pool.hpp"
#include "blackbox/storage/log_manager.hpp"
#include "blackbox/storage/log_record.hpp"
#include "blackbox/storage/slotted_page.hpp"

#include <functional>
#include <system_error>

namespace blackbox::storage::detail {

/// Re-applies a tuple record or CLR to `page` (does not touch the page LSN).
std::error_code redo_on_page(SlottedPage& page, const LogRecord& record);

/// Appends a CLR as the transaction's next record (it fills in prev_lsn; append sets lsn).
using ClrAppender = std::function<std::error_code(LogRecord& clr)>;

/// Undoes one tuple record: applies the inverse change to its page, appends a CLR with
/// undo_next = record.prev_lsn, and stamps the page with the CLR's LSN.
std::error_code compensate(LogManager& log, BufferPoolManager& pool, const LogRecord& record,
                           const ClrAppender& append);

}  // namespace blackbox::storage::detail
