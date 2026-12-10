#include "simulator/checker.h"

#include <algorithm>
#include <utility>

#include "core/invariants.h"

namespace ledger::simulator {
namespace {

// kAccountExists answers a retry of a create that already succeeded: for C1
// it is the same answer as kOk.
Status create_class(Status s) { return s == Status::kAccountExists ? Status::kOk : s; }

std::string describe(const TransferRequest& r) {
  return "key " + to_string(r.key) + " (" + std::to_string(r.debit_account) + " -> " +
         std::to_string(r.credit_account) + ", amount " + std::to_string(r.amount) + ", currency " +
         std::to_string(r.currency) + ")";
}

std::string describe_reply(Status status, TransferId id) {
  std::string s = to_string(status);
  if (id != 0) s += " #" + std::to_string(id);
  return s;
}

bool replay(Ledger& ledger, const storage::Command& command) {
  if (const auto* c = std::get_if<storage::CreateAccountCommand>(&command)) {
    return ledger.create_account(c->spec) == Status::kOk;
  }
  const auto& t = std::get<storage::TransferCommand>(command);
  return changed_state(ledger.transfer(t.request, t.now));
}

std::string summarize_difference(const LedgerState& expected, const LedgerState& actual) {
  std::string s = "expected " + std::to_string(expected.accounts.size()) + " accounts, " +
                  std::to_string(expected.transfers.size()) + " transfers, " +
                  std::to_string(expected.idempotency.size()) + " keys; recovered " +
                  std::to_string(actual.accounts.size()) + ", " +
                  std::to_string(actual.transfers.size()) + ", " +
                  std::to_string(actual.idempotency.size());
  const std::size_t n = std::min(expected.transfers.size(), actual.transfers.size());
  for (std::size_t i = 0; i < n; ++i) {
    if (!(expected.transfers[i] == actual.transfers[i])) {
      s += "; first differing transfer is #" + std::to_string(i + 1);
      break;
    }
  }
  return s;
}

}  // namespace

void Checker::fail(std::string invariant, std::string detail) {
  if (!failure_) failure_ = Failure{.invariant = std::move(invariant), .detail = std::move(detail)};
}

void Checker::on_operation(NodeId client, std::uint64_t op_id, const server::RequestBody& body) {
  if (!operations_.emplace(std::pair{client, op_id}, body).second) {
    fail("protocol", "client " + std::to_string(client) + " reused op id " + std::to_string(op_id));
  }
}

void Checker::on_reply_sent(NodeId client, const server::Reply& reply) {
  ++stats_.replies_checked;
  auto op = operations_.find({client, reply.op_id});
  if (op == operations_.end()) {
    return fail("protocol", "reply to client " + std::to_string(client) + " for unknown op " +
                                std::to_string(reply.op_id));
  }
  if (const auto* spec = std::get_if<AccountSpec>(&op->second)) {
    if (reply.kind != server::ReplyKind::kCreateAccount) return fail("protocol", "reply kind mismatch");
    check_create_reply(*spec, reply);
  } else {
    if (reply.kind != server::ReplyKind::kTransfer) return fail("protocol", "reply kind mismatch");
    check_transfer_reply(std::get<TransferRequest>(op->second), reply);
  }
}

void Checker::check_transfer_reply(const TransferRequest& request, const server::Reply& reply) {
  const bool claims_execution = !reply.replayed && is_recorded_outcome(reply.status);
  auto& seen = transfer_replies_[request.key];
  for (FirstReply& first : seen) {
    if (first.request != request) continue;
    if (first.reply.status != reply.status || first.reply.transfer_id != reply.transfer_id) {
      return fail("C1", describe(request) + ": first reply was " +
                            describe_reply(first.reply.status, first.reply.transfer_id) + ", now " +
                            describe_reply(reply.status, reply.transfer_id) + (reply.replayed ? " (replayed)" : ""));
    }
    if (claims_execution && first.executed_reply_seen) {
      return fail("C1", describe(request) + ": a second reply claims to be the first execution (replayed = false)");
    }
    first.executed_reply_seen = first.executed_reply_seen || claims_execution;
    return;
  }
  seen.push_back(FirstReply{.request = request, .reply = reply, .executed_reply_seen = claims_execution});
  if (is_recorded_outcome(reply.status)) {
    ++stats_.effects_acked;
    unverified_transfers_.push_back(
        TransferAck{.request = request, .status = reply.status, .transfer_id = reply.transfer_id});
  }
}

void Checker::check_create_reply(const AccountSpec& spec, const server::Reply& reply) {
  const Status cls = create_class(reply.status);
  const auto [it, inserted] = create_replies_.emplace(SpecKey{spec.id, spec.currency, spec.allow_negative}, cls);
  if (!inserted) {
    if (it->second != cls) {
      fail("C1", "create account " + std::to_string(spec.id) + ": first reply was " +
                     to_string(it->second) + ", now " + to_string(reply.status));
    }
    return;
  }
  if (cls == Status::kOk) {
    ++stats_.effects_acked;
    unverified_accounts_.push_back(spec);
  }
}

void Checker::on_logged(storage::Lsn lsn, const storage::Command& command) {
  if (lsn != history_.size() + 1) {
    return fail("D2", "the server logged lsn " + std::to_string(lsn) + " but the log ends at " +
                          std::to_string(history_.size()));
  }
  history_.push_back(command);
}

void Checker::on_recovered(const storage::DurableLedger& store) {
  ++stats_.recoveries_checked;
  const storage::Lsn p = store.last_lsn();
  if (p < reference_lsn_) {
    return fail("D2", "recovered up to lsn " + std::to_string(p) + ", but an earlier recovery had lsn " +
                          std::to_string(reference_lsn_) + ": durable commands were lost");
  }
  if (p > history_.size()) {
    return fail("D2", "recovered up to lsn " + std::to_string(p) + ", but only " +
                          std::to_string(history_.size()) + " commands were ever logged");
  }
  for (storage::Lsn lsn = reference_lsn_ + 1; lsn <= p; ++lsn) {
    ++stats_.commands_replayed;
    if (!replay(reference_, history_[lsn - 1])) {
      return fail("D2", "logged command at lsn " + std::to_string(lsn) +
                            " changes nothing when the log is replayed in order");
    }
  }
  reference_lsn_ = p;
  history_.resize(p);  // what was logged after p did not survive; the log continues from p + 1

  const LedgerState& recovered = store.ledger().state();
  if (!(reference_.state() == recovered)) {
    return fail("D2", "the recovered state is not the replay of lsns 1.." + std::to_string(p) + ": " +
                          summarize_difference(reference_.state(), recovered));
  }
  verify_acks(recovered);
}

void Checker::verify_acks(const LedgerState& state) {
  for (const TransferAck& ack : unverified_transfers_) {
    auto it = state.idempotency.find(ack.request.key);
    if (it == state.idempotency.end() || it->second.request != ack.request ||
        it->second.result.status != ack.status || it->second.result.transfer_id != ack.transfer_id) {
      return fail("D1", "acknowledged " + describe_reply(ack.status, ack.transfer_id) + " for " +
                            describe(ack.request) + " is missing after recovery");
    }
  }
  for (const AccountSpec& spec : unverified_accounts_) {
    auto it = state.accounts.find(spec.id);
    if (it == state.accounts.end() || it->second.currency != spec.currency ||
        it->second.allow_negative != spec.allow_negative) {
      return fail("D1", "acknowledged account " + std::to_string(spec.id) + " is missing after recovery");
    }
  }
  stats_.effects_verified += unverified_transfers_.size() + unverified_accounts_.size();
  unverified_transfers_.clear();
  unverified_accounts_.clear();
}

void Checker::audit(const LedgerState& state) {
  ++stats_.audits;
  const std::vector<Violation> violations = check_invariants(state);
  if (violations.empty()) return;
  fail("I" + std::to_string(static_cast<int>(violations.front().invariant) + 1),
       format_violations(violations));
}

}  // namespace ledger::simulator
