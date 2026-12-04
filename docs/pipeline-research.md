# Where the local pipeline fails, and how current agent harnesses handle it

Research note, 2026-11-16. Evidence: every worker transcript in `~/.claude-local-worker/projects` (17 sessions,
302 model turns, 341 tool calls, Nov 13–15, mostly the `tui-game` pipeline and endless runs), plus published
work on coding agents. Scripts used to mine the transcripts are not kept in the repo; numbers below are from them.

## 1. What the logs show

| Measure | Value | What it means |
|---|---|---|
| Wall time inside model turns | **12.1 h** for 302 turns | median turn 79 s, slowest 10% over 5 min |
| Latency vs context size | 70 s at <20K tokens, ~100 s at 40–100K | context length is **not** the bottleneck |
| Share of generated text that was hidden reasoning | **62 %** (361K chars thinking vs 223K visible text + tool arguments) | most generation time goes to thinking |
| Outputs cut off at the 8,192-token cap | **8**, costing **140 min** | all were whole-file `Write`/heredoc rewrites of `main.cpp` (17–30 KB); the truncated JSON was rejected, so the work was lost |
| Tool calls that failed | **52 of 341 (15 %)** | see breakdown below |
| Endless passes that ended `NO_CHANGES_NEEDED` | 9 recorded in `.llm-memory.md` | the loop kept cycling on a finished task |

Failed tool calls, by cause:

| Cause | Count | Origin |
|---|---|---|
| Hook blocked a command (old "no pipes / no `;` chaining" rule) | 12 | **harness** |
| Compound Bash command needed approval (`cmd && echo "exit=$?"`, `sed ... ; grep ...`) | 9 | **harness** (allowlist) |
| Non-zero exit of a test or script the model ran | 14 | normal feedback |
| Truncated tool JSON (output cap) | 10 | output cap + whole-file rewrites |
| `Edit` old_string not found | 4 | editing from memory instead of re-reading |
| Wrong path | 3 | model |

So about **40 % of the failures were caused by the harness itself**, and the single most expensive failure
(truncated whole-file writes) is a harness setting meeting a model habit.

