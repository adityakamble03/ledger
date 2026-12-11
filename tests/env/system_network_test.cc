// SystemNetwork over real UDP on the loopback interface.
#include "env/system_network.h"

#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ledger {
namespace {

std::vector<std::byte> bytes(const std::string& s) {
  std::vector<std::byte> out;
  for (char c : s) out.push_back(static_cast<std::byte>(c));
  return out;
}

// Loopback delivery is not instant: wait for it, a bounded number of times.
std::optional<Message> receive_soon(SystemNetwork& net) {
  for (int i = 0; i < 200; ++i) {
    if (std::optional<Message> m = net.receive(net.self())) return m;
    net.wait(10'000'000);  // 10 ms
  }
  return std::nullopt;
}

std::unique_ptr<SystemNetwork> open_any_port(NodeId self) {
  IoResult<std::unique_ptr<SystemNetwork>> net = SystemNetwork::open("127.0.0.1", 0, self);
  EXPECT_TRUE(net.ok());
  EXPECT_NE(net.value->port(), 0);
  return std::move(net.value);
}

TEST(SystemNetworkTest, AClientReachesTheServerAndTheServerRepliesToAnUnknownSender) {
  std::unique_ptr<SystemNetwork> server = open_any_port(1);
  std::unique_ptr<SystemNetwork> client = open_any_port(1);
  const IoResult<NodeId> server_id = client->add_peer("127.0.0.1", server->port());
  ASSERT_TRUE(server_id.ok());

  client->send(client->self(), server_id.value, bytes("ping"));
  const std::optional<Message> request = receive_soon(*server);
  ASSERT_TRUE(request.has_value());
  EXPECT_EQ(request->payload, bytes("ping"));
  EXPECT_NE(request->from, server->self());  // a fresh id for an address the server never saw

  server->send(server->self(), request->from, bytes("pong"));
  const std::optional<Message> reply = receive_soon(*client);
  ASSERT_TRUE(reply.has_value());
  EXPECT_EQ(reply->from, server_id.value);
  EXPECT_EQ(reply->payload, bytes("pong"));
}

TEST(SystemNetworkTest, OneSenderKeepsOneIdAndMessagesStayWhole) {
  std::unique_ptr<SystemNetwork> server = open_any_port(1);
  std::unique_ptr<SystemNetwork> client = open_any_port(1);
  const NodeId to = client->add_peer("localhost", server->port()).value;
  for (int i = 0; i < 5; ++i) client->send(client->self(), to, bytes("message " + std::to_string(i)));
  std::optional<NodeId> sender;
  for (int i = 0; i < 5; ++i) {
    const std::optional<Message> m = receive_soon(*server);
    ASSERT_TRUE(m.has_value());
    EXPECT_EQ(m->payload.size(), 9u);
    if (sender) {
      EXPECT_EQ(m->from, *sender);
    }
    sender = m->from;
  }
}

TEST(SystemNetworkTest, SendingNeverFails) {
  std::unique_ptr<SystemNetwork> net = open_any_port(1);
  net->send(net->self(), 999, bytes("to nobody"));  // an unknown node: dropped
  net->send(42, 1, bytes("not from me"));           // the wrong sender: dropped
  const NodeId closed = net->add_peer("127.0.0.1", 9).value;  // nothing listens there
  net->send(net->self(), closed, bytes("lost"));
  net->wait(1'000'000);
  EXPECT_FALSE(net->receive(net->self()).has_value());
  EXPECT_FALSE(net->receive(net->self() + 1).has_value());  // not this node's queue
}

TEST(SystemNetworkTest, BadAddressesAreRefused) {
  EXPECT_FALSE(SystemNetwork::open("not an address", 0, 1).ok());
  std::unique_ptr<SystemNetwork> net = open_any_port(1);
  EXPECT_FALSE(net->add_peer("300.1.1.1", 1).ok());
}

}  // namespace
}  // namespace ledger
