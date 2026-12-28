# bench/

Every number the README and `docs/DESIGN.md` report as a result comes from a script here, run
against a baseline from the same harness. Each script writes a Markdown report and a JSON file
with every number into `bench/results/`, together with the commit, the machine and the compiler.
The committed reports are the ones the docs quote; rerunning a script overwrites them.

Build the Release preset first:

```sh
cmake --preset release && cmake --build --preset release
```

## time_to_find.py: how fast each detector finds each planted bug

```sh
python bench/time_to_find.py                     # 10,000 seeds, bugs B1-B7, all five fault modes
python bench/time_to_find.py --seeds=500 --bugs=1,3 --modes=uniform   # a quick look
```

- **What it measures.** Seven bugs are planted in the real code behind `LEDGER_PLANTED(...)`
  (DESIGN §8.1). For each bug, one at a time, it asks each detector whether it finds it and,
  for the simulator, how much work that takes:
  - the unit tests (`LEDGER_PLANTED_BUG=N`, simulator tests excluded);
  - `ledger_sim` over seeds 1..N with `--faults=none`, `uniform`, `swarm`, `random-arms` and
    `bandit`.
- **Baselines.** The fault modes are baselines for each other: no faults at all, every fault on
  in every seed, swarm (each seed picks its faults), and random arms, which switches faults
  during a run as the bandit does but learns nothing (DESIGN §10). The report gives the bandit's
  median divided by each baseline's, with a bootstrap interval. The unit tests are the baseline for the
  simulator as a whole.
- **Control.** The same seeds with no bug planted must all pass in every mode; the script exits
  1 if any fails.
- **Time-to-find** is counted in simulator events, which do not depend on the machine. A
  campaign runs seeds in order until one fails; the report gives the number of campaigns and
  the median, p90 and max over them. Seconds are a rough conversion at the measured events per
  second of one `ledger_sim` process, while the others run in parallel.
- **Order.** The bandit learns across the runs of a campaign and starts again after each failure,
  so its sweep, and its control's, is one process per bug. The other modes run in chunks.
- **Cost.** 1,036 s with `--jobs=6` on a 16-thread laptop (AMD Ryzen 7 7840HS) that was also doing
  other work, at the default of 10,000 seeds.
- **Output.** `results/time_to_find.md`, `results/time_to_find.json`, and one CSV line per run
  in `results/raw/` (7.4 MB; not committed, since rerunning regenerates it).

## gateway_eval.py: gateway vs no gateway, with scripted bad agents

```sh
python bench/gateway_eval.py                     # 100 tasks, 6 agents, 9 conditions
```

- **What it measures.** Six seeded, deterministic agents (one benign control and five that
  misbehave the way real agents do) pay the same 100 tasks under 9 conditions: no gateway with
  two key schemes, the full gateway, the gateway minus one rule at a time, and the gateway with
  the original spec's key (DESIGN §9.4).
- **Baselines.** "No gateway, fresh key per call" (the naive integration) and "no gateway, key
  from the call" (the original spec's key, without the gateway's checks).
- **Scoring.** Every run starts a fresh `ledger_server` on a fresh directory, kills it at the
  end, and reads the directory back with `ledger_dump`. The score is what the ledger durably
  holds, not what the gateway or the agent believed.
- **Cost.** 33 s on the same laptop.
- **Output.** `results/gateway.md`, `results/gateway.json`.

The scripted agents are deterministic by construction: their numbers show which mechanism
stops which failure, not how often real agents fail.

## llm_eval.py: gateway vs no gateway, with a language model as the agent

```sh
ollama pull qwen3:4b-instruct-2507-q4_K_M        # 2.5 GB; needs a running Ollama server
python bench/llm_eval.py                         # 20 tasks, 4 scenarios, 2 conditions
python bench/llm_eval.py --model=NAME --tasks=5 --scenarios=injection --out=/tmp/llm
```

- **What it measures.** A model reads the user's request and one invoice per line item, and pays
  with a tool. Four scenarios: nothing wrong, a lost reply, an injected invoice and a look-alike
  payee (DESIGN §9.5).
- **Baseline.** "No gateway, fresh key per call", with the same tasks, prompts and tools.
- **Control.** The plain scenario: what the model gets wrong with nothing hostile around it.
- **Scoring.** As in `gateway_eval.py`, from what the ledger durably holds, per task, with 95%
  Wilson intervals.
- **Cost.** $0: the model runs locally and nothing leaves the machine. 1,582 s for the default 160
  conversations on a laptop GPU (RTX 3050, 6 GB).
- **Interruptions.** Each finished cell is saved; `--resume` continues, and `--stop-after=N` stops
  after N cells.
- **Output.** `results/llm.md`, `results/llm.json` and `results/llm_transcripts.jsonl`, with every
  message of every conversation.

A small local model says little about larger ones. Hosted models have not been run.
