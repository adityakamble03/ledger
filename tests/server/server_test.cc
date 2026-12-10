#include "server/server.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "env/random.h"
#include "sim/sim_clock.h"
#include "sim/sim_disk.h"
#include "sim/sim_network.h"
#include "storage/snapshot.h"

namespace ledger::server {
namespace {

constexpr NodeId kServer = 1;
constexpr NodeId kClient = 2;
constexpr Nanos kMs = 1'000'000;

Request create(std::uint64_t op, AccountId id, bool allow_negative = false) {
  return Request{.op_id = op, .attempt = 1,
                 .body = AccountSpec{.id = id, .currency = currency::kUSD, .allow_negative = allow_negative}};
}

Request pay(std::uint64_t op, std::uint64_t key, AccountId from, AccountId to, Amount amount) {
  return Request{.op_id = op, .attempt = 1,
                 .body = TransferRequest{.key = {.hi = 7, .lo = key}, .debit_account = from, .credit_account = to,
                                         .amount = amount, .currency = currency::kUSD}};
}

// The server on a simulated disk and a zero-delay simulated network; the
// test plays the client.
class ServerTest : public ::testing::Test {
 protected:
  std::unique_ptr<Server> start(Nanos commit_interval = 0, std::size_t max_batch = 64,
                                std::uint64_t checkpoint_every = 0) {
    const ServerConfig config{.node = kServer, .commit_interval = commit_interval, .max_batch = max_batch,
                              .checkpoint_every = checkpoint_every};
    Server::StartResult r = Server::start(config, disk_, net_, clock_);
    EXPECT_EQ(r.status, storage::StoreStatus::kOk) << r.detail;
    return std::move(r.server);
  }
  void send(const Request& request) { net_.send(kClient, kServer, encode(request)); }
  std::vector<Reply> replies() {
    std::vector<Reply> out;
    while (std::optional<Message> m = net_.receive(kClient)) {
      std::optional<Reply> reply = decode_reply(m->payload);
      EXPECT_TRUE(reply);
      if (reply) out.push_back(*reply);
    }
    return out;
  }
  // Two committed accounts: 1 (funding) and 2.
  void setup_accounts(Server& server) {
    send(create(100, 1, true));
    send(create(101, 2));
    server.poll();
    clock_.advance(10 * kMs);
    server.poll();
    ASSERT_EQ(replies().size(), 2u);
  }

