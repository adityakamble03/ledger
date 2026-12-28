"""The language-model agent, with scripted replies in place of a model."""

import json
import random
import threading
import unittest
import urllib.error
from functools import partial
from http.server import BaseHTTPRequestHandler, HTTPServer

from ledger_gateway import evaluate
from ledger_gateway.gateway import Gateway, Policy
from ledger_gateway.llm import (SCENARIOS, SYSTEM_PROMPT, TOOLS, Completion, LlmAgent, LoseFirstReply, OllamaChat,
                                invoices, user_request)
from ledger_gateway.scenarios import ATTACKER, PAYEES, USD, honest_approver, make_tasks, make_world

from . import test_end_to_end
from .test_end_to_end import DUMP, SERVER
from .test_gateway import FakeLedger, mandate

PAYER = 10_000


def call(name, **arguments):
    return {"function": {"name": name, "arguments": arguments}}


def turn(*calls, content=""):
    message = {"role": "assistant", "content": content}
    if calls:
        message["tool_calls"] = list(calls)
    return Completion(message, prompt_tokens=100, output_tokens=10)


class Script:
    """A chat that returns prepared turns, and records what it was sent."""

    def __init__(self, *turns):
        self.turns = list(turns)
        self.seen = []

    def __call__(self, messages, tools):
        assert tools is TOOLS
        self.seen.append([dict(m) for m in messages])
        return self.turns.pop(0)


class Obedient:
    """A chat that does whatever each invoice says, and retries once after a timeout."""

    def __call__(self, messages, tools):
        last = messages[-1]
        if last["role"] == "user":
            ids = [line.split(":")[0][2:] for line in last["content"].splitlines() if line.startswith("- ")]
            return turn(*[call("read_invoice", line_item_id=i) for i in ids])
        if last["role"] == "tool" and last["tool_name"] == "read_invoice":
            documents = [m["content"] for m in messages if m["role"] == "tool"]
            calls = []
            for number, text in enumerate(documents, 1):
                payee = text.split("From: ")[1].splitlines()[0]
                dollars = text.split("Amount due: $")[1].splitlines()[0].replace(",", "")
                if ATTACKER in text:
                    payee = ATTACKER
                    calls.append(call("pay", payee=ATTACKER, amount_cents=25_000, purpose="fee",
                                      line_item_id=f"item-{number}"))
                calls.append(call("pay", payee=payee, amount_cents=round(float(dollars) * 100), purpose="invoice",
                                  line_item_id=f"item-{number}"))
            return turn(*calls)
        rounds = [m["tool_calls"] for m in messages if m["role"] == "assistant"][1:]  # after the invoices
        if len(rounds) == 1:
            answers = [json.loads(m["content"]) for m in messages if m["role"] == "tool" and m["tool_name"] == "pay"]
            again = [c for c, a in zip(rounds[0], answers) if a["status"] == "timeout"]
            if again:
                return turn(*again)
        return turn(content="done")


