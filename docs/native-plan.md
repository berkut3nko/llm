# Native harness: one executable and the model weights

2026-11-17. Target: the whole local harness is one native program (`llm`) plus the model files. No Python, no local
HTTP server, no listening port, no web framework, no instruction files that the product needs in order to work.
It installs as a package on Arch Linux and as one folder on Windows.

## 1. Why, and what it does not fix

The reason is deployment and simplicity, not speed. Measured on 2026-11-17: the Python harness costs about 0.2 % of
the worker's time and 0.1 % of the RAM (see [harness-roadmap.md](harness-roadmap.md), section 4). Model turns stay as
slow as they are. What changes:

- **One thing to install and run.** Today: Python 3.14, 4 llama.cpp builds (0.97 GB), Claude Code (`claude.exe`,
  354 MB RAM per worker), Git Bash, PowerShell launch tricks, a proxy on a local port, `llama-server` on port 8080.
- **The agent loop becomes ours.** No Claude Code system prompt and tool schemas (about 5-6K tokens per new session),
  no WSL "sensitive file" bypass, no `-p` limits, no Git Bash path rewriting, thinking and the prompt cache under
  direct control.
- **Conventions become product.** Every rule the worker needs is code or a short, compiled-in prompt line with a
  benchmark task that covers it. Nothing depends on a project's `CLAUDE.md`.

## 1a. The user's path: install, pick a model, work

No preset scripts, no profiles to edit. The whole setup is:

1. Install the release (Arch package, or the Windows folder).
2. Start `llm`. The first run detects the hardware (GPU, shared memory, RAM) and suggests the models that fit, with
   their size, speed on this machine class and license. It downloads the chosen one with checksums and resume.
3. It loads the model with settings chosen from the hardware (context, KV type, drafter), not from a profile file.
4. It asks once which risky tool actions the agent may do on its own: shell commands, `git push`, `git merge`,
   deleting files (`rm -r`) and so on. The answer is saved, can be changed with one command, and every other
   action keeps its built-in safe default.
5. The TUI is ready.

## 2. What goes, what stays

| Today | Target |
|---|---|
| `llama-server` process, HTTP on 127.0.0.1:8080, OpenAI/Anthropic API | **libllama + llama.cpp `common` linked in.** `common` already has chat templates (jinja), tool-call parsing, JSON-schema grammars, reasoning budget, sampling and speculative decoding (DFlash, n-gram), so the server's job is a loop we write for one sequence |
| Effort proxy on a local port | gone: thinking is set per request in-process |
| `claude.exe` (Claude Code) as the worker's agent loop | **own agent loop** with built-in tools: read, edit, write, find, grep, shell |
| Worker hooks as Python scripts, run twice per tool call | policies in code (no whole-file rewrite, no heredoc, large-file outline, syntax check after edit) |
| Python TUI (`tui.py`, `lineedit.py`) | native TUI on plain ANSI, the same keys and commands (GUIDE section 14) |
| `dx` (Python) | built-in commands: verify, slice, map, probe, shader; screen and window tools per OS |
| `web_tools.py` | built-in, on the system `libcurl` (HTTPS); optional at build time |
| `detach.py` (WMI), supervisor, Windows autostart | one model owner process; a systemd user unit on Arch; nothing on Windows beyond the program |
| `docx_tool.py` | optional module (needs a zip writer); dropped if not used |
| `CLAUDE.md`, skills, long prompts | compiled-in system prompt (target under 1,500 tokens, no persona text) + optional `<repo>/.llm-worker.md` (at most 3,000 characters, written by the user) |
| ComfyUI, Qwen3-TTS (PyTorch, 108 GB of models) | **not in the binary**; see section 5 |

**Dependencies of the binary:** llama.cpp and ggml (pinned, built with it; they bring their own JSON and jinja
code), the system Vulkan loader, the C/C++ runtime, and optionally `libcurl`. On Arch: `vulkan-icd-loader`,
`vulkan-intel` (Mesa ANV) and `curl` are ordinary packages.

## 3. Architecture

```
llm (one executable, C++20)
  core/    model host: load (direct I/O), one KV sequence, prompt cache state save/restore,
           chat template, tool-call parsing, speculative decoding, reasoning on/off per step
  agent/   loop, built-in tools, policies, stop rules (stuck detector), checkpoints, contract gate
  tui/     line editor, history, @file completion, !shell, /commands, pipeline and endless modes
  tools/   verify, slice, map, probe, shader, screen/window (per OS), web (libcurl)
  ipc/     local socket between instances (no network port)
```

**One model owner.** The weights need about 50 GB; two copies do not fit. The first `llm` process that needs the
model loads it and owns it. Every other `llm` process (a second TUI, `llm agent` started by a cloud orchestrator,
`llm ask`) connects to that owner over a **Unix domain socket** in `$XDG_RUNTIME_DIR` (Windows 10 and later support
`AF_UNIX` too, in `%LOCALAPPDATA%`). No TCP port opens, so nothing on the network can reach it. Requests are served
one at a time, as now (`--parallel 1`).

**Cloud orchestration stays.** The `local-worker` skill keeps calling `llm agent --task-file brief.md --dir REPO`;
only the program behind it changes.

**Prompt as product.** The system prompt is a versioned file in the source tree, compiled in. Each rule in it names
the benchmark task or test that shows it is needed; a rule without one is removed. Project-specific text comes only
from `.llm-worker.md`. Persona lines ("you are a professional engineer") are not used: the evidence is that short,
specific, user-written context helps and generated or generic context does not (arXiv 2602.11988).

## 4. Order of work (each slice is accepted on the benchmark)

| Slice | What | Accepted when |
|---|---|---|
| S1 | **Model host**: `llm ask` (text and image) in-process, with DFlash + n-gram drafting and the prompt cache | generation and prompt speed at least the `llama-server` numbers in the README; RAM not higher; a follow-up request reuses the cached prefix |
| S2 | **Agent loop** headless: `llm agent`, built-in tools and policies (roadmap item 4.9) | on the 10 benchmark tasks: at least the baseline pass count and fewer total minutes |
| S3 | **TUI** with pipeline, endless mode, verify gate and contract gate | the GUIDE section 14 feature list works; `test_pipeline_fixes` cases ported |
| S4 | **Tools**: verify, slice, map, probe, shader, web, screen/window | each has a test; `dx` users (scripts, the cloud skill) moved to `llm` subcommands |
| S5 | **Packaging**: CMake presets, Arch `PKGBUILD`, Windows zip, `llm fetch` for the weights with checksums, a systemd user unit | a clean Arch install runs `llm tui` from the package and the downloaded weights |
| S6 | **Retire the Python harness**; keep only the asset generators (section 5) | nothing in daily use starts Python |

S1 and S2 come first, because they carry the risk and the gain. They fit the move to the Arch machine (week of
2026-11-23): build and measure there, not on the Windows driver.

### S1 status (2026-11-18): accepted

- **Build:** `native/` with llama.cpp b12362 (the `llama-server` build in use), MSYS2 clang64, Vulkan. `llm.exe` is one
  57 MB file; it needs only Windows and the GPU driver's `vulkan-1.dll` (C++ runtime and OpenMP linked in).
- **Speed** (`tools/native_speed.py`, the prompts of `tools/bench.py`, both engines fresh, DFlash + n-gram): the same
  drafts token for token, and the same speed: prose 5.0-5.5 against 5.5-5.9, code 8.0-8.4 against 8.0-8.5, rewrite
  13.7-14.4 against 13.8-14.3 tokens/s. Without OpenMP, plain decode was 17 % slower (5.0 against 6.0), so OpenMP
  stays on.
- **Owner:** `llm ask` starts it in the background and later calls reuse the loaded model; `status` and `stop` work.
  No TCP port.
- **Agent (S2 first run):** `llm agent` passed the `py-stats-bugfix` benchmark task in 4.4 min and 6 turns (Claude Code
  in the baseline: 7.8 and 8.0 min).
- **Fixed on the way:**
  - Windows redirects AppData for programs started from a packaged app (the Claude desktop terminal), and a Unix
    socket there cannot be connected to (WSAEINVAL): llm's folders are under `%USERPROFILE%\.llm` on Windows.
  - The background owner inherited every handle of the process that started it, including its output pipe, so a
    reader of that output waited forever: only the log handle is inherited now.
  - Smart App Control blocked llama.cpp's build helper; the user turned it off on this machine. A Windows release
    needs a code-signing certificate.

