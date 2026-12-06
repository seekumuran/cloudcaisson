#include "blackbox/control/raft.hpp"
#include "blackbox/control/raft_codec.hpp"
#include "blackbox/control/raft_wal.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <gtest/gtest.h>

#include <random>
#include <string>

namespace blackbox::control {
namespace {

using storage::lsm::MemoryFileSystem;

std::vector<std::byte> bytes_of(const std::string& text) {
    std::vector<std::byte> out;
    for (const char c : text) {
        out.push_back(static_cast<std::byte>(c));
    }
    return out;
}

LogEntry entry(Index index, Term term, const std::string& data = "", EntryType type = EntryType::normal) {
    return LogEntry{term, index, type, bytes_of(data)};
}

// ----------------------------------------------------------------------------------------------
// Wire codec
// ----------------------------------------------------------------------------------------------

TEST(RaftCodec, RoundTripsEveryFieldAndRejectsDamage) {
    std::mt19937_64 rng(5);
    for (int i = 0; i < 200; ++i) {
        Message m;
        m.type = static_cast<MessageType>(rng() % 6);
        m.from = 1 + rng() % 9;
        m.to = 1 + rng() % 9;
        m.term = rng();
        m.last_log_index = rng();
        m.last_log_term = rng();
        m.vote_granted = rng() % 2 == 0;
        m.prev_log_index = rng();
        m.prev_log_term = rng();
        m.leader_commit = rng();
        m.success = rng() % 2 == 0;
        m.match_index = rng();
        m.rejected_index = rng();
        m.conflict_index = rng();
        m.conflict_term = rng();
        for (std::uint64_t k = 0; k < rng() % 4; ++k) {
            m.entries.push_back(entry(k + 1, 3, std::string(rng() % 20, 'e'), static_cast<EntryType>(rng() % 3)));
        }
        if (rng() % 3 == 0) {
            Snapshot s;
            s.meta = SnapshotMeta{rng(), rng(), {Member{1, "127.0.0.1:1"}, Member{7, ""}}};
            s.data = bytes_of(std::string(rng() % 50, 's'));
            m.snapshot = s;
        }
        const auto encoded = encode_message(m);
        Message back;
        ASSERT_FALSE(decode_message(encoded, back));
        ASSERT_EQ(back, m);
        if (i < 20) {
            for (std::size_t len = 0; len < encoded.size(); ++len) {
                EXPECT_TRUE(decode_message(std::span(encoded).first(len), back)) << len;
            }
            auto extra = encoded;
            extra.push_back(std::byte{0});
            EXPECT_TRUE(decode_message(extra, back)) << "trailing bytes";
            auto version = encoded;
            version[0] = std::byte{9};
            EXPECT_TRUE(decode_message(version, back)) << "unknown version";
        }
    }
}

// ----------------------------------------------------------------------------------------------
// WAL
// ----------------------------------------------------------------------------------------------

std::unique_ptr<RaftWal> open_wal(storage::lsm::FileSystem& fs, PersistentState& recovered, RaftWalOptions options = {}) {
    std::unique_ptr<RaftWal> wal;
    EXPECT_FALSE(RaftWal::open(fs, options, wal, recovered));
    return wal;
}

/// What a kill -9 right now would leave, reopened.
PersistentState recover_image(MemoryFileSystem& fs, RaftWalStats* stats = nullptr) {
    auto image = fs.snapshot();
    PersistentState recovered;
    auto wal = open_wal(*image, recovered);
    if (stats != nullptr && wal) {
        *stats = wal->stats();
    }
    return recovered;
}

Snapshot snapshot_at(Index index, Term term, const std::string& data) {
    Snapshot s;
    s.meta = SnapshotMeta{index, term, {Member{1, "a"}, Member{2, "b"}}};
    s.data = bytes_of(data);
    return s;
}

TEST(RaftWal, EverySavedReadyIsRecoveredExactly) {
    MemoryFileSystem fs;
    PersistentState recovered;
    auto wal = open_wal(fs, recovered);
    EXPECT_EQ(recovered.hard_state, HardState{});
    EXPECT_TRUE(recovered.entries.empty());

    std::vector<Ready> script(6);
    script[0].hard_state = HardState{1, 1, 0};
    script[0].entries = {entry(1, 1, "a"), entry(2, 1, "b"), entry(3, 1, "c")};
    script[1].hard_state = HardState{2, 0, 2};
    script[1].entries = {entry(3, 2, "C"), entry(4, 2, "d")};  // overwrites a conflicting suffix
    script[2].entries = {entry(5, 2, "", EntryType::noop)};
    script[3].hard_state = HardState{3, 3, 9};
    script[3].snapshot = snapshot_at(9, 3, "image-9");  // a leader's snapshot replaces the log
    script[4].entries = {entry(10, 3, "x"), entry(11, 3, "y"), entry(12, 3, "z")};
    script[5].hard_state = HardState{3, 3, 12};
    for (const Ready& ready : script) {
        ASSERT_FALSE(wal->save(ready));
        EXPECT_EQ(recover_image(fs).entries, wal->state().entries);
        const PersistentState image = recover_image(fs);
        EXPECT_EQ(image.hard_state, wal->state().hard_state);
        EXPECT_EQ(image.snapshot, wal->state().snapshot);
    }
    EXPECT_EQ(wal->state().entries.size(), 3u);
    EXPECT_EQ(wal->state().entries.front().index, 10u);

    // A local compaction keeps the entries after the snapshot.
    ASSERT_FALSE(wal->save_snapshot(snapshot_at(11, 3, "image-11")));
    const PersistentState image = recover_image(fs);
    ASSERT_EQ(image.entries.size(), 1u);
    EXPECT_EQ(image.entries[0].index, 12u);
    EXPECT_EQ(image.snapshot->meta.last_index, 11u);
    EXPECT_EQ(wal->stats().syncs, 1u + script.size() + 1u) << "one sync per Ready (plus the header)";

    // The recovered state is what RaftNode::restart accepts.
    std::unique_ptr<RaftNode> node;
    RaftConfig config;
    config.id = 1;
    config.voters = {1, 2, 3};
    ASSERT_FALSE(RaftNode::restart(config, image, node));
    EXPECT_EQ(node->status().last_index, 12u);
    EXPECT_EQ(node->status().commit, 12u);
}

TEST(RaftWal, TornOrCorruptTailFallsBackToThePreviousReady) {
    MemoryFileSystem fs;
    PersistentState recovered;
    auto wal = open_wal(fs, recovered);
    Ready first;
    first.hard_state = HardState{1, 1, 0};
    first.entries = {entry(1, 1, "keep")};
    ASSERT_FALSE(wal->save(first));
    const PersistentState before = wal->state();
    const std::uint64_t boundary = wal->stats().file_bytes;
    Ready second;
    second.hard_state = HardState{2, 2, 1};
    second.entries = {entry(2, 2, "lost-if-torn")};
    ASSERT_FALSE(wal->save(second));
    const std::uint64_t end = wal->stats().file_bytes;
    const std::string name = "raft-00000000000000000001.wal";

    for (std::uint64_t cut = boundary; cut < end; cut += 3) {
        auto image = fs.snapshot();
        std::shared_ptr<storage::LogStorage> file;
        ASSERT_FALSE(image->open(name, false, file));
        ASSERT_FALSE(file->truncate(cut));
        file.reset();
        PersistentState got;
        std::unique_ptr<RaftWal> reopened;
        ASSERT_FALSE(RaftWal::open(*image, {}, reopened, got)) << cut;
        EXPECT_EQ(got.hard_state, before.hard_state) << cut;
        EXPECT_EQ(got.entries, before.entries) << cut;
        EXPECT_EQ(reopened->stats().truncated_tail, cut - boundary) << cut;
        // And the WAL keeps working after the truncation.
        ASSERT_FALSE(reopened->save(second));
    }
    for (std::uint64_t flip = boundary; flip < end; flip += 5) {
        auto image = fs.snapshot();
        std::shared_ptr<storage::LogStorage> file;
        ASSERT_FALSE(image->open(name, false, file));
        std::byte b{};
        std::size_t read = 0;
        ASSERT_FALSE(file->read_at(flip, std::span(&b, 1), read));
        b ^= std::byte{0x10};
        ASSERT_FALSE(file->write_at(flip, std::span(&b, 1)));
        file.reset();
        PersistentState got;
        std::unique_ptr<RaftWal> reopened;
        ASSERT_FALSE(RaftWal::open(*image, {}, reopened, got)) << flip;
        EXPECT_EQ(got.hard_state, before.hard_state) << "flip at " << flip;
    }

    // A damaged header is never silently replaced by an empty log.
    auto image = fs.snapshot();
    std::shared_ptr<storage::LogStorage> file;
    ASSERT_FALSE(image->open(name, false, file));
    const std::byte junk{0xFF};
    ASSERT_FALSE(file->write_at(3, std::span(&junk, 1)));
    file.reset();
    std::unique_ptr<RaftWal> reopened;
    EXPECT_EQ(RaftWal::open(*image, {}, reopened, recovered), ControlErrc::invalid_state);
}

TEST(RaftWal, RewritesIntoNewGenerationsAndSurvivesACrashDuringOne) {
    MemoryFileSystem fs;
    PersistentState recovered;
    RaftWalOptions options;
    options.rewrite_bytes = 2048;
    auto wal = open_wal(fs, recovered, options);
    Index index = 0;
    for (int round = 0; round < 30; ++round) {
        Ready ready;
        ready.hard_state = HardState{1, 1, index};
        for (int k = 0; k < 5; ++k) {
            ++index;
            ready.entries.push_back(entry(index, 1, std::string(40, static_cast<char>('a' + round % 26))));
        }
        ASSERT_FALSE(wal->save(ready));
        if (round % 5 == 4) {
            ASSERT_FALSE(wal->save_snapshot(snapshot_at(index - 2, 1, "img" + std::to_string(index))));
        }
        const PersistentState image = recover_image(fs);
        ASSERT_EQ(image.entries, wal->state().entries) << round;
        ASSERT_EQ(image.snapshot, wal->state().snapshot) << round;
    }
    EXPECT_GT(wal->stats().rewrites, 2u);
    EXPECT_LT(wal->stats().file_bytes, 4096u) << "rewrites keep the file near the live size";
    std::vector<std::string> names;
    ASSERT_FALSE(fs.list(names));
    EXPECT_EQ(names.size(), 1u) << "old generations are removed";

    // Crash during a rewrite: the new generation's write fails; the old one still holds
    // everything, and the stray temp file is cleaned up on open.
    // Each save gets a budget of exactly one write: its append. The first save that also
    // triggers a rewrite has that rewrite's write fail.
    std::error_code crashed;
    PersistentState durable;
    for (int i = 0; i < 100 && !crashed; ++i) {
        Ready ready;
        ready.entries = {entry(++index, 1, std::string(60, 'r'))};
        fs.set_write_budget(1);
        crashed = wal->save(ready);
        fs.set_write_budget(-1);
        if (!crashed && i % 3 == 2) {
            ASSERT_FALSE(wal->save_snapshot(snapshot_at(index - 1, 1, "s")));
        }
        durable = wal->state();
    }
    ASSERT_TRUE(crashed) << "a rewrite was attempted";
    PersistentState after_crash = recover_image(fs);
    ASSERT_FALSE(after_crash.entries.empty());
    EXPECT_EQ(after_crash.entries.back().index, index) << "the Ready appended before the rewrite is durable";
    EXPECT_EQ(after_crash.snapshot, durable.snapshot);
    auto image = fs.snapshot();
    std::unique_ptr<RaftWal> reopened;
    ASSERT_FALSE(RaftWal::open(*image, options, reopened, after_crash));
    ASSERT_FALSE(image->list(names));
    for (const std::string& n : names) {
        EXPECT_FALSE(n.ends_with(".tmp")) << n;
    }
}

TEST(RaftWal, DurableVotesPreventDoubleVotingAcrossACrash) {
    // Node 1 votes for 2 in term 5 and crashes right after persisting. Restarted from its WAL,
    // it must refuse node 3 in the same term — the property that stops a restarted voter from
    // helping elect two leaders in one term.
    MemoryFileSystem fs;
    PersistentState recovered;
    auto wal = open_wal(fs, recovered);
    RaftConfig config;
    config.id = 1;
    config.voters = {1, 2, 3};
    std::unique_ptr<RaftNode> node;
    ASSERT_FALSE(RaftNode::restart(config, recovered, node));
    Message request;
    request.type = MessageType::request_vote;
    request.from = 2;
    request.to = 1;
    request.term = 5;
    ASSERT_FALSE(node->step(request));
    Ready ready = node->take_ready();
    ASSERT_TRUE(ready.messages[0].vote_granted);
    ASSERT_FALSE(wal->save(ready));  // persisted before the grant is sent
    node.reset();                    // crash

    const PersistentState image = recover_image(fs);
    EXPECT_EQ(image.hard_state.voted_for, 2u);
    ASSERT_FALSE(RaftNode::restart(config, image, node));
    request.from = 3;
    ASSERT_FALSE(node->step(request));
    const Ready second = node->take_ready();
    ASSERT_EQ(second.messages.size(), 1u);
    EXPECT_FALSE(second.messages[0].vote_granted) << "already voted for 2 in term 5";
}

}  // namespace
}  // namespace blackbox::control
