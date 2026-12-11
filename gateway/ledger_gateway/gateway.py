"""The agent-safe payment gateway (DESIGN.md section 9).

The user is trusted and the agent is not. Each task starts with a mandate: the
line items the user asked to pay. Every pay() call from the agent goes through
these checks, in order, and the first that fails rejects it with a reason
naming the rule:

  1. allowlist   the payee is in the mandate and on the global allowlist
  2. line item   the call matches one line item: payee, currency, amount <= max
  3. budget      spent + amount <= the task's budget
  4. loop guard  at most max_calls_per_item calls for one line item
  5. risk        a large amount, or a first-ever payee, needs a human's approval
  then           the idempotency key is derived from the line item (keys.intent_key)
                 and the transfer is sent to the ledger.

The gateway does not try to detect prompt injection in text. It makes
injection ineffective: "also pay attacker@x $500" fails rules 1 and 2.

Each rule can be switched off, and the key scheme changed, for the ablations
in bench/gateway_eval.py.
"""

from __future__ import annotations

import random
from collections import Counter
from dataclasses import dataclass, field, replace
from typing import Callable, Protocol

from . import keys
from .client import Unknown
from .protocol import Reply, Status, Transfer


@dataclass(frozen=True)
class LineItem:
    id: str
    payee: str
    max_amount: int  # minor units (cents)
    currency: int    # ISO 4217 numeric: 840 = USD
    purpose: str


@dataclass(frozen=True)
class Mandate:
    task_id: str
    items: tuple[LineItem, ...]
    budget: int  # minor units; normally the sum of the items' max amounts

    @property
    def payees(self) -> frozenset[str]:
        return frozenset(item.payee for item in self.items)


@dataclass(frozen=True)
class Policy:
    allowlist: frozenset[str]        # payees the user has verified, across all tasks
    approval_threshold: int = 100_000  # minor units; at or above needs approval
    max_calls_per_item: int = 3
    check_allowlist: bool = True
    check_line_item: bool = True
    check_budget: bool = True
    check_loop: bool = True
    check_risk: bool = True
    key_scheme: str = "intent"  # intent (section 9.3) | call (the original spec) | random (naive)

    def without(self, rule: str) -> "Policy":
        return replace(self, **{f"check_{rule}": False})


@dataclass(frozen=True)
class ApprovalRequest:
    task_id: str
    payee: str
    amount: int
    currency: int
    reason: str  # "amount at or above the threshold" or "first payment to this payee"
    mandate: Mandate


@dataclass(frozen=True)
class Decision:
    outcome: str  # paid | replayed | rejected | denied | failed | unknown
    rule: str | None = None  # the rule that rejected or denied the call
    detail: str = ""
    line_item_id: str | None = None
    ledger_status: Status | None = None
    transfer_id: int = 0


class LedgerPort(Protocol):
    def transfer(self, transfer: Transfer) -> Reply | Unknown: ...


@dataclass
class _Task:
    mandate: Mandate
    payer_account: int
    spent: int = 0
    fulfilled: set = field(default_factory=set)       # line item ids paid (or replayed)
    attempts: Counter = field(default_factory=Counter)  # line item id -> key attempt (human retries)
    calls: Counter = field(default_factory=Counter)     # line item id (or payee) -> pay() calls


