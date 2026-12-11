#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "env/clock.h"
#include "env/disk.h"  // IoResult, IoStatus
#include "env/network.h"

namespace ledger {

// Production Network: UDP datagrams, IPv4, one socket per node.
//
// UDP gives exactly the contract in env/network.h: datagrams may be lost,
// duplicated or reordered, and send() never reports failure. One message per
// datagram, as the wire protocol requires (src/server/protocol.h).
//
// Node ids are local names for remote addresses. add_peer() names an address
// this node sends to first (a client naming its server). A datagram from an
// address not seen before gets the next free id, so a server can reply to
// clients it has never heard of.
class SystemNetwork final : public Network {
 public:
  // Binds `host`:`port` (port 0: any free port). `self` is this node's id.
  static IoResult<std::unique_ptr<SystemNetwork>> open(const std::string& host, std::uint16_t port, NodeId self);
  ~SystemNetwork() override;

  std::uint16_t port() const { return port_; }
  NodeId self() const { return self_; }

  // The id for `host`:`port`, assigning one if it is new.
  IoResult<NodeId> add_peer(const std::string& host, std::uint16_t port);

  void send(NodeId from, NodeId to, std::vector<std::byte> payload) override;
  std::optional<Message> receive(NodeId self) override;

  // Blocks until a datagram may have arrived or `timeout` has passed. The only
  // blocking call: an event loop calls it between polls.
  void wait(Nanos timeout);

  SystemNetwork(const SystemNetwork&) = delete;
  SystemNetwork& operator=(const SystemNetwork&) = delete;

 private:
  using Address = std::pair<std::uint32_t, std::uint16_t>;  // IPv4, port; host byte order

  SystemNetwork(std::uintptr_t socket, std::uint16_t port, NodeId self) : socket_(socket), port_(port), self_(self) {}
  NodeId id_for(const Address& address);

  std::uintptr_t socket_;  // a SOCKET on Windows, an fd elsewhere
  std::uint16_t port_;
  NodeId self_;
  NodeId next_id_ = 1;
  std::map<Address, NodeId> ids_;
  std::map<NodeId, Address> addresses_;
};

}  // namespace ledger