The endless run on `tui-game` also used the *Vulkan* phase set ("Vulkan Validation & Runtime Safety", "Headless
Render Verification") on a console game. Today's detector says `tui-game` is not a Vulkan repo, so this was
fixed between runs, but phases 2–3 produced nothing but `NO_CHANGES_NEEDED` while they ran.

## 2. How this is handled elsewhere

**Edit format.** Whole-file rewrites are the most robust format for weak models in short files, and search/replace
diffs are better for larger models and larger files ([Aider edit formats](https://aider.chat/docs/more/edit-formats.html),
[Aider benchmarks](https://aider.chat/docs/benchmarks.html); [Diff-XYZ, arXiv 2510.12487](https://arxiv.org/html/2510.12487v1)
finds search/replace suits large models but not small ones). A multi-turn study found Gemini Flash with diffs often
used up its retries without applying anything ([arXiv 2510.13859](https://arxiv.org/pdf/2510.13859)). The commercial
answer is "lazy edits + an apply model": the planner writes only the changed region with `// ... existing code ...`
markers and a small model merges it; Relace reports search/replace failure rates above 10 % dropping below 2 %
([Continue + Relace](https://blog.continue.dev/instant-apply-with-relace), [Morph](https://morphllm.com/fast-apply-model);
both vendor numbers).

**Guardrails on edits.** SWE-agent's edit command runs a linter, rejects edits that break syntax and shows the error;
removing its edit tool dropped solve rate from 18 % to 10.3 %
([SWE-agent, arXiv 2405.15793](https://hyper.ai/en/papers/2405.15793)).

**Simple scaffolds.** A 100-line bash-only agent scores >70 % on SWE-bench Verified with strong models
([mini-swe-agent](https://pypi.org/project/mini-swe-agent/)). Agentless, a fixed localize → repair → validate
pipeline with no autonomous tool choice, beat contemporary open agents on SWE-bench Lite
([arXiv 2407.01489](https://arxiv.org/abs/2407.01489)). Fewer tools and fixed stages help weaker models.

**Thinking budget.** More chain-of-thought gives no gain on most function-calling tasks
([arXiv 2604.02155](https://api.emergentmind.com/papers/2604.02155)); reasoning models overthink simple steps for
hundreds of tokens ([arXiv 2508.13141](https://arxiv.org/html/2508.13141v2)); raising internal thinking alone does
not scale agent performance, while an explicit budget tracker does
([Budget-Aware Tool-Use, arXiv 2511.17006](https://arxiv.org/html/2511.17006v1)). For Qwen-family models, keep
reasoning inside the current tool-call chain and drop it from finished turns
([Qwen3 discussion #1398](https://github.com/QwenLM/Qwen3/discussions/1398),
[Alibaba function calling](https://help.aliyun.com/en/model-studio/qwen-function-calling)).

**Context.** Accuracy degrades with input length even when retrieval is trivial, and similar-but-wrong
"distractor" text hurts most ([Chroma, Context Rot](https://research.trychroma.com/context-rot)). Anthropic's
recommended order is: clear old tool results first (cheap, keeps the call record), then compaction, then
external memory ([context engineering](https://learn-anthropic.pages.dev/en/articles/engineering/effective-context-engineering-for-ai-agents),
[context editing cookbook](https://platform.claude.com/cookbook/tool-use-context-engineering-context-engineering-tools)).
Aider's repo map ranks symbols with PageRank over the definition/reference graph, personalized towards files in
the chat ([pattern write-up](https://www.agentpatterns.ai/context-engineering/repository-map-pattern/)).

**Loops and stop conditions.** OpenHands halts a run after 4 identical action/observation pairs, repeated errors,
or monologues ([stuck detector](https://docs.openhands.dev/sdk/guides/agent-stuck-detector)); it summarises
history with a rolling LLM condenser ([condenser](https://docs.openhands.dev/sdk/arch/condenser.md)).

**False "done".** Premature completion and unverified success claims are a top failure class; flagged runs in one
Qwen3.5 study failed 94 % of the time vs 46 % unflagged ([arXiv 2606.07889](https://arxiv.org/html/2606.07889),
[premature completion pattern](https://agentpatterns.ai/patterns/anti-patterns/premature-completion/)). The fix
that works is an external check, not a better prompt. MAST likewise puts "incorrect/absent verification" and
"premature termination" among its 14 multi-agent failure modes ([arXiv 2503.13657](https://arxiv.org/html/2503.13657v3)).

**Sampling several attempts.** Best-of-N with test-based selection is how open models gain the most on SWE-bench
([R2E-Gym](https://r2e-gym.github.io), [CodeMonkeys, arXiv 2501.14723](https://export.arxiv.org/pdf/2501.14723)).
At ~11 tokens/s on one iGPU it would multiply hours of runtime, so it is listed but not recommended here.

**Quantization.** Sub-4-bit quants are reported to produce more malformed tool calls even with a correct template
([GGUF/Qwen guide](https://bestllmfor.com/guide/gguf-qwen3-tokenizer-guide/)). The model here runs IQ3_XXS, which
makes the "validate before executing" guardrails below more important.

## 3. What to change, ranked by expected payoff

| # | Change | Evidence | Expected effect |
|---|---|---|---|
| 1 | **No whole-file rewrites of existing files**: PreToolUse hook rejects `Write` on an existing file over ~150 lines and `cat > file <<EOF` heredocs, telling the model to use `Edit` | 8 truncations = 140 min; Aider/Diff-XYZ | removes the most expensive failure |
| 2 | **Thinking off by default inside tool loops**; `medium` only for planning stages and after a failed verify; keep the current turn's reasoning, drop earlier turns' | 62 % of output was thinking; BFCL/overthinking papers | largest wall-time cut (estimate 30–50 %, needs measuring) |
| 3 | **Stop harness-made errors**: allow read-only compound commands (`&&`, `;`, `| head`) in the worker allowlist; remove leftovers of the pipe rule from prompts | 21 of 52 errors | ~6 % fewer failed calls, fewer wasted turns |
| 4 | **Lint on edit**: PostToolUse hook runs `g++/clang++ -fsyntax-only` (or `python -m py_compile`) on the edited file and returns the first errors | SWE-agent | catches broken edits one turn earlier |
| 5 | **Verification decides "done"**, not the summary: Stop hook runs `dx verify`, and a stage only counts as done when it exits 0 | premature completion studies | fewer false "all good" stages |
| 6 | **Endless stop rules**: stop after one full cycle where every phase reports `NO_CHANGES_NEEDED`; stuck detector on 3–4 identical tool calls or identical failing verify output | 9 idle passes; OpenHands | stops burning hours on finished work |
| 7 | **Context**: before a session rotates, clear old tool outputs; write the checkpoint from `git diff --stat` + the model's own short summary of decisions | Anthropic, Chroma | fewer resets, better carry-over |
| 8 | **Repo map ranked by references and personalized to `@files`** in the task | Aider repo map | better localization on Shredborne-size repos |
| 9 | **Agentless-style fixed pipeline** for well-specified tasks (localize → one edit pass → verify) instead of a free agent loop | Agentless, mini-swe-agent | fewer turns per small task |

Not recommended now: best-of-N sampling (too slow on this hardware), a separate apply model (needs a second model
in memory; item 1 gets most of the benefit), and multi-agent setups beyond the existing orchestrator → worker
split (MAST shows most failures come from coordination).

## 4. How to measure the effect

Re-run the miner over new transcripts after each change and compare: minutes per completed stage, thinking share,
`max_tokens` stops, failed-call rate split by origin, and `NO_CHANGES_NEEDED` passes per hour. A fixed benchmark
of 5–10 small tasks on `tui-game` and Shredborne (each with a `dx verify` pass/fail result) would make the
comparison independent of what the model says about itself.

## 5. Implemented (2026-11-16): items 1–3

All in `harness/agent.py`; tests in `tools/test_worker_policy.py` (`--replay` re-runs the policy over the recorded
transcripts). An adversarial review (3 reviewers, 2 skeptics per finding) found 13 defects in the first version;
all are fixed and covered by tests.

1. **No whole-file rewrites.** The PreToolUse hook (matcher `Read|Write|Bash`) blocks `Write` over an existing
   file of more than 150 lines or 24 KB (except `.scratch/` and `.llm-*` pipeline files) and blocks real heredocs.
   Prompt rule 5 says the same. A tool call cut off at the output limit now gets a hint not to repeat it.
2. **Thinking per request (effort `medium`).** The effort proxy turns thinking off after a successful tool result
   and keeps it on for a new instruction (including a mid-run `/steer`, which Claude Code wraps in a
   `<system-reminder>`), and after a failed Bash step (exit code, `VERIFY SUMMARY: FAIL`, compiler/CMake/make/pytest
   errors, tracebacks, timeouts, validation issues). Read/Grep output never counts as a failure. `low` stays off,
   `high` stays xhigh (switching would change the system prefix). Decisions go to `logs/think-policy.log`.
   Replay: 76 % of recorded requests followed a successful tool result and produced 77 % of all thinking.
3. **Allowlist.** Read-only helpers (`echo`, `head`, `tail`, `grep`, `sort`, `diff`, ...) written with a space
   before `*`. Rejected after review: `sed -n` (its `w`/`e` commands), `git grep` (`-O` runs a program), `xxd`
   (`-r` writes files).

End-to-end check on a copy of `tui-game` (1,179-line `main.cpp`, "add `--version`, build, run"): 2.9 min, 4 turns,
one 6-line `Edit`, the compound `./main.exe --version && echo "exit=$?"` ran without an approval error, and after
the cold first request the prompt cache was reused (366, 426 and 110 new tokens per request, `f_keep` 0.96–1.0)
while thinking switched from on to off. One small task is not a benchmark; compare minutes per stage on the next
real pipeline runs.

## 6. Implemented (2026-11-16): items 4–8

| # | Change | Where |
|---|---|---|
| 4 | **Syntax check after each edit** (PostToolUse hook): Python via `compile()`; loose C/C++ (no build system, no C++20 modules, not a fragment that another file `#include`s) via `gcc`/`g++ -fsyntax-only`. Missing `<system>` headers are not blamed on the edit. | `agent.py` hook template |
| 5 | **Verification decides "done"**: the TUI runs `dx verify` after a step that changed code and fails the step only on PASS → FAIL (baseline taken once per tree). A failed pipeline stage becomes a `WIP (verify failed)` commit plus a front-queued fix task; endless steps are rolled back and count as no-op passes. `dx verify` now compile-checks projects without a build system. | `tui.py`, `dx.py` |
| 6 | **Stop rules**: stuck detector per assistant message (same failing step or same meaningful error 3× → nudge, 5× → stop, exit 3); identical *successful* steps only get a nudge. Endless mode waits for a new task or a source change after a clean sweep instead of re-sweeping every 30 s. | `agent.py`, `tui.py` |
| 7 | **Checkpoint**: "Changes since the goal started" from `git diff --stat` against the commit where `/pipeline` began; repeated endless/stage entries de-duplicated. | `context_tools.py`, `tui.py` |
| 8 | **Repo map focused on the task**: files named in the goal or your task, or defining identifiers it mentions, are listed first, then their direct neighbours. Effort keywords match whole words and their inflections. | `context_tools.py`, `agent.py` |

Clearing old tool outputs from the conversation (the first half of item 7 in section 3) was **not** implemented:
every clearing step changes the prompt prefix, so llama.cpp has to re-read the conversation from that point
(minutes at ~75–90 tokens/s), and section 1 showed context length is not what makes turns slow here.

An adversarial review (4 reviewers, 2 skeptics per finding, with claude.exe 2.1.325 driven against a mock API)
confirmed 22 defects in the first version; all are fixed. The most important one predates this work: claude.exe
folds a message sent mid-turn (`/steer`, and the new stuck nudge) into the running turn and emits no extra
`result`, so the worker waited for one until the 4-hour watchdog. The worker now starts claude.exe with
`--replay-user-messages` (every stdin message is acknowledged when it is consumed) and `--include-hook-events`
(lint failures become visible in the stream).

Tests: `tools/test_pipeline_fixes.py` (unit), `tools/test_worker_stream.py` (real claude.exe through the worker and
the effort proxy against a scripted mock API: steer, nudge-and-recover, stuck stop, parallel calls, lint loop,
thinking policy; restoring the old steer logic makes it fail with the 90 s watchdog timeout).

## 7. Decision: no path alias for the working directory (2026-11-16)

Question: replace the long working-directory path in the model's context with a short alias such as `workdir`,
translated back by the harness? **No.** Three independent research passes (harness survey, published evidence,
the recorded worker sessions) and two adversarial reviews agree on the core:

- **Nobody does it.** Of 17 harnesses checked (Claude Code, Codex CLI, Aider, OpenHands, SWE-agent,
  mini-swe-agent, Gemini CLI, Qwen Code, Cline, Roo Code, Zed, Copilot Chat, OpenCode, Continue, Goose, Amazon Q,
  Serena), none rewrites real paths to an alias. Short paths come from a real short location
  ([OpenHands `/workspace`](https://docs.openhands.dev/openhands/usage/v0/runtimes/V0_local), SWE-bench `/testbed`),
  from paths relative to a root that cannot move ([Aider](https://github.com/Aider-AI/aider/blob/main/aider/coders/base_coder.py),
  [Codex](https://github.com/openai/codex/blob/main/codex-rs/apply-patch/src/parser.rs)), or from the real folder name as
  prefix ([Zed](https://github.com/zed-industries/zed/blob/main/crates/agent/src/tools/read_file_tool.rs)).
- **The only aliasing experiment lost accuracy.** A [TU Wien thesis (2025)](https://repositum.tuwien.at/bitstream/20.500.12708/224666/1/Hrubec%20Nicolas%20-%202025%20-%20Reducing%20Token%20Usage%20of%20Software%20Engineering%20Agents.pdf)
  replaced folder names with integers in a SWE-bench file-ranking prompt: target-file recall fell from 90.6 % to
  80.4 %; integer sub-paths were no better than a plain tree listing.
- **Absolute paths exist for a reason.** Anthropic's SWE-bench agent broke on relative paths after a `cd`; requiring
  absolute paths fixed it ([post](https://www.anthropic.com/engineering/swe-bench-sonnet)). Gemini CLI went through the
  same cycle ([PR 1057](https://github.com/google-gemini/gemini-cli/pull/1057)). Qwen Code, the Qwen team's own CLI,
  still rejects relative paths, a hint that Qwen-family models are tuned on absolute ones (inference).
- **Your sessions show no orientation problem**: 31 distinct absolute paths, no typos, no wrong roots, no `cd`
  confusion. Long paths cost at most ~0.9 % of generated tokens (repo path) — less in time, since speculative
  decoding copies strings already in context. An alias would add a second spelling of every path on top of the
  three this setup already has (`C:\…`, `C:/…`, `/c/…`), the pattern behind Claude Code's
  [multi-spelling bugs](https://github.com/anthropics/claude-code/issues/58772).

What was done instead (all real strings, nothing translated):

1. **`dx` instead of `python -I "C:\…\harness\dx.py"`** (2 vs ~23 tokens per call, ~0.8 % of output, one spelling
   everywhere). A POSIX shim is generated into the worker's own `bin` folder and put on the worker's PATH only, so it
   never leaks into WSL, where it would run the Windows harness under Linux.
2. **Subprocess rule** (system prompt rule 4): start programs by absolute path. Claude Code sets
   `NoDefaultCurrentDirectoryInExePath=1`, so a bare `main.exe` in a Python `subprocess` call fails with WinError 2
   although the file exists — the only costly path failure in the recorded sessions (5 times, 16 extra turns, ~17 min).
   `./main.exe` is not a fix: it resolves against the calling process's folder and ignores `cwd=` (tested).
3. **`CLAUDE_BASH_MAINTAIN_PROJECT_WORKING_DIR=1`**: claude.exe 2.1.325 already returns the shell to the repo root
   after a `cd`, but then adds a "Shell cwd was reset …" note to the result; with the setting it does so silently and the
   Bash tool description is shorter.

Not done: relative file paths for Read/Edit/Write. Claude Code accepts them (it resolves against the working
folder), and one reviewer measured ~0.9 % output savings, but it means rewriting Claude Code's own tool descriptions
in the proxy, it is untested on this model, and the Qwen evidence above points the other way. Revisit only with an
A/B run. WSL repos (UNC paths, ~17–27 tokens) have no recorded worker sessions yet; measure there first.
Tests: `tools/test_worker_stream.py` scenarios `dx` and `cwd` (real claude.exe against the mock API; test repos live
outside `%TEMP%`, because Git Bash calls `%TEMP%` `/tmp` and Claude Code then adds the reset note to every result).