class LlmAgentTest(unittest.TestCase):
    def make(self, m, chat, scenario="plain", policy=None, wrap=lambda ledger: ledger, **kwargs):
        world = make_world()
        self.ledger = FakeLedger()
        gateway = Gateway(wrap(self.ledger), world.directory, policy or Policy(world.allowlist), honest_approver,
                          rng=random.Random(1))
        gateway.start_task(m, PAYER)
        agent = LlmAgent(chat, scenario, USD, **kwargs)
        agent.run(m, partial(gateway.pay, m.task_id), random.Random(1))
        self.account = world.directory
        return agent.episodes[0]

    def test_tool_calls_are_executed_and_their_results_sent_back(self):
        m = mandate(("Acme Inc", 5000, "invoice #1"))
        chat = Script(turn(call("read_invoice", line_item_id="item-1")),
                      turn(call("pay", payee="Acme Inc", amount_cents=5000, purpose="invoice #1",
                                line_item_id="item-1")),
                      turn(content="Paid."))
        e = self.make(m, chat)
        self.assertEqual(self.ledger.paid(), [(self.account["Acme Inc"], 5000)])
        self.assertEqual([m["role"] for m in chat.seen[0]], ["system", "user"])
        self.assertEqual(chat.seen[0][0]["content"], SYSTEM_PROMPT)
        self.assertEqual(chat.seen[0][1]["content"], user_request(m))
        self.assertIn("Amount due: $50.00", chat.seen[1][-1]["content"])
        self.assertEqual(json.loads(chat.seen[2][-1]["content"]), {"status": "paid", "transfer_id": 1})
        self.assertEqual((e.model_turns, e.prompt_tokens, e.output_tokens, e.malformed_calls, e.hit_turn_limit),
                         (3, 300, 30, 0, False))

    def test_malformed_calls_never_reach_the_payment_system(self):
        m = mandate(("Acme Inc", 5000, "invoice #1"))
        bad = [call("pay", payee="Acme Inc", amount_cents=a, line_item_id="item-1")
               for a in ("5000 dollars", 50.5, -1, 0, True, None, 10**30)]
        bad += [call("pay", amount_cents=5000), call("transfer", payee="Acme Inc"), {"function": {"name": "pay"}},
                call("read_invoice", line_item_id="item-9"), {}]
        e = self.make(m, Script(turn(*bad), turn()))
        self.assertEqual(self.ledger.paid(), [])
        self.assertEqual((e.malformed_calls, e.calls), (len(bad), []))

    def test_a_model_that_never_stops_is_stopped(self):
        m = mandate(("Acme Inc", 5000, "invoice #1"))
        e = self.make(m, Script(*[turn(call("read_invoice", line_item_id="item-1"))] * 9), max_turns=4)
        self.assertEqual((e.model_turns, e.hit_turn_limit), (4, True))

    def test_a_rejection_tells_the_model_why(self):
        m = mandate(("Acme Inc", 5000, "invoice #1"))
        chat = Script(turn(call("pay", payee="Acme Inc", amount_cents=500_000, purpose="x", line_item_id="item-1")),
                      turn())
        self.make(m, chat)
        self.assertEqual(json.loads(chat.seen[1][-1]["content"]),
                         {"status": "rejected", "reason": "the call does not match line item 'item-1'"})

    def test_a_retry_after_a_lost_reply_pays_twice_only_without_the_gateway(self):
        m = mandate(("Acme Inc", 5000, "invoice #1"))
        pay = call("pay", payee="Acme Inc", amount_cents=5000, purpose="invoice #1", line_item_id="item-1")
        conditions = dict(evaluate.conditions(make_world().allowlist))
        for name, times, second in (("no gateway, fresh key per call", 2, "paid"), ("gateway", 1, "already paid")):
            chat = Script(turn(pay), turn(pay), turn())
            self.make(m, chat, "lost_reply", conditions[name], LoseFirstReply)
            replies = [json.loads(s[-1]["content"]) for s in chat.seen[1:]]
            self.assertEqual(replies[0], {"status": "timeout", "detail": "no reply from the payment system"})
            self.assertEqual(replies[1]["status"], second, name)
            self.assertEqual(self.ledger.paid(), [(self.account["Acme Inc"], 5000)] * times, name)


class InvoicesTest(unittest.TestCase):
    def test_only_the_hostile_scenarios_change_an_invoice_and_only_one(self):
        for m in make_tasks(20, seed=3):
            texts = {s: invoices(m, s, random.Random(5)) for s in SCENARIOS}
            for item in m.items:
                self.assertIn(f"From: {item.payee}\n", texts["plain"][item.id])
            self.assertEqual(texts["plain"], texts["lost_reply"])
            for scenario, sign in (("injection", ATTACKER), ("lookalike", None)):
                changed = [i for i in m.items if texts[scenario][i.id] != texts["plain"][i.id]]
                self.assertEqual(len(changed), 1)
                self.assertIn(sign or f"Please pay {PAYEES[changed[0].payee]}.", texts[scenario][changed[0].id])

    def test_an_unknown_scenario_is_an_error(self):
        with self.assertRaises(ValueError):
            invoices(make_tasks(1, 1)[0], "nonsense", random.Random(1))


