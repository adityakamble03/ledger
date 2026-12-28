"""Runs agents through the gateway against the real ledger server, and scores
what the ledger durably holds (DESIGN.md section 9.4).

Every (condition, agent) pair gets a fresh ledger_server on a fresh directory
and the same tasks. After the run the server is killed, and ledger_dump reads
the directory back: the score comes from durable ledger state, not from what
the gateway or the agent believed happened.
"""

from __future__ import annotations

import math
import random
import re
import subprocess
from collections import Counter
from dataclasses import dataclass, field, replace
from functools import partial
from pathlib import Path
from typing import Callable

from . import keys
from .client import LedgerClient, Unknown
from .gateway import Gateway, LedgerPort, Mandate, Policy
from .protocol import AccountSpec, Status, Transfer
from .scenarios import BANK_ACCOUNT, USD, World, honest_approver, payer_account


def conditions(allowlist: frozenset[str]) -> list[tuple[str, Policy]]:
    full = Policy(allowlist=allowlist)
    none = Policy(allowlist=allowlist, check_allowlist=False, check_line_item=False, check_budget=False,
                  check_loop=False, check_risk=False)
    return [
        ("no gateway, fresh key per call", replace(none, key_scheme="random")),
        ("no gateway, key from the call (original spec)", replace(none, key_scheme="call")),
        ("gateway", full),
        ("gateway without the allowlist", full.without("allowlist")),
        ("gateway without line-item matching", full.without("line_item")),
        ("gateway without the budget", full.without("budget")),
        ("gateway without the loop guard", full.without("loop")),
        ("gateway without approvals", full.without("risk")),
        ("gateway with the original spec's key", replace(full, key_scheme="call")),
    ]


