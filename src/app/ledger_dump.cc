// ledger_dump --data-dir=DIR: recovers the ledger stored in DIR and prints it
// as CSV, so that tools can check what is actually durable rather than what
// the server replied.
//
//   account,<id>,<currency>,<allow_negative>,<debits>,<credits>
//   transfer,<id>,<debit>,<credit>,<amount>,<currency>,<timestamp>,<key hi>,<key lo>
//
// Recovery may truncate a torn tail, as on any restart: run it only on the
// directory of a server that has stopped.
#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "env/system_disk.h"
#include "storage/durable_ledger.h"

int main(int argc, char** argv) {
  if (argc != 2 || !std::string_view(argv[1]).starts_with("--data-dir=")) {
    std::fputs("usage: ledger_dump --data-dir=DIR\n", stderr);
    return 2;
  }
  const std::string dir(std::string_view(argv[1]).substr(11));
  ledger::IoResult<std::unique_ptr<ledger::SystemDisk>> disk = ledger::SystemDisk::open_directory(dir);
  if (!disk.ok()) return std::fprintf(stderr, "ledger_dump: cannot use directory %s\n", dir.c_str()), 1;
  ledger::storage::DurableLedger::OpenResult opened = ledger::storage::DurableLedger::open(*disk.value);
  if (opened.status != ledger::storage::StoreStatus::kOk) {
    std::fprintf(stderr, "ledger_dump: recovery failed (%s): %s\n", ledger::storage::to_string(opened.status),
                 opened.detail.c_str());
    return 1;
  }
  const ledger::LedgerState& state = opened.ledger->ledger().state();
  std::vector<const ledger::Account*> accounts;
  for (const auto& entry : state.accounts) accounts.push_back(&entry.second);
  std::sort(accounts.begin(), accounts.end(), [](auto* a, auto* b) { return a->id < b->id; });
  for (const ledger::Account* a : accounts) {
    std::printf("account,%llu,%u,%d,%lld,%lld\n", static_cast<unsigned long long>(a->id), a->currency,
                a->allow_negative ? 1 : 0, static_cast<long long>(a->debits), static_cast<long long>(a->credits));
  }
  for (const ledger::Transfer& t : state.transfers) {
    std::printf("transfer,%llu,%llu,%llu,%lld,%u,%lld,%llu,%llu\n", static_cast<unsigned long long>(t.id),
                static_cast<unsigned long long>(t.debit_account), static_cast<unsigned long long>(t.credit_account),
                static_cast<long long>(t.amount), t.currency, static_cast<long long>(t.timestamp),
                static_cast<unsigned long long>(t.key.hi), static_cast<unsigned long long>(t.key.lo));
  }
  return 0;
}
