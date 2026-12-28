#include "simulator/simulator.h"

#include <algorithm>
#include <bit>
#include <memory>
#include <utility>
#include <vector>

#include "common/assert.h"
#include "common/planted_bugs.h"
#include "env/random.h"
#include "server/server.h"
#include "sim/sim_clock.h"
#include "sim/sim_disk.h"
#include "sim/sim_network.h"
#include "simulator/client.h"
#include "simulator/trace.h"
#include "storage/snapshot.h"
#include "storage/wal.h"

namespace ledger::simulator {
namespace {

constexpr NodeId kServerNode = 1;
constexpr NodeId kFirstClientNode = 2;
constexpr std::uint64_t kMaxEvents = 20'000'000;  // a safety net; real runs need far fewer
// A correct run handles at most a few dozen events at one instant. Many more
// means something keeps asking to run "now" without making progress (a
// deadline that never becomes due, say): a livelock, reported as L1.
constexpr std::uint64_t kMaxEventsAtOneInstant = 10'000;

std::string node_name(NodeId node) { return node == kServerNode ? "S" : "c" + std::to_string(node); }

std::string describe(const server::Request& r) {
  std::string s = "op " + std::to_string(r.op_id) + "#" + std::to_string(r.attempt) + " ";
  if (const auto* spec = std::get_if<AccountSpec>(&r.body)) return s + "create " + std::to_string(spec->id);
  const auto& t = std::get<TransferRequest>(r.body);
  return s + "transfer " + std::to_string(t.key.hi) + ":" + std::to_string(t.key.lo);
}

std::string describe(const server::Reply& r) {
  std::string s = "op " + std::to_string(r.op_id) + "#" + std::to_string(r.attempt) + " " + to_string(r.status);
  if (r.transfer_id != 0) s += " #" + std::to_string(r.transfer_id);
  if (r.replayed) s += " (replayed)";
  return s;
}

class Simulation final : public sim::SimNetwork::Observer {
 public:
  Simulation(std::uint64_t seed, const RunOptions& options);
  RunResult run();
  void on_network_event(sim::SimNetwork::Event event, const Message& message) override;

 private:
  // Listed in tie-break order: when two things are due at the same time, the
  // earlier one in this list happens first.
  enum class Action : std::uint8_t { kHeal, kCrash, kClockJump, kBitRot, kRestart, kDiscard, kServer, kClient };
  struct Next {
    Nanos at = 0;
    Action action = Action::kServer;
    std::size_t client = 0;
  };

  std::optional<Next> next_action() const;
  void execute(const Next& next);
  void poll_server();
  void crash_server(bool power_loss, const std::string& why);
  void restart_server();
  void inject_bit_rot();
  void jump_clock();
  void heal();
  void finish();
  void check_liveness(Nanos at);
  bool enabled(Arm faults) const { return (arm_ & faults) != 0; }
  void start_segment();
  void end_segment();
  bool skip_switched_off(const Next& next);
  void retire_server();
  bool all_clients_done() const;
  std::string replay_command() const;
  Nanos now() const { return clock_.monotonic_ns(); }
  // Uniform in [mean / 2, 3 * mean / 2].
  Nanos around(Nanos mean) { return mean / 2 + static_cast<Nanos>(faults_rng_.uniform(static_cast<std::uint64_t>(mean) + 1)); }
  Nanos downtime() { return healed_ ? 0 : kMillisecond + static_cast<Nanos>(faults_rng_.uniform(100 * kMillisecond)); }

  std::uint64_t seed_;
  RunOptions options_;
  // Each component draws from its own stream, derived from the seed, so a
  // change in how one component uses randomness does not reshuffle the others.
  Xoshiro256 root_;
  Xoshiro256 swarm_rng_;
  Swarm swarm_;
  Xoshiro256 network_rng_;
  Xoshiro256 disk_rng_;
  Xoshiro256 faults_rng_;
  sim::SimClock clock_;
  sim::SimDisk disk_;
  sim::SimNetwork network_;
  Checker checker_;
  Trace trace_;
  std::vector<std::unique_ptr<Xoshiro256>> client_rngs_;
  std::vector<std::unique_ptr<SimClient>> clients_;
  std::unique_ptr<server::Server> server_;

