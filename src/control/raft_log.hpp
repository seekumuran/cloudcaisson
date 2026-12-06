#pragma once

// Internal: the in-memory Raft log — a snapshot (everything through snapshot.meta.last_index,
// folded) followed by contiguous entries. Index 0 is the empty prefix (term 0).

#include "blackbox/control/raft.hpp"

#include <cstddef>
#include <optional>
#include <vector>

namespace blackbox::control::detail {

class RaftLog {
public:
    /// Replaces the whole log. `entries` must start at snapshot index + 1 and be contiguous.
    void reset(Snapshot snapshot, std::vector<LogEntry> entries);

    [[nodiscard]] const Snapshot& snapshot() const noexcept { return snapshot_; }
    [[nodiscard]] Index snapshot_index() const noexcept { return snapshot_.meta.last_index; }
    [[nodiscard]] Index first_index() const noexcept { return snapshot_index() + 1; }
    [[nodiscard]] Index last_index() const noexcept { return snapshot_index() + entries_.size(); }
    [[nodiscard]] Term last_term() const noexcept;

    /// The term at `index`: the snapshot's for the snapshot index, nullopt if compacted away or
    /// beyond the end.
    [[nodiscard]] std::optional<Term> term_at(Index index) const noexcept;
    /// first_index() <= index <= last_index().
    [[nodiscard]] const LogEntry& at(Index index) const noexcept;

    /// Appends at last_index() + 1.
    void append(LogEntry entry);
    /// Drops entries with index >= `index` (index >= first_index()).
    void truncate_from(Index index);
    /// Entries in [lo, hi), at most `max_entries`, stopping before `max_bytes` of data — but
    /// always at least one if the range is not empty. lo >= first_index().
    [[nodiscard]] std::vector<LogEntry> slice(Index lo, Index hi, std::size_t max_entries, std::size_t max_bytes) const;

    /// Folds entries through `index` (first_index() <= index <= last_index()) into a snapshot.
    void compact(Index index, std::vector<std::byte> data, std::vector<Member> members);
    /// Installs a snapshot from the leader, discarding the whole log. (Keeping a matching
    /// suffix would save a resend, but the host could not tell which persisted entries to keep.)
    void install(Snapshot snapshot);

    /// The first index of the run of entries sharing `index`'s term (fast backtracking hint).
    [[nodiscard]] Index first_index_of_term(Index index) const noexcept;
    /// The last index holding `term`, if any (searching back to the snapshot).
    [[nodiscard]] std::optional<Index> last_index_of_term(Term term) const noexcept;

private:
    Snapshot snapshot_;
    std::vector<LogEntry> entries_;
};

}  // namespace blackbox::control::detail
