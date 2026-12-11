#include "server/protocol.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <limits>
#include <string>
#include <vector>

namespace ledger::server {
namespace {

std::string hex(const std::vector<std::byte>& bytes) {
  std::string out;
  char buf[3];
  for (std::byte b : bytes) {
    std::snprintf(buf, sizeof buf, "%02x", std::to_integer<unsigned>(b));
    out += buf;
  }
  return out;
}

const Request kTransfer{
    .op_id = 0x0102030405060708,
    .attempt = 3,
    .body = TransferRequest{.key = {.hi = 0x1111111111111111, .lo = 0x2222222222222222},
                            .debit_account = 5, .credit_account = 6, .amount = 100, .currency = 840}};

// Pins the wire format byte for byte. The Python gateway encodes the same
// bytes independently, and gateway/tests/test_protocol.py pins the same hex.
TEST(ProtocolTest, TransferRequestEncodingIsPinned) {
  EXPECT_EQ(hex(encode(kTransfer)),
            "01"                  // version
            "02"                  // type: transfer
            "0807060504030201"    // op_id
            "03000000"            // attempt
            "1111111111111111"    // key hi
            "2222222222222222"    // key lo
            "0500000000000000"    // debit account
            "0600000000000000"    // credit account
            "6400000000000000"    // amount
            "4803");              // currency 840
}

TEST(ProtocolTest, ReplyEncodingIsPinned) {
  const Reply reply{.op_id = 9, .attempt = 2, .kind = ReplyKind::kTransfer, .status = Status::kInsufficientFunds,
                    .transfer_id = 0, .replayed = true};
  EXPECT_EQ(hex(encode(reply)),
            "01" "82" "0900000000000000" "02000000"
            "09"                  // status kInsufficientFunds
            "0000000000000000"    // transfer id
            "01");                // replayed
}

TEST(ProtocolTest, RequestsRoundTrip) {
  const std::vector<Request> requests = {
      kTransfer,
      Request{.op_id = 1, .attempt = 1, .body = AccountSpec{.id = 42, .currency = 978, .allow_negative = true}},
      Request{.op_id = std::numeric_limits<std::uint64_t>::max(), .attempt = std::numeric_limits<std::uint32_t>::max(),
              .body = TransferRequest{.key = {}, .debit_account = 0, .credit_account = 0,
                                      .amount = std::numeric_limits<Amount>::min(), .currency = 0}},
  };
  for (const Request& r : requests) EXPECT_EQ(decode_request(encode(r)), r);
}

TEST(ProtocolTest, RepliesRoundTripForEveryStatus) {
  for (int s = 0; s <= static_cast<int>(Status::kAccountIdConflict); ++s) {
    const Reply reply{.op_id = 77, .attempt = 4, .kind = ReplyKind::kCreateAccount,
                      .status = static_cast<Status>(s), .transfer_id = 123, .replayed = s % 2 == 0};
    EXPECT_EQ(decode_reply(encode(reply)), reply);
  }
}

TEST(ProtocolTest, EveryTruncationAndAnyTrailingByteIsRejected) {
  const std::vector<std::byte> request = encode(kTransfer);
  for (std::size_t n = 0; n < request.size(); ++n) {
    EXPECT_FALSE(decode_request(std::span(request).first(n))) << n;
  }
  std::vector<std::byte> longer = request;
  longer.push_back(std::byte{0});
  EXPECT_FALSE(decode_request(longer));

  const std::vector<std::byte> reply = encode(Reply{});
  for (std::size_t n = 0; n < reply.size(); ++n) EXPECT_FALSE(decode_reply(std::span(reply).first(n))) << n;
}

TEST(ProtocolTest, MalformedFieldsAreRejected) {
  std::vector<std::byte> bad_version = encode(kTransfer);
  bad_version[0] = std::byte{2};
  EXPECT_FALSE(decode_request(bad_version));

  std::vector<std::byte> bad_type = encode(kTransfer);
  bad_type[1] = std::byte{9};
  EXPECT_FALSE(decode_request(bad_type));

  std::vector<std::byte> bad_bool =
      encode(Request{.op_id = 1, .attempt = 1, .body = AccountSpec{.id = 1, .currency = 840, .allow_negative = false}});
  bad_bool.back() = std::byte{2};
  EXPECT_FALSE(decode_request(bad_bool));

  std::vector<std::byte> bad_status = encode(Reply{});
  bad_status[14] = static_cast<std::byte>(static_cast<int>(Status::kAccountIdConflict) + 1);
  EXPECT_FALSE(decode_reply(bad_status));
}

TEST(ProtocolTest, RequestsAndRepliesAreNotConfused) {
  EXPECT_FALSE(decode_reply(encode(kTransfer)));
  EXPECT_FALSE(decode_request(encode(Reply{})));
}

}  // namespace
}  // namespace ledger::server
