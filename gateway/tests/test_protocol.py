"""The wire format, pinned to the same bytes as tests/server/protocol_test.cc."""

import unittest

from ledger_gateway.protocol import AccountSpec, Status, Transfer, decode_reply, encode_request


class ProtocolTest(unittest.TestCase):
    def test_transfer_request_matches_the_cpp_golden_bytes(self):
        body = Transfer(0x1111111111111111, 0x2222222222222222, 5, 6, 100, 840)
        self.assertEqual(encode_request(0x0102030405060708, 3, body).hex(),
                         "01" "02" "0807060504030201" "03000000" "1111111111111111" "2222222222222222"
                         "0500000000000000" "0600000000000000" "6400000000000000" "4803")

    def test_reply_matches_the_cpp_golden_bytes(self):
        data = bytes.fromhex("01" "82" "0900000000000000" "02000000" "09" "0000000000000000" "01")
        reply = decode_reply(data)
        self.assertEqual((reply.op_id, reply.attempt, reply.kind, reply.status, reply.transfer_id, reply.replayed),
                         (9, 2, 0x82, Status.INSUFFICIENT_FUNDS, 0, True))

    def test_create_account_request(self):
        self.assertEqual(encode_request(1, 1, AccountSpec(42, 978, True)).hex(),
                         "01" "01" "0100000000000000" "01000000" "2a00000000000000" "d203" "01")

    def test_malformed_replies_are_refused(self):
        good = bytes.fromhex("01" "82" "0900000000000000" "02000000" "00" "0700000000000000" "00")
        self.assertIsNotNone(decode_reply(good))
        for bad in (good[:-1], good + b"\0", b"\x02" + good[1:], good[:1] + b"\x02" + good[2:],
                    good[:14] + b"\x0d" + good[15:], good[:-1] + b"\x02"):
            self.assertIsNone(decode_reply(bad), bad.hex())


if __name__ == "__main__":
    unittest.main()