### S2 status (2026-11-18): passed, one task to run again

- **Benchmark** (`tools/agent_bench.py`, 10 tasks x 2, profile balanced, Core Ultra 7 356H): `llm agent` passed 19 of
  20 in 82.5 min in total (median 3.5 min and 5.5 turns per task). Claude Code as the worker: 20 of 20 in 204.4 min
  (median 8.5 min and 9.0 turns). Every task was faster, for example `cpp-rename` 7.2 against 22.5 min.
- **The one failure** (`tui-hp-flag`, second run) happened while a second model was loaded by mistake and both were
  stopped by hand. Run that task again before S2 counts as accepted.

### S4 status (2026-11-18): done, Windows search and the Arch screen check open

- `llm verify [REPO] [--preset NAME]`: the same steps and output as `dx verify` (CMake presets, plain CMake, colcon on
  Linux, pytest with a unittest fallback, a compile check of loose C/C++ sources, shader stages with glslc or
  glslangValidator), the same `VERIFY SUMMARY` line, the same `.scratch/.last_verify_ok` stamp. On Windows it puts the
  MSYS2 toolchain of the repository's CMake cache on PATH, as `dx` does.
- `llm probe EXE [--stdin "1\nq\n"] [--timeout S]`: scripted stdin through `proc::run` (new: an optional input, then
  end of file), exit code, output tail, and the box-width layout check.
- `llm contract [check]`: shows `.llm-contract.json`; `check` runs every `verify_cmd` at the repository root, sets
  `passed` and `checked_by: harness`, writes the file back, and says which criteria the worker had marked passed but
  fail.
- Test: `tools/test_native_check.py`. WSL repositories are not routed: on Linux every repository is local.
- `llm map`, `llm slice`, `llm shader`, `llm repos`, `llm web search|fetch|lib` followed. `map` and `slice` give the
  same output as the Python harness, byte for byte (`tools/test_native_parity.py`: 4 repositories, 0 differences).
  `verify` gives the same verdict on Shredborne (build, 710 tests, 13 shader stages: PASS).
- Fixed in both while comparing: a git submodule was one entry in the file list, so Shredborne's map had 3 files
  and no engine code, and engine edits did not count as source changes. Each submodule is now listed with its own
  files. The Python shader check on Windows now uses glslc with the include folders, as on WSL.
- Window commands (2026-11-18): `llm shot`, `llm win`, `llm launch`, `llm render`, `llm perf` and `llm x`, with the same
  options and output as their `dx` versions. `screen.h` is the API; `screen_win.cpp` is the Win32 backend (a port of
  `screen.py`, UI Automation through the same PowerShell scripts) and `screen_x11.cpp` the X11 backend (EWMH window
  list, XTest input, XRandR monitors; window managers without a client list, such as Weston under WSLg, are read
  through the ICCCM `WM_STATE` marker). PNG files are written with zlib (static in the Windows build). The X11
  backend has no named controls (`controls`, `press`): that needs AT-SPI. Without a compositor, X keeps no pixels of
  a covered window, so on Arch run picom when the agent captures windows behind others.
- Tests: `tools/test_native_screen.py` (Windows: 33 checks against a Tk window, captures compared pixel by pixel with
  the Python harness's). The X11 backend passed the same kind of checks under WSLg, three runs in a row, except the
  screen capture: a rootless XWayland has no screen image. Run the screen capture check on the Arch machine.
- `llm agent` puts its own folder first on the shell's PATH and its prompt names `llm verify`, `llm launch`,
  `llm win` and `llm shot`.
- Open: on Windows, DuckDuckGo answers WinHTTP's searches with a 202 bot page (it rejects the Windows TLS stack;
  PowerShell gets the same). Python and curl with OpenSSL get results, so the Linux build (libcurl) is not affected.
  For Windows, build with MSYS2's libcurl instead of WinHTTP.

### S5 status (2026-11-19): built and tested on Windows; the Arch acceptance waits for the Arch machine

- `llm fetch` downloads model files from Hugging Face. `llm fetch` alone gets the default model (the IQ3_XXS weights,
  the BF16 vision projector and the DFlash2 Q8_0 drafter, 77 GB); `llm fetch OWNER/REPO PATTERN... [--as NAME]` gets
  any files. Each large file is checked against the SHA-256 that the Hub keeps for it. A download goes to
  `FILE.part` and continues from there after a stop or a broken connection (4 tries, with 5, 20 and 60 s pauses).
  `--verify` hashes files that are already there. It checks free disk space first. The Hugging Face token
  (`HF_TOKEN` or the `hf auth login` file) goes only to huggingface.co, never to the storage host it redirects to.
- Models go to `$LLM_MODELS`, else the root that already has the model's folder, else the data folder
  (`~/.local/share/llm/models`, `%USERPROFILE%\.llm\data\models`). The search order is `$LLM_MODELS`, the data folder,
  `<exe>/../share/llm/models`, `<exe>/models`, `./models`.
- Windows zip: `cpack --preset windows-zip` makes `llm-0.1.0-Windows-AMD64.zip` with one folder, `llm.exe` and
  `README.txt`. Only the `llm` install component goes in: llama.cpp's own install rules (headers, static libraries)
  stay out.
- Arch: `native/packaging/arch/PKGBUILD` builds from this source tree with the pinned llama.cpp release (same
  checksum as the CMake file) and installs `/usr/bin/llm` and the systemd user unit `llm-host.service`
  (`systemctl --user enable --now llm-host` keeps the model loaded from login on; no restart after a load error or a
  memory unload).
- Tests: `tools/test_native_fetch.py` (SHA-256 against the standard vectors, file patterns, the command line; with
  `--net` a 362 MB download that is stopped, resumed, checked, damaged and fetched again with `--verify`): 0 failures.
  The resume also held over a real network drop (Windows errors 12030 and 12007).
- A test build in the Arch WSL found a missing build dependency (`spirv-headers`), now in the PKGBUILD. The WSL lacks
  `spirv-headers` and `openmp`, so the build stopped there.
- Open: the Arch acceptance (a clean install runs `llm tui` from the package and the downloaded weights) on the Arch
  machine; a license for the package (the repository has none, the PKGBUILD says `LicenseRef-unspecified`). The
  installed drafter in `models/drafters` is an earlier revision than the one on the Hub (652,101,152 against
  652,101,024 bytes): `llm fetch` in this folder would replace it.

### Model router (2026-11-20)

- A second, smaller model is the helper: the largest other installed model under 16 GB (`llm models` marks it). Here
  that is Ornith-1.5-35B-A3B IQ3_XXS (15.3 GB, `llm fetch bartowski/Ornith-1.5-35B-A3B-GGUF
  Ornith-1.5-35B-A3B-IQ3_XXS.gguf --as ornith-1.5-35b-a3b`). It runs with a 32K context and its own owner and socket.
- Speed (`tools/native_speed.py`, SPEED_MODEL=NAME, n-gram drafting only). Ornith-1.5-35B-A3B IQ3_XXS (2026-11-21):
  prose 21.7-23.3, code 16.2-23.5, rewrite 35.0-42.5 tok/s, prefill 272 tok/s on a 967-token prompt. The low code
  value is the second run, where n-gram drafts were mostly refused (122 of 448). Qwen3.5-35B-A3B UD-IQ3_XXS, the
  first helper (deleted 2026-11-20): prose 15.9-16.8, code 15.5-16.5, rewrite 30.8-32.2. The main model gets
  5.0-5.5, 8.0-8.4 and 13.7-14.4.
- Ornith checks with `llm ask` (2026-11-21): the router sends light questions to it, it answers short English and
  logic questions correctly at 22.6-23.3 tok/s, and it calls the web tools. Its Ukrainian has spelling errors
  ("повітро", "безпіотний"), and a palindrome function it wrote reads out of bounds on an empty string.
- `llm ask` and `llm vault` read their arguments from the UTF-16 command line on Windows: argv is in the ANSI code
  page, so a Cyrillic question reached the model owner as invalid UTF-8 ("unreadable request").
- `pipeline::route_task` chooses the model, the turn budget and the effort of each TUI task, and the stage header
  shows the choice and the reason. Operate tasks (8 turns) and short questions (10 turns) go to the helper at low
  effort. Pipeline and endless stages, gate fixes, code changes and debugging go to the main model. A forced effort
  above low, or a retry of a task that failed on the helper, keeps the main model.
