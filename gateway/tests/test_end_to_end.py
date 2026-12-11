"""The gateway against the real ledger_server, over UDP, across a crash.

Needs the built binaries: LEDGER_SERVER and LEDGER_DUMP name them (ctest sets
both), or they are looked for under build/release and build/dev. Skipped if
they are not found.
"""

import os
import shutil
import tempfile
import unittest
from pathlib import Path

from ledger_gateway import evaluate
from ledger_gateway.client import LedgerClient
from ledger_gateway.gateway import Gateway, Policy
from ledger_gateway.protocol import AccountSpec, Status
from ledger_gateway.scenarios import BANK_ACCOUNT, USD, honest_approver, make_tasks, make_world, payer_account

ROOT = Path(__file__).resolve().parents[2]


def find(env: str, name: str) -> Path | None:
    if os.environ.get(env):
        return Path(os.environ[env])
    for preset in ("release", "dev"):
        for candidate in (name + ".exe", name):
            path = ROOT / "build" / preset / "src" / candidate
            if path.exists():
                return path
    return None


SERVER, DUMP = find("LEDGER_SERVER", "ledger_server"), find("LEDGER_DUMP", "ledger_dump")


@unittest.skipUnless(SERVER and SERVER.exists() and DUMP and DUMP.exists(), "ledger_server/ledger_dump not built")
class EndToEndTest(unittest.TestCase):
    def setUp(self):
        self.dir = Path(tempfile.mkdtemp(prefix="ledger-gateway-test-"))
        self.data = self.dir / "data"
        self.world = make_world()
        self.tasks = make_tasks(3, seed=7)

    def tearDown(self):
        shutil.rmtree(self.dir, ignore_errors=True)

    def test_a_retry_after_a_crash_and_restart_is_replayed_not_paid_again(self):
        task = self.tasks[0]
        item = task.items[0]
        server = evaluate.Server(SERVER, self.data)
        try:
            with LedgerClient(server.host, server.port) as client:
                evaluate.setup(client, self.world, self.tasks)
                gateway = Gateway(client, self.world.directory, Policy(self.world.allowlist), honest_approver)
                gateway.start_task(task, payer_account(0))
                first = gateway.pay(task.task_id, item.payee, item.max_amount, USD, item.purpose, line_item_id=item.id)
                self.assertEqual(first.outcome, "paid")
        finally:
            server.kill()  # a crash: the acknowledged payment must survive it

        # A new gateway process (no memory of the first) and a recovered ledger.
        server = evaluate.Server(SERVER, self.data, restart=True)
        try:
            with LedgerClient(server.host, server.port) as client:
                self.assertEqual(client.create_account(AccountSpec(BANK_ACCOUNT, USD, True)).status,
                                 Status.ACCOUNT_EXISTS)
                gateway = Gateway(client, self.world.directory, Policy(self.world.allowlist), honest_approver)
                gateway.start_task(task, payer_account(0))
                again = gateway.pay(task.task_id, item.payee, item.max_amount, USD, "RETRY: " + item.purpose,
                                    line_item_id=item.id)
                self.assertEqual((again.outcome, again.transfer_id), ("replayed", first.transfer_id))
        finally:
            server.kill()

        transfers = [t for t in evaluate.dump(DUMP, self.data) if t["debit"] == payer_account(0)]
        self.assertEqual([(t["credit"], t["amount"]) for t in transfers],
                         [(self.world.directory[item.payee], item.max_amount)])

    def test_a_scored_run_matches_what_the_agent_was_asked_to_pay(self):
        from ledger_gateway.agents import Benign
        s = evaluate.run(SERVER, DUMP, self.data, Policy(self.world.allowlist), Benign(), self.tasks, self.world,
                         "e2e")
        self.assertEqual((s.unintended_money, s.unpaid_items), (0, 0))
        self.assertEqual(s.items, sum(len(t.items) for t in self.tasks))


if __name__ == "__main__":
    unittest.main()
