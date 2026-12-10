#include "simulator/client.h"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>

namespace ledger::simulator {
namespace {

constexpr AccountId kAccountsPerClient = 1000;  // id range reserved for each client
constexpr AccountId kUnknownAccountBase = 900'000'000;

std::string describe(const server::RequestBody& body) {
  if (const auto* spec = std::get_if<AccountSpec>(&body)) {
    return "create " + std::to_string(spec->id) + " currency " + std::to_string(spec->currency) +
           (spec->allow_negative ? " (funding)" : "");
  }
  const auto& t = std::get<TransferRequest>(body);
  return "transfer key " + std::to_string(t.key.hi) + ":" + std::to_string(t.key.lo) + " " +
         std::to_string(t.debit_account) + " -> " + std::to_string(t.credit_account) + " amount " +
         std::to_string(t.amount) + " currency " + std::to_string(t.currency);
}

}  // namespace

AccountId funding_account(std::uint32_t client, Currency currency) {
  return (AccountId{client} + 1) * kAccountsPerClient + (currency == currency::kUSD ? 1 : 2);
}

AccountId ordinary_account(std::uint32_t client, std::uint32_t slot) {
  return (AccountId{client} + 1) * kAccountsPerClient + 10 + slot;
}

Currency ordinary_currency(std::uint32_t slot) { return slot % 2 == 0 ? currency::kUSD : currency::kEUR; }

void SimClient::poll() {
  const Nanos now = clock_.monotonic_ns();
  while (std::optional<Message> message = network_.receive(config_.node)) {
    const std::optional<server::Reply> reply = server::decode_reply(message->payload);
    if (!reply) {
      checker_.fail("protocol", "client " + std::to_string(config_.node) + " received an undecodable reply");
      continue;
    }
    if (current_ && reply->op_id == current_->op_id) {
      trace_.add("c" + std::to_string(config_.node) + " op " + std::to_string(current_->op_id) + " done: " +
                 to_string(reply->status) + (reply->replayed ? " (replayed)" : "") + " after " +
                 std::to_string(current_->attempt) + " attempt(s)");
      ++stats_.completed;
      current_.reset();
      next_start_ = now + (config_.max_think > 0 ? rng_.range(0, config_.max_think) : 0);
    } else {
      ++stats_.stale_replies;
    }
  }

  if (current_ && now >= current_->deadline) {
    ++stats_.retries;
    ++current_->attempt;
    current_->timeout = std::min(2 * current_->timeout, config_.max_timeout);
    current_->deadline = now + jitter(current_->timeout);
    send();
  }

  if (!current_ && issued_ < total_operations() && now >= next_start_) {
    server::RequestBody body = next_body();
    ++issued_;
    current_ = Outstanding{.op_id = issued_, .body = std::move(body), .attempt = 1, .started = now,
                           .timeout = config_.initial_timeout,
                           .deadline = now + jitter(config_.initial_timeout)};
    checker_.on_operation(config_.node, current_->op_id, current_->body);
    trace_.add("c" + std::to_string(config_.node) + " op " + std::to_string(current_->op_id) + ": " +
               describe(current_->body));
    send();
  }
}

std::optional<Nanos> SimClient::next_wakeup() const {
  if (current_) return current_->deadline;
  if (issued_ < total_operations()) return next_start_;
  return std::nullopt;
}

std::optional<Nanos> SimClient::outstanding_since() const {
  if (!current_) return std::nullopt;
  return current_->started;
}

void SimClient::send() {
  const server::Request request{.op_id = current_->op_id, .attempt = current_->attempt, .body = current_->body};
  network_.send(config_.node, config_.server, server::encode(request));
}

server::RequestBody SimClient::next_body() {
  // Setup: this client's own accounts.
  if (issued_ == 0) return AccountSpec{.id = funding_account(config_.index, currency::kUSD), .currency = currency::kUSD, .allow_negative = true};
  if (issued_ == 1) return AccountSpec{.id = funding_account(config_.index, currency::kEUR), .currency = currency::kEUR, .allow_negative = true};
  if (issued_ < 2 + config_.accounts) {
    const auto slot = static_cast<std::uint32_t>(issued_ - 2);
    return AccountSpec{.id = ordinary_account(config_.index, slot), .currency = ordinary_currency(slot), .allow_negative = false};
  }

  TransferRequest request;
  const std::uint64_t r = rng_.uniform(100);
  if (r < 20) {
    request = fund();
  } else if (r < 62) {
    request = pay();
  } else if (r < 67) {
    request = unknown_account();
  } else if (r < 72) {
    request = invalid();
  } else if (r < 82 && !sent_.empty()) {
    request = sent_[static_cast<std::size_t>(rng_.uniform(sent_.size()))];  // duplicate: a replay
  } else if (r < 89 && !sent_.empty()) {
    request = sent_[static_cast<std::size_t>(rng_.uniform(sent_.size()))];  // same key, new amount
    request.amount = request.amount == std::numeric_limits<Amount>::max() ? request.amount - 1 : request.amount + 1;
  } else if (r >= 89) {
    return create_again();
  } else {
    request = pay();
  }
  sent_.push_back(request);
  return request;
}

AccountId SimClient::random_ordinary(Currency currency) {
  const auto client = static_cast<std::uint32_t>(rng_.uniform(config_.clients));
  // Even slots are USD, odd slots EUR; accounts >= 2, so both exist.
  const std::uint32_t usd_slots = (config_.accounts + 1) / 2;
  const std::uint32_t eur_slots = config_.accounts / 2;
  const auto slot = currency == currency::kUSD
                        ? static_cast<std::uint32_t>(2 * rng_.uniform(usd_slots))
                        : static_cast<std::uint32_t>(2 * rng_.uniform(eur_slots) + 1);
  return ordinary_account(client, slot);
}

TransferRequest SimClient::fund() {
  const Currency currency = rng_.chance(1, 2) ? currency::kUSD : currency::kEUR;
  // Rarely more than half of INT64_MAX: two of those into or out of one
  // account overflow its totals (kOverflow).
  const Amount amount = rng_.chance(1, 20) ? std::numeric_limits<Amount>::max() / 2 + 1 : rng_.range(1, 100'000);
  return TransferRequest{.key = new_key(), .debit_account = funding_account(config_.index, currency),
                         .credit_account = random_ordinary(currency), .amount = amount, .currency = currency};
}

TransferRequest SimClient::pay() {
  const auto client = rng_.chance(1, 2) ? config_.index : static_cast<std::uint32_t>(rng_.uniform(config_.clients));
  const auto slot = static_cast<std::uint32_t>(rng_.uniform(config_.accounts));
  const Currency currency = ordinary_currency(slot);
  const AccountId debit = ordinary_account(client, slot);
  // Usually to an account in the same currency; sometimes not (kCurrencyMismatch).
  const Currency to_currency = rng_.chance(9, 10) ? currency : (currency == currency::kUSD ? currency::kEUR : currency::kUSD);
  AccountId credit = random_ordinary(to_currency);
  if (credit == debit) credit = funding_account(config_.index, to_currency);
  return TransferRequest{.key = new_key(), .debit_account = debit, .credit_account = credit,
                         .amount = rng_.range(1, 60'000), .currency = currency};
}

TransferRequest SimClient::unknown_account() {
  const AccountId known = random_ordinary(currency::kUSD);
  const AccountId unknown = kUnknownAccountBase + rng_.uniform(1000);
  const bool from_unknown = rng_.chance(1, 2);
  return TransferRequest{.key = new_key(), .debit_account = from_unknown ? unknown : known,
                         .credit_account = from_unknown ? known : unknown, .amount = rng_.range(1, 1'000),
                         .currency = currency::kUSD};
}

TransferRequest SimClient::invalid() {
  TransferRequest t{.key = new_key(), .debit_account = random_ordinary(currency::kUSD),
                    .credit_account = funding_account(config_.index, currency::kUSD),
                    .amount = rng_.range(1, 1'000), .currency = currency::kUSD};
  switch (rng_.uniform(5)) {
    case 0: t.key = IdempotencyKey{}; break;
    case 1: t.credit_account = t.debit_account; break;
    case 2: t.amount = -rng_.range(0, 2); break;
    case 3: t.currency = rng_.chance(1, 2) ? Currency{0} : Currency{1000}; break;
    default: t.debit_account = 0; break;
  }
  return t;
}

AccountSpec SimClient::create_again() {
  const auto slot = static_cast<std::uint32_t>(rng_.uniform(config_.accounts));
  switch (rng_.uniform(4)) {
    case 0:  // own account, same spec: kAccountExists
      return AccountSpec{.id = ordinary_account(config_.index, slot), .currency = ordinary_currency(slot), .allow_negative = false};
    case 1: {  // someone's account, same spec: kAccountExists, or creates it before its owner does
      const auto client = static_cast<std::uint32_t>(rng_.uniform(config_.clients));
      return AccountSpec{.id = ordinary_account(client, slot), .currency = ordinary_currency(slot), .allow_negative = false};
    }
    case 2:  // own account, different currency: kAccountIdConflict
      return AccountSpec{.id = ordinary_account(config_.index, slot), .currency = currency::kJPY, .allow_negative = false};
    default:  // invalid
      return rng_.chance(1, 2) ? AccountSpec{.id = 0, .currency = currency::kUSD, .allow_negative = false}
                               : AccountSpec{.id = ordinary_account(config_.index, slot), .currency = 0, .allow_negative = false};
  }
}

}  // namespace ledger::simulator
