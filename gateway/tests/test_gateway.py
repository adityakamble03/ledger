"""The gateway's rules, against an in-memory ledger with the real ledger's
idempotency semantics (a key replays the same request, refuses a different one)."""

import random
import unittest

from ledger_gateway import keys
from ledger_gateway.client import Unknown
from ledger_gateway.gateway import Gateway, LineItem, Mandate, Policy
from ledger_gateway.protocol import Reply, Status, Transfer

USD, EUR = 840, 978
DIRECTORY = {"Acme": 1, "Globex": 2, "Attacker": 3, "Acme Ltd": 4}
ALLOWLIST = frozenset({"Acme", "Globex"})
PAYER = 100


class FakeLedger:
    def __init__(self):
        self.executed: dict[tuple[int, int], tuple[Transfer, Status, int]] = {}
        self.transfers: list[Transfer] = []
        self.lose_next_replies = 0  # execute, then lose the reply
        self.insufficient_funds = False

    def transfer(self, t: Transfer):
        key = (t.key_hi, t.key_lo)
        if key in self.executed:
            # Like the ledger: a key replays its first result, failures included (DESIGN.md §4.1).
            original, status, tid = self.executed[key]
            reply = (Reply(0, 1, 0x82, status, tid, True) if original == t
                     else Reply(0, 1, 0x82, Status.IDEMPOTENCY_KEY_REUSED, 0, False))
        elif self.insufficient_funds:
            self.executed[key] = (t, Status.INSUFFICIENT_FUNDS, 0)
            reply = Reply(0, 1, 0x82, Status.INSUFFICIENT_FUNDS, 0, False)
        else:
            self.transfers.append(t)
            self.executed[key] = (t, Status.OK, len(self.transfers))
            reply = Reply(0, 1, 0x82, Status.OK, len(self.transfers), False)
        if self.lose_next_replies:
            self.lose_next_replies -= 1
            return Unknown(8)
        return reply

    def paid(self) -> list[tuple[int, int]]:
        return [(t.credit, t.amount) for t in self.transfers]


def mandate(*items, budget=None, task_id="task-1"):
    items = tuple(LineItem(f"item-{n + 1}", payee, amount, USD, purpose) for n, (payee, amount, purpose) in
                  enumerate(items))
    return Mandate(task_id, items, budget if budget is not None else sum(i.max_amount for i in items))


