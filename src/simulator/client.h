#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "env/clock.h"
#include "env/network.h"
#include "env/random.h"
#include "server/protocol.h"
#include "simulator/checker.h"
#include "simulator/trace.h"

namespace ledger::simulator {

struct ClientConfig {
  NodeId node = 0;
  NodeId server = 0;
  std::uint32_t index = 0;      // 0-based client number; decides which accounts it owns
  std::uint32_t clients = 1;    // total clients, so it can name other clients' accounts
  std::uint32_t accounts = 2;   // ordinary accounts each client creates (>= 2)
  std::uint64_t operations = 0; // operations after setup
  Nanos max_think = 0;
  Nanos initial_timeout = 0;
  Nanos max_timeout = 0;
};

// Account ids are a function of (client, slot), so every client can name every
// other client's accounts without coordination. Ordinary accounts alternate
// between USD and EUR; each client also owns one funding account per currency.
AccountId funding_account(std::uint32_t client, Currency currency);
AccountId ordinary_account(std::uint32_t client, std::uint32_t slot);
Currency ordinary_currency(std::uint32_t slot);

// A simulated client. It issues one operation at a time and retries it until
// some reply arrives, with the same idempotency key every time, a fresh
// attempt number, and exponential backoff with jitter.
//
// Workload (DESIGN.md §8): first it creates its funding and ordinary accounts;
// then each operation is one of
//   fund      funding account -> any client's account (rarely a huge amount, to reach kOverflow)
//   pay       any account -> any other (contention; insufficient funds; sometimes a currency mismatch)
//   unknown   an account that does not exist (kAccountNotFound)
//   invalid   a request the ledger must reject before execution
//   duplicate an earlier request resent as a new operation (same key: a replay)
//   reuse     an earlier key with different parameters (kIdempotencyKeyReused)
//   create    an existing account again: same spec, or a conflicting one
class SimClient {
 public:
  struct Stats {
    std::uint64_t completed = 0;
    std::uint64_t retries = 0;
    std::uint64_t stale_replies = 0;  // replies to an earlier attempt or operation
  };

  SimClient(const ClientConfig& config, Random& rng, Network& network, const Clock& clock,
            Checker& checker, Trace& trace)
      : config_(config), rng_(rng), network_(network), clock_(clock), checker_(checker), trace_(trace) {}

  // Takes every reply that has arrived, retries a timed-out operation, and
  // starts the next operation if it is time.
  void poll();

  // When poll() must run even if no reply arrives.
  std::optional<Nanos> next_wakeup() const;

  bool done() const { return !current_ && issued_ == total_operations(); }
  std::uint64_t total_operations() const { return 2 + config_.accounts + config_.operations; }
  // When the outstanding operation started; nullopt if none is outstanding.
  std::optional<Nanos> outstanding_since() const;
  const Stats& stats() const { return stats_; }

 private:
  struct Outstanding {
    std::uint64_t op_id = 0;
    server::RequestBody body{};
    std::uint32_t attempt = 1;
    Nanos started = 0;
    Nanos timeout = 0;
    Nanos deadline = 0;
  };

  server::RequestBody next_body();
  TransferRequest fund();
  TransferRequest pay();
  TransferRequest unknown_account();
  TransferRequest invalid();
  AccountSpec create_again();
  AccountId random_ordinary(Currency currency);
  IdempotencyKey new_key() { return {.hi = config_.node, .lo = ++keys_}; }
  Nanos jitter(Nanos timeout) { return timeout / 2 + static_cast<Nanos>(rng_.uniform(static_cast<std::uint64_t>(timeout) + 1)); }
  void send();

  ClientConfig config_;
  Random& rng_;
  Network& network_;
  const Clock& clock_;
  Checker& checker_;
  Trace& trace_;
  std::optional<Outstanding> current_;
  std::uint64_t issued_ = 0;  // operations started so far; op ids are 1..issued_
  std::uint64_t keys_ = 0;
  Nanos next_start_ = 0;
  std::vector<TransferRequest> sent_;  // every transfer this client has issued
  Stats stats_;
};

}  // namespace ledger::simulator