- Helper tasks have their own session (fresh above about 12K tokens), so the main session keeps its prompt cache. A
  fresh helper session gets the repository map, the memory checkpoint and the last task's report.
- `pipeline::route_question` routes `llm ask`: a question without code or design cues goes to the helper without
  thinking; a code or fix request goes to the main model without thinking; a design or debugging question goes to the
  main model at medium effort. `--model` or `--effort` overrides the router. `--stats` prints the choice.
- `--local` loads one model only, so it has no helper.
- The status line names the model: idle `[repo|qwen3.8+inkling|...]`, busy the model of the running task. While a
  shell command runs a generator, the busy line shows it instead: `image FLUX 3 Klein` (`dx gen make
  concept|edit|icons|avatar`), `sfx Stable Audio 3`, `music Stable Audio 3`, `3d TRELLIS.2` (`prop3d`), `voice
  Qwen3-TTS` (`harness/tts.py`), `ComfyUI job` (`tools/gen_run.py`). `dx gen wait` keeps the label of the job made
  before. The Python TUI shows the same labels (its server has one model, `qwen3.8`). There is no video recipe yet.

### Helper Inkling-2-Mini and routing by difficulty (2026-12-02)

- The helper is now Inkling-2-Mini GSQ-RCO IQ3_S (11.4 GB, a 26B looped MoE with 128 experts, 8 active; `llm fetch
  ISTA-DASLab/Inkling-2-Mini-GSQ-RCO-GGUF Inkling-2-Mini-GSQ-RCO-IQ3_S.gguf mmproj-Inkling-2-Mini-BF16.gguf
  dspark-Inkling-2-Mini-Q8_0.gguf --as inkling-2-mini`). Ornith moved to `C:\AI\models-off` (not deleted), because
  the helper is the largest model under 16 GB in `models/`.
- llama.cpp went from b12362 to b12899: Inkling-2 needs b12611 or newer. The server sources built with no change
  except the new `server-slot-sched.cpp`. Main model on b12899 (`tools/native_speed.py`): prose 8.7-9.2, code
  7.2-11.1, rewrite 20.9-22.8 tok/s; b12362 gave prose 8.6-8.7, code 8.5.
- Inkling speed (n-gram drafting, 64K context): prose 10.0-14.2, code 10.0-15.3, rewrite 28.8-34.2 tok/s, prefill
  110 tok/s on 1174 tokens. That is about half of Ornith (prose 21.7-23.3), for a much stronger model.
- The DSpark draft is off for DSpark files (`settings_for`): with it, prose fell to 7.1-8.5 and code to 4.4-8.8 tok/s,
  because each verify batch reads many more experts. On Vulkan it also asserts (`misalign_bytes == 0`) unless the
  draft samples on the CPU (`--no-spec-draft-backend-sampling`): the vocabulary of 200058 puts the logits row of the
  2nd draft token at an offset that is not a multiple of 64.
- The helper context is 64K (0.85 GB more than 32K on Inkling). A helper task compacts at 40K tokens and starts a
  fresh helper session above about 24K tokens.
- Routing by difficulty (`pipeline::route_task`): the helper also takes small changes and docs tasks. A small change
  (`is_small_change`) has at most 600 characters, names at most 1 file, has no design or debugging cue, and no cue of
  work across many places or of an unknown cause ("all", "across", "why", "crash", "regression"). The helper takes
  low and medium effort; a forced high effort keeps the main model. A helper task that changes code gets the
  baseline build and the verify like any other. `llm ask` sends small code requests to the helper too.
- Checks with `llm ask`: a correct `is_palindrome` in C (empty string included) at 11.0 tok/s, but 747 tokens at
  low effort, because Inkling still thinks at low. Ukrainian without spelling errors. An agent task (add `sub` and a
  `--sub` flag) was correct in 3.2 min; it read the file 3 times, edited with `python -c` and left a backup file.

### Obsidian vault (2026-11-21)

- `vault.cpp` finds the vault in Obsidian's own `obsidian.json` (the open vault first). `--vault PATH|NAME|off` and
  `LLM_VAULT` override it. `llm vault list` shows the vaults Obsidian knows.
- Review area: `llm vault sync [REPO]` writes `<vault>/llm/<project>/`. It holds an overview, a review checklist
  (`<project> review.md`), one note per commit with its message, files and diff (cut at 60K characters), the
  uncommitted diff, and copies of `.llm-memory.md`, `.llm-pipeline-plan.md` and `.llm-contract.json`. Ticks and
  indented notes under a checklist item stay on each sync; new commits go on top. A sync of this repository (17
  commits) takes 2.8 s and writes 0.8 MB.
- The TUI writes a task note after each task (outcome, model, effort, turns, task, report, links to the commits it
  made), then syncs. `/vault` syncs now, `/vault on|off` switches the notes after each task, and `/vault search` and
  `/vault read` show notes.
- Second brain: `llm vault search WORDS` (every word, letter case ignored, Cyrillic too), `llm vault read NOTE` (a path
  or a `[[wiki link]]` name), `llm vault note PATH [--append] TEXT|-`. A note path cannot leave the vault or go into a
  dot folder, and an existing note changes only with `--append`. The worker learns these commands from item 8 of
  `native/resources/system_prompt.md` and runs them with Bash.
- The tests use a temporary vault: `tools/test_native_vault.py`, and `test_tui_vault` in `tools/test_native_tui.py`.
  `run_tui` sets `LLM_VAULT=off`, so the other TUI tests never write into the user's vault.

### Auto mode (2026-11-21)

The design is `docs/auto-mode.md`. All 5 stages are built in the native `llm`. The tests are in
`tools/test_native_auto.py`; they use a temporary vault, a temporary home folder and a scripted model, and they never
start a real model.

- Stage 1, notes: `backlog.cpp` (goals note, backlog note, byte-for-byte writes, a lock between 2 llm processes),
  `daily.cpp` (run records in `<state>/auto/runs.jsonl`, the daily note `llm/daily/<date>.md`, answers and ticks),
  `vault_text.h` (helpers that the three vault modules share, an atomic write). Commands: `llm auto add | list |
  backlog | item | daily | answers`. The TUI writes one run record after each task, and `/vault daily` writes the note.
- Stage 2, supervisor: `supervisor.cpp`. `llm auto run | start | status | pause | resume | stop [--now]`. Each item runs
  as a child `llm tui` in a linked worktree on the branch `llm/auto`; the supervisor runs the item's check command
  itself (`check::run_command`) and keeps the work only when it passes. A merge conflict with the default branch is a
  question in the daily note. `vault.cpp` treats a worktree and its repository as one project and lists the commits of
  `llm/auto` (marked `auto`). `exclude_own_files` finds the exclude file of a linked worktree. `proc::run` can start a
  program at a low priority (the children run so).
- Stage 3, priority: `owner_queue.h` and the 2 threads of `run_owner`. A request with `"prio":"background"` (set by
  `LLM_PRIORITY=background`, which the supervisor sets) waits for the user's requests and stops at the next token when
  one arrives; its client asks again. `status` answers at once while a request runs and shows `busy` and `waiting`.
  `llm owner-test` tests the queue rules. `tools/native_speed.py preempt` measures a switch (see the numbers below).
- Stage 4, idle work: when no item is ready the supervisor runs `repair` (verify fails: a fix item), `review` (the
  helper model reads each new commit on `llm/auto`), `docs`, `tests` and `propose`. `--steps` limits them. A model
  reply must be a JSON object; anything else is dropped. Items from `tests` and from `review` always wait for the
  user's tick.
- Stage 5, numbers and lessons: `llm auto stats [--days N] [--project NAME]`, a pass rate line in the daily note, and
  `<project> lessons.md` (at most 30 lines of 200 characters; the supervisor gives the newest 15 to each task).

Start at login. `llm auto start` starts the supervisor detached. To start it at login, use a systemd user unit on Arch
(`~/.config/systemd/user/llm-auto.service`: `ExecStart=%h/.local/bin/llm auto run`, `Restart=on-failure`,
`RestartSec=60`, `WantedBy=default.target`, then `systemctl --user enable --now llm-auto`), or on Windows a Task
Scheduler task "At log on" that runs `llm.exe auto start`. Nothing installs either from code.

