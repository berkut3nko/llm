# Harness review and roadmap

2026-11-17. Follows [pipeline-research.md](pipeline-research.md), whose items 1-8 are implemented. Inputs: the harness
source, the worker transcripts and server log recorded after those fixes, and two web research passes.
Research numbers are quoted from the sources as the research passes reported them. I did not re-open every page, so
check a source before a decision depends on its number.

## 1. Where the harness stands

### What works (measured on 10 worker sessions, Nov 16-17: 102 tool calls, 157 min)

| Measure | Before (Nov 13-15) | Now | Note |
|---|---|---|---|
| Outputs cut off at the token cap | 8 (140 min lost) | **0** | the whole-file rewrite block works |
| Failed tool calls | 15 % | 19 % (19 of 102) | 8 are normal build failures; 8 came from the WSL share and are fixed since (commit `b07340e`) |
| Failed calls caused by the harness, after the WSL fix | about 6 % | **about 3 %** (3 of 102) | 1 `web_tools.py` traceback, 1 blocked `curl`, 1 compound `ls` |
| Prompt cache reuse (`f_keep` >= 0.95) | not measured | **41 of 42 requests** | the stable prefix holds |
| Share of generated text that is hidden reasoning | 62 % | **71 %** | see gap 2 |

### Gaps found in this review

1. **No fixed benchmark.** Every number above comes from different tasks on different repos. The transcript miner
   is not in the repo. No change can be compared with the previous state.