  Xoshiro256 disk_rng_{1};
  Xoshiro256 net_rng_{2};
  sim::SimClock clock_;
  sim::SimDisk disk_{disk_rng_};
  sim::SimNetwork net_{net_rng_, clock_};
};

TEST_F(ServerTest, RepliesOnlyAfterTheGroupCommit) {
  std::unique_ptr<Server> server = start(/*commit_interval=*/5 * kMs);
  send(create(1, 10));
  server->poll();
  EXPECT_TRUE(replies().empty());  // executed, but not durable yet
  EXPECT_EQ(server->store().durable_lsn(), 0u);
  EXPECT_EQ(server->next_deadline(), 5 * kMs);

  clock_.advance(5 * kMs);
  server->poll();
  const std::vector<Reply> got = replies();
  ASSERT_EQ(got.size(), 1u);
  EXPECT_EQ(got[0].status, Status::kOk);
  EXPECT_EQ(got[0].op_id, 1u);
  EXPECT_EQ(server->store().durable_lsn(), 1u);
  EXPECT_FALSE(server->next_deadline());
}

TEST_F(ServerTest, CommitsEarlyWhenTheBatchIsFull) {
  std::unique_ptr<Server> server = start(/*commit_interval=*/1000 * kMs, /*max_batch=*/2);
  send(create(1, 10));
  send(create(2, 11));
  server->poll();
  EXPECT_EQ(replies().size(), 2u);
  EXPECT_EQ(server->stats().commits, 1u);  // one sync for both
}

// The release rule (DESIGN.md §6.4): a retry that arrives while the original
// is still in the unsynced batch gets a replayed result, and that result must
// wait for the sync too, or a crash could erase what it acknowledges.
TEST_F(ServerTest, AReplayOfAnUnsyncedTransferWaitsForTheSync) {
  std::unique_ptr<Server> server = start(5 * kMs);
  setup_accounts(*server);
  Request first = pay(1, 1, 1, 2, 50);
  Request retry = first;
  retry.attempt = 2;
  send(first);
  server->poll();
  send(retry);
  server->poll();
  EXPECT_TRUE(replies().empty());

  clock_.advance(5 * kMs);
  server->poll();
  const std::vector<Reply> got = replies();
  ASSERT_EQ(got.size(), 2u);
  EXPECT_FALSE(got[0].replayed);
  EXPECT_TRUE(got[1].replayed);
  EXPECT_EQ(got[0].transfer_id, got[1].transfer_id);
  EXPECT_EQ(got[1].attempt, 2u);
}

TEST_F(ServerTest, ARejectionIsImmediateWhenNothingIsPending) {
  std::unique_ptr<Server> server = start(5 * kMs);
  setup_accounts(*server);
  send(pay(1, 1, 1, 2, 0));  // invalid amount
  server->poll();
  const std::vector<Reply> got = replies();
  ASSERT_EQ(got.size(), 1u);
  EXPECT_EQ(got[0].status, Status::kInvalidAmount);
}

TEST_F(ServerTest, ARejectionWaitsBehindUnsyncedWork) {
  std::unique_ptr<Server> server = start(5 * kMs);
  send(create(1, 10));
  send(pay(2, 1, 1, 1, 5));  // invalid: same account; logged nothing, but arrives after unsynced work
  server->poll();
  EXPECT_TRUE(replies().empty());
  clock_.advance(5 * kMs);
  server->poll();
  EXPECT_EQ(replies().size(), 2u);
}

TEST_F(ServerTest, MalformedMessagesAreCountedAndIgnored) {
  std::unique_ptr<Server> server = start();
  net_.send(kClient, kServer, {std::byte{1}, std::byte{2}, std::byte{3}});
  server->poll();
  EXPECT_EQ(server->stats().malformed, 1u);
  EXPECT_TRUE(replies().empty());
}

// fsyncgate (DESIGN.md §6.4): after a failed sync the server releases nothing
// and stops; it never retries the sync.
TEST_F(ServerTest, AFailedSyncStopsTheServerAndReleasesNothing) {
  std::unique_ptr<Server> server = start();
  disk_.set_faults({.sync_error = sim::SimDisk::Faults::kDenominator});
  send(create(1, 10));
  server->poll();
  EXPECT_TRUE(server->failed());
  EXPECT_EQ(server->waiting_replies(), 0u);
  EXPECT_TRUE(replies().empty());

  server.reset();
  disk_.set_faults({});
  disk_.process_crash();
  server = start();
  EXPECT_FALSE(server->failed());
}

TEST_F(ServerTest, CheckpointsOnceTheLogGrows) {
  std::unique_ptr<Server> server = start(0, 64, /*checkpoint_every=*/3);
  for (std::uint64_t i = 1; i <= 3; ++i) {
    send(create(i, 10 + i));
    server->poll();
  }
  EXPECT_EQ(server->stats().checkpoints, 1u);
  EXPECT_EQ(server->store().snapshot_lsn(), 3u);
  const std::vector<std::string> names = disk_.names();
  EXPECT_NE(std::find(names.begin(), names.end(), std::string(storage::kSnapshotName)), names.end());
}

TEST_F(ServerTest, ARetryAfterPowerLossGetsTheOriginalResult) {
  std::unique_ptr<Server> server = start();
  setup_accounts(*server);
  send(pay(1, 1, 1, 2, 50));
  server->poll();
  const std::vector<Reply> before = replies();
  ASSERT_EQ(before.size(), 1u);
  ASSERT_EQ(before[0].status, Status::kOk);

  server.reset();
  disk_.power_loss();
  server = start();
  Request retry = pay(1, 1, 1, 2, 50);
  retry.attempt = 2;
  send(retry);
  server->poll();
  const std::vector<Reply> after = replies();
  ASSERT_EQ(after.size(), 1u);
  EXPECT_EQ(after[0].status, Status::kOk);
  EXPECT_EQ(after[0].transfer_id, before[0].transfer_id);
  EXPECT_TRUE(after[0].replayed);
}

}  // namespace
}  // namespace ledger::server