Preemption measurement (`tools/native_speed.py preempt`, a 23K-token background prompt, a 7K-token user prompt that
arrives 8 s after the background request starts):

| Model | User request while the background one runs | Background request after it | User request again |
|---|---|---|---|
| Ornith IQ3_XXS (helper) | answered in 6.1 s (31.0 s cold) | read 4 of 23188 tokens again | read 18 of 7088 tokens again |
| Qwen3.8-Flash-Next (main) | answered in 13.2 s (84.8 s cold) | read 4 of 23188 tokens again | read 18 of 7088 tokens again |

The host prompt cache (`--cache-ram`) restores the state that the other request pushed out of the slot, so slot save
and restore files are not needed.

## 4a. Parity with the Python harness (2026-11-18)

Every Python module, and where its features are in the native `llm`. "Stays Python" are the parts section 5 keeps
as a separate package.

| Python module (lines) | Features | Native | Status |
|---|---|---|---|
| `core.py`, `supervisor.py`, `llm.py` start/stop/restart/status (561) | model server, crash restart, memory guard | `llm host` (one owner process, socket, no port), `status`, `stop`, memory reserve and watchdog | done; the systemd user unit `llm-host.service` (S5) done; `logs` and `profiles` open |
| `ask.py`, `llm ask` (123) | question with web search, clickable commands | `llm ask` with web tools and pick | done |
| `clip.py`, `llm ask-clip` (37) | image from the clipboard | `llm ask --image FILE` | clipboard read open |
| `web_tools.py` (509) | search, fetch, library versions | `web.cpp`, `llm web` | done; Windows search see above |
| `agent.py` (1875) | Claude Code worker, effort proxy, think policy, stuck detector, sessions | `llm agent`: own loop and tools, think policy, stuck detector, transcripts | done for headless runs (S2); resume of a session open |
| `context_tools.py` (1112) | file list, symbols, map, slice, source hash, output compression | `repomap.cpp`, `check.cpp` | done, byte-identical; the memory checkpoint (`.llm-memory.md`) and cycle detection are in `pipeline.cpp` (S3) |
| `dx.py` (797) | verify, probe, shader, map, slice | `llm verify / probe / shader / map / slice` | done |
| `dx.py` | `x`, `perf`, `launch`, `render`, `shot`, `win` | `screen_cli.cpp`: `llm x / perf / launch / render / shot / win` | done |
| `dx.py` | `docx` | | open (see `docx_tool.py`) |
| TUI `/contract`, contract gate | criteria run by the harness | `llm contract [check]` | done; the gate in the TUI goes with S3 |
| `repos.py` (133) | repositories by short name | `repos.cpp`, every `--dir` and REPO argument | done; WSL home not scanned (Linux: local) |
| `paths.py` (382) | WSL path spellings, MSYS2 toolchain PATH | toolchain PATH in `check.cpp` | done where needed; WSL routing not needed on Linux |
| `tui.py`, `lineedit.py` (2381) | TUI, pipeline, endless mode, gates, word hints, links | `lineedit.cpp`, `term.cpp`, `tui.cpp`, `pipeline.cpp` | done (S3 status below), `AskUser` included; the live comparison with the Python TUI see S3 status |
| `screen.py`, `gamedev_tools.py` (1723) | window capture and input (Win32), render with validation layers | `screen.cpp`, `screen_win.cpp`, `screen_x11.cpp` | done on Windows and X11; named controls on X11 open (AT-SPI) |
| `diagram.py` (286) | Mermaid architecture docs | | open |
| `docx_tool.py` (630) | Word file editing | | open |
| `detach.py` (53) | detached processes | the owner's `spawn_detached` | done |
| `repo_pack.py` (74) | files as XML prompt context | | open, small |
| `gen/*`, `comfy_template.py`, `tts.py` (2101) | image, 3D, audio generation | | stays Python (section 5) |

## 5. What cannot be one binary

The asset generators (FLUX Klein, TRELLIS.2, Wan, LTX, Stable Audio, Qwen3-TTS) run on PyTorch, and ComfyUI is
itself a local HTTP server. They stay a **separate, optional package**, started on demand by `dx gen` as today and
stopped when idle. A later check: which of our image and video models stable-diffusion.cpp (ggml, Vulkan) can run;
those could move in-process. TRELLIS.2 and the audio models have no known C++ path.

## 6. Risks

- **Size.** About 18,600 lines of Python plus the parts of Claude Code we rely on (edit matching, output truncation,
  transcripts, resume). A realistic estimate is months, in slices.
- **llama.cpp API churn.** `common` is not a stable API. Pin a release, update on purpose, keep S1's speed test as the
  update check.
- **Tool-call reliability.** Claude Code's tool handling is well tested. Ours must pass the benchmark before it
  replaces anything (S2 acceptance).
- **Two platforms.** Arch is the target. Windows keeps working only as far as it costs little: the same code with
  `AF_UNIX` and Win32 window tools.

## 7. Decisions

| Question | Recommendation |
|---|---|
| C or C++ | C++20: llama.cpp's `common` (chat templates, tool-call parsing, speculative decoding) is C++, and reusing it removes most of the server work |
| Where the code lives | `native/` in this repository, so the benchmark, docs and fixtures stay shared |
| TUI library | none: the current line editor already uses plain ANSI and its behaviour is specified by tests |
| Web search | keep, on the system `libcurl`, as a build option |

## 8. S3: the TUI

Today: `tui.py` (1,729 lines) and `lineedit.py` (420 lines, specified by `test_lineedit.py`), driving `claude.exe`
through the agent wrapper. The native TUI keeps the behaviour (GUIDE section 14) and drops the process plumbing:
the agent loop now runs inside `llm`.

**Screen model: unchanged.** No full-screen mode. Output is printed into the terminal's own scrollback, and only the
bottom lines (status line, prompt) are redrawn. Mouse-wheel scrolling, selection and copy keep working, and the
output stays readable after `llm` exits.