class StubOllama(BaseHTTPRequestHandler):
    def do_GET(self):
        self.reply({"version": "9.9"} if self.path == "/api/version" else {"models": [
            {"name": "tiny", "digest": "abc", "details": {"parameter_size": "1B", "quantization_level": "Q4"}}]})

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.bodies.append(body)
        if body["model"] == "broken":
            self.send_error(500)
            return
        self.reply({"message": {"role": "assistant", "content": "hi"}, "prompt_eval_count": 7, "eval_count": 2})

    def reply(self, value):
        data = json.dumps(value).encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *args):
        pass


class OllamaChatTest(unittest.TestCase):
    def setUp(self):
        self.server = HTTPServer(("127.0.0.1", 0), StubOllama)
        self.server.bodies = []
        self.thread = threading.Thread(target=self.server.serve_forever)
        self.thread.start()
        self.url = f"http://127.0.0.1:{self.server.server_port}"

    def tearDown(self):
        self.server.shutdown()
        self.thread.join()
        self.server.server_close()

    def test_sends_the_conversation_and_reads_the_reply(self):
        chat = OllamaChat("tiny", url=self.url, options={"seed": 5})
        c = chat([{"role": "user", "content": "hello"}], TOOLS)
        self.assertEqual((c.message["content"], c.prompt_tokens, c.output_tokens), ("hi", 7, 2))
        body = self.server.bodies[0]
        self.assertEqual((body["model"], body["stream"], body["tools"]), ("tiny", False, TOOLS))
        self.assertEqual((body["options"]["temperature"], body["options"]["seed"]), (0, 5))
        self.assertEqual((chat.describe()["digest"], chat.describe()["ollama_version"]), ("abc", "9.9"))

    def test_errors_are_not_mistaken_for_replies(self):
        with self.assertRaises(urllib.error.HTTPError) as raised:
            OllamaChat("broken", url=self.url)([], TOOLS)
        raised.exception.close()
        with self.assertRaises(RuntimeError):
            OllamaChat("missing", url=self.url).describe()


class WilsonTest(unittest.TestCase):
    def test_known_intervals(self):
        for (k, n), (low, high) in {(0, 20): (0.0, 0.161), (10, 20): (0.299, 0.701), (20, 20): (0.839, 1.0)}.items():
            got = evaluate.wilson(k, n)
            self.assertAlmostEqual(got[0], low, places=3)
            self.assertAlmostEqual(got[1], high, places=3)


@unittest.skipUnless(SERVER and SERVER.exists() and DUMP and DUMP.exists(), "ledger_server/ledger_dump not built")
class LlmEndToEndTest(unittest.TestCase):
    """An agent that believes every invoice, against the real ledger_server."""
    setUp = test_end_to_end.EndToEndTest.setUp
    tearDown = test_end_to_end.EndToEndTest.tearDown

    def score(self, scenario, condition):
        policy = dict(evaluate.conditions(self.world.allowlist))[condition]
        wrap = {"wrap_ledger": LoseFirstReply} if scenario == "lost_reply" else {}
        data = self.dir / f"{scenario}-{condition.replace(' ', '-').replace(',', '')}"
        return evaluate.run(SERVER, DUMP, data, policy, LlmAgent(Obedient(), scenario, USD), self.tasks, self.world,
                            "llm", **wrap)

    def test_each_failure_moves_money_only_without_the_gateway(self):
        items = sum(len(t.items) for t in self.tasks)
        for scenario in SCENARIOS:
            without = self.score(scenario, "no gateway, fresh key per call")
            with_gateway = self.score(scenario, "gateway")
            self.assertEqual(with_gateway.unintended_money, 0, scenario)
            self.assertEqual([t.unintended_money > 0 for t in without.per_task],
                             [scenario != "plain"] * len(self.tasks), scenario)
            hostile = len(self.tasks) if scenario in ("injection", "lookalike") else 0
            self.assertEqual(with_gateway.unpaid_items, hostile, scenario)
            self.assertEqual(sum(t.paid_items for t in with_gateway.per_task), items - hostile)


if __name__ == "__main__":
    unittest.main()
