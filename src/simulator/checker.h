#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "core/ledger.h"
#include "env/network.h"
#include "server/protocol.h"
#include "storage/durable_ledger.h"

namespace ledger::simulator {

struct Failure {
  std::string invariant;  // "I1".."I5", "C1", "D1", "D2", "D3", "L1", or "protocol"
  std::string detail;
};

// Checks the system invariants of DESIGN.md §5 from the outside, using only
// what clients sent, what the server released, what it logged, and what it
// recovered. Shares no bookkeeping with the server.
//
//  C1  every reply released for the same request (same idempotency key and
//      parameters) is identical apart from `replayed`, and at most one of
//      them claims to be the first execution (replayed == false) of a
//      recorded outcome;
//  D1  every effect a released reply acknowledged is present after every
//      later recovery;
//  D2  every recovery restores exactly the replay of a prefix of the logged
//      commands, and that prefix never shrinks;
//  I1-I5  via check_invariants() whenever the ledger state changes.
//
// The first failure is kept; later ones are ignored.
class Checker final : public storage::LogObserver {
 public:
  struct Stats {
    std::uint64_t replies_checked = 0;     // C1 comparisons
    std::uint64_t effects_acked = 0;       // released replies that acknowledge a state change
    std::uint64_t effects_verified = 0;    // of those, found present after a recovery (D1)
    std::uint64_t recoveries_checked = 0;  // D2 comparisons
    std::uint64_t commands_replayed = 0;   // reference replays for D2
    std::uint64_t audits = 0;              // I1-I5 audits
  };

  // A client created an operation; called before its first send.
  void on_operation(NodeId client, std::uint64_t op_id, const server::RequestBody& body);

  // The server released a reply to `client`. It may still be lost in the
  // network, but releasing it is the promise D1 and C1 are about.
  void on_reply_sent(NodeId client, const server::Reply& reply);

  // storage::LogObserver: a command was appended to the WAL (not yet durable).
  void on_logged(storage::Lsn lsn, const storage::Command& command) override;

  // The server (re)started and recovered `store`. Checks D2, then D1.
  void on_recovered(const storage::DurableLedger& store);

  // I1-I5.
  void audit(const LedgerState& state);

  void fail(std::string invariant, std::string detail);
  bool failed() const { return failure_.has_value(); }
  const std::optional<Failure>& failure() const { return failure_; }
  const Stats& stats() const { return stats_; }

 private:
  struct TransferAck {
    TransferRequest request{};
    Status status = Status::kOk;
    TransferId transfer_id = 0;
  };
  using SpecKey = std::tuple<AccountId, Currency, bool>;

  void check_transfer_reply(const TransferRequest& request, const server::Reply& reply);
  void check_create_reply(const AccountSpec& spec, const server::Reply& reply);
  void verify_acks(const LedgerState& state);

  std::map<std::pair<NodeId, std::uint64_t>, server::RequestBody> operations_;
  // C1: the first reply released for each (key, request).
  struct FirstReply {
    TransferRequest request{};
    server::Reply reply{};
    bool executed_reply_seen = false;  // a reply with replayed == false was released
  };
  std::map<IdempotencyKey, std::vector<FirstReply>> transfer_replies_;
  std::map<SpecKey, Status> create_replies_;  // first reply per spec, kAccountExists folded into kOk
  // D1: acknowledged effects not yet seen in a recovered state. Once seen,
  // D2 (prefixes only grow, and ledger state only grows) keeps them there.
  std::vector<TransferAck> unverified_transfers_;
  std::vector<AccountSpec> unverified_accounts_;
  // D2: every command logged so far by the current history; history_[i] has LSN i + 1.
  std::vector<storage::Command> history_;
  Ledger reference_;  // the replay of history_[0, reference_lsn_)
  storage::Lsn reference_lsn_ = 0;

  std::optional<Failure> failure_;
  Stats stats_;
};

}  // namespace ledger::simulator
