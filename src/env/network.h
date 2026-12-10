#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace ledger {

// Interface only for now. Implementations arrive with their first user, the
// ledger server (DESIGN.md §8, Week 3):
//   production: SystemNetwork   (src/env/system_network.*)
//   simulation: sim::SimNetwork (src/sim/sim_network.*), which injects every fault below

using NodeId = std::uint32_t;

struct Message {
  NodeId from = 0;
  NodeId to = 0;
  std::vector<std::byte> payload;
};

// An unreliable datagram network between nodes.
//
// DELIVERY CONTRACT: what the simulator may do to callers, and therefore
// what callers must survive.
//  * A sent message may be dropped, delayed for any length of time, or
//    delivered more than once, and messages may arrive in a different order
//    from the one they were sent in.
//  * Payloads are never corrupted or forged (an integrity-checked transport is
//    assumed; Byzantine faults are a non-goal).
//  * send() never blocks and never reports failure. Only a reply proves that
//    a message arrived.
//
// So a request may execute zero, one or many times, and a missing reply says
// nothing about which. Idempotency keys exist for exactly this.
class Network {
 public:
  virtual ~Network() = default;

  virtual void send(NodeId from, NodeId to, std::vector<std::byte> payload) = 0;

  // The next message delivered to `self`, or nullopt if none is ready now.
  // Never blocks.
  virtual std::optional<Message> receive(NodeId self) = 0;
};

}  // namespace ledger
