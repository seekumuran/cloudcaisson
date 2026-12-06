#include "raft_log.hpp"

#include <utility>

namespace blackbox::control::detail {

void RaftLog::reset(Snapshot snapshot, std::vector<LogEntry> entries) {
    snapshot_ = std::move(snapshot);
    entries_ = std::move(entries);
}

Term RaftLog::last_term() const noexcept {
    return entries_.empty() ? snapshot_.meta.last_term : entries_.back().term;
}

std::optional<Term> RaftLog::term_at(Index index) const noexcept {
    if (index == snapshot_index()) {
        return snapshot_.meta.last_term;
    }
    if (index < snapshot_index() || index > last_index()) {
        return std::nullopt;
    }
    return at(index).term;
}

const LogEntry& RaftLog::at(Index index) const noexcept {
    return entries_[static_cast<std::size_t>(index - first_index())];
}

void RaftLog::append(LogEntry entry) { entries_.push_back(std::move(entry)); }

void RaftLog::truncate_from(Index index) {
    entries_.resize(static_cast<std::size_t>(index - first_index()));
}

std::vector<LogEntry> RaftLog::slice(Index lo, Index hi, std::size_t max_entries, std::size_t max_bytes) const {
    std::vector<LogEntry> out;
    std::size_t bytes = 0;
    for (Index i = lo; i < hi && i <= last_index() && out.size() < max_entries; ++i) {
        const LogEntry& entry = at(i);
        if (!out.empty() && bytes + entry.data.size() > max_bytes) {
            break;
        }
        bytes += entry.data.size();
        out.push_back(entry);
    }
    return out;
}

void RaftLog::compact(Index index, std::vector<std::byte> data, std::vector<Member> members) {
    const Term term = at(index).term;
    entries_.erase(entries_.begin(), entries_.begin() + static_cast<std::ptrdiff_t>(index - snapshot_index()));
    snapshot_.meta.last_index = index;
    snapshot_.meta.last_term = term;
    snapshot_.meta.members = std::move(members);
    snapshot_.data = std::move(data);
}

void RaftLog::install(Snapshot snapshot) {
    snapshot_ = std::move(snapshot);
    entries_.clear();
}

Index RaftLog::first_index_of_term(Index index) const noexcept {
    const std::optional<Term> term = term_at(index);
    Index first = index;
    while (first > first_index() && term_at(first - 1) == term) {
        --first;
    }
    return first;
}

std::optional<Index> RaftLog::last_index_of_term(Term term) const noexcept {
    for (Index i = last_index(); i > snapshot_index(); --i) {
        const Term t = at(i).term;
        if (t == term) {
            return i;
        }
        if (t < term) {
            return std::nullopt;  // terms only grow along the log
        }
    }
    if (snapshot_.meta.last_term == term && snapshot_index() > 0) {
        return snapshot_index();
    }
    return std::nullopt;
}

}  // namespace blackbox::control::detail