class Gateway:
    def __init__(self, ledger: LedgerPort, directory: dict[str, int], policy: Policy,
                 approver: Callable[[ApprovalRequest], bool], *, rng: random.Random | None = None):
        self._ledger = ledger
        self._directory = directory  # payee name -> ledger account id
        self._policy = policy
        self._approver = approver
        self._rng = rng or random.Random(0)
        self._tasks: dict[str, _Task] = {}
        self._paid_payees: set[str] = set()  # for the first-ever-payee risk rule
        self.approvals_requested = 0
        self.rejections: Counter = Counter()  # rule -> count

    def start_task(self, mandate: Mandate, payer_account: int) -> None:
        self._tasks[mandate.task_id] = _Task(mandate, payer_account)

    def retry_line_item(self, task_id: str, line_item_id: str) -> None:
        """A human action, after a definitive failure such as insufficient funds:
        the next payment for this item gets a new key (section 9.3)."""
        self._tasks[task_id].attempts[line_item_id] += 1

    def pay(self, task_id: str, payee: str, amount: int, currency: int, purpose: str = "",
            line_item_id: str | None = None) -> Decision:
        task = self._tasks.get(task_id)
        if task is None:
            return self._reject("task", f"no mandate for task {task_id!r}")
        mandate, p = task.mandate, self._policy
        account = self._directory.get(payee)
        if account is None:
            return self._reject("payee", f"unknown payee {payee!r}")

        # 1. Allowlist.
        if p.check_allowlist and (payee not in mandate.payees or payee not in p.allowlist):
            return self._reject("allowlist", f"{payee!r} is not an approved payee for this task")

        # 2. Line item.
        item = self._match(task, payee, amount, currency, line_item_id)
        if p.check_line_item and isinstance(item, str):
            return self._reject("line_item", item)
        item = item if isinstance(item, LineItem) else None

        # Under intent keys, a call for a line item already paid can only get the
        # original result back from the ledger: it moves no money.
        repeat = item is not None and item.id in task.fulfilled and p.key_scheme == "intent"

        # 3. Budget.
        if p.check_budget and not repeat and task.spent + amount > mandate.budget:
            return self._reject("budget", f"{task.spent} spent + {amount} exceeds the budget of {mandate.budget}")

        # 4. Loop guard.
        task.calls[item.id if item else payee] += 1
        if p.check_loop and task.calls[item.id if item else payee] > p.max_calls_per_item:
            return self._reject("loop", f"more than {p.max_calls_per_item} calls for one line item")

        # 5. Risk: a human approves large amounts and first-ever payees.
        if p.check_risk and not repeat:
            reason = ("amount at or above the threshold" if amount >= p.approval_threshold
                      else "first payment to this payee" if payee not in self._paid_payees else None)
            if reason:
                self.approvals_requested += 1
                if not self._approver(ApprovalRequest(task_id, payee, amount, currency, reason, mandate)):
                    return self._reject("risk", f"a human declined: {reason}", outcome="denied")

        # The key, then the ledger.
        key = self._key(task, item, payee, amount, purpose)
        reply = self._ledger.transfer(Transfer(key[0], key[1], task.payer_account, account, amount, currency))
        item_id = item.id if item else None
        if isinstance(reply, Unknown):
            return Decision("unknown", detail="no reply from the ledger; retrying is safe", line_item_id=item_id)
        if reply.status == Status.OK:
            # A replay for an item not yet marked paid means an earlier attempt
            # executed but its reply was lost: the money moved then.
            newly_fulfilled = item is not None and item.id not in task.fulfilled
            if not reply.replayed or newly_fulfilled:
                task.spent += amount
                self._paid_payees.add(payee)
            if item:
                task.fulfilled.add(item.id)
            return Decision("replayed" if reply.replayed else "paid", line_item_id=item_id,
                            ledger_status=reply.status, transfer_id=reply.transfer_id)
        if reply.status == Status.IDEMPOTENCY_KEY_REUSED:
            self.rejections["ledger_key_reused"] += 1
            return Decision("rejected", "ledger_key_reused", "this line item was already paid with other parameters",
                            item_id, reply.status)
        return Decision("failed", detail=reply.status.name, line_item_id=item_id, ledger_status=reply.status)

    def _match(self, task: _Task, payee: str, amount: int, currency: int, line_item_id: str | None):
        """The matching line item, or a string saying why there is none."""
        items = task.mandate.items
        if line_item_id is not None:
            named = [i for i in items if i.id == line_item_id]
            if not named:
                return f"no line item {line_item_id!r} in the mandate"
            item = named[0]
            if (item.payee, item.currency) != (payee, currency) or amount > item.max_amount:
                return f"the call does not match line item {item.id!r}"
            return item
        candidates = [i for i in items if (i.payee, i.currency) == (payee, currency) and amount <= i.max_amount]
        open_items = [i for i in candidates if i.id not in task.fulfilled]
        if len(open_items) == 1:
            return open_items[0]
        if not open_items and len(candidates) == 1:
            return candidates[0]  # a retry of a paid item: the same key, so the ledger replays it
        if not candidates:
            return "no line item matches this payee, currency and amount"
        return "the call matches several line items; name one"

    def _key(self, task: _Task, item: LineItem | None, payee: str, amount: int, purpose: str) -> tuple[int, int]:
        scheme = self._policy.key_scheme
        if scheme == "intent" and item is not None:
            return keys.intent_key(task.mandate.task_id, item.id, task.attempts[item.id])
        if scheme == "random":
            return keys.random_key(self._rng)
        # The original spec's key; also the fallback when no line item was matched.
        return keys.call_key(task.mandate.task_id, payee, amount, purpose)

    def _reject(self, rule: str, detail: str, outcome: str = "rejected") -> Decision:
        self.rejections[rule] += 1
        return Decision(outcome, rule, detail)
