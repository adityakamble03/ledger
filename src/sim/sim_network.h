#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "env/clock.h"
#include "env/network.h"
#include "env/random.h"

namespace ledger::sim {

// A simulated datagram network that does to its callers everything the
// Network contract (env/network.h) allows, driven by a seeded Random:
//
//  * each message is dropped with probability `drop`;
//  * each surviving message is duplicated with probability `duplicate`;
//  * each copy is delayed independently, uniformly in [min_delay, max_delay],
//    so messages are reordered whenever their delays overlap.
//
// Time comes from the Clock (in the simulator, a SimClock): receive() returns
// only messages whose delivery time has passed. The simulator asks
// next_delivery() when a node next has something to receive.
class SimNetwork final : public Network {
 public:
  struct Faults {
    static constexpr std::uint64_t kDenominator = 1'000'000;
    std::uint64_t drop = 0;       // probability per message, out of kDenominator
    std::uint64_t duplicate = 0;  // probability per message, out of kDenominator
    Nanos min_delay = 0;
    Nanos max_delay = 0;
  };

  enum class Event : std::uint8_t {
    kSent,        // send() was called
    kDropped,     // lost in the network
    kDuplicated,  // an extra copy was made
    kDelivered,   // returned by receive()
    kDiscarded,   // arrived at a node that was down (see discard_arrived)
  };

  // Sees every network event, for tracing and checking. Not owned.
  class Observer {
   public:
    virtual ~Observer() = default;
    virtual void on_network_event(Event event, const Message& message) = 0;
  };

  SimNetwork(Random& rng, const Clock& clock) : rng_(rng), clock_(clock) {}

  // Network
  void send(NodeId from, NodeId to, std::vector<std::byte> payload) override;
  std::optional<Message> receive(NodeId self) override;

  void set_faults(const Faults& faults);
  const Faults& faults() const { return faults_; }
  void set_observer(Observer* observer) { observer_ = observer; }

  // When the next message for `node` arrives (it may already have), or
  // nullopt if none is in flight.
  std::optional<Nanos> next_delivery(NodeId node) const;

  // Drops every message that has already arrived at `node`: a node that is
  // down loses datagrams sent to it. Returns how many were dropped.
  std::size_t discard_arrived(NodeId node);

  std::size_t in_flight() const;

 private:
  void schedule(const Message& message);
  void notify(Event event, const Message& message) {
    if (observer_ != nullptr) observer_->on_network_event(event, message);
  }

  Random& rng_;
  const Clock& clock_;
  Faults faults_;
  Observer* observer_ = nullptr;
  std::uint64_t next_seq_ = 0;  // breaks ties between equal delivery times: deterministic order
  // Per destination, ordered by (delivery time, send sequence).
  std::map<NodeId, std::map<std::pair<Nanos, std::uint64_t>, Message>> queues_;
};

}  // namespace ledger::sim
