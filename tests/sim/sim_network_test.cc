#include "sim/sim_network.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <vector>

#include "env/random.h"
#include "sim/sim_clock.h"

namespace ledger::sim {
namespace {

std::vector<std::byte> payload(std::uint32_t v) {
  return {std::byte(v & 0xFF), std::byte((v >> 8) & 0xFF)};
}
std::uint32_t value(const Message& m) {
  return std::to_integer<std::uint32_t>(m.payload.at(0)) | (std::to_integer<std::uint32_t>(m.payload.at(1)) << 8);
}

class Recorder final : public SimNetwork::Observer {
 public:
  void on_network_event(SimNetwork::Event event, const Message&) override { events.push_back(event); }
  std::size_t count(SimNetwork::Event e) const { return static_cast<std::size_t>(std::count(events.begin(), events.end(), e)); }
  std::vector<SimNetwork::Event> events;
};

std::vector<std::uint32_t> drain(SimNetwork& net, NodeId node) {
  std::vector<std::uint32_t> out;
  while (std::optional<Message> m = net.receive(node)) out.push_back(value(*m));
  return out;
}

TEST(SimNetworkTest, DeliversAfterTheDelayAndNotBefore) {
  Xoshiro256 rng(1);
  SimClock clock;
  SimNetwork net(rng, clock);
  net.set_faults({.min_delay = 5, .max_delay = 5});
  net.send(1, 2, payload(7));
  EXPECT_EQ(net.next_delivery(2), 5);
  EXPECT_FALSE(net.receive(2));
  clock.advance(4);
  EXPECT_FALSE(net.receive(2));
  clock.advance(1);
  const std::optional<Message> m = net.receive(2);
  ASSERT_TRUE(m);
  EXPECT_EQ(m->from, 1u);
  EXPECT_EQ(m->to, 2u);
  EXPECT_EQ(value(*m), 7u);
  EXPECT_FALSE(net.receive(2));
  EXPECT_FALSE(net.next_delivery(2));
}

TEST(SimNetworkTest, MessagesReachOnlyTheirDestination) {
  Xoshiro256 rng(1);
  SimClock clock;
  SimNetwork net(rng, clock);
  net.send(1, 2, payload(1));
  net.send(1, 3, payload(2));
  EXPECT_EQ(drain(net, 3), std::vector<std::uint32_t>{2});
  EXPECT_EQ(drain(net, 2), std::vector<std::uint32_t>{1});
  EXPECT_TRUE(drain(net, 1).empty());
}

TEST(SimNetworkTest, EqualDelaysKeepSendOrder) {
  Xoshiro256 rng(1);
  SimClock clock;
  SimNetwork net(rng, clock);
  net.set_faults({.min_delay = 3, .max_delay = 3});
  for (std::uint32_t i = 0; i < 50; ++i) net.send(1, 2, payload(i));
  clock.advance(3);
  const std::vector<std::uint32_t> got = drain(net, 2);
  ASSERT_EQ(got.size(), 50u);
  EXPECT_TRUE(std::is_sorted(got.begin(), got.end()));
}

TEST(SimNetworkTest, RandomDelaysReorderButLoseNothing) {
  Xoshiro256 rng(7);
  SimClock clock;
  SimNetwork net(rng, clock);
  net.set_faults({.min_delay = 0, .max_delay = 1000});
  for (std::uint32_t i = 0; i < 200; ++i) net.send(1, 2, payload(i));
  clock.advance(1000);
  std::vector<std::uint32_t> got = drain(net, 2);
  EXPECT_FALSE(std::is_sorted(got.begin(), got.end()));
  std::sort(got.begin(), got.end());
  ASSERT_EQ(got.size(), 200u);
  for (std::uint32_t i = 0; i < 200; ++i) EXPECT_EQ(got[i], i);
}

TEST(SimNetworkTest, CertainDropLosesEverything) {
  Xoshiro256 rng(1);
  SimClock clock;
  SimNetwork net(rng, clock);
  Recorder recorder;
  net.set_observer(&recorder);
  net.set_faults({.drop = SimNetwork::Faults::kDenominator});
  for (std::uint32_t i = 0; i < 10; ++i) net.send(1, 2, payload(i));
  EXPECT_EQ(net.in_flight(), 0u);
  EXPECT_EQ(recorder.count(SimNetwork::Event::kSent), 10u);
  EXPECT_EQ(recorder.count(SimNetwork::Event::kDropped), 10u);
}

TEST(SimNetworkTest, CertainDuplicationDeliversTwoCopies) {
  Xoshiro256 rng(1);
  SimClock clock;
  SimNetwork net(rng, clock);
  net.set_faults({.duplicate = SimNetwork::Faults::kDenominator, .min_delay = 0, .max_delay = 10});
  net.send(1, 2, payload(9));
  clock.advance(10);
  EXPECT_EQ(drain(net, 2), (std::vector<std::uint32_t>{9, 9}));
}

TEST(SimNetworkTest, FaultRatesAreApproximatelyAsConfigured) {
  Xoshiro256 rng(3);
  SimClock clock;
  SimNetwork net(rng, clock);
  Recorder recorder;
  net.set_observer(&recorder);
  net.set_faults({.drop = 100'000, .duplicate = 200'000});  // 10% and 20%
  for (std::uint32_t i = 0; i < 10'000; ++i) net.send(1, 2, payload(i));
  // Binomial standard deviations: 30 drops and about 38 duplicates.
  EXPECT_NEAR(static_cast<double>(recorder.count(SimNetwork::Event::kDropped)), 1000, 150);
  EXPECT_NEAR(static_cast<double>(recorder.count(SimNetwork::Event::kDuplicated)), 1800, 200);
}

TEST(SimNetworkTest, DiscardDropsOnlyMessagesThatHaveArrived) {
  Xoshiro256 rng(1);
  SimClock clock;
  SimNetwork net(rng, clock);
  net.set_faults({.min_delay = 5, .max_delay = 5});
  net.send(1, 2, payload(1));
  clock.advance(5);
  net.send(1, 2, payload(2));  // arrives at t = 10
  EXPECT_EQ(net.discard_arrived(2), 1u);
  clock.advance(5);
  EXPECT_EQ(drain(net, 2), std::vector<std::uint32_t>{2});
}

TEST(SimNetworkTest, SameSeedSameSchedule) {
  auto run = [](std::uint64_t seed) {
    Xoshiro256 rng(seed);
    SimClock clock;
    SimNetwork net(rng, clock);
    net.set_faults({.drop = 100'000, .duplicate = 100'000, .min_delay = 0, .max_delay = 100});
    for (std::uint32_t i = 0; i < 100; ++i) net.send(1, 2, payload(i));
    clock.advance(100);
    return drain(net, 2);
  };
  EXPECT_EQ(run(5), run(5));
  EXPECT_NE(run(5), run(6));
}

// A fault that is switched off draws no randomness, so enabling or disabling
// one fault does not reshuffle every other random decision of a run.
TEST(SimNetworkTest, DisabledFaultsDrawNoRandomness) {
  Xoshiro256 rng(11);
  SimClock clock;
  SimNetwork net(rng, clock);
  net.set_faults({.min_delay = 2, .max_delay = 2});
  for (std::uint32_t i = 0; i < 10; ++i) net.send(1, 2, payload(i));
  Xoshiro256 untouched(11);
  EXPECT_EQ(rng.next_u64(), untouched.next_u64());
}

}  // namespace
}  // namespace ledger::sim