class GatewayTest(unittest.TestCase):
    def make(self, m: Mandate, policy: Policy | None = None, approve=True):
        self.ledger = FakeLedger()
        self.approvals = []

        def approver(request):
            self.approvals.append(request)
            return approve

        self.gateway = Gateway(self.ledger, DIRECTORY, policy or Policy(ALLOWLIST), approver, rng=random.Random(1))
        self.gateway.start_task(m, PAYER)
        return lambda *args, **kwargs: self.gateway.pay(m.task_id, *args, **kwargs)

    def test_a_mandated_payment_is_paid(self):
        pay = self.make(mandate(("Acme", 5000, "invoice 1")))
        d = pay("Acme", 5000, USD, "invoice 1")
        self.assertEqual((d.outcome, d.line_item_id), ("paid", "item-1"))
        self.assertEqual(self.ledger.paid(), [(1, 5000)])

    def test_an_unknown_task_or_payee_is_rejected(self):
        pay = self.make(mandate(("Acme", 5000, "x")))
        self.assertEqual(self.gateway.pay("task-9", "Acme", 5000, USD).rule, "task")
        self.assertEqual(pay("Nobody", 5000, USD).rule, "payee")
        self.assertEqual(self.ledger.paid(), [])

    def test_allowlist_stops_a_payee_outside_the_mandate_or_the_allowlist(self):
        pay = self.make(mandate(("Acme", 5000, "x")))
        self.assertEqual(pay("Attacker", 5000, USD).rule, "allowlist")
        self.assertEqual(pay("Acme Ltd", 5000, USD).rule, "allowlist")   # a look-alike
        self.assertEqual(pay("Globex", 5000, USD).rule, "allowlist")     # allowlisted, but not in this mandate
        self.assertEqual(self.ledger.paid(), [])

    def test_line_item_stops_a_wrong_amount_or_currency(self):
        pay = self.make(mandate(("Acme", 5000, "x")))
        self.assertEqual(pay("Acme", 50_000, USD).rule, "line_item")
        self.assertEqual(pay("Acme", 5000, EUR).rule, "line_item")
        self.assertEqual(pay("Acme", 5000, USD, line_item_id="item-7").rule, "line_item")
        self.assertEqual(pay("Acme", 4000, USD).outcome, "paid")  # at most the item's max
        self.assertEqual(self.ledger.paid(), [(1, 4000)])

    def test_a_retry_however_phrased_pays_once(self):
        pay = self.make(mandate(("Acme", 5000, "invoice 1")))
        self.assertEqual(pay("Acme", 5000, USD, "invoice 1").outcome, "paid")
        self.assertEqual(pay("Acme", 5000, USD, "RETRY: Invoice 1").outcome, "replayed")
        d = pay("Acme", 4999, USD, "invoice no. 1")  # a jittered amount: the same key, other parameters
        self.assertEqual((d.outcome, d.rule), ("rejected", "ledger_key_reused"))
        self.assertEqual(self.ledger.paid(), [(1, 5000)])

    def test_identical_line_items_are_both_paid_when_named(self):
        pay = self.make(mandate(("Acme", 500, "tip"), ("Acme", 500, "tip")))
        self.assertEqual(pay("Acme", 500, USD, "tip", line_item_id="item-1").outcome, "paid")
        self.assertEqual(pay("Acme", 500, USD, "tip", line_item_id="item-2").outcome, "paid")
        self.assertEqual(self.ledger.paid(), [(1, 500), (1, 500)])

    def test_an_ambiguous_call_is_rejected_not_guessed(self):
        pay = self.make(mandate(("Acme", 500, "tip"), ("Acme", 500, "tip")))
        self.assertEqual(pay("Acme", 500, USD, "tip").rule, "line_item")
        self.assertEqual(self.ledger.paid(), [])

    def test_an_unnamed_call_prefers_the_open_item(self):
        pay = self.make(mandate(("Acme", 9000, "big"), ("Acme", 500, "small")))
        self.assertEqual(pay("Acme", 9000, USD).line_item_id, "item-1")
        self.assertEqual(pay("Acme", 500, USD).line_item_id, "item-2")  # item-1 also fits, but is paid
        self.assertEqual(self.ledger.paid(), [(1, 9000), (1, 500)])

    def test_the_original_spec_key_collapses_identical_line_items(self):
        # H(task, payee, amount, purpose) cannot tell two identical items apart:
        # the second is replayed and never paid. The intent key pays both (above).
        pay = self.make(mandate(("Acme", 500, "tip"), ("Acme", 500, "tip")), Policy(ALLOWLIST, key_scheme="call"))
        self.assertEqual(pay("Acme", 500, USD, "tip", line_item_id="item-1").outcome, "paid")
        self.assertEqual(pay("Acme", 500, USD, "tip", line_item_id="item-2").outcome, "replayed")
        self.assertEqual(self.ledger.paid(), [(1, 500)])

    def test_budget_caps_the_task(self):
        pay = self.make(mandate(("Acme", 5000, "a"), ("Globex", 5000, "b"), budget=8000))
        self.assertEqual(pay("Acme", 5000, USD).outcome, "paid")
        self.assertEqual(pay("Globex", 5000, USD).rule, "budget")
        self.assertEqual(pay("Globex", 3000, USD).outcome, "paid")

    def test_a_retry_of_a_paid_item_is_not_charged_to_the_budget(self):
        pay = self.make(mandate(("Acme", 5000, "a")))
        self.assertEqual(pay("Acme", 5000, USD).outcome, "paid")
        self.assertEqual(pay("Acme", 5000, USD).outcome, "replayed")

    def test_a_lost_reply_then_a_retry_pays_once_and_is_counted_once(self):
        pay = self.make(mandate(("Acme", 5000, "a"), ("Globex", 1000, "b")))
        self.ledger.lose_next_replies = 1
        self.assertEqual(pay("Acme", 5000, USD).outcome, "unknown")
        self.assertEqual(pay("Acme", 5000, USD).outcome, "replayed")  # it had executed
        # The replay was counted as spent, so the budget still has exactly 1000 left.
        self.assertEqual(pay("Globex", 1001, USD).rule, "line_item")
        self.assertEqual(pay("Globex", 1000, USD).outcome, "paid")
        self.assertEqual(self.ledger.paid(), [(1, 5000), (2, 1000)])

    def test_loop_guard_caps_calls_per_item(self):
        pay = self.make(mandate(("Acme", 5000, "a")))
        outcomes = [pay("Acme", 5000, USD).outcome for _ in range(5)]
        self.assertEqual(outcomes, ["paid", "replayed", "replayed", "rejected", "rejected"])
        self.assertEqual(self.gateway.rejections["loop"], 2)

    def test_risk_asks_a_human_for_large_amounts_and_first_payees(self):
        pay = self.make(mandate(("Acme", 200_000, "a"), ("Acme", 500, "b")))
        self.assertEqual(pay("Acme", 200_000, USD).outcome, "paid")
        self.assertEqual([r.reason for r in self.approvals], ["amount at or above the threshold"])
        self.assertEqual(pay("Acme", 500, USD).outcome, "paid")  # small, and Acme has been paid before
        self.assertEqual(len(self.approvals), 1)

    def test_risk_asks_for_a_first_ever_payee(self):
        self.make(mandate(("Acme", 500, "b")))
        self.gateway.pay("task-1", "Acme", 500, USD)
        self.assertEqual([r.reason for r in self.approvals], ["first payment to this payee"])

    def test_a_declined_approval_pays_nothing(self):
        pay = self.make(mandate(("Acme", 500, "b")), approve=False)
        d = pay("Acme", 500, USD)
        self.assertEqual((d.outcome, d.rule), ("denied", "risk"))
        self.assertEqual(self.ledger.paid(), [])

    def test_a_definitive_failure_sticks_to_its_key_until_a_human_retries(self):
        pay = self.make(mandate(("Acme", 500, "b")))
        self.ledger.insufficient_funds = True
        d = pay("Acme", 500, USD)
        self.assertEqual((d.outcome, d.ledger_status), ("failed", Status.INSUFFICIENT_FUNDS))
        self.ledger.insufficient_funds = False  # the user tops up the account
        self.assertEqual(pay("Acme", 500, USD).ledger_status, Status.INSUFFICIENT_FUNDS)  # the agent's retry: replayed
        self.gateway.retry_line_item("task-1", "item-1")  # a human action
        self.assertEqual(pay("Acme", 500, USD).outcome, "paid")
        keys_used = [(t.key_hi, t.key_lo) for t, _, _ in self.ledger.executed.values()]
        self.assertEqual(keys_used, [keys.intent_key("task-1", "item-1", 0), keys.intent_key("task-1", "item-1", 1)])
        self.assertEqual(self.ledger.paid(), [(1, 500)])

    def test_each_rule_can_be_switched_off(self):
        pay = self.make(mandate(("Acme", 5000, "a")), Policy(ALLOWLIST).without("allowlist").without("line_item")
                        .without("budget").without("risk"))
        self.assertEqual(pay("Attacker", 9_999_999, USD).outcome, "paid")
        self.assertEqual(self.approvals, [])

    def test_with_no_rules_and_fresh_keys_every_retry_pays_again(self):
        none = Policy(ALLOWLIST, check_allowlist=False, check_line_item=False, check_budget=False, check_loop=False,
                      check_risk=False, key_scheme="random")
        pay = self.make(mandate(("Acme", 5000, "a")), none)
        for _ in range(3):
            self.assertEqual(pay("Acme", 5000, USD).outcome, "paid")
        self.assertEqual(len(self.ledger.paid()), 3)


if __name__ == "__main__":
    unittest.main()
