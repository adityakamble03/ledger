#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "env/clock.h"
#include "env/disk.h"
#include "env/network.h"
#include "server/protocol.h"
#include "storage/durable_ledger.h"

namespace ledger::server {

struct ServerConfig {
  NodeId node = 1;
  // Group commit: a reply waits at most this long for the sync that makes
  // its effects durable...
  Nanos commit_interval = 0;
  // ...or less, once this many replies are waiting.
  std::size_t max_batch = 64;
  // Checkpoint once the log has this many records beyond the snapshot. 0 = never.
  std::uint64_t checkpoint_every = 0;
};

// The ledger server: receives requests from the Network, executes them on a
// DurableLedger, and sends each reply only once everything it depends on is
// durable (DESIGN.md §6.4, the release rule).
//
// It never blocks and never reads the clock except through Clock, so the
// simulator drives it: poll() whenever a message may have arrived or
// next_deadline() has passed.
class Server {
 public:
  struct StartResult {
    storage::StoreStatus status = storage::StoreStatus::kOk;
    std::string detail;
    storage::RecoveryInfo info;
    std::unique_ptr<Server> server;  // non-null iff status == kOk
  };

  struct Stats {
    std::uint64_t requests = 0;
    std::uint64_t malformed = 0;  // undecodable messages, ignored
    std::uint64_t replies = 0;
    std::uint64_t commits = 0;
    std::uint64_t checkpoints = 0;
  };

  // Recovers the ledger from `disk` (or starts an empty one) and starts
  // serving. `observer` (optional, not owned) sees every logged command.
  static StartResult start(const ServerConfig& config, Disk& disk, Network& network,
                           const Clock& clock, storage::LogObserver* observer = nullptr);

  // Handles every message that has arrived, commits if the batch is due,
  // releases durable replies, and checkpoints if due. Must not be called once
  // failed().
  void poll();

  // When poll() must run again even if no message arrives: the group-commit
  // deadline, in monotonic time. nullopt if no reply is waiting.
  std::optional<Nanos> next_deadline() const;

  // A disk operation failed. The server has stopped and dropped every
  // unreleased reply; the process must exit and recover from disk. It never
  // retries a failed sync (DESIGN.md §6.4).
  bool failed() const { return failed_; }

  const storage::DurableLedger& store() const { return *store_; }
  const Stats& stats() const { return stats_; }
  std::size_t waiting_replies() const { return waiting_.size(); }

  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

 private:
  struct Waiting {
    NodeId to = 0;
    Reply reply{};
    storage::Lsn wait_lsn = 0;  // release once durable_lsn() >= this
    bool sent = false;          // planted bug B1 only: already sent, waiting just for the commit
  };

  Server(const ServerConfig& config, Network& network, const Clock& clock,
         std::unique_ptr<storage::DurableLedger> store)
      : config_(config), network_(network), clock_(clock), store_(std::move(store)) {}

  void handle(const Message& message);
  void send(NodeId to, const Reply& reply);
  void commit();
  void release();
  void maybe_checkpoint();
  void fail();
  Nanos commit_clock() const;

  ServerConfig config_;
  Network& network_;
  const Clock& clock_;
  std::unique_ptr<storage::DurableLedger> store_;
  std::vector<Waiting> waiting_;  // in arrival order, so wait_lsn never decreases
  Nanos batch_deadline_ = 0;      // meaningful only while waiting_ is non-empty
  bool failed_ = false;
  Stats stats_;
};

}  // namespace ledger::server