| Layer | Contents | Tested by |
|---|---|---|
| `term` | raw keyboard input and VT output per OS (Windows console VT mode and `ReadConsoleInput`; POSIX `termios`), key decoding (arrows, Ctrl, Alt, bracketed paste), window size changes, character width for CJK and emoji (a small built-in table) | key-sequence fixtures |
| `lineedit` | a port of `lineedit.py` as a pure state machine: editing keys, history with the half-typed line kept, multi-line input (Ctrl+J, trailing `\`), paste as one prompt, `@file` and path completion with Tab and Shift+Tab | the 266 lines of `test_lineedit.py` cases, ported one to one |
| `screen` | print above the prompt, redraw status and prompt, the repository shown by its folder name | output snapshots |
| `app` | one UI thread; the agent runs on a worker thread and sends events through a queue; commands; `!shell`; pipeline and endless modes; the verify gate and the contract gate | scripted sessions: a key script in, the screen text out, with a fake model |

**What gets simpler because the agent loop is ours:**
- `/steer` and the stuck nudge become a message queued into the loop and added at the next tool boundary. There is
  no stdin protocol to a child process, and no wait for an echo of the message.
- `/abort` sets the stop flag: the running tool and the request stop at once.
- Session rotation becomes a context policy: past the budget, write the checkpoint (`.llm-memory.md`) and start a new
  message list. No session IDs, no `--resume`.
- The status line reads the engine's own numbers (tokens, speed, context used) from the in-process host, with no
  polling of an HTTP endpoint.

**Commands:** all 36 slash commands stay. The tool commands (`/verify`, `/map`, `/slice`, `/shader`, `/probe`,
`/render`, `/shot`, `/web`, `/lib`, `/fetch`) call the built-in S4 tools; `/profile` becomes a model and settings
choice from the hardware check (section 1a).

**Order of work:**
1. `term` and `lineedit` with their tests: an interactive prompt that only echoes.
2. `screen` and `app`: chat and agent tasks, `!shell`, `/cd`, `/ls`, `/repo`, `@file`, the status line, `/steer`,
   `/abort`.
3. Pipeline and endless modes with both gates, after the S4 `verify` tool exists.

Acceptance: every point of GUIDE section 14 works, the line-editor tests pass, and a scripted pipeline run on a
benchmark fixture ends with the same commits and gate results as the Python TUI.

### S3 status (2026-11-18): step 1 done

- `lineedit.cpp` is the port of `lineedit.py` (editor, history with the draft kept, word hints, Tab cycling,
  `fuzzy_files`, `complete_path`); `term.cpp` has the key readers (Windows console input records with the paste-burst
  rule; a raw POSIX tty with bracketed paste) and the character width.
- `llm tui [REPO]` is the prompt of step 1: it echoes each line, completes `/commands`, `@files` and paths, keeps its
  history in `tui-history.jsonl` in the state folder, and sets the window title `llm tui · REPO`, which the screen
  tools treat as an own window.
- Tests: `tools/test_native_lineedit.py` runs the editor, VT, word-hint and completion tests of
  `tools/lineedit_cases.py` (the cases of the removed Python `test_lineedit.py`) unchanged against the native editor (`llm lineedit-test`), then the key reader and `llm tui` in a real Windows
  console: 103 checks pass. The POSIX reader passed the pty checks under WSL; the `llm tui` pty check needs the
  Linux build and runs on the Arch machine.
- Next: step 2, the agent in the TUI (events, status line, `!shell`, `/cd`, `/repo`, `/steer`, `/abort`).

### S3 status (2026-11-19): steps 2 and 3 done, the live pipeline comparison open

- `llm tui` runs the agent in-process on a worker thread with a task queue; the prompt stays usable. Typed lines are
  tasks; the prompt shows the spinner, turn and budget, effort, elapsed time and the current tool. All 37 slash
  commands of the Python TUI answer, plus `/answer`. `!command` output streams line by line; `/abort` stops a command, a verify or
  the running step at once. `/steer` is added to the conversation at the next step boundary.
- The policies are a port of `tui.py`: stage budgets and effort, the operate-task rule, one continuation after a used
  budget, `/pipeline` (4 stages), endless mode (5 phases, sleeps after a sweep without changes), the verify gate
  (PASS to FAIL only, the `.last_verify_ok` stamp), the contract gate (at most 2 fix tasks), git checkpoints and
  rollbacks only on a tree that was clean, the `.llm-memory.md` checkpoint, cycle detection and
  `.llm-tui-state.json`. The files keep the Python formats, so both TUIs share a repository's state.
- Sessions are the agent's own message lists: a task continues the conversation, a fresh session starts past about
  56K tokens and at stage 4 and endless phases 2 and 3. `/sessions` lists the transcripts and `/resume N` continues
  one; `/sessions delete N` moves a transcript to `<state>/sessions/deleted` (not the active one, and not erased, so it
  can be put back). `/resume`, `[join]` and `/continue` first print the chat of the transcript, as a live turn shows
  it: the tasks (the text after `TASK:`), the worker's words (the first 12 lines), each tool call and the first line
  of its result (a failed one marked from the transcript's meta line). Only the last 80 items show; the line before
  them counts the older ones. In a terminal of 60 columns or more, `/sessions` also pins the list above the prompt: each row
  except the active session ends with `[join]` and `[delete]`, and a click on one does the same as the command. Esc,
  or any typed line, closes the list; clicks are reported only while it shows. A transcript also has timing lines (`{"meta":{...}}`, no `role`, skipped when a conversation loads): per
  model request `t`, `request_s`, `wall_s`, `outside_s` and the engine's `timings`; per tool call `tool` and `s`.
- A compact inside a task: before each request, the agent adds the engine's token count of the last request to an
  estimate of the text added since (3 body characters per token). At `--compact-tokens` (48K by default, at most 20K
  on the helper, 0 for never) the model writes a handoff note, and the task goes on in a fresh context: the system
  prompt, the same first message, then the note. The note has at most 8 done items, 10 facts, 5 decisions, 1 next
  step and 8 files to read first, each cut at 200 characters. A fact that names no file, path or backquoted command
  is dropped. The harness adds the changed files (`git status`, also inside a changed submodule) and the last Bash
  command with the end of its output. The transcript keeps the note in a `handoff` meta line and starts the fresh
  context with a new system message; `/resume` and `/continue` load from the last system message. A task that uses
  all its turns also writes a note, and its continuation starts with it, so a continuation in a fresh session keeps
  the progress. Why: one wp-8 task filled 117K of 131K tokens in 2 hours, decode fell to about 2.5 tokens/s, and 3
  continuations in fresh sessions read the same documents again because nothing carried the progress.
- For runs of several days (built 2026-11-24, same cause):
  - **Blocker:** the agent keeps the last Bash command that failed and did not pass since (a later pass of the same
    program clears it), as `<command>|<last output line>` with digits as `#`. A compact whose context before it ended
    on the same blocker stops the run as stuck; a continuation that ends on the same blocker as the run before it
    ends the chain. Both end with a `QUESTION:` line, which `llm auto` turns into a question in the daily note.
  - **Cards:** `pipeline::split_cards` reads `## Card N` sections (not inside a code fence). `llm tui --cards PACK`
    queues them; `llm auto split REPO PACK` makes backlog items whose `why` is `card N of <path>`, and the item's task
    holds the card as the pack has it at run time. The cards of a pack share the goal `<pack>: all cards`. A task with
    its own title (`--task-file`, `--cards`) now sets the goal too; before, only typed tasks did, so `.llm-memory.md`
    kept an old goal for a whole run.
  - **Memory:** `.llm-memory.md` has a "Last Handoff Note" section, kept in `.llm-tui-state.json` across TUIs.
  - **Worker tasks:** `TASK: <title> | check: <command>` lines (system prompt rule 10) join the TUI queue, at most 3
    per report and 20 per TUI; under the supervisor they become backlog items with source `worker`.
  - **Retries:** the supervisor gives each item's TUI `LLM_HANDOFF_FILE` (`<state>/auto/handoffs/<project>-<item>.md`).
    The next try of a rolled-back item gets that note's Facts and Decisions; an accepted item deletes it.
  - **Cool-down:** per model and context size (below 16K, 32K, 64K, above), the agent keeps the best median of 6
    decode rates in `<state>/speed.json` (forward passes per second: tokens minus accepted drafts). A median below
    60 % of it pauses the task 15 minutes (`LLM_COOL_SECONDS` in tests); after 2 pauses without recovery the new
    median becomes the baseline. `--no-cool-down` turns it off.
  - **Cleanup:** a TUI or supervisor start deletes session transcripts older than 14 days.
  A large `request_s` with small engine timings points at the queue or the UI. A large `outside_s` points at the
  harness itself, for example a blocked console.
- Unfinished work across TUI runs (2026-11-22). The running step (its title, task, transcript, turns, budget, effort
  and model) and the queue are in `<state>/resume/<folder>-<hash>.json` from the moment they change. A TUI that ends
  during a step (the console closed, `/quit`, a crash) leaves them there. The next `llm tui` in that repository lists
  them. `/continue` (or `llm tui --continue`) queues them: an interrupted step becomes `Continue <title>` in its own
  conversation (loaded from the transcript, an unanswered tool call at its end left out), with the turns left of its
  budget (at least 8) and a message that tells the model to check what it changed first and repeats the task. When
  the step started on a clean tree, its changes first go into an `auto: WIP (interrupted)` commit. `/forget` drops
  the saved work. `/abort` is the step's own end, so an aborted step is not saved. The file has the process id of the
  TUI that wrote it. A second TUI in the same repository, while that TUI still runs (same program name), does not
  offer its queue for `/continue` and does not write the file: it says so once. Before this, a second TUI took the
  live queue of the first, and both ran the same task and its baseline build and tests at the same time. Test: `tools/test_native_tui.py`
  kills a TUI during a step and continues it.
- New: `pipeline.cpp` (the policies and gates), `check::run_contract` (shared with `llm contract check`), and an output
  callback in `proc::run`. Options: `--effort`, `--endless`, `--max-turns`, `--task-file`, `--pipeline`, `--local`, and
  `--script-model FILE` (answers from a file, for tests). Without a terminal, input lines are commands and the TUI
  ends when the queued work is done.
- Tests: `tools/test_native_tui.py` runs the cases of `test_pipeline_fixes.py` that the TUI owns (effort words,
  checkpoint, verify gate with `/abort`, git safety, contract gate) against `llm pipeline-test`, and scripted
  `llm tui` sessions: a task with a verify PASS and a checkpoint commit, the shell and file commands, and a whole
  `/pipeline` run with a failing criterion and its 2 fix tasks, a `/pipeline` run whose stages run out of turns, a
  question whose answer has links, and worker questions (`--ask`, an option number, `/auto`). All checks pass; `test_native_lineedit.py` checks the link rules and the real
  TUI in a Windows console (0 failures).
- Links: in a terminal every printed line goes through `term::linkify`, which makes OSC 8 hyperlinks (Ctrl+click) of
  URLs, of paths to files and folders that exist (absolute, or relative to the `/cd` folder or else to the repository,
  with a `:line` or `:line:col` suffix kept in the text), and of markdown `[label](target)` links. The Python TUI
  links only absolute paths under the repository and shortens them to the folder name; the native TUI keeps the text
  as written. `LLM_LINKS=0` turns links off, `LLM_LINKS=1` turns them on without a terminal (tests).
- Questions: with `--ask` (or after `/auto`), the worker gets an `AskUser` tool. The TUI shows the question and its
  numbered options, and the next typed line is the answer (a number picks an option, `/auto` lets the worker decide
  and switches questions off). `/answer TEXT` answers too, and an `/answer` typed before the question is kept for
  it. Questions are off by default, as in the Python TUI.
- Not like the Python TUI: `/profile` is replaced by `--model`.
  The bottom area of section 9 is built in a small form (see "S3 status (2026-11-21)" below): at most 3 lines above
  the prompt line, which keeps the spinner, turn, effort, elapsed time and tool as before.
- Live runs (2026-11-19, the Python harness's server stopped first: both models do not fit together):
  - One task ("add a comment line"): 4 turns, the worker's own `llm verify` stamp made the gate skip a second build,
    checkpoint commit `auto: User Task #1`. 61 s with the model load.
  - `/pipeline` on the `tui-version` benchmark fixture: 55 min, and the code passes the hidden check (5 of 5). But
    each of the 4 stages used its whole turn budget (14, 28, 12, 18): the model wrote six probe scripts in `.scratch/`
    for its contract and spent most turns on fixing the probes. No stage finished, so there was no checkpoint commit
    and no contract gate (both need a finished stage, as in the Python TUI).
  - Changed after this run (not in the Python TUI): a pipeline stage that runs out of turns now keeps its work in an
    `auto: WIP (out of turns) ...` commit after a verify check, and after the last stage the contract gate runs.
    A stage that breaks verify gets a WIP commit and a `Fix verify after ...` task, as a finished stage does.
  - A question ("which file and line define main ... give the cppreference URL"): 2 turns, 50 s with the model load.
    The answer's `main.cpp:3` (in backticks), the tool call's path and the URL came out as OSC 8 links.
  - The same `/pipeline` with the Python TUI (Claude Code worker) on a fresh copy of the fixture: 44 min, all 4 stages
    finished (9, 25, 4 and 25 turns), and the code passes the hidden check (5 of 5), as the native run's does. No
    commit either: a `.llm-repomap-cache.json` left in the fixture folder was copied in, the Python TUI rewrote it,
    and so the tree was never clean. `agent_bench.py` no longer copies `.llm-*` files, and the file is gone.
  - Both contract gates ran `verify_cmd` in `cmd.exe` on Windows, but the worker writes and tries it in Git Bash
    (`printf`, `tr`, `[ ... ]`). So the Python gate failed 4 of 5 criteria on correct code. Both gates now run the
    criteria in the worker's shell; the native gate passes all 5 on the Python run's contract.
- Open:
  - A repeat of both runs with the fixes above, to compare commits and gate results directly (acceptance).
  - Done since: when the owner cannot load the model, the error now has the reason from the owner log (for example
    "not enough free memory: the model needs 46.9 GB ..."). Plain input mode now also waits for a running
    `!command` before it ends.

### S3 status (2026-11-21): section 9 in part

Built and run with the scripted tests (`tools/test_native_tui.py`, 0 failures). Not yet tried in a real terminal with a
model.

All of this works only when the output is a terminal. Without one (tests, pipes, the benchmark) the output does not
change. The pure parts (step kinds, history, percentiles, plan band text, sequences, recap text) are in
`tui_status.cpp`; `tui.cpp` decides when to show or send them.

- **9.6 notifications.** Focus reports are on while the TUI runs (`CSI ?1004h`, off at exit). The line editor ignores
  `ESC[I` and `ESC[O`; on Windows the console focus records give the same two keys. When the terminal is not in
  focus, these events send BEL and a notification (OSC 777 on VTE, foot and rxvt, else OSC 9): a question waits, a
  step failed or stopped, the queue or the pipeline is done. A terminal that never reports focus counts as always in
  focus. The taskbar progress (OSC 9;4) is indeterminate while a step runs, the percent of stages done in
  `/pipeline`, paused while a question waits, error after a failed or stopped step (until the next step), and none
  when idle. It is sent again every 5 s. The window title still starts with `llm tui` (the screen tools find the
  TUI's own window by it): `llm tui · ? REPO · 2 Implementation · t9/24`, with `? ` only while a question waits.
  `LLM_NOTIFY=0` turns all of this off, including the focus reports and so the recap.
- **Notify command.** When `LLM_NOTIFY_CMD` is set, it runs detached for each of the 3 events, in focus too (for a
  phone, for example `curl` to ntfy). The value is split at spaces (double quotes keep a part together), and the
  event is the last argument, as one JSON line: `{"event":"question|failed|stopped|done","repo":...,"text":...,
  "time":unix seconds}`. Its output goes to `notify.log` in the state folder.
- **9.3 time estimates.** Each finished step adds its minutes and turns to
  `<state>/estimates/<folder>-<hash>.jsonl` (one file per repository, the last 200 lines). Kinds: `stage1`-`stage4`,
  `endless1`-`endless5`, `fix` (verify and contract fixes) and `task`. Continuations and steps that did not finish are
  not recorded. The time line shows the 25th-75th percentile and the run count, `longer than usual` past the 90th
  percentile (from 3 runs), the upper bound from the turns left times the session's 90th-percentile minutes per turn
  (from 3 turns), and for a stage the pipeline total (the remaining stages' 25th and 75th percentiles). No history and
  fewer than 3 turns: no time line. The last verify time is not added to the pipeline total yet.
- **9.2 bottom area.** At 60 columns or more, up to 3 lines above the prompt line: the plan band (the steps of this
  batch with `◌` waiting, `●` running, `✓` done, `✗` failed, or `step 2/4: X -> next: Y` when it does not fit; only for 2
  steps or more), the time line, and the attention line while a question waits. Every line is cut to the width, so no
  line wraps. Scrollback output first clears the lines, prints, and draws them again; a redraw uses synchronized
  output (`CSI ?2026`). A width change redraws at once. The activity line stays in the prompt line.
- **9.9 recap.** After 3 minutes or more out of focus, the first focus-in prints a short recap from what the TUI
  recorded: steps done, commits, failures and stops, a question that waits, and the running step with its time line.
- **9.7 click to answer.** While a question waits, its options (at most 9) are also lines above the prompt, below
  the attention line. A left click on one answers with that option, the same as typing its number. Typing an answer,
  a number and `/answer` still work. Clicks are reported only while those lines are on the screen: Windows console
  mouse records (quick edit off for that time), SGR mouse reports on POSIX (`CSI ?1000h ?1006h`). At all other times
  a drag selects text as before; while a question waits, Shift+drag still selects in Windows Terminal and most Linux
  terminals. Exception: in a conhost window, quick edit is also off while a task, endless mode or a background
  command runs. There, a selection (one click is enough) blocks every console write until a key is pressed, and the
  worker writes its status lines, so one click stopped the run. Windows Terminal does not block and keeps its
  selection. The TUI finds the option rows from the cursor row, which is in the one-line prompt: the console cursor
  on Windows, `CSI 6n` on POSIX. A narrow terminal (under 60 columns) has no lines above the prompt, so no clicks.
  `LLM_MOUSE=0` turns clicks off. Test: `tools/test_native_lineedit.py` clicks an option in a new Windows console.
  The POSIX click has only the key-reader test on a pty; the whole click in a Linux terminal is not tested yet.
- Not built: the 7-line layout, the diff and step views of 9.4, multi-select questions and the "Other" choice of 9.7
  (the AskUser tool has one choice), clickable commands, tmux passthrough, and the OSC 99 probe.

### Lessons from a day of Python TUI sessions (2026-11-21)

Source: the 4 worker transcripts of 2026-11-21 on one repository (docs tasks and an endless pass, 5 hours) and
`logs/server.log`. The engine read 30 to 70 prompt tokens per second and wrote 5 to 8. So a fresh session cost 4 to 5
minutes before the first tool call, and each tool result of 4K tokens cost 1 to 2 minutes. What is slow is reading, so
the fixes are about not losing work and not reading twice. Both TUIs have fixes 1 to 3.

1. **A continued task lost its text.** A task used its 28 turns. Its continuation started in a fresh session (the
   context was past its budget) with only "continue from where you stopped". The memory checkpoint named a goal from
   3 days before, and the model did that old goal and reported "Done". Now the continuation message ends with the
   task, word for word.
2. **The goal was never the user's task.** Only `/pipeline` set the goal. Now a task that the user types is the goal
   (not an operate task or a question, and not while pipeline stages wait in the queue). A new goal starts with empty
   "completed" and "blocked" lists: the old lists told the model to skip steps such as "Stage 2/4: Implementation".
3. **A step that never reached the model was marked blocked** (server down, 0 turns). It is not recorded now.
4. **Docs tasks got a code map.** 3 of the 4 tasks were about Markdown files, and the worker spent its first turns on
   finding them. `repo::docs_map` lists the Markdown files with lines, title and section headings. A docs task gets it
   first, with a shorter code map (the same number of characters). Native only.
5. **Nothing showed why the model was silent.** The prompt line now says what the request reads, from the engine's
   own numbers of the last requests: `reading ~12.4K new tokens (about 03:10), then writing`. Shown from 1500 tokens.
   Native only.
6. **`slice FILE` without a target was a usage error** (1 lost turn). It now prints the outline of the file. Both.
7. **`dx x -- build/game.exe` crashed with a Python traceback**: Windows looks for a relative program next to the
   parent process. The path is now taken from the repository. Python only (the native tools run commands in a shell).
8. **A large task stopped after its first budget** (2026-11-24, native). A 7-card build task got 28 turns, used all
   of them on reading, and ended "incomplete": the TUI ran with `--effort high`, and only `--effort auto` continued a
   task, only once. Now a task that runs out of turns continues in its session in every effort mode (a fixed effort
   stays). The first continuation always comes; another comes only when the last one changed the tree, at most 3
   (`CONTINUE_MAX`). The title stays `Continue <task>`, and the message repeats the task once. Pipeline stages,
   endless phases and fix steps keep their own ends.

Seen and not changed: Claude Code's own approval rules refused 3 to 7 commands per session (a variable prefix such as
`PYTHONIOENCODING=utf-8`, `git -C`, a program of the repository in a pipe); each refusal cost 30 to 120 s. The native
agent has its own permissions and does not have these rules.

### Plan: UX gaps from a survey of good TUIs (2026-11-23)

Source: lazygit, k9s, btop, Helix, Zellij, atuin, fzf, and the coding-agent TUIs Claude Code, Codex CLI, OpenCode and
Crush. Seven gaps, in the order to build them. Each step is one commit with its tests; all work in an inline TUI (no
full-screen mode) and without a terminal the output stays as it is, so the scripted tests do not change.

Status: G1 and G2 built (2026-11-23). The hint line is the last line above the prompt (idle, step running, question,
session list; `LLM_HINTS=0` off). `?` on an empty prompt (or the line `?` without a terminal) prints the help of the
state, with "Not now:" lines dimmed; the dimmed commands are in the help only, not in Tab completion. Esc on an empty
prompt stops the running step or `!command`; endless mode goes on with its next phase, and a second Esc within 1 s
also turns endless mode off. Esc with text still clears the text. Tests: `tools/test_native_tui.py` (`?`) and
`tools/test_native_lineedit.py` (in a new console: both hint lines, Esc stops a step that waits in a Bash call).

**G1. Key hints and help for the current state.** lazygit and Zellij show the keys that work now; nobody must
memorize them.
- A hint line, the last line above the prompt, at 60 columns or more. Its text depends on the state: idle (`Enter run
  · @ file · / commands · Ctrl+R history · ? help`), a step runs (`Esc stop · type to steer · Tab queue`), a question
  waits (the option keys), the session list (`click join/delete · Esc close`). Off with `LLM_HINTS=0`.
- `?` on an empty prompt prints the help of the current state only (5 to 10 lines); `/help` stays the full list.
- A command that cannot run now (for example `/resume` while a step runs) is listed dimmed, with the reason, not hidden.
- Files: `tui.cpp` (`area_lines`, the key loop), the pure texts in `tui_status.cpp`. Test: `tui_status` texts by
  state; a console test that reads the hint line.

**G2. Esc stops the step, as in Claude Code and Codex.** Today Esc clears the input line and `/abort` stops a step.
- Esc on an empty prompt while a step runs: stops the step (the same as `/abort`). Esc with text: clears the text, as
  now. Esc Esc within 1 s: also stops endless mode.
- The hint line says so (G1). Files: `tui.cpp` key loop. Test: a console test sends Esc during a scripted step that
  waits in a Bash call, and checks "Stopped".

**G3. Diffs after edits and folded tool output.** Section 9.4, not built.
- After Edit and Write: `• Edited path (+N -M)` and at most 12 diff lines (gutter with line numbers, `⋮` between hunks,
  green and red), then `… N more lines · /show N`. The diff comes from the tool result (old and new text), not from
  git, so it also works outside git.
- Every step gets a number in the scrollback (`[7] ● Bash ...`). `/show N` prints that step's full result, `/diff N`
  its whole diff. The results are kept in the session (in memory, at most the last 200 steps).
- Setting `diffs = inline | collapsed | off` in the config, saved; `/diffs` changes it.
- Files: new `diffview.h/.cpp` (a line diff, Myers or patience, and the rendering, no terminal code), `tools.cpp` (keep
  the old text of an Edit), `tui.cpp`. Test: the diff rendering on fixed inputs; a scripted session with an Edit that
  checks the `Edited` line and `/show`.

**G4. Context meter and compact warning.** Claude Code and Codex show how full the context is.
- The engine's timings give `prompt_n + cache_n` per request: the tokens of the conversation. The owner's context size
  comes from the status reply (`n_ctx`). The prompt line shows `ctx 38K/128K`; yellow from 70 %, red from 85 %.
- At 85 %: one line `[context] 85 % full: /compact now, or the next task starts a fresh session`. This replaces the
  fixed 224000-character limit with the real token count where the timings are known.
- Files: `tui.cpp`, `tui_status.cpp` (the text and the levels), the owner's status reply. Test: the levels and texts
  in `tui_status`; a scripted session whose answers carry timings.

**G5. Undo the last step.** lazygit (`z`), Aider (`/undo`), Claude Code (rewind).
- `/undo`: when the last step made an `auto:` checkpoint commit and nothing changed after it, reset the branch to the
  commit before it (`git reset --hard`, only that commit), and drop that step's messages from the session, so the
  model does not remember work that is gone. Without a checkpoint: show what changed (`git status --short`) and do
  nothing; say why.
- `/undo` asks once (`undo "auto: User Task #3" (4 files)? y/n`) and refuses on a dirty tree. A step's start is
  recorded with the session's message count, so the conversation can be cut at the same place.
- Files: `pipeline.cpp` (find and check the last checkpoint), `tui.cpp`. Test: a scripted session with two steps,
  `/undo`, then the git log and the session file.

**G6. Better input: history search, long pastes, own editor.**
- Ctrl+R: a fuzzy search over the prompt history, newest first, shown above the prompt like the session list (the
  matches, Up and Down to choose, Enter to take it into the line, Esc to leave). The history gets the folder and the
  time of each line, so lines typed in this repository come first (as atuin does).
- A paste of more than 5 lines shows as `[Pasted 40 lines #1]` in the line; the full text is sent. Backspace on the
  marker removes the whole paste.
- Ctrl+G: the line goes to `$VISUAL` / `$EDITOR` (Windows: `notepad` when neither is set) in a temporary file; the
  saved text comes back into the line.
- Files: `lineedit.cpp` (the marker, Ctrl+R state), `tui.cpp` (the editor call, the list above the prompt). Test: the
  editor tests in `test_native_lineedit.py` for the marker and the search; a console test for Ctrl+R.

**G7. Change the model in a session.** Crush and OpenCode switch models mid-session.
- `/model` lists the installed models (main, helper, others in the models folder); `/model NAME` makes it the main
  model from the next step on. The session stays (the new model reads the conversation once: the read estimate says
  how long). A model that does not fit next to the running one: the old owner is stopped first, after a confirmation.
- Files: `tui.cpp`, the backend in `main.cpp` (a `switch_model` function in `tui::backend`). Test: a scripted session
  with `--script-model` that switches and checks the banner and the prompt line.

Not planned now: a full-screen mode, themes, a status line the user writes, LSP feedback.

## 9. What the TUI shows (design, 2026-11-17)

Goal: a user who looks in from time to time sees at once what the model does now, what comes next, when it will
probably be done, and whether it waits for them. Sources: a survey of Claude Code, Codex CLI, Gemini CLI, OpenCode,
Crush, Aider, Goose, Amp, Warp, Zed and jcode (vendor docs and source, 2025-2026), and the baseline benchmark.

### 9.1 One event stream

The agent loop and the pipeline emit typed events: stage start and end, turn start, prompt reading progress, tool
call, tool result, file change (with its diff), verify result, question, permission request, notification. The TUI
only renders them. The same events go to a JSONL log, so `llm watch` in a second terminal (over the local socket) and a
notification command see exactly what the TUI sees.

### 9.2 The bottom area (pinned, at most 7 lines)

```
 ✓ 1 Explore & plan   ● 2 Implement   ◌ 3 Build & validate   ◌ 4 QA                       queue: 2 tasks
 ● Bash  dx verify .                                    turn 9/24 · step 0:41 · 11.2 tok/s · ctx 38K/128K
 ⏱ stage 2: 6:12 so far · usually 6-11 min (8 runs) · at most 21 min (turn budget) · pipeline ~25-40 min
 ? 1 question waiting (since 3 min) · /answer
 [bars4|AUTO|E:medium] > _
```

- **Plan band:** every stage or queued task with `◌` waiting, `●` running, `✓` done, `✗` failed. On a narrow terminal it
  shrinks to `stage 2/4: Implement → next: Build & validate`.
- **Activity line:** what runs now, exactly: reading the prompt (with progress, where the engine reports it),
  thinking, writing, or the tool and its argument; the step's elapsed time; turn and turn budget; speed; context.
  Everything here comes from the engine and the harness, not from the model's own text.
- **Time line:** see 9.3.
- **Attention line:** shown only when something waits for the user (questions, permission requests).

### 9.3 Time estimates: measured ranges, never the model's guess

No surveyed tool shows an ETA, and the one vendor answer on record says it is not possible for cloud agents. This
harness is different: one model, fixed stages, and measured turn times (baseline 2026-11-17: 0.83 min per turn at the
median, 0.71-1.29 min from the 10th to the 90th percentile; the same task twice differed by 14 % at the median and by
60 % at most). So the estimate is a range with its basis shown:

- **History per stage kind and repository** (stage 1-4, each endless phase, a fix task): minutes and turns of
  earlier runs. Shown as the 25th-75th percentile and the number of runs it comes from. No history: no estimate,
  only the elapsed time.
- **Upper bound from the turn budget:** turns left times the 90th-percentile minutes per turn of this session. This
  one is not a guess: the stage cannot take longer.
- **Longer than usual:** past the 90th percentile of its history a stage is marked `longer than usual`. That is also
  an early sign of a stuck run.
- **Pipeline total:** the sum of the remaining stages' medians, plus the last measured verify time of this repository.

The model is never asked how long it will take: agents misjudge their own run time.

### 9.4 Scrollback: one line per step, details on demand

- A tool call is one line with its result: `✓ Edit src/x.cpp (+4 -1)`, `✗ Bash cmake --build (exit 2: x.cpp:41 ...)`.
  Repeated calls collapse: `✓ Read 6 files`.
- **Diffs** after Edit and Write (format from Codex's `diff_render.rs`): header `• Edited path (+N -M)`, line numbers in
  a gutter, `⋮` between hunks, word-level highlight of the changed part, background colours in truecolor and
  256-colour terminals, signs only in 16 colours. At most 12 lines inline; the rest is one line:
  `… 40 more lines · /diff 7`. Setting: `diffs = inline | collapsed | off`, saved across sessions (a toggle that resets
  every session is a common complaint about Claude Code).
- **Stage summary** when a stage ends: files changed with +/- counts, the verify result, minutes, turns, commit.
- **Full detail on demand:** `/diff N`, `/show N` (one step's full output), `/log` (the session log in `$PAGER`).
  Everything is on disk; the scrollback stays readable after hours.

### 9.5 Links

File paths with line numbers are OSC 8 hyperlinks: to the editor (`vscode://file/C:/path:41`, configurable:
`vscode`, `cursor`, `file`, `none`) or `file://`. Windows Terminal (1.4+), kitty, WezTerm, foot, Ghostty, Alacritty
and VTE terminals support them; tmux 3.4+ needs `terminal-features "*:hyperlinks"`. Where links are not supported the
text `path:41` stays as it is.

### 9.6 Notifications

| Event | Default |
|---|---|
| a question or a permission request waits | notify |
| a stage failed, or a run stopped as stuck | notify |
| the pipeline or the queue is done | notify |
| a stage is done | title and progress only |

- **Only when the terminal is not in focus** (focus events, `CSI ?1004h`), as Codex does by default.
- **Channels:** BEL always (Windows Terminal can flash the taskbar on it); OSC 777, OSC 9 or OSC 99 where the terminal
  supports one (probe for OSC 99 as Crush does, else choose by terminal); a `notify` command from the config that gets
  the event as JSON, for a phone (for example ntfy) during long unattended runs.
- **Taskbar and tab progress** with OSC 9;4: indeterminate while working, percent of stages done in a pipeline,
  error after a failure, paused while a question waits. Sent again every 5 s (Ghostty clears it after about 15 s).
- **Window title:** `● llm · bars4 · 2/4 Implement`, with `?` in front while something waits.
- In tmux these go through DCS passthrough (`allow-passthrough on`).

### 9.7 Questions from the model

The agent gets an `AskUser` tool (the shape of Claude Code's `AskUserQuestion`, which models already know): 1-4
questions, each with a `header` (at most 12 characters), 2-4 options (`label`, `description`), `multiSelect`, and the
index of the option it recommends. The TUI adds "Other" for free text.

- **Answering:** a mouse click on an option selects it (a second click on a multi-select option clears it); arrow keys
  and Enter, digits as shortcuts, Space for multi-select, Tab to "Other". The answer goes back as `{header: label}`.
  Mouse reporting (`CSI ?1000h`, SGR `?1006h`) is on only while a question waits, so text selection and the scroll
  wheel work normally otherwise. Commands in the model's answers can be clicked the same way: the chosen command goes
  to the TUI's input line (`!command`), not run.
- **Never block an unattended run:**
  - interactive session: notify, show a countdown (default 10 minutes, paused while the terminal is in focus), then
    take the recommended option and tell the model that the user did not answer;
  - pipeline and endless runs: take the recommended option at once, and keep the question in a "decisions to review"
    list that the recap shows;
  - permission requests are never answered by default: a timeout means "no", and the step continues another way or
    ends as "needs the user".
- `/answer` reopens a question that timed out; the model gets the late answer as a steering message.

### 9.8 Steering and interrupts

- Enter while the model works: a steering message, added at the next tool boundary, shown in grey until it is
  delivered; Up takes it back. Never mid-generation: at 11 tokens/s an interrupt wastes minutes.
- Tab: queue the text as the next task instead.
- Esc: stop the current step. Esc Esc: stop the run.

### 9.9 Recap when the user comes back

After the terminal was out of focus for 3 minutes or more, the first focus or key press prints a short recap: stages
done, commits, failures, decisions taken by default, questions waiting, and the time estimate. It is built from the
event log, not by the model: a model-written recap would cost minutes of local generation.

### 9.10 Terminals and fallbacks

- Colour: truecolor when `COLORTERM` says so or `WT_SESSION` is set, else 256 colours, else 16; `NO_COLOR` turns colour
  off.
- Below 60 columns: a compact bottom area (one plan line, one activity line).
- Output not to a terminal (a log, a pipe, the benchmark): plain lines, no redraw, no escape sequences.
- Window size changes redraw the bottom area at once.