  std::optional<Nanos> next_crash_;
  std::optional<Nanos> next_clock_jump_;
  std::optional<Nanos> next_bit_rot_;
  std::optional<Nanos> restart_at_;
  Nanos heal_at_ = 0;
  Nanos heal_time_ = 0;
  Nanos liveness_bound_ = 0;
  bool healed_ = false;
  bool started_once_ = false;
  bool bit_rot_injected_ = false;
  bool crash_armed_ = false;  // the disk will die during one of the server's next few operations
  storage::Lsn audited_lsn_ = 0;

  // Segmented modes (DESIGN.md §10). In the others every class of fault that
  // the swarm configures stays enabled, and there are no segments.
  std::unique_ptr<ArmScheduler> own_scheduler_;
  ArmScheduler* scheduler_ = nullptr;
  Arm arm_ = kAllFaults;
  bool in_segment_ = false;
  std::uint64_t segment_start_ = 0;  // stats_.events when it started
  Signature signature_;              // of the current segment, so far
  std::vector<Arm> arms_;
  RunStats stats_;
};

Simulation::Simulation(std::uint64_t seed, const RunOptions& options)
    : seed_(seed),
      options_(options),
      root_(seed),
      swarm_rng_(root_.next_u64()),
      swarm_(choose_swarm(swarm_rng_, options.faults)),
      network_rng_(root_.next_u64()),
      disk_rng_(root_.next_u64()),
      faults_rng_(root_.next_u64()),
      disk_(disk_rng_),
      network_(network_rng_, clock_),
      trace_(clock_, options.echo_trace, options.trace_tail) {
  swarm_.server.node = kServerNode;
  network_.set_faults(swarm_.network);
  network_.set_observer(this);
  disk_.set_faults(swarm_.disk);
  for (std::uint32_t i = 0; i < swarm_.clients; ++i) {
    client_rngs_.push_back(std::make_unique<Xoshiro256>(root_.next_u64()));
    const ClientConfig config{.node = kFirstClientNode + i, .server = kServerNode, .index = i,
                              .clients = swarm_.clients, .accounts = swarm_.accounts_per_client,
                              .operations = swarm_.operations_per_client, .max_think = swarm_.max_think,
                              .initial_timeout = swarm_.client_initial_timeout,
                              .max_timeout = swarm_.client_max_timeout};
    clients_.push_back(std::make_unique<SimClient>(config, *client_rngs_.back(), network_, clock_, checker_, trace_));
  }
  heal_at_ = swarm_.fault_duration;
  if (swarm_.crash_interval > 0) next_crash_ = around(swarm_.crash_interval);
  if (swarm_.clock_jump_interval > 0) next_clock_jump_ = around(swarm_.clock_jump_interval);
  if (swarm_.bit_rot) next_bit_rot_ = static_cast<Nanos>(faults_rng_.uniform(static_cast<std::uint64_t>(heal_at_)));
  // Once faults stop, an outstanding operation is retried within 1.5 x the
  // largest timeout, and the retry is answered within a few milliseconds.
  liveness_bound_ = 2 * swarm_.client_max_timeout + kSecond;
  if (is_segmented(options_.faults)) {
    scheduler_ = options_.scheduler;
    if (scheduler_ == nullptr) {
      own_scheduler_ = make_scheduler(options_.faults, seed_);
      scheduler_ = own_scheduler_.get();
    }
  }
}

RunResult Simulation::run() {
  trace_.add("seed " + std::to_string(seed_) + " | " + describe(swarm_));
  if (scheduler_ != nullptr) start_segment();
  restart_server();  // the first start, on an empty disk
  std::uint64_t events_at_this_instant = 0;
  while (!checker_.failed() && !stats_.stopped_on_corruption) {
    if (all_clients_done()) {
      finish();
      break;
    }
    if (stats_.events >= kMaxEvents) {
      checker_.fail("L1", "no end in sight: " + std::to_string(kMaxEvents) + " events");
      break;
    }
    const std::optional<Next> next = next_action();
    if (!next) {
      checker_.fail("L1", "nothing is left to happen, but some clients are not done");
      break;
    }
    if (skip_switched_off(*next)) continue;
    const Nanos at = std::max(next->at, now());
    events_at_this_instant = at == now() ? events_at_this_instant + 1 : 0;
    if (events_at_this_instant > kMaxEventsAtOneInstant) {
      checker_.fail("L1", "simulated time stopped advancing: " + std::to_string(kMaxEventsAtOneInstant) +
                              " events at t=" + format_time(now()) + " without progress");
      break;
    }
    if (healed_) {
      check_liveness(at);
      if (checker_.failed()) break;
    }
    clock_.advance(at - now());
    ++stats_.events;
    execute(*next);
    if (in_segment_ && stats_.events - segment_start_ >= kSegmentEvents) {
      end_segment();
      start_segment();
    }
  }
  if (in_segment_) end_segment();
  retire_server();

  RunResult result;
  result.seed = seed_;
  result.swarm = swarm_;
  for (const auto& client : clients_) {
    stats_.operations += client->stats().completed;
    stats_.retries += client->stats().retries;
    stats_.stale_replies += client->stats().stale_replies;
  }
  stats_.sim_time = now();
  stats_.checks = checker_.stats();
  result.stats = stats_;
  result.digest = trace_.digest();
  result.arms = arms_;
  result.failure = checker_.failure();
  if (result.failure) {
    result.report = "FAILED seed " + std::to_string(seed_) + ": " + result.failure->invariant +
                    " violated at event " + std::to_string(stats_.events) + ", t=" + format_time(now()) +
                    "\n  " + result.failure->detail + "\nswarm: " + describe(swarm_) + "\nlast " +
                    std::to_string(options_.trace_tail) + " events:\n" + trace_.tail() +
                    "replay: " + replay_command() + "\n";
  }
  return result;
}

// Everything that decides the run: the seed, and the fault mode, the arms of its
// segments and the planted bug when they are not the defaults. Without them a
// replay would not fail.
std::string Simulation::replay_command() const {
  std::string command = "ledger_sim --seed=" + std::to_string(seed_);
  if (options_.faults != FaultMode::kSwarm) command += std::string(" --faults=") + to_string(options_.faults);
  if (!arms_.empty()) command += " --arms=" + encode_arms(arms_);
  if (const planted::Bug bug = planted::active(); bug != planted::Bug::kNone) {
    command += " --bug=" + std::to_string(static_cast<int>(bug));
  }
  return command + " --trace";
}

void Simulation::start_segment() {
  in_segment_ = true;
  segment_start_ = stats_.events;
  signature_ = {};
  arm_ = scheduler_->next();
  arms_.push_back(arm_);
  sim::SimNetwork::Faults network = swarm_.network;
  if (!enabled(kArmNetwork)) network.drop = network.duplicate = 0;
  network_.set_faults(network);
  disk_.set_faults(enabled(kArmDisk) ? swarm_.disk : sim::SimDisk::Faults{});
  trace_.add("SEGMENT " + std::to_string(arms_.size()) + ": faults on: " + describe_arm(arm_));
}

void Simulation::end_segment() {
  in_segment_ = false;
  if (stats_.events == segment_start_) return;  // the run ended just as this segment began
  if (server_) {
    const storage::DurableLedger& store = server_->store();
    signature_.wal_bucket = static_cast<std::uint32_t>(std::bit_width(store.last_lsn() - store.snapshot_lsn() + 1));
  }
  scheduler_->observe(arm_, signature_);
}

// A crash or clock jump that comes due while its class is switched off does not
// happen. Its timer keeps running, so switching a class on does not wait for a
// whole new interval, and rare faults keep their rate however short segments are.
// This is not an event: nothing happens to the system.
bool Simulation::skip_switched_off(const Next& next) {
  if (next.action == Action::kCrash && !enabled(kArmCrashes)) {
    next_crash_ = std::max(next.at, now()) + around(swarm_.crash_interval);
    return true;
  }
  if (next.action == Action::kClockJump && !enabled(kArmClock)) {
    next_clock_jump_ = std::max(next.at, now()) + around(swarm_.clock_jump_interval);
    return true;
  }
  return false;
}

std::optional<Simulation::Next> Simulation::next_action() const {
  std::optional<Next> best;
  auto consider = [&best](std::optional<Nanos> at, Action action, std::size_t client = 0) {
    if (at && (!best || *at < best->at)) best = Next{.at = *at, .action = action, .client = client};
  };
  auto earliest = [](std::optional<Nanos> a, std::optional<Nanos> b) -> std::optional<Nanos> {
    if (!a) return b;
    if (!b) return a;
    return std::min(*a, *b);
  };
  if (!healed_) {
    consider(heal_at_, Action::kHeal);
    if (server_ && !crash_armed_) consider(next_crash_, Action::kCrash);
    consider(next_clock_jump_, Action::kClockJump);
    consider(next_bit_rot_, Action::kBitRot);
  }
  if (server_) {
    consider(earliest(network_.next_delivery(kServerNode), server_->next_deadline()), Action::kServer);
  } else {
    consider(restart_at_, Action::kRestart);
    consider(network_.next_delivery(kServerNode), Action::kDiscard);
  }
  for (std::size_t i = 0; i < clients_.size(); ++i) {
    const auto node = static_cast<NodeId>(kFirstClientNode + i);
    consider(earliest(network_.next_delivery(node), clients_[i]->next_wakeup()), Action::kClient, i);
  }
  return best;
}

void Simulation::execute(const Next& next) {
  switch (next.action) {
    case Action::kHeal:
      heal();
      break;
    case Action::kCrash:
      next_crash_.reset();
      if (faults_rng_.chance(1, 2)) {
        crash_server(faults_rng_.chance(1, 2), "crash between events");
      } else {
        // Crash in the middle of the server's next disk work instead, which can
        // be between a WAL write and its sync: the disk fails at that point,
        // and the server is then crashed (poll_server).
        const std::uint64_t ops = faults_rng_.uniform(3);
        disk_.die_after(ops);
        crash_armed_ = true;
        trace_.add("crash armed: the machine dies at the server's disk operation #" + std::to_string(ops + 1) +
                   " from now");
      }
      break;
    case Action::kClockJump:
      jump_clock();
      break;
    case Action::kBitRot:
      inject_bit_rot();
      break;
    case Action::kRestart:
      restart_server();
      break;
    case Action::kDiscard:
      network_.discard_arrived(kServerNode);
      break;
    case Action::kServer:
      poll_server();
      break;
    case Action::kClient:
      clients_[next.client]->poll();
      break;
  }
}

void Simulation::poll_server() {
  const std::uint64_t commits = server_->stats().commits;
  const std::uint64_t checkpoints = server_->stats().checkpoints;
  server_->poll();
  if (server_->failed()) {
    if (disk_.dead()) {
      ++stats_.crashes_mid_operation;
      crash_server(faults_rng_.chance(1, 2), "machine died during a disk operation");
    } else {
      ++stats_.disk_error_exits;
      crash_server(false, "I/O error, so the server exits");
    }
    return;
  }
  const storage::DurableLedger& store = server_->store();
  if (server_->stats().commits != commits) {
    trace_.add("S commit: durable lsn " + std::to_string(store.durable_lsn()));
  }
  if (server_->stats().checkpoints != checkpoints) {
    trace_.add("S checkpoint: snapshot at lsn " + std::to_string(store.snapshot_lsn()));
  }
  // The ledger state changes only when a command is logged: audit exactly then.
  if (store.last_lsn() != audited_lsn_) {
    audited_lsn_ = store.last_lsn();
    checker_.audit(store.ledger().state());
  }
}

void Simulation::retire_server() {
  if (!server_) return;
  stats_.commits += server_->stats().commits;
  stats_.checkpoints += server_->stats().checkpoints;
  server_.reset();
}

void Simulation::crash_server(bool power_loss, const std::string& why) {
  LEDGER_ASSERT(server_ != nullptr);
  retire_server();
  ++stats_.crashes;
  if (power_loss) {
    ++stats_.power_losses;
    disk_.power_loss();
  } else {
    disk_.process_crash();
  }
  trace_.add(std::string("S CRASH: ") + why + (power_loss ? ", with power loss" : ", process only"));
  crash_armed_ = false;  // both kinds of crash cancel a pending die_after
  restart_at_ = now() + downtime();
  if (!healed_ && swarm_.crash_interval > 0 && !next_crash_) next_crash_ = now() + around(swarm_.crash_interval);
}

void Simulation::restart_server() {
  restart_at_.reset();
  if (!healed_ && swarm_.crash_during_recovery && enabled(kArmCrashes) && faults_rng_.chance(1, 3)) {
    disk_.die_after(faults_rng_.uniform(6));  // the disk fails partway through recovery
  }
  server::Server::StartResult started = server::Server::start(swarm_.server, disk_, network_, clock_, &checker_);
  disk_.stay_alive();
  if (started.status == storage::StoreStatus::kOk) {
    server_ = std::move(started.server);
    if (started_once_) ++stats_.restarts;
    started_once_ = true;
    signature_.recovery_path |= Signature::kRecovered;
    if (started.info.truncated_bytes > 0) {
      ++stats_.torn_tails;
      signature_.recovery_path |= Signature::kTornTail;
    }
    if (started.info.snapshot_lsn > 0) {
      ++stats_.snapshot_recoveries;
      signature_.recovery_path |= Signature::kFromSnapshot;
    }
    const storage::DurableLedger& store = server_->store();
    trace_.add("S up: recovered to lsn " + std::to_string(store.last_lsn()) + " (snapshot " +
               std::to_string(started.info.snapshot_lsn) + ", truncated " +
               std::to_string(started.info.truncated_bytes) + " torn bytes)");
    checker_.on_recovered(store);
    checker_.audit(store.ledger().state());
    audited_lsn_ = store.last_lsn();
    return;
  }

  ++stats_.failed_restarts;
  if (started.status == storage::StoreStatus::kIoError) {
    signature_.recovery_path |= Signature::kRecoveryFailed;
    const bool power_loss = faults_rng_.chance(1, 2);
    trace_.add("S recovery failed (" + started.detail + "); crashes again" +
               (power_loss ? " with power loss" : ""));
    ++stats_.crashes;
    if (power_loss) {
      ++stats_.power_losses;
      disk_.power_loss();
    } else {
      disk_.process_crash();
    }
    restart_at_ = now() + downtime();
    return;
  }
  // kCorrupt: correct only if corruption was injected (D3: detected, never served).
  if (bit_rot_injected_) {
    stats_.stopped_on_corruption = true;
    signature_.recovery_path |= Signature::kRefusedToStart;
    trace_.add("S refuses to start: " + started.detail + " (injected bit rot detected: fail-stop)");
    return;
  }
  checker_.fail("D3", "recovery reported corruption, but none was injected: " + started.detail);
}

void Simulation::inject_bit_rot() {
  next_bit_rot_.reset();
  // Only data whose damage recovery is designed to detect: the snapshot and
  // sealed WAL segments. Damage to the last synced batch of the active
  // segment is a known, documented limitation (DESIGN.md §13).
  std::vector<std::string> candidates;
  std::vector<storage::Lsn> segments;
  for (const std::string& name : disk_.names()) {
    if (name == storage::kSnapshotName) candidates.push_back(name);
    if (std::optional<storage::Lsn> first = storage::parse_segment_name(name)) segments.push_back(*first);
  }
  std::sort(segments.begin(), segments.end());
  for (std::size_t i = 0; i + 1 < segments.size(); ++i) candidates.push_back(storage::segment_name(segments[i]));
  std::erase_if(candidates, [this](const std::string& name) { return disk_.durable_size(name).value_or(0) == 0; });
  if (candidates.empty()) {
    trace_.add("bit rot: no synced snapshot or sealed segment yet");
    next_bit_rot_ = now() + 500 * kMillisecond;
    return;
  }
  const std::string& name = candidates[static_cast<std::size_t>(faults_rng_.uniform(candidates.size()))];
  const std::uint64_t offset = faults_rng_.uniform(*disk_.durable_size(name));
  const auto bit = static_cast<unsigned>(faults_rng_.uniform(8));
  disk_.flip_bit(name, offset, bit);
  bit_rot_injected_ = true;
  ++stats_.bit_flips;
  trace_.add("BIT ROT: " + name + " offset " + std::to_string(offset) + " bit " + std::to_string(bit));
  next_crash_ = now() + kMillisecond;  // make recovery read it soon
}

void Simulation::jump_clock() {
  const Nanos magnitude = 1 + static_cast<Nanos>(faults_rng_.uniform(static_cast<std::uint64_t>(swarm_.clock_jump_max)));
  const Nanos delta = faults_rng_.chance(1, 2) ? -magnitude : magnitude;
  clock_.jump_realtime(delta);
  ++stats_.clock_jumps;
  trace_.add("CLOCK JUMP: wall clock " + std::string(delta < 0 ? "back " : "forward ") +
             std::to_string(magnitude / kMicrosecond) + "us");
  next_clock_jump_ = now() + around(swarm_.clock_jump_interval);
}

void Simulation::heal() {
  if (in_segment_) end_segment();  // from here on no arm decides anything
  healed_ = true;
  stats_.healed = true;
  heal_time_ = now();
  sim::SimNetwork::Faults calm = swarm_.network;
  calm.drop = 0;
  calm.duplicate = 0;
  calm.max_delay = std::min(calm.max_delay, kMillisecond);
  calm.min_delay = std::min(calm.min_delay, calm.max_delay);
  network_.set_faults(calm);
  disk_.set_faults({});
  disk_.stay_alive();
  crash_armed_ = false;
  next_crash_.reset();
  next_clock_jump_.reset();
  next_bit_rot_.reset();
  if (!server_) restart_at_ = now();
  trace_.add("HEAL: faults stop; every client must now finish (L1)");
}

void Simulation::finish() {
  if (!healed_) heal();
  trace_.add("all clients done: final power loss, then every acknowledged effect must survive (D1)");
  if (server_) crash_server(true, "final check");
  for (int attempt = 0; attempt < 10 && !server_; ++attempt) {
    restart_server();
    if (checker_.failed() || stats_.stopped_on_corruption) return;
  }
  if (!server_) checker_.fail("L1", "the server does not restart after faults stopped");
}

void Simulation::check_liveness(Nanos at) {
  for (const auto& client : clients_) {
    const std::optional<Nanos> since = client->outstanding_since();
    if (!since) continue;
    const Nanos waited = at - std::max(*since, heal_time_);
    if (waited > liveness_bound_) {
      checker_.fail("L1", "a client has had no reply for " + format_time(waited) +
                              " since faults stopped (bound " + format_time(liveness_bound_) + ")");
      return;
    }
  }
}

bool Simulation::all_clients_done() const {
  return std::all_of(clients_.begin(), clients_.end(), [](const auto& c) { return c->done(); });
}

void Simulation::on_network_event(sim::SimNetwork::Event event, const Message& message) {
  std::string what;
  std::optional<server::Reply> reply;
  if (message.from == kServerNode) {
    reply = server::decode_reply(message.payload);
    LEDGER_ASSERT(reply.has_value());  // the server only sends well-formed replies
    what = describe(*reply);
  } else {
    const std::optional<server::Request> request = server::decode_request(message.payload);
    what = request ? describe(*request) : "malformed request";
  }
  const std::string route = node_name(message.from) + "->" + node_name(message.to) + " ";
  switch (event) {
    case sim::SimNetwork::Event::kSent:
      ++stats_.messages_sent;
      if (reply) {
        checker_.on_reply_sent(message.to, *reply);
        const auto status = static_cast<std::size_t>(reply->status);
        LEDGER_ASSERT(status < stats_.replies_by_status.size());
        ++stats_.replies_by_status[status];
        signature_.statuses |= std::uint32_t{1} << status;
        if (reply->replayed) ++stats_.replayed_replies;
      }
      trace_.add("send " + route + what);
      break;
    case sim::SimNetwork::Event::kDropped:
      ++stats_.messages_dropped;
      trace_.add("DROP " + route + what);
      break;
    case sim::SimNetwork::Event::kDuplicated:
      ++stats_.messages_duplicated;
      trace_.add("DUP  " + route + what);
      break;
    case sim::SimNetwork::Event::kDelivered:
      trace_.add("recv " + route + what);
      break;
    case sim::SimNetwork::Event::kDiscarded:
      ++stats_.messages_discarded;
      trace_.add("LOST " + route + what + " (server down)");
      break;
  }
}

}  // namespace

std::unique_ptr<ArmScheduler> make_scheduler(FaultMode mode, std::uint64_t first_seed) {
  LEDGER_ASSERT(is_segmented(mode));
  // Runs draw from streams derived from Xoshiro256(seed). An unrelated constant
  // keeps the scheduler's stream apart from all of them.
  const std::uint64_t seed = Xoshiro256(first_seed ^ 0x6a09e667f3bcc908).next_u64();
  if (mode == FaultMode::kBandit) return std::make_unique<UcbScheduler>(seed);
  return std::make_unique<RandomArmScheduler>(seed);
}

RunResult run_simulation(std::uint64_t seed, const RunOptions& options) {
  Simulation simulation(seed, options);
  return simulation.run();
}

}  // namespace ledger::simulator
