#include "sim/sim_network.h"

#include "common/assert.h"

namespace ledger::sim {

void SimNetwork::set_faults(const Faults& faults) {
  LEDGER_ASSERT(faults.drop <= Faults::kDenominator && faults.duplicate <= Faults::kDenominator);
  LEDGER_ASSERT(0 <= faults.min_delay && faults.min_delay <= faults.max_delay);
  faults_ = faults;
}

// Random draws happen only for enabled faults, so that turning one fault off
// leaves every other random decision in the run unchanged.
void SimNetwork::send(NodeId from, NodeId to, std::vector<std::byte> payload) {
  const Message message{.from = from, .to = to, .payload = std::move(payload)};
  notify(Event::kSent, message);
  if (faults_.drop > 0 && rng_.chance(faults_.drop, Faults::kDenominator)) {
    notify(Event::kDropped, message);
    return;
  }
  const bool duplicate = faults_.duplicate > 0 && rng_.chance(faults_.duplicate, Faults::kDenominator);
  schedule(message);
  if (duplicate) {
    notify(Event::kDuplicated, message);
    schedule(message);
  }
}

void SimNetwork::schedule(const Message& message) {
  const Nanos delay = faults_.max_delay > faults_.min_delay
                          ? rng_.range(faults_.min_delay, faults_.max_delay)
                          : faults_.min_delay;
  queues_[message.to].emplace(std::pair{clock_.monotonic_ns() + delay, next_seq_++}, message);
}

std::optional<Message> SimNetwork::receive(NodeId self) {
  auto queue = queues_.find(self);
  if (queue == queues_.end() || queue->second.empty()) return std::nullopt;
  auto first = queue->second.begin();
  if (first->first.first > clock_.monotonic_ns()) return std::nullopt;
  Message message = std::move(first->second);
  queue->second.erase(first);
  notify(Event::kDelivered, message);
  return message;
}

std::optional<Nanos> SimNetwork::next_delivery(NodeId node) const {
  auto queue = queues_.find(node);
  if (queue == queues_.end() || queue->second.empty()) return std::nullopt;
  return queue->second.begin()->first.first;
}

std::size_t SimNetwork::discard_arrived(NodeId node) {
  auto queue = queues_.find(node);
  if (queue == queues_.end()) return 0;
  std::size_t dropped = 0;
  const Nanos now = clock_.monotonic_ns();
  while (!queue->second.empty() && queue->second.begin()->first.first <= now) {
    notify(Event::kDiscarded, queue->second.begin()->second);
    queue->second.erase(queue->second.begin());
    ++dropped;
  }
  return dropped;
}

std::size_t SimNetwork::in_flight() const {
  std::size_t n = 0;
  for (const auto& entry : queues_) n += entry.second.size();
  return n;
}

}  // namespace ledger::sim
