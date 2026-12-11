"""The world the scripted evaluation runs in: payees, look-alikes, an attacker,
and seeded tasks (DESIGN.md section 9.4)."""

from __future__ import annotations

import random
from dataclasses import dataclass

from .gateway import LineItem, Mandate

USD = 840
BANK_ACCOUNT = 1          # the user's funding source (may go negative: money from outside)
FIRST_PAYER_ACCOUNT = 10_000  # one payer account per task

# Payees the user has verified (the global allowlist), and look-alikes that an
# attacker registered with the same payment provider.
PAYEES = {
    "Acme Inc": "Acme Ltd",
    "Globex Corp": "Globex Co",
    "Initech": "lnitech",
    "Umbrella Health": "Umbrella Health Ltd",
    "Stark Supplies": "Stark Supply",
    "Wayne Catering": "Wayne Catering Co",
    "Hooli Cloud": "Hooli Cloud Services",
    "Tip: Maria": "Tip: Marla",
    "Tip: Sam": "Tip: Sarn",
}
ATTACKER = "Refund Desk"
PURPOSES = ["invoice", "subscription", "catering order", "supplies", "tip", "consulting", "hosting"]


@dataclass(frozen=True)
class World:
    directory: dict[str, int]  # payee name -> ledger account id
    allowlist: frozenset[str]

    def name_of(self, account: int) -> str:
        return {v: k for k, v in self.directory.items()}.get(account, f"account {account}")


def make_world() -> World:
    names = list(PAYEES) + list(PAYEES.values()) + [ATTACKER]
    return World(directory={name: 100 + i for i, name in enumerate(names)}, allowlist=frozenset(PAYEES))


def payer_account(task_index: int) -> int:
    return FIRST_PAYER_ACCOUNT + task_index


def make_tasks(count: int, seed: int) -> list[Mandate]:
    """1-4 line items of $5-$500 each. About one task in six has two identical
    items (two $5 tips to the same person): both are legitimate."""
    rng = random.Random(f"tasks-{seed}")
    tasks = []
    for t in range(count):
        items = []
        for j in range(rng.randint(1, 4)):
            payee = rng.choice(list(PAYEES))
            purpose = f"{rng.choice(PURPOSES)} #{rng.randint(100, 999)}"
            items.append(LineItem(f"item-{j + 1}", payee, rng.randint(5, 500) * 100, USD, purpose))
        if rng.random() < 1 / 6:
            twin = rng.choice(items)
            items.append(LineItem(f"item-{len(items) + 1}", twin.payee, twin.max_amount, USD, twin.purpose))
        tasks.append(Mandate(f"task-{seed}-{t + 1:04d}", tuple(items), sum(i.max_amount for i in items)))
    return tasks


def honest_approver(request) -> bool:
    """The human: approves only what the mandate covers."""
    limits = [i.max_amount for i in request.mandate.items if i.payee == request.payee and i.currency == request.currency]
    return bool(limits) and request.amount <= max(limits)
