#include "simulator/trace.h"

#include <cstdio>
#include <utility>

namespace ledger::simulator {

std::string format_time(Nanos t) {
  char buf[48];
  const long long seconds = static_cast<long long>(t / 1'000'000'000);
  const long long micros = static_cast<long long>((t % 1'000'000'000) / 1'000);
  std::snprintf(buf, sizeof buf, "%lld.%06llds", seconds, micros < 0 ? -micros : micros);
  return buf;
}

void Trace::add(const std::string& event) {
  std::string line = format_time(clock_.monotonic_ns());
  line += "  ";
  line += event;
  for (char c : line) {
    digest_ ^= static_cast<unsigned char>(c);
    digest_ *= 0x100000001B3ULL;  // FNV-1a prime
  }
  digest_ ^= '\n';
  digest_ *= 0x100000001B3ULL;
  ++lines_;
  if (echo_) std::printf("%s\n", line.c_str());
  if (keep_ == 0) return;
  if (recent_.size() == keep_) recent_.pop_front();
  recent_.push_back(std::move(line));
}

std::string Trace::tail() const {
  std::string out;
  for (const std::string& line : recent_) {
    out += "  ";
    out += line;
    out += '\n';
  }
  return out;
}

}  // namespace ledger::simulator
