#pragma once

// RaftServer: a Raft node hosted on CloudCaisson-RPC (bb-wire) with a durable RaftWal.
//
// Threading: one bb-wire Reactor thread owns everything — the RaftNode, the WAL, the state
// machine and every connection — so the Raft core keeps its single-threaded contract. Ticks
// are reactor timers; inbound RPC messages are stepped on arrival; client calls (propose,
// change_membership, …) are posted to the reactor and wait on a future.
//
// Every Ready is handled in the order the core demands: WAL save (one write, one sync), then
// the messages go out, then entries are applied. If the WAL fails the server stops for good:
// it never sends what it could not persist (a vote, an acknowledgement).
//
// Transport: each peer gets one outbound CloudCaisson-RPC connection with one long-lived stream;
// every Raft message is one stream message (raft_codec.hpp). Replies travel on the replier's
// own outbound connection, so the protocol is purely one-way messages, like Raft's RPCs
// modelled as messages. Peer addresses come from the options, from membership entries (which
// carry them), and from set_peer_address(). Connections are made lazily and re-made with
// backoff; messages that cannot be delivered are dropped — Raft retransmits.
//
// Fault injection: block_peer() drops all traffic to and from a peer at this server, which is
// how the split-brain tests carve partitions out of a real loopback cluster.

#include "blackbox/control/raft.hpp"
#include "blackbox/control/raft_wal.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <vector>

namespace blackbox::control {

/// The replicated application. Calls arrive on the server's reactor thread, in log order.
class StateMachine {
public:
    StateMachine() = default;
    virtual ~StateMachine() = default;
    StateMachine(const StateMachine&) = delete;
    StateMachine& operator=(const StateMachine&) = delete;

    /// A committed client command (normal entries only; no-ops and config entries are
    /// handled by the server).
    virtual void apply(const LogEntry& entry) = 0;
    /// An image of the state after everything applied so far.
    [[nodiscard]] virtual std::vector<std::byte> snapshot() = 0;
    /// Replaces the state with a snapshot image (at startup, or one sent by the leader).
    virtual void restore(std::span<const std::byte> image) = 0;
};

struct RaftServerOptions {
    RaftConfig raft;
    std::string listen{"127.0.0.1:0"};
    /// Known peer addresses (the bootstrap members, at least).
    std::vector<Member> peers;
    std::chrono::milliseconds tick{10};
    /// Compact the log once this many entries were applied since the last snapshot.
    Index snapshot_threshold{1024};
    RaftWalOptions wal;
    std::chrono::milliseconds reconnect_backoff{50};
    std::size_t max_queued_per_peer{4096};
};

struct RaftServerStats {
    std::uint64_t messages_sent{0};
    std::uint64_t messages_received{0};
    std::uint64_t messages_dropped{0};  ///< Blocked, undeliverable, or over the queue bound.
    std::uint64_t malformed{0};
    std::uint64_t connects{0};
    std::uint64_t snapshots_taken{0};
    RaftWalStats wal;
};

class RaftServer {
public:
    /// Opens the WAL in `wal_dir`, restores `machine` from its snapshot, binds the listener
    /// and starts the reactor thread. `machine` must start empty and outlive the server.
    static std::error_code start(const RaftServerOptions& options, storage::lsm::FileSystem& wal_dir,
                                 StateMachine& machine, std::unique_ptr<RaftServer>& out);
    ~RaftServer();
    RaftServer(const RaftServer&) = delete;
    RaftServer& operator=(const RaftServer&) = delete;

    /// Stops the reactor and closes every connection. Pending calls fail with
    /// std::errc::operation_canceled. Idempotent.
    void stop();

    /// The bound listen address ("127.0.0.1:port").
    [[nodiscard]] std::string address() const;

    /// Replicates `command` and waits until it is applied here. not_leader on followers;
    /// proposal_dropped if another leader's entry took its index; std::errc::timed_out if
    /// `timeout` passes first (the command may still commit later).
    std::error_code propose(std::span<const std::byte> command, std::chrono::milliseconds timeout,
                            Index* index = nullptr);
    /// Replicates a one-voter membership change and waits until it is applied here.
    std::error_code change_membership(std::vector<Member> members, std::chrono::milliseconds timeout);
    /// Starts an election now.
    void campaign();

    /// Adds or updates a peer's address (reconnecting if it changed).
    void set_peer_address(NodeId id, std::string address);
    /// Fault injection: drop all traffic to and from `peer` at this server.
    void block_peer(NodeId peer, bool blocked);

    [[nodiscard]] RaftStatus status() const;
    [[nodiscard]] RaftServerStats stats() const;
    /// The fatal error that stopped the server (a WAL failure), if any.
    [[nodiscard]] std::error_code error() const;

    class Impl;

private:
    explicit RaftServer(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace blackbox::control
