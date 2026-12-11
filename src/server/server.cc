#include "server/server.h"

#include <utility>

#include "common/assert.h"
#include "common/planted_bugs.h"

namespace ledger::server {

Server::StartResult Server::start(const ServerConfig& config, Disk& disk, Network& network,
                                  const Clock& clock, storage::LogObserver* observer) {
  LEDGER_ASSERT(config.max_batch > 0 && config.commit_interval >= 0);
  storage::DurableLedger::OpenResult opened = storage::DurableLedger::open(disk);
  StartResult out;
  out.status = opened.status;
  out.detail = std::move(opened.detail);
  out.info = opened.info;
  if (opened.status != storage::StoreStatus::kOk) return out;
  opened.ledger->set_observer(observer);
  out.server.reset(new Server(config, network, clock, std::move(opened.ledger)));
  return out;
}

void Server::poll() {
  LEDGER_ASSERT(!failed_);
  while (std::optional<Message> message = network_.receive(config_.node)) handle(*message);
  if (!waiting_.empty() &&
      (waiting_.size() >= config_.max_batch || commit_clock() >= batch_deadline_)) {
    commit();
  }
  if (failed_) return;
  release();
  maybe_checkpoint();
}

std::optional<Nanos> Server::next_deadline() const {
  if (failed_ || waiting_.empty()) return std::nullopt;
  return batch_deadline_;
}

void Server::handle(const Message& message) {
  const std::optional<Request> request = decode_request(message.payload);
  if (!request) {
    ++stats_.malformed;
    return;
  }
  ++stats_.requests;
  const storage::Lsn logged_before = store_->last_lsn();
  Reply reply{.op_id = request->op_id, .attempt = request->attempt};
  if (const auto* spec = std::get_if<AccountSpec>(&request->body)) {
    reply.kind = ReplyKind::kCreateAccount;
    reply.status = store_->create_account(*spec);
  } else {
    // The wall clock may jump; the ledger clamps timestamps (DESIGN.md §4.1).
    const TransferResult result =
        store_->transfer(std::get<TransferRequest>(request->body), clock_.realtime_ns());
    reply.kind = ReplyKind::kTransfer;
    reply.status = result.status;
    reply.transfer_id = result.transfer_id;
    reply.replayed = result.replayed;
  }

  // Planted bug B2 (DESIGN.md §8.1): "a reply that wrote nothing has nothing
  // to wait for". But a replay, or a rejection, can report state that is still
  // in the unsynced batch.
  if (LEDGER_PLANTED(kOnlyLoggedRepliesWait) && store_->last_lsn() == logged_before) {
    send(message.from, reply);
    return;
  }

  // The release rule: this reply may depend on anything logged so far, even
  // if it logged nothing itself (a replay of a transfer still in the unsynced
  // batch, for example). So it waits for everything logged so far.
  const storage::Lsn wait_lsn = store_->last_lsn();
  if (wait_lsn <= store_->durable_lsn()) {
    send(message.from, reply);
    return;
  }
  // Planted bug B1: acknowledge at once and make the write durable later.
  const bool sent_early = LEDGER_PLANTED(kAckBeforeSync);
  if (sent_early) send(message.from, reply);
  if (waiting_.empty()) batch_deadline_ = commit_clock() + config_.commit_interval;
  waiting_.push_back(Waiting{.to = message.from, .reply = reply, .wait_lsn = wait_lsn, .sent = sent_early});
}

// The group-commit deadline runs on the monotonic clock. Planted bug B6 puts it
// on the wall clock, which can jump: backwards, and the commit waits until the
// wall clock catches up; forwards, and the deadline and the real time disagree.
Nanos Server::commit_clock() const {
  return LEDGER_PLANTED(kWallClockCommitDeadline) ? clock_.realtime_ns() : clock_.monotonic_ns();
}

void Server::send(NodeId to, const Reply& reply) {
  ++stats_.replies;
  network_.send(config_.node, to, encode(reply));
}

void Server::commit() {
  if (store_->commit() != storage::StoreStatus::kOk) return fail();
  ++stats_.commits;
}

void Server::release() {
  std::size_t released = 0;
  while (released < waiting_.size() && waiting_[released].wait_lsn <= store_->durable_lsn()) {
    if (!waiting_[released].sent) send(waiting_[released].to, waiting_[released].reply);
    ++released;
  }
  waiting_.erase(waiting_.begin(), waiting_.begin() + static_cast<std::ptrdiff_t>(released));
}

void Server::maybe_checkpoint() {
  if (config_.checkpoint_every == 0 || !waiting_.empty()) return;
  if (store_->last_lsn() - store_->snapshot_lsn() < config_.checkpoint_every) return;
  if (store_->checkpoint() != storage::StoreStatus::kOk) return fail();
  ++stats_.checkpoints;
}

void Server::fail() {
  // Never release a reply after a disk error: what is durable is unknown.
  failed_ = true;
  waiting_.clear();
}

}  // namespace ledger::server