2. **Effort `high` always thinks at `xhigh`.** The largest session (106 model turns, 114 min, a C# repo) ran at
   `high`. The thinking policy from `medium` does not apply there, so thinking is still most of the output.
3. **The acceptance contract is self-graded.** The worker writes `.llm-contract.json` in stage 1 and sets
   `"passed": true` in stage 4. `_verify_contract_gate` only reads the flag. The TUI never runs a `verify_cmd`.
4. **"Done" depends on one visible oracle.** `dx verify` decides, and the worker can see and run the same check.
5. **No learning between runs.** `.llm-memory.md` is a checkpoint of one goal. A lesson from one run (a build
   quirk, a wrong path, a failed approach) is lost when the goal ends.
6. **One system prompt for every repo.** It says "C++/Vulkan engineering worker" and lists `dx gen`, `dx win` and
   `dx docx` on a C# plugin repo. Repo-specific build commands come from nowhere.
7. **The worker reads much more than it edits.** 50 Read/Grep/Glob calls for 12 edits, and tool results total
   276K characters (about 13 min of prompt reading). The repo map is the only localization aid.
8. **The machine move is not prepared.** Detached launches, the window tools and the installer are Windows code.
   The 285H with the Linux `xe` driver has an open crash report for this model class (section 2, item B1).
9. **Size.** `agent.py` (1,729 lines) holds the proxy, the policy, the hook template as a string, and the worker.
   `tui.py` has 1,678 lines. Both are hard to test in parts.
10. **Small defects.** `web_tools.py fetch` ends with a traceback on a failed download. `effort=high` on resume
    changes the prefix.

## 2. What public work shows

### A. Harness

| # | Finding | Number | Source |
|---|---|---|---|
| A1 | A strong model that directs a weak worker matches a strong single agent. Planning adds much more than review. | strong manager + weak worker 62 %, strong alone 60 %, weak alone 44 %; planning about +11 points, review-only loop about +2 | [arXiv 2603.26458](https://arxiv.org/abs/2603.26458), preprint, 200 SWE-bench Lite tasks |
| A2 | Give the worker a map of which tests cover the changed code. Do not tell it to "do TDD". | regressions 6.08 % to 1.82 % with a test-impact map; generic TDD instructions raised them to 9.94 % (Qwen3-Coder 30B, Qwen3.5-35B-A3B) | [TDAD, arXiv 2603.17973](https://arxiv.org/abs/2603.17973), preprint |
| A3 | Judge the work from the transcript, not from the final report. | agents skipped assigned files in 67.9 % of runs; 80.4 % of those reports were misleading | [arXiv 2609.20812](https://arxiv.org/abs/2609.20812), preprint, frontier models |
| A4 | An agent that sees the test oracle builds to it. Keep part of the check hidden. | 7 of 12 runs scored 221-222 of 222 with a dead or missing subsystem; a prompt rule did not prevent it | [arXiv 2606.28430](https://arxiv.org/abs/2606.28430), preprint, 1 task |
| A5 | Context files (AGENTS.md, CLAUDE.md) help only when a person writes them and they are short. | generated files: no gain, 20-23 % more cost; developer-written: +2.4 % average; Qwen Code + Qwen3-30b-coder 45.7 % to 53.6 % | [arXiv 2602.11988](https://arxiv.org/abs/2602.11988), preprint |
| A6 | Memory as a list of short bullets with helpful and harmful counters, merged by code. Never let the model rewrite the whole memory. | +14.8 points (42.4 % to 57.2 %); a full rewrite collapsed 18,282 tokens to 122 and scored below the no-memory baseline | [ACE, arXiv 2510.04618](https://arxiv.org/abs/2510.04618), not a coding benchmark |
| A7 | Structured code search helps small models find the place to edit. One hop is enough. | +17-21 points over grep-only at 1.7-4B, +4-5 at 32B; localization only | [arXiv 2610.33958](https://deeplearn.org/arxiv/856072/how-do-small-coding-agents-use-code-graphs-and-embeddings), preprint |
| A8 | Rule-based removal of tool output is the most efficient context strategy. A planning scaffold raises accuracy for weak models. | no effect sizes in the abstract | [arXiv 2609.20804](https://arxiv.org/abs/2609.20804), preprint |
| A9 | Benchmark infrastructure alone moves scores. Do not trust small differences. | resource limits moved Terminal-Bench 2.0 by 6 points; be skeptical below 3 points | [Anthropic, infrastructure noise](https://www.anthropic.com/engineering/infrastructure-noise), vendor |
| A10 | Hash-anchored edits cut output tokens. Accuracy against search/replace is mixed. | -17 % to -61 % output tokens; -8.3 to +11.3 points over 16 models | [The Harness Problem](https://stencil.so/blog/the-harness-problem), the tool author's own benchmark |

Weak or contradicted: LSP tools cost 6-118 % more tokens on localization ([arXiv 2608.13568](https://arxiv.org/abs/2608.13568));
learned skill banks need RL training; sub-agents with clean contexts gain +2.1 points
([SWE-Edit, arXiv 2604.26102](https://arxiv.org/abs/2604.26102)) but evict the single KV cache slot here.

### B. Serving

| # | Finding | Number | Source |
|---|---|---|---|
| B1 | **Risk for the move:** Arrow Lake 285H + Linux `xe` driver + MoE model on Vulkan crashes with `vk::DeviceLostError`. | workarounds reported by users: a longer `xe` job timeout, or the `i915` driver; no fix merged | [llama.cpp issue 19327](https://github.com/ggml-org/llama.cpp/issues/19327), community reports |
| B2 | A context-checkpoint bug makes hybrid Qwen models re-read the whole prompt. A fix is open. | a 22.8k-token resend went from about 96 s to a 4-token cache hit | [llama.cpp PR 25592](https://github.com/ggml-org/llama.cpp/pull/25592), unmerged, user numbers |
| B3 | Claude Code's billing header changes on each request and breaks prefix reuse. llama.cpp neutralizes it since build b8906. | 18,577 of 60k+ tokens reused before the fix | [release b8906](https://newreleases.io/project/github/ggml-org/llama.cpp/release/b8906), merged |
| B4 | Vulkan is the right backend for a large MoE model on an Intel iGPU. | Panther Lake Xe3: Vulkan 341 prompt / 16.4 output t/s; SYCL 167-213 / 17.5-18.5; OpenVINO backend crashed | [llama.cpp discussion 23313](https://github.com/ggml-org/llama.cpp/discussions/23313), one benchmarker |
| B5 | IQ3_XXS loses little on tool calls at short context and more at long context. KV cache precision does not change tool accuracy. | long context: IQ3_XXS 136.6, Q4_K_M 140.4 of 168; KV f16 144.8, q8_0 144.7 | [tool-eval-bench report](https://prismix.dev/news/5e791f421aa5), noisy by the author's own note |
| B6 | KV cache `q8_0` can slow generation on some setups. | about 35 to 12 t/s on Qwen3.6 on an M1 Max | [local-LLM notes](https://pchalasani.github.io/claude-code-tools/integrations/local-llms/), community, other hardware |
| B7 | The server has a hard reasoning cap and newer drafter modes. | `--reasoning-budget N`; `--spec-type draft-dflash2`, `draft-dspark`, `ngram-map-k4v`; `--lookup-cache-static` | [server README](https://raw.githubusercontent.com/ggml-org/llama.cpp/master/tools/server/README.md), [speculative.md](https://raw.githubusercontent.com/ggml-org/llama.cpp/master/docs/speculative.md) |
| B8 | A parser-side recovery for this model family raises correctly parsed tool calls. A complete call inside an unclosed think block stops the loop. | 92.9 % to 98.3 % over 1,462 turns; the stop occurs in about 1 of 100 replies | [Qwen3.8-Flash-Next quickstart](https://glukhov.org/llm-hosting/strata/strata-qwen3-8-flash-next-quickstart/), blog |
| B9 | Some Claude Code tool schemas make the tool grammar fail with HTTP 400. | workaround: disallow the tool | [llama.cpp issue 25923](https://github.com/ggml-org/llama.cpp/issues/25923) |

Not found: a controlled result for a smaller model at higher precision against a larger model at 3 bits, a Vulkan
iGPU sweep of `-ub`, and Linux against Windows driver speed for this workload.

## 3. Roadmap

Each item names its evidence (G = gap in section 1, A/B = section 2). Order is by payoff per day of work.

### Phase 0: measure first (before the move, 1-2 days)

| # | Item | Evidence | Done when |
|---|---|---|---|
| 0.1 | `tools/worker_stats.py`: the transcript miner, kept in the repo. Output: minutes per stage, thinking share, failed calls by origin, cache reuse, read-to-edit ratio. | G1 | one command prints the table in section 1 |
| 0.2 | `tools/bench_tasks/`: 8-10 fixed tasks on copies of `tui-game`, Shredborne and one Python repo. Each task has a hidden check script that the worker cannot see. Report pass count, minutes and turns. Run each configuration 2 times. | G1, A4, A9 | a baseline run is recorded; a difference of 1 task counts as noise |
| 0.3 | Run the baseline on the 356H now. The same suite then measures the 285H and Linux. | G8 | numbers stored with the commit hash |

### Phase 1: cheap fixes with direct evidence (2-3 days)

| # | Item | Evidence | Done when |
|---|---|---|---|
| 1.1 | **The TUI runs the contract.** After stage 4 it runs each `verify_cmd` itself and sets `passed` from the exit code. The worker's flag is ignored. | G3, A3 | a contract with a false `passed: true` fails the gate in a test |
| 1.2 | **Thinking policy for `high`.** Think at `xhigh` for the first request and after a failed step. Use the `medium` rules for the rest. Measure the cost of the template switch first; if it re-reads the prompt, cap with `--reasoning-budget` instead. | G2, B7 | thinking share at `high` falls below 50 % with no lost bench task |
| 1.3 | **Stop on a tool call inside an unclosed think block.** Detect it in the effort proxy and return the call as a normal tool call. | B8 | replay over recorded turns shows 0 lost calls |
| 1.4 | **Per-repo context file.** The TUI loads `<repo>/.llm-worker.md` (written by you, at most 30 lines: build command, test command, layout, traps) after the static prefix. The harness never generates it. The static prefix loses "C++/Vulkan"; the asset and window tool lines go to a section that is added only for repos that use them. | G6, A5 | the C# repo session starts with its real build command |
| 1.5 | Fix `web_tools.py fetch` to print one error line. Add a KV `f16` against `q8_0` bench at 32K and 128K context. | G10, B5, B6 | bench table in the README |

### Status (2026-11-17)

| # | State | Evidence |
|---|---|---|
| 0.1 | done: `tools/worker_stats.py` | reproduces section 1 (72 % thinking, 19 of 103 calls failed) |
| 0.2 | done: `tools/agent_bench.py`, 10 tasks in `tools/bench_tasks/` (5 Python, 3 C++, 2 tui-game, 1 of them in WSL) | `self-test`: every check fails on its fixture and passes on its reference solution |
| 0.3 | done: 20 of 20 passed, 204 min in total, 8.5 min and 9 turns per task at the median, 31 % thinking, 9.6 % failed tool calls (8 caused by the harness) | the suite is too easy to show a better pass rate; until it has harder tasks, compare minutes and turns only |
| 1.1 | done | `test_pipeline_fixes.py` `test_contract_gate`: a criterion marked passed whose command fails is recorded as failed, and a fix task is queued |
| 1.2 | done, without `--reasoning-budget`: the patched chat template keeps the xhigh system text when one request turns thinking off | `tools/test_template_prefix.py`: the old template gives a different system prefix for `high` with thinking off, the new one the same prefix for every effort |
| 1.3 | skipped | 0 of 954 recorded assistant messages hold a tool call as text |
| 1.4 | done: `.llm-worker.md`, asset-generator line only for repos with `assets/` | prompt test in this session |
| 1.5 | `web_tools` fixed; KV bench waits for a free LLM | a 404 and a DNS failure now print one line |

Found while building Phase 0, fixed before the baseline: `llm agent` crashed on its first banner line when stdout
was a file (cp1251); `dx verify` failed every Python repo when pytest was missing (now installed on Windows, and
`unittest` is the fallback in WSL).

RAM, measured on the 356H: an idle ComfyUI held 47.5 GB, and system commit was 128.7 GB of a 131.2 GB limit. `dx gen`
now starts ComfyUI on demand, unloads its models when its queue is empty, and `dx gen stop` ends it: commit 80.2 GB.
llama-server holds 59 GB, of which up to 8 GB is the host prompt cache (`--cache-ram 8192`, entries of 1-6.4 GB);
a smaller cache is a speed trade-off, to be measured with the bench.

### Phase 2: the machine move (week of 2026-11-23)

| # | Item | Evidence | Done when |
|---|---|---|---|
| 2.1 | **Test the `xe` driver first.** Run `llm validate` on the 285H before anything else. On `DeviceLostError`, raise the `xe` job timeout; if that fails, boot with `i915`. | B1 | a 1-hour soak passes |
| 2.2 | Update llama.cpp and re-test: confirm the billing-header fix is in the build, test PR 25592 if it is merged, and bench `draft-dflash2` and `draft-dspark` against the current drafter. | B2, B3, B7 | README speed table for the new machine |
| 2.3 | Platform layer: one module for detached launch (systemd user units on Linux), autostart and window tools. No Windows calls outside it. | G8 | `llm start`, `llm tui` and the test suite pass on Arch |
| 2.4 | Re-run the bench suite and compare with the Phase 0 baseline. | 0.3 | table in this file |

### Phase 3: better direction and better checks (1-2 weeks)

| # | Item | Evidence | Done when |
|---|---|---|---|
| 3.1 | **Cloud plan, local execution.** `/pipeline --plan-file`: a cloud session writes the plan and the contract (files to touch, steps, `verify_cmd` per criterion); the local stages 2-4 run it. The `local-worker` skill produces this format. Cloud review stays optional. | A1 | bench tasks with a cloud plan against tasks with a local plan |
| 3.2 | **Test-impact hint.** `dx tests-for <file>` lists the tests that reference the symbols of a file (from the repo map index). The stage 2 prompt adds this list for the focus files. | A2 | fewer PASS to FAIL verify results on the bench |
| 3.3 | **Coverage check from the transcript.** After a stage, the TUI compares the files named in the plan with the files the worker read or edited. Missing files become a follow-up task. | A3 | a stage that skips a planned file is reported |
| 3.4 | **Hidden checks for pipeline goals.** The plan can hold checks that only the TUI runs after stage 4 (a probe script, a render inspection). The worker does not see them. | G4, A4 | a stub implementation fails the gate on a bench task |
| 3.5 | **Lessons file.** `.llm-lessons.md` per repo: one-line bullets with helpful and harmful counters. The TUI adds a bullet from a fixed set of events (stuck stop, verify fixed after N tries, wrong path). Merge and removal are code, not model output. At most 25 bullets enter the prompt. | G5, A6 | repeated failures of one kind fall on the bench |

### Phase 4: only if the bench shows the need

| # | Item | Evidence | Condition |
|---|---|---|---|
| 4.1 | `dx refs <symbol>`: definition plus direct callers in one call, from the existing index. | G7, A7 | read-to-edit ratio stays above 4 after Phase 3 |
| 4.2 | Shorter tool output at write time: `dx` commands cap their own output and store the full text in `.scratch/`. | G7, A8 | tool results stay above 10 % of wall time |
| 4.3 | Hash-anchored edit tool. | A10 | `Edit` "not found" errors exceed 5 % of edits; today they are 0 |
| 4.4 | Split `agent.py` into proxy, policy, hooks (a real file, not a string) and worker. | G9 | before the next large change to the worker |
| 4.5 | Compare a smaller model at Q5-Q6 with the current model on the bench suite. | B5, no public evidence | after the move, when a candidate model fits in memory with the generators |
| 4.6 | **Classify prompt-cache misses in the effort proxy** (jcode `kv_cache_monitor`): keep a signature of the system text, the tools and each message per request, and name the first change (system, tools, message N) when llama-server re-reads more than 1,024 tokens. | J3 | requests with `f_keep` below 0.95 exceed 5 % |
| 4.7 | **Destructive-command gate by blast radius** (jcode `command-risk`): for WSL repos, where the worker runs without an allowlist, assess each `rm`/`mv`/`git` target against the repo instead of matching command strings; deny targets outside the repo, ask for a written justification inside it. | J4 | before the worker runs unattended on WSL repos |
| 4.8 | **Classify how each worker run stopped** (jcode turn-stop diagnostics): normal, turn limit, output limit, failure, or unknown (no result event); "unknown" is never counted as success. Record it in the bench results. | J5 | with the next change to the worker report |
| 4.9 | **Direct agent loop instead of `claude.exe`** (experiment). Run the bench suite with a worker that talks to llama-server itself, against the baseline. Two candidates: jcode with its OpenAI-compatible profile, and a minimal loop of our own (mini-swe-agent style: Read, Edit, Bash, the same hooks and `dx`). Possible gains: about 5-6K fewer system and tool-schema tokens per new session, thinking and prompt-cache control per request without the proxy, grammar-constrained tool calls, no WSL "sensitive file" bypass, `-p` limits or Git Bash path rewriting, and about 330 MB less worker RAM. Risk: Claude Code's tool handling (edit matching, permission checks, output truncation) is well tested, and ours is not. | section 4 of this file | after the Phase 1 bench, while the baseline numbers are fresh; adopt only with at least the same pass count and fewer minutes |

## 4. Rewriting the harness in C/C++? (2026-11-17)

**No.** The harness is 18,600 lines of Python with the standard library only; numpy and Pillow are used by three asset
tools, and PyTorch only by the voice tool. Its own cost is small:

| | Python now | C/C++ estimate | Share of the whole |
|---|---|---|---|
| Worker hook per tool call (2 per call) | 90 ms | about 5 ms | about 0.2 % of a median 79 s model turn |
| `dx` command start | 115 ms | about 5 ms | the same order |
| Harness processes RAM | about 70 MB in total | about 10 MB | 0.1 % next to llama-server's 58 GB |

A rewrite would cost months (about 2-3 times the code, plus C++ libraries for HTTP and TLS, JSON, regex and zip/XML)
and change none of the real costs: model turns, thinking, ComfyUI's RAM and `claude.exe`. The generators (ComfyUI,
Qwen3-TTS) run on PyTorch and have no C++ path for our models; llama.cpp is C++ already. Worth porting only where it
removes a dependency: `glb2vox` (numpy, Pillow) could move into Shredborne's own C++ code. The one change with a real
expected gain, replacing `claude.exe` as the worker's agent loop, does not depend on the language: item 4.9.

## 5. Review of jcode (2026-11-17)

[jcode](https://github.com/1jehuang/jcode) (MIT, Rust, about 21,800 stars) is a multi-agent harness for cloud models.
Most of it targets many parallel sessions on cloud providers (swarm messaging, account routing, mobile clients),
which does not apply to one local model on one KV slot. The parts below were checked against our own transcripts.

| # | jcode solution | Our evidence | Decision |
|---|---|---|---|
| J1 | `agentgrep`: return file structure (symbols with line ranges) instead of whole files | 11 whole-file Reads over 8K characters held 45 % of all Read output; the largest (51K characters, about 4 minutes of prompt reading) was a C# file, and our outline gate covered only C/C++/Python/shaders | **done**: the gate and the repo map now cover C#, Java, Kotlin, TypeScript, JavaScript, Go, Rust and Swift (the C++ scanner finds their symbols; 855-line C# file: 30 symbols) |
| J2 | `agentgrep` trims output by what the agent has already seen, weighted by recency and file changes | 1 of 134 recorded Reads repeated an unchanged range | not planned: nothing to gain here |
| J3 | KV cache monitor: classify each cache miss by its cause | 41 of 42 logged requests reused at least 95 % of the prefix | 4.6, conditional |
| J4 | Command risk: blast-radius assessment, a justification field that a blind retry cannot fill, catastrophic targets denied | WSL repos run in `bypassPermissions` with a string deny list | 4.7 |
| J5 | A turn that ends without completion evidence is "unknown", not "normal" | the bench records only the worker exit code | 4.8 |
| J6 | Bounded automatic continuation: 3 attempts, reset when the open work changes | our contract gate allows 2 fix tasks | matches; no change |
| J7 | Benchmark campaigns refuse to mix runs with different settings | `agent_bench show` compared any two files | **done**: `show` warns when profile, host, platform, effort or repeat count differ |
| J8 | Memory recall injected only at a fresh user turn, at most 5 entries, never padded; exact duplicates reinforce an entry | — | design input for 3.5 (lessons file): add lessons only at session start, so the prompt prefix stays stable |
| J9 | Small base prompt (about 1 KB) plus per-project overlay files | — | matches 1.4 (`.llm-worker.md`) |

Not adopted: remote memory relevance scoring (sends memories to a cloud service; this harness is offline), swarm
file-change notifications and automatic backgrounding of slow tools (one model, one request at a time).

## 6. Not planned

- **Sub-agents with clean contexts.** One KV slot: each sub-agent evicts the main cache.
- **LSP tools.** Measured as more expensive than grep for localization.
- **Generated context files and model-rewritten memory.** Both measured as harmful or neutral.
- **OpenVINO GenAI serving.** Faster on Intel's own numbers, but text-only and with no prefix cache.
- **Best-of-N, an apply model, path aliases in the model's context, clearing old tool results.** Rejected earlier;
  nothing new changes that.
- **Claude Code's Code Mode for the worker** (one `REPL` tool; the model writes JavaScript that calls the other tools
  as functions). It cannot be turned on for the worker: it needs a Claude model on the Anthropic API directly (no
  custom `ANTHROPIC_BASE_URL`), an interactive terminal session (not `-p`), and feature-flag fetching (the worker sets
  `DISABLE_TELEMETRY`). Our own version would gain little: in 528 recorded worker turns with tool calls, 18 % already
  send several calls at once, and only 58 turns are runs of read-only steps that one script could merge (about 11 %).
  Scripts that chain steps are already possible with `.scratch/*.py` (prompt rule 4).
