#include "env/system_network.h"

#include <algorithm>
#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace ledger {
namespace {

constexpr std::size_t kMaxDatagram = 2048;  // protocol messages are far smaller

#ifdef _WIN32
using Socket = SOCKET;
const Socket kNoSocket = static_cast<Socket>(~static_cast<Socket>(0));

bool start_winsock() {
  static const bool started = [] {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  return started;
}

void close_socket(Socket s) { closesocket(s); }

bool make_non_blocking(Socket s) {
  u_long on = 1;
  if (ioctlsocket(s, static_cast<long>(FIONBIO), &on) != 0) return false;
  // Otherwise an ICMP "port unreachable" from an earlier send makes the next
  // recvfrom fail with WSAECONNRESET.
  constexpr DWORD kSioUdpConnreset = 0x9800000C;
  BOOL report = FALSE;
  DWORD returned = 0;
  WSAIoctl(s, kSioUdpConnreset, &report, sizeof report, nullptr, 0, &returned, nullptr, nullptr);
  return true;
}

int receive_from(Socket s, std::byte* buf, std::size_t size, sockaddr_in& from) {
  int from_len = sizeof from;
  return recvfrom(s, reinterpret_cast<char*>(buf), static_cast<int>(size), 0, reinterpret_cast<sockaddr*>(&from),
                  &from_len);
}

void send_to(Socket s, const std::vector<std::byte>& payload, const sockaddr_in& to) {
  sendto(s, reinterpret_cast<const char*>(payload.data()), static_cast<int>(payload.size()), 0,
         reinterpret_cast<const sockaddr*>(&to), sizeof to);
}

void wait_readable(Socket s, int timeout_ms) {
  WSAPOLLFD fd{};
  fd.fd = s;
  fd.events = POLLRDNORM;
  WSAPoll(&fd, 1, timeout_ms);
}
#else
using Socket = int;
constexpr Socket kNoSocket = -1;

bool start_winsock() { return true; }

void close_socket(Socket s) { ::close(s); }

bool make_non_blocking(Socket s) {
  const int flags = fcntl(s, F_GETFL, 0);
  return flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0 && fcntl(s, F_SETFD, FD_CLOEXEC) == 0;
}

int receive_from(Socket s, std::byte* buf, std::size_t size, sockaddr_in& from) {
  socklen_t from_len = sizeof from;
  for (;;) {
    const ssize_t n = recvfrom(s, buf, size, 0, reinterpret_cast<sockaddr*>(&from), &from_len);
    if (n >= 0 || errno != EINTR) return static_cast<int>(n);
  }
}

void send_to(Socket s, const std::vector<std::byte>& payload, const sockaddr_in& to) {
  sendto(s, payload.data(), payload.size(), 0, reinterpret_cast<const sockaddr*>(&to), sizeof to);
}

void wait_readable(Socket s, int timeout_ms) {
  pollfd fd{};
  fd.fd = s;
  fd.events = POLLIN;
  poll(&fd, 1, timeout_ms);
}
#endif

Socket as_socket(std::uintptr_t s) { return static_cast<Socket>(s); }

std::optional<std::uint32_t> parse_ipv4(const std::string& host) {
  in_addr addr{};
  if (inet_pton(AF_INET, host == "localhost" ? "127.0.0.1" : host.c_str(), &addr) != 1) return std::nullopt;
  return ntohl(addr.s_addr);
}

sockaddr_in to_sockaddr(std::uint32_t ip, std::uint16_t port) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(ip);
  a.sin_port = htons(port);
  return a;
}

}  // namespace

IoResult<std::unique_ptr<SystemNetwork>> SystemNetwork::open(const std::string& host, std::uint16_t port,
                                                             NodeId self) {
  IoResult<std::unique_ptr<SystemNetwork>> out;
  out.status = IoStatus::kIoError;
  const std::optional<std::uint32_t> ip = parse_ipv4(host);
  if (!ip || !start_winsock()) return out;
  const Socket s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s == kNoSocket) return out;
  const sockaddr_in local = to_sockaddr(*ip, port);
  sockaddr_in bound{};
#ifdef _WIN32
  int bound_len = sizeof bound;
#else
  socklen_t bound_len = sizeof bound;
#endif
  if (bind(s, reinterpret_cast<const sockaddr*>(&local), sizeof local) != 0 || !make_non_blocking(s) ||
      getsockname(s, reinterpret_cast<sockaddr*>(&bound), &bound_len) != 0) {
    close_socket(s);
    return out;
  }
  out.status = IoStatus::kOk;
  out.value.reset(new SystemNetwork(static_cast<std::uintptr_t>(s), ntohs(bound.sin_port), self));
  return out;
}

SystemNetwork::~SystemNetwork() { close_socket(as_socket(socket_)); }

NodeId SystemNetwork::id_for(const Address& address) {
  if (auto it = ids_.find(address); it != ids_.end()) return it->second;
  if (next_id_ == self_) ++next_id_;
  const NodeId id = next_id_++;
  ids_.emplace(address, id);
  addresses_.emplace(id, address);
  return id;
}

IoResult<NodeId> SystemNetwork::add_peer(const std::string& host, std::uint16_t port) {
  const std::optional<std::uint32_t> ip = parse_ipv4(host);
  if (!ip) return {.status = IoStatus::kIoError, .value = 0};
  return {.status = IoStatus::kOk, .value = id_for({*ip, port})};
}

void SystemNetwork::send(NodeId from, NodeId to, std::vector<std::byte> payload) {
  // The contract: send() never fails. A message to an unknown node is lost.
  if (from != self_ || payload.size() > kMaxDatagram) return;
  auto it = addresses_.find(to);
  if (it == addresses_.end()) return;
  send_to(as_socket(socket_), payload, to_sockaddr(it->second.first, it->second.second));
}

std::optional<Message> SystemNetwork::receive(NodeId self) {
  if (self != self_) return std::nullopt;
  std::byte buf[kMaxDatagram + 1];
  for (;;) {
    sockaddr_in from{};
    const int n = receive_from(as_socket(socket_), buf, sizeof buf, from);
    if (n < 0) return std::nullopt;  // nothing ready (or a transient error): try again later
    if (static_cast<std::size_t>(n) > kMaxDatagram) continue;  // not one of ours
    Message m;
    m.from = id_for({ntohl(from.sin_addr.s_addr), ntohs(from.sin_port)});
    m.to = self_;
    m.payload.assign(buf, buf + n);
    return m;
  }
}

void SystemNetwork::wait(Nanos timeout) {
  const Nanos ms = std::clamp<Nanos>((timeout + 999'999) / 1'000'000, 0, 1'000'000);
  wait_readable(as_socket(socket_), static_cast<int>(ms));
}

}  // namespace ledger