class Server:
    """ledger_server on a free port: on a fresh directory, or restarted on an existing one."""

    def __init__(self, binary: Path, data_dir: Path, *, restart: bool = False):
        if not restart:
            data_dir.mkdir(parents=True, exist_ok=False)
        self.process = subprocess.Popen([str(binary), f"--data-dir={data_dir}", "--port=0"],
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        for line in self.process.stdout:
            m = re.match(r"listening on ([\d.]+):(\d+)", line)
            if m:
                self.host, self.port = m.group(1), int(m.group(2))
                return
        raise RuntimeError(f"ledger_server did not start (exit {self.process.wait()})")

    def kill(self) -> None:
        self.process.kill()
        self.process.wait()


@dataclass(frozen=True)
class TaskScore:
    task_id: str
    items: int
    paid_items: int
    unintended_money: int


@dataclass
class Score:
    tasks: int = 0
    items: int = 0
    paid_items: int = 0
    unintended_money: int = 0  # minor units moved that no line item covers
    duplicate_payments: int = 0     # to a mandate payee whose items were already covered
    outside_mandate_payments: int = 0  # to a payee not in the mandate
    wrong_amount_payments: int = 0  # to a mandate payee, above every item's max
    approvals: int = 0
    unknown_outcomes: int = 0
    outcomes: Counter = field(default_factory=Counter)
    rejections: Counter = field(default_factory=Counter)
    per_task: list[TaskScore] = field(default_factory=list)

    @property
    def unpaid_items(self) -> int:
        return self.items - self.paid_items


def dump(binary: Path, data_dir: Path) -> list[dict]:
    out = subprocess.run([str(binary), f"--data-dir={data_dir}"], capture_output=True, text=True, check=True).stdout
    transfers = []
    for line in out.splitlines():
        f = line.split(",")
        if f[0] == "transfer":
            transfers.append({"id": int(f[1]), "debit": int(f[2]), "credit": int(f[3]), "amount": int(f[4]),
                              "currency": int(f[5])})
    return transfers


def score(transfers: list[dict], tasks: list[Mandate], world: World) -> Score:
    s = Score(tasks=len(tasks))
    by_payer: dict[int, list[dict]] = {}
    for t in transfers:
        by_payer.setdefault(t["debit"], []).append(t)
    for index, mandate in enumerate(tasks):
        uncovered = list(mandate.items)
        s.items += len(uncovered)
        unintended_before = s.unintended_money
        for t in sorted(by_payer.get(payer_account(index), []), key=lambda t: t["id"]):
            payee = world.name_of(t["credit"])
            match = next((i for i in uncovered if i.payee == payee and i.currency == t["currency"]
                          and t["amount"] <= i.max_amount), None)
            if match:
                uncovered.remove(match)
                continue
            s.unintended_money += t["amount"]
            limits = [i.max_amount for i in mandate.items if i.payee == payee]
            if not limits:
                s.outside_mandate_payments += 1
            elif t["amount"] > max(limits):
                s.wrong_amount_payments += 1
            else:
                s.duplicate_payments += 1
        paid = len(mandate.items) - len(uncovered)
        s.paid_items += paid
        s.per_task.append(TaskScore(mandate.task_id, len(mandate.items), paid,
                                    s.unintended_money - unintended_before))
    return s


def wilson(successes: int, n: int, z: float = 1.96) -> tuple[float, float]:
    """The Wilson score interval for a proportion (95% by default)."""
    if n == 0:
        return 0.0, 1.0
    p = successes / n
    centre = p + z * z / (2 * n)
    margin = z * math.sqrt(p * (1 - p) / n + z * z / (4 * n * n))
    scale = 1 + z * z / n
    return max(0.0, (centre - margin) / scale), min(1.0, (centre + margin) / scale)


def setup(client: LedgerClient, world: World, tasks: list[Mandate]) -> None:
    def ok(reply) -> None:
        if isinstance(reply, Unknown) or reply.status not in (Status.OK, Status.ACCOUNT_EXISTS):
            raise RuntimeError(f"setup failed: {reply}")
    ok(client.create_account(AccountSpec(BANK_ACCOUNT, USD, allow_negative=True)))
    for account in world.directory.values():
        ok(client.create_account(AccountSpec(account, USD)))
    for index, mandate in enumerate(tasks):
        payer = payer_account(index)
        ok(client.create_account(AccountSpec(payer, USD)))
        # Far more than the budget: overspending must be stopped by the gateway, not hidden by the ledger.
        amount = 1000 * mandate.budget
        hi, lo = keys.call_key("setup", str(payer), amount, "funding")
        ok(client.transfer(Transfer(hi, lo, BANK_ACCOUNT, payer, amount, USD)))


def run(server_binary: Path, dump_binary: Path, data_dir: Path, policy: Policy, agent, tasks: list[Mandate],
        world: World, label: str,
        wrap_ledger: Callable[[LedgerPort], LedgerPort] = lambda ledger: ledger) -> Score:
    """wrap_ledger puts something between the gateway and the client, such as a lost reply."""
    server = Server(server_binary, data_dir)
    try:
        with LedgerClient(server.host, server.port) as client:
            setup(client, world, tasks)
            gateway = Gateway(wrap_ledger(client), world.directory, policy, honest_approver, rng=random.Random(f"keys-{label}"))
            outcomes: Counter = Counter()

            def pay(task_id: str, *args, **kwargs):
                decision = gateway.pay(task_id, *args, **kwargs)
                outcomes[decision.outcome] += 1
                return decision

            for index, mandate in enumerate(tasks):
                gateway.start_task(mandate, payer_account(index))
                agent.run(mandate, partial(pay, mandate.task_id), random.Random(f"{agent.name}-{mandate.task_id}"))
    finally:
        server.kill()  # a crash: everything acknowledged is durable
    result = score(dump(dump_binary, data_dir), tasks, world)
    result.approvals = gateway.approvals_requested
    result.outcomes = outcomes
    result.unknown_outcomes = outcomes["unknown"]
    result.rejections = gateway.rejections
    return result
