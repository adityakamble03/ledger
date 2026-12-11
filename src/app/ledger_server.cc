// ledger_server: the ledger server in production (DESIGN.md §8), on the real
// disk, network and clock: SystemDisk, SystemNetwork (UDP) and SystemClock.
//
//   ledger_server --data-dir=DIR [--host=127.0.0.1] [--port=7400]
//                 [--commit-interval-us=N] [--max-batch=N] [--checkpoint-every=N]
//
// Recovers DIR (or starts an empty ledger), then prints "listening on
// HOST:PORT" and serves until it is killed. Killing it is a crash, which is
// exactly what recovery exists for. Exits 3 on a disk error: what is durable
// is then unknown, so it stops (fail-stop, DESIGN.md §6.4); restart it to
// recover from disk.
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>

#include "env/system_clock.h"
#include "env/system_disk.h"
#include "env/system_network.h"
#include "server/server.h"

namespace {

constexpr const char* kUsage =
    "usage: ledger_server --data-dir=DIR [--host=127.0.0.1] [--port=7400]\n"
    "                     [--commit-interval-us=0] [--max-batch=64] [--checkpoint-every=1000]\n";

template <typename T>
bool parse(std::string_view s, T& out) {
  const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), out);
  return error == std::errc{} && end == s.data() + s.size();
}

}  // namespace

int main(int argc, char** argv) {
  using ledger::Nanos;
  std::string data_dir;
  std::string host = "127.0.0.1";
  std::uint16_t port = 7400;
  std::uint64_t commit_interval_us = 0;
  ledger::server::ServerConfig config{.node = 1, .commit_interval = 0, .max_batch = 64, .checkpoint_every = 1000};
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    bool ok = true;
    if (arg.starts_with("--data-dir=")) {
      data_dir = arg.substr(11);
    } else if (arg.starts_with("--host=")) {
      host = arg.substr(7);
    } else if (arg.starts_with("--port=")) {
      ok = parse(arg.substr(7), port);
    } else if (arg.starts_with("--commit-interval-us=")) {
      ok = parse(arg.substr(21), commit_interval_us) && commit_interval_us <= 10'000'000;
    } else if (arg.starts_with("--max-batch=")) {
      ok = parse(arg.substr(12), config.max_batch) && config.max_batch > 0;
    } else if (arg.starts_with("--checkpoint-every=")) {
      ok = parse(arg.substr(19), config.checkpoint_every);
    } else {
      ok = false;
    }
    if (!ok) return std::fputs(kUsage, stderr), 2;
  }
  if (data_dir.empty()) return std::fputs(kUsage, stderr), 2;
  config.commit_interval = static_cast<Nanos>(commit_interval_us) * 1'000;

  ledger::IoResult<std::unique_ptr<ledger::SystemDisk>> disk = ledger::SystemDisk::open_directory(data_dir);
  if (!disk.ok()) return std::fprintf(stderr, "ledger_server: cannot use directory %s\n", data_dir.c_str()), 1;
  ledger::IoResult<std::unique_ptr<ledger::SystemNetwork>> net = ledger::SystemNetwork::open(host, port, config.node);
  if (!net.ok()) return std::fprintf(stderr, "ledger_server: cannot bind %s:%u\n", host.c_str(), port), 1;
  const ledger::SystemClock clock;

  ledger::server::Server::StartResult started = ledger::server::Server::start(config, *disk.value, *net.value, clock);
  if (started.status != ledger::storage::StoreStatus::kOk) {
    std::fprintf(stderr, "ledger_server: recovery failed (%s): %s\n", ledger::storage::to_string(started.status),
                 started.detail.c_str());
    return 1;
  }
  ledger::server::Server& server = *started.server;
  std::printf("recovered to lsn %llu (snapshot %llu, truncated %llu torn bytes)\nlistening on %s:%u\n",
              static_cast<unsigned long long>(server.store().last_lsn()),
              static_cast<unsigned long long>(started.info.snapshot_lsn),
              static_cast<unsigned long long>(started.info.truncated_bytes), host.c_str(), net.value->port());
  std::fflush(stdout);

  // The event loop: sleep until a datagram arrives or the group commit is due.
  constexpr Nanos kIdle = 100'000'000;
  for (;;) {
    const std::optional<Nanos> deadline = server.next_deadline();
    net.value->wait(deadline ? std::max<Nanos>(0, *deadline - clock.monotonic_ns()) : kIdle);
    server.poll();
    if (server.failed()) {
      std::fputs("ledger_server: disk error; stopping without releasing unsynced replies (restart to recover)\n",
                 stderr);
      return 3;
    }
  }
}
