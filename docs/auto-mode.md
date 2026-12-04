# Auto mode: unattended work with a daily review (design, 2026-11-21)

Status: built on 2026-11-21 (see section 11 for the points that differ from the text).

This document is the full specification of 5 stages. A developer (a person or a model) who has not seen the earlier
discussion must be able to build each stage from this text and the code. Section 2 lists the rules for that developer.

## 1. Purpose

### 1.1 The problem

The model works 2 to 3 hours each day. The machine can run it almost 24 hours. The cause is not compute. The cause is
that each task needs the user to write it and to check its result, and the user has other work.

### 1.2 The goal

- The model works on side projects without a prompt from the user.
- A prompt from the user gets the model at once. The unattended work stops, then continues later.
- At the end of the day the user reads 1 note in Obsidian. The note is short and built from facts.
- The user answers at most 5 questions in that note. The answers change the goals and the work of the next day.
- The model's work never changes the user's checkout, the default branch, or a remote.

### 1.3 The token budget

Measured on this machine (see `docs/native-plan.md`):

| Model | Role | Output speed | Tokens in 24 h |
|---|---|---|---|
| Qwen3.8-Flash-Next | main, code changes | 5 to 8 tok/s | 430K to 690K |
| Inkling-2-Mini | helper, review, small changes and short text | 10 to 15 tok/s | 860K to 1.3M |

Prefill on the helper is about 110 tok/s. The budget is small. Each stage must spend tokens only on work that a command can accept
or reject.

### 1.4 What "self-improving" means here

The weights do not change. The model does not learn. Three things can improve, and all are files:

1. The backlog: items that failed get a better description or a better check.
2. The lessons file: short rules that the harness adds after a failure and gives to each later task.
3. The harness: a change to a prompt or a gate is kept only when the measured pass rate does not go down.

### 1.5 Not in scope

- Fine-tuning or any change to model files.
- A push to a remote, a merge into the default branch, a pull request.
- Notifications to a phone (planned separately in `docs/native-plan.md`, section 9.6).
- The Python harness (`harness/`). Auto mode is native only.
- More than 1 unattended task at a time. Each model owner serves 1 request at a time.

## 2. Rules for the developer

1. Build 1 stage in 1 session. Do not start the next stage in the same change.
2. Before each stage, read the files in its "Read first" list in full. Do not write code from this document alone.
3. Where this document and the code disagree about existing behaviour, the code is correct. Report the difference.
4. Follow `CLAUDE.md`: ASD-STE100 prose, Conventional Commits, no em-dashes, no attribution lines, comments only for
   a non-obvious reason, no ticket or stage names in code or comments.
5. Do not commit. The user asks for each commit.
6. Tests must never touch the user's real vault or real state folder. Section 2.3 says how.
7. Update `docs/native-plan.md` and the `usage()` text in `native/src/main.cpp` in the same change as the code.
8. Do not add a dependency. Use `nlohmann::json` (already used as `json`), `std::filesystem`, and the modules below.

### 2.1 Build

Run from Git Bash. The MSYS2 clang64 folder must be first on `PATH`.

```bash
export PATH="/c/msys64/clang64/bin:$PATH"
cd native
cmake --preset dev        # only when build/dev is missing or CMakeLists.txt changed
cmake --build --preset dev
```

Known problems:

- A running model owner locks `llm.exe`. The link then fails with "Permission denied". Run `llm stop --model inkling`
  and `llm stop` before the build. Read the full linker output; a filter for compiler errors hides this failure.
- A configure without the clang64 `PATH` breaks `build/dev` ("rules.ninja" missing). Configure again with the `PATH`.
- A Python edit script inside a Bash heredoc loses backslashes. Use the Edit tool, or write the script to a file.
- On Windows `argv` is in the ANSI code page. Text from the command line that can hold non-ASCII letters must come
  from `utf8_args()` in `main.cpp`. An environment variable with a path must be read with `_wgetenv`.

### 2.2 Modules that exist (use them, do not copy them)

| Module | What it gives |
|---|---|
| `native/src/vault.h` | `find`, `read`, `write_note` (safe paths), `project_folder`, `sync`, `task_note`, `fold` |
| `native/src/pipeline.h` | `git`, `head`, `is_git`, `tree_clean`, `checkpoint`, `rollback`, `verify_gate`, `route_task` |
| `native/src/check.h` | `verify`, `run_contract`, `toolchain_dirs`, `compress_output` |
| `native/src/tui.h`, `tui.cpp` | the task loop with every gate: `app::worker_loop`, `app::run_task` |
| `native/src/agent.h` | `agent::run`, the stop reasons |
| `native/src/owner.h`, `ipc.h` | the model owner process and its socket protocol |
| `native/src/proc.h` | child processes with a timeout and a kill of the process tree |
| `native/src/dirs.h` | `dirs::state()`, `dirs::runtime()`, `dirs::config()` |
| `native/src/permissions.h` | `perm::policy`: which command classes the worker may run |
| `native/src/repos.h` | the repositories llm knows, `repos::source_hash` |

Facts that the design depends on. Verify each one in the code before use.

- `llm tui` without a terminal reads lines from stdin, runs the queued work, and exits when the queue is empty
  (`app::read_plain`).
- `llm tui --script-model FILE` takes the model's answers from a file, 1 response JSON per line. Tests use it.
- After each task the TUI runs `llm verify` on a changed tree, makes an `auto: <title>` commit when the tree was clean
  at the start, queues "Fix verify after ..." and "Continue ..." tasks by itself, and writes the vault task note.
- The owner starts with `--parallel 1` and `--cache-ram N` (`engine_args` in `settings.cpp`). The host prompt cache
  keeps the state of earlier prompts in RAM: 8192 MiB for the main model, 1024 MiB for the helper.
- The owner handles 1 connection at a time in 1 thread (`run_owner` in `owner.cpp`). A second request waits in the
  socket queue until the first request ends.
- The worker may not run `git commit`, `git push`, history changes, recursive deletes, installs or admin commands
  unless `permissions.json` allows the class. The defaults deny all of them.

### 2.3 Tests

- Each stage adds checks to `tools/test_native_auto.py` (new in stage 1). Run it with `python -I`.
- Copy the helpers of `tools/test_native_tui.py`: `check`, `git`, `write`, `new_repo`, `run_tui`. Look at how `run_tui`
  sets the home folder, so that `dirs::state()` points into a temporary folder.
- Each test makes its vault with `tempfile.TemporaryDirectory()` and gives it with `--vault PATH`. Each test process
  also gets `LLM_VAULT=off` in its environment, so a missing `--vault` cannot reach the real vault.
- A test that needs a model uses `--script-model`. No test loads a real model.
- After a change, run all 4: `test_native_auto.py`, `test_native_vault.py`, `test_native_tui.py`,
  `test_native_lineedit.py`. The console-key checks of the lineedit test depend on window focus; run it again when
  only those fail.

## 3. Architecture

### 3.1 Parts

```
 Obsidian vault (the user reads and edits)            State folder (the harness only)
 llm/<project>/<project> goals.md      user           dirs::state()/auto/runs.jsonl
 llm/<project>/<project> backlog.md    both           dirs::state()/auto/logs/<date>/<run>.log
 llm/<project>/<project> lessons.md    both           dirs::state()/auto/worktrees/<project>/
 llm/daily/<date>.md                   both           dirs::runtime()/auto.sock
        ^                |
        | notes          | goals, items, answers
        |                v
   +---------------------------+     child process, 1 at a time     +------------------------+
   | llm auto run (supervisor) | ---------------------------------> | llm tui <worktree>     |
   | no model in this process  | <--- run records (runs.jsonl) ---- | all gates, vault notes |
   +---------------------------+                                    +------------------------+
                                                                              |
                                              background requests             | interactive requests
                                                        v                     v   (the user's llm tui, llm ask)
                                                   +-------------------------------+
                                                   | model owner (1 per model)     |
                                                   | interactive first, preemption |
                                                   +-------------------------------+
```

### 3.2 Decisions

| Decision | Reason |
|---|---|
| The supervisor runs each item as a child `llm tui` process. | `app::run_task` has every gate. A second copy of that logic would drift. A crash of a child does not stop the supervisor. |
| The work happens in a linked git worktree on the branch `llm/auto`. | The user's checkout, index and build folder are never touched. The worktree keeps its own build folder, so builds stay incremental. |
| The backlog is a Markdown note in the vault. | The user reviews and edits it in Obsidian. The harness is the only writer of the machine fields. |
| An item needs a check command to run. | Without a check, "done" is the model's own claim. |
| The worker asks by a `QUESTION:` line in its report. | No new tool. The supervisor parks the item and goes to the next one. |
| State is in files and git, never in a model context. | A fresh context for each item costs a prefill and removes drift. This is the pattern of the long-running harnesses in the sources (section 11). |
| Preemption happens in the model owner. | The owner is the 1 place that sees both kinds of requests. Clients need only a retry. |

### 3.3 Words used in this document

| Word | Meaning |
|---|---|
| project | a git repository that has a goals note with `auto: on` |
| main repository | the user's checkout of a project |
| worktree | the linked git worktree of a project that the supervisor owns |
| item | 1 entry of a backlog |
| run | 1 child `llm tui` process for 1 item, or 1 TUI task of the user |
| run record | 1 JSON line in `runs.jsonl` |
| supervisor | the `llm auto run` process |
| interactive request | a model request from the user's TUI, `llm ask` or `llm agent` |
| background request | a model request from a child of the supervisor |

The TUI command `/auto` (worker questions on or off) is a different thing and keeps its name.

## 4. File formats

All notes are UTF-8 with `\n` line ends. All writes go through `vault::write_note` or the same safe-path checks.
A note is written to a temporary file in the same folder and then renamed over the target.

### 4.1 Goals note: `llm/<project>/<project> goals.md`

Made once by `llm auto add`. After that the harness changes only the front matter keys that a command sets. The body
belongs to the user.

```markdown
---
tags: [llm/goals]
repo: "C:\\Users\\oleks\\Projects\\shredborne"
auto: on
priority: 2
approve: ask
daily_turns: 400
---
# shredborne goals

## Now
- A playable first level with 1 enemy type.

## Later
- Controller support.

## Never
- No change to the save file format.

## Notes for the worker
- Build with the `dev` preset. The game needs the assets folder next to the executable.
```

| Key | Values | Default | Meaning |
|---|---|---|---|
| `repo` | absolute path | set by `add` | the main repository |
| `auto` | `on`, `off` | `on` | `off`: the supervisor skips the project |
| `priority` | 1 to 9 | 5 | 1 is first. Equal priority: the project that ran longest ago goes first |
| `approve` | `ask`, `all` | `ask` | `ask`: an item that the model proposed runs only after the user accepts it. `all`: it runs at once |
| `daily_turns` | integer | 400 | the sum of model turns that the project may use in 1 calendar day |

The parser reads only the block between the first 2 `---` lines. It accepts `key: value` lines, with or without
quotes. An unknown key is kept as it is. A missing or bad value takes the default. The body is given to the worker as
text, cut at 6000 characters.

### 4.2 Backlog note: `llm/<project>/<project> backlog.md`

```markdown
---
tags: [llm/backlog]
---
# shredborne backlog

Items run from the top. Move a line to change the order. Change `state` to `ready` to accept a proposed item.

## Items

- [ ] B-0007 Add a pause menu with Resume and Quit
  - state: ready
  - check: `ctest --preset dev -R pause_menu`
  - source: user
  - tries: 0

- [ ] B-0008 Cover the tile loader with tests
  - state: proposed
  - check: `ctest --preset dev -R tile_loader`
  - source: ladder/tests
  - why: the file `src/tiles.cpp` has no test
  - tries: 0

- [ ] B-0005 Fix the camera shake on resize
  - state: blocked
  - check: `ctest --preset dev -R camera`
  - source: user
  - tries: 3
  - question: Q-0005-1 The check `camera` does not exist. Which test covers the shake?
  - options: a) write a new test | b) drop the item

- [x] B-0003 Show the frame time in the debug overlay
  - state: done
  - check: `ctest --preset dev -R overlay`
  - source: user
  - tries: 1
  - done: 2026-11-21 commit a1b2c3d4e5

## Notes

Text below this heading belongs to the user. The harness never changes it.
```

Rules for the parser (`backlog::parse`):

1. An item starts at a line that matches `^- \[( |x|X)\] (B-\d{4,}) (.+)$`. Its title is group 3.
2. The item's fields are the lines that follow and match `^\s+- ([a-z_]+): (.*)$`. The first `: ` splits key and value.
3. Any other indented line below an item is a user line. It is kept in place, in order, and is given to the worker as
   part of the item text.
4. The item ends at the next item line, at a line that starts with `## `, or at the end of the file.
5. Lines before `## Items`, and from the first `## ` heading after the last item to the end, are kept byte for byte.
6. A line that looks like an item but has no ID (`- [ ] Add a pause menu`) is a user item. `parse` gives it the next
   free ID, `state: ready` when it has a `check` field, else `state: proposed` with `source: user`, and the daily
   note asks for the check.
7. The next free ID is the highest ID in the file plus 1, with 4 digits and leading zeros.
8. The `check` value is taken without its backticks. An empty value means "no check".
9. `[x]` and `state: done` must agree. When they differ, the checkbox is correct: the user ticked or cleared it.
   A cleared box on a done item sets `state: ready` and `tries: 0`.

Item states:

| State | Meaning | Who sets it |
|---|---|---|
| `proposed` | not accepted yet, or has no check | the model, or the parser for a user item without a check |
| `ready` | may run | the user; the harness after an answer; the harness at once when `approve: all` |
| `running` | a run works on it now | the supervisor |
| `done` | the check passed and the commit is on `llm/auto` | the supervisor |
| `blocked` | waits for an answer of the user | the supervisor |
| `dropped` | will not be done | the user, or an answer |

Fields:

| Field | Meaning |
|---|---|
| `state` | see the table above |
| `check` | a shell command, run at the root of the worktree. Exit code 0 means the item is done |
| `source` | `user`, or `ladder/<step>` for an item that stage 4 made |
| `why` | 1 line, for a proposed item |
| `tries` | the number of runs that ended without a passed check |
| `question` | `Q-<item number>-<n>` and the text. Present only in state `blocked` |
| `options` | answers to offer, split by ` | `. Optional |
| `answer` | `<date>: <text>`. Added when the user answered. More than 1 line may exist |
| `done` | `<date> commit <10-letter hash>` |

Writes (`backlog::save`):

- Read the file again immediately before the write. Change only the lines of the items that this write is about.
  Find them by ID. Keep every other line byte for byte.
- If the file's size or change time differs from the values at the read, read and apply again. Try 3 times, then
  report an error and change nothing.
- When a user edit removed an item that the supervisor is about to update, add nothing and log 1 line.

### 4.3 Run record: 1 line of `dirs::state()/auto/runs.jsonl`

```json
{"time":"2026-11-21T14:03:55","run":"20261121-140012-B-0007","source":"auto","project":"shredborne",
 "repo":"C:\\Users\\oleks\\Projects\\shredborne","worktree":"C:\\Users\\oleks\\.llm\\state\\auto\\worktrees\\shredborne",
 "branch":"llm/auto","item":"B-0007","title":"Add a pause menu with Resume and Quit","outcome":"finished",
 "model":"qwen3.8-flash-next","effort":"medium","turns":17,"budget":28,"seconds":1310,
 "head_before":"<40 letters>","head_after":"<40 letters>","verify":"pass","report":"<at most 4000 characters>"}
```

| Field | Values |
|---|---|
| `source` | `tui` for a task of the user, `auto` for a child of the supervisor, `supervisor` for a line that the supervisor writes itself |
| `run` | the value of the environment variable `LLM_RUN_ID`, empty for `tui` |
| `item` | the value of `LLM_RUN_ITEM`, empty when there is none |
| `outcome` | from the TUI: `finished`, `incomplete`, `continues`, `stopped`. From the supervisor: `accepted`, `check_failed`, `rejected`, `question`, `timeout`, `crashed` |
| `verify` | `pass`, `fail`, `not_run` |
| `check_tail` | supervisor lines only: the last 40 lines of the check command's output |

The line is built in memory and written with 1 write call to a file opened in append mode. No line is longer than
8 KB (the report is cut). A reader skips a line that is not valid JSON.

### 4.4 Lessons note: `llm/<project>/<project> lessons.md` (stage 5)

```markdown
---
tags: [llm/lessons]
---
# shredborne lessons

- 2026-11-21 (B-0005) The test names are in `tests/CMakeLists.txt`; read it before you name a test in a check.
- 2026-11-20 (B-0002) The game exits at once without the `assets` folder; copy it next to a new executable.
```

1 lesson is 1 line of at most 200 characters. The newest is on top. At most 30 lines are kept; the user may delete or
edit any line.

### 4.5 Daily note: `llm/daily/<YYYY-MM-DD>.md`

```markdown
---
tags: [llm/daily]
date: 2026-11-21
written: "2026-11-21 18:00"
---
# 2026-11-21

Worked 9 h 40 min on 2 projects. 6 items accepted, 1 failed, 2 wait for you.

## Questions (2)

### Q-0005-1 shredborne B-0005 Fix the camera shake on resize
The check `camera` does not exist. Which test covers the shake?
- [ ] a) write a new test
- [ ] b) drop the item
answer:

### Q-0009-1 llm B-0009 Add a `--json` flag to `llm models`
The item has no check command. Give a command that fails now and passes when the item is done.
answer:

## Proposed items (3)

Tick an item to accept it.

- [ ] shredborne B-0008 Cover the tile loader with tests (check: `ctest --preset dev -R tile_loader`)
- [ ] llm B-0011 Fix the size_t underflow in the palindrome example (check: `python -I tools/test_examples.py`)
- [ ] llm B-0012 Update the README section "Models" (check: `llm verify .`)

## Ready to merge

### shredborne: 4 commits on `llm/auto`
- B-0007 Add a pause menu with Resume and Quit: [[2026-11-21 a1b2c3d4e5 auto B-0007 Add a pause menu|a1b2c3d4e5]]
- B-0003 Show the frame time in the debug overlay: [[2026-11-21 0f9e8d7c6b auto B-0003 Show the frame time|0f9e8d7c6b]]

To take the work: `git -C "C:\Users\oleks\Projects\shredborne" merge llm/auto`

## Failed or parked

- shredborne B-0005: the check failed 3 times. Last output: `No tests were found!!!` (see the question above)

## Numbers

| Project | Runs | Accepted | Failed | Turns | Model time |
|---|---|---|---|---|---|
| shredborne | 6 | 4 | 1 | 143 | 6 h 10 min |
| llm | 4 | 2 | 0 | 61 | 3 h 30 min |

## Your tasks today

- llm: 3 tasks in the TUI, 3 finished.
```

Rules:

- Every number and every list comes from `runs.jsonl`, the backlog notes and git. No model writes this note.
  A stage may add 1 optional model-written line per accepted item later; the facts stay as they are.
- "Questions" lists the `blocked` items with a `question` field, by project priority, then by ID. At most 5. When more
  exist, 1 line says how many more wait.
- "Proposed items" lists items in state `proposed` that have a check. At most 10.
- "Ready to merge" lists the commits of `llm/auto` that are not in the default branch, per project. The link text is
  the name of the commit note that `vault::sync` writes. Use the same function that `vault.cpp` uses for that name.
- The note is written again each time (see stage 2). A rewrite keeps the user's input: for each `### Q-...` heading
  the ticked options and the text after `answer:` up to the next heading; for each line under "Proposed items" its
  tick. Match questions by ID and proposals by item ID and project name.
- A section without content is left out, except "Numbers".

Answers (`daily::take_answers`):

1. For each `### Q-<id>` block, the answer is: the text of each ticked option, then the text after `answer:`, joined
   by "; ". An empty result means "not answered".
2. Find the item whose `question` field starts with the same ID. If none exists, skip the block (it was applied).
3. Add `- answer: <date>: <text>` to the item and remove the `question` and `options` fields.
4. Set the state: `dropped` when a ticked option or the answer text, in lower case, starts with "drop". Else `ready`.
5. When the question asked for a check command (the item had no `check`), and the answer has text in backticks, set
   `check` to the first such text.
6. Set `tries` to 0.
7. For each ticked line under "Proposed items", set that item to `ready`.
8. Read the daily notes of today and of the 6 days before. A question that got an answer in an older note counts.

## 5. Stage 1: backlog, daily note and answers

The value of this stage alone: the user gets the daily note for their own TUI work, and a place to put goals and tasks.

### 5.1 Read first

`native/src/vault.h`, `native/src/vault.cpp` (all of it), `native/src/main.cpp` (`cmd_vault`, `utf8_args`, `git_root`,
`usage`, `main`), `native/src/tui.cpp` (`run_task`, `vault_record`, `vault_command`), `native/src/dirs.h`,
`tools/test_native_vault.py`, `tools/test_native_tui.py`.

### 5.2 New files

| File | Content |
|---|---|
| `native/src/backlog.h`, `backlog.cpp` | namespace `llm::backlog`: goals front matter, backlog parse and save, item changes |
| `native/src/daily.h`, `daily.cpp` | namespace `llm::daily`: run records (append, read), the daily note, answers |
| `tools/test_native_auto.py` | the tests of auto mode |

Add both `.cpp` files to the source list in `native/CMakeLists.txt`.

### 5.3 Interfaces

```cpp
namespace llm::backlog {

struct goals {
    std::filesystem::path repo;
    bool on = true;
    int priority = 5;
    bool approve_all = false;
    int daily_turns = 400;
    std::string body;  // the note below the front matter
};

struct item {
    std::string id, title, state, check, source, why, question;
    std::vector<std::string> options, answers, user_lines;
    std::string done;
    int tries = 0;
    bool ticked = false;
};

struct project {
    std::string name;    // the folder name below <vault>/llm
    std::string folder;  // "llm/<name>", relative to the vault
    goals g;
};

// Every project that has a goals note, by priority and then by name. A goals note without a readable `repo` is
// skipped and named in *warnings.
std::vector<project> projects(const std::filesystem::path & vault, std::string * warnings);

// Makes the goals note and the backlog note of `repo` when they do not exist. Returns the project.
project add(const std::filesystem::path & vault, const std::filesystem::path & repo, int priority, std::string * error);

std::vector<item> load(const std::filesystem::path & vault, const project & p, std::string * error);

// Applies `change` to the item with this ID, read fresh from the file, and writes the file. False when the item is
// gone or the file kept changing.
bool update(const std::filesystem::path & vault, const project & p, const std::string & id,
            const std::function<void(item &)> & change, std::string * error);

// Adds an item at the end of "## Items" and returns its ID.
std::string append(const std::filesystem::path & vault, const project & p, item it, std::string * error);

// The first item in state ready that has a check, in file order.
std::optional<item> next_ready(const std::vector<item> & items);

}  // namespace llm::backlog
```

```cpp
namespace llm::daily {

struct run_record { /* the fields of section 4.3 */ };

void append_run(const run_record & r);
// The records whose time is on `date` (local time, "YYYY-MM-DD").
std::vector<run_record> runs_on(const std::string & date);

// Writes llm/daily/<date>.md and keeps the user's answers and ticks. Returns the path relative to the vault.
std::string write(const std::filesystem::path & vault, const std::string & date, std::string * error);

// Applies the answers and the accepted proposals of the last 7 daily notes to the backlogs. Returns 1 line per
// change, for the log.
std::vector<std::string> take_answers(const std::filesystem::path & vault);

}  // namespace llm::daily
```

`daily.cpp` and `backlog.cpp` need helpers that are file-local in `vault.cpp` today (front matter text, `yaml_str`,
`split_lines`, `write_if_changed`, the name of a commit note). Move the ones that are needed into a small internal
header `native/src/vault_text.h` and use them from all 3 files. Do not copy them.

### 5.4 Commands

Add `cmd_auto` to `main.cpp`. Its arguments come from `utf8_args()`. Every sub-command accepts `--vault PATH|NAME`.

| Command | Does |
|---|---|
| `llm auto add [REPO] [--priority N]` | runs `vault::sync` for the repository, then `backlog::add`. Prints the 2 note paths |
| `llm auto list` | 1 line per project: name, on or off, priority, counts of items by state |
| `llm auto backlog [REPO]` | prints the items: ID, state, tries, title |
| `llm auto item [REPO] "TITLE" [--check CMD]` | appends an item with `source: user`; `ready` with a check, else `proposed` |
| `llm auto daily [--date YYYY-MM-DD]` | runs `take_answers`, then `daily::write`. Prints the note path and the lines of changes |
| `llm auto answers` | runs `take_answers` only |

`REPO` is a path or a short name (use `repo_arg`). Without it, the git repository around the current folder
(use `git_root`).

### 5.5 Changes to the TUI

In `app::run_task`, after the vault notes are written, append 1 run record with `source: "tui"`. When the environment
variable `LLM_RUN_ID` is set, use `source: "auto"`, and copy `LLM_RUN_ID` and `LLM_RUN_ITEM` into the record. Write
the record also when no vault is found: the record does not depend on the vault. `project` is the folder name that
`vault::project_folder` returns without its `llm/` prefix, or the repository's folder name when there is no vault.
`verify` is `pass` or `fail` when the task ran the verify gate, else `not_run`.

Add `/vault daily` to `app::vault_command`: it runs the same code as `llm auto daily` on the aux thread and prints the
note's link.

### 5.6 Tests (stage 1)

Each line is at least 1 check in `tools/test_native_auto.py`.

1. `auto add` on a new repository makes both notes; a second `auto add` changes neither file.
2. Parse and save without a change gives a byte-identical file, for a backlog that has user lines below items, a
   heading between items, CRLF line ends in 1 line, and text before `## Items`.
3. A user item without an ID gets the next ID; with a `check` it is `ready`, without one it is `proposed`.
4. Ticking a `ready` item by hand makes it `done`; clearing a `done` item makes it `ready` with `tries: 0`.
5. Two `llm auto item` processes that start at the same time on 1 backlog both add their item, with 2 different IDs.
   Run the pair 10 times. Do not add a test-only pause or hook to the product code.
6. `auto item` with a Cyrillic title round-trips.
7. A scripted TUI task appends 1 run record with the right outcome, turns and head values.
8. `auto daily` lists that task under "Your tasks today".
9. A blocked item with a question shows under "Questions"; the test writes an answer; `auto daily` moves the answer to
   the item, sets `ready`, and the question is gone from the rewritten note.
10. An answer that starts with "drop" sets `dropped`.
11. A ticked proposed item becomes `ready`.
12. A rewrite keeps the user's input. The test puts an answer under 1 question of an old daily note (a date 8 days
    back, which `take_answers` does not read), runs `auto daily --date` for that date, and finds the answer text
    still under that question.
13. With 7 questions, the note shows 5 and the line "2 more questions wait".
14. `auto daily` with `--vault` in a temporary folder never creates a file outside that folder and the temporary state
    folder.

### 5.7 Done when

- All tests of section 2.3 pass.
- `llm auto add` on this repository, then 1 real TUI task, then `llm auto daily` gives a correct note in the user's
  vault. The developer asks the user before this step, because it writes to the real vault.

## 6. Stage 2: the supervisor

### 6.1 Read first

Stage 1 files, `native/src/tui.cpp` (`app::run`, `read_plain`, `worker_loop`, `run_task` in full),
`native/src/pipeline.h` and the git part of `pipeline.cpp`, `native/src/check.cpp` (`run_contract` and how it starts a
command with the toolchain `PATH`), `native/src/proc.h`, `native/src/owner.cpp` (`spawn_detached`,
`connect_or_start`), `native/src/ipc.h`, `native/src/permissions.h`.

### 6.2 New files

| File | Content |
|---|---|
| `native/src/supervisor.h`, `supervisor.cpp` | namespace `llm::supervisor`: the loop, the worktree, acceptance, the control socket |

### 6.3 Commands

| Command | Does |
|---|---|
| `llm auto run [--once] [--project NAME] [--until HH:MM] [--report-at HH:MM] [--dry-run]` | the supervisor, in the foreground. `--once`: 1 item, then exit. `--dry-run`: print what would run, start nothing |
| `llm auto start [the same options]` | starts `llm auto run` with `spawn_detached`; the log is `dirs::state()/auto/supervisor.log` |
| `llm auto status` | asks the control socket: running or not, the current project and item, turns, time, the last 3 outcomes |
| `llm auto pause` / `resume` | no new item starts while paused; the running item continues |
| `llm auto stop [--now]` | stops after the running item; `--now` stops the child at once (its work is rolled back) |

The control socket is `dirs::runtime()/auto.sock`, with the protocol style of `ipc.h`: 1 JSON line in, 1 JSON line
out, ops `status`, `pause`, `resume`, `stop`, `stop_now`. `ipc::listener::listen` returns "busy" when a supervisor
already runs: then `llm auto run` prints that and exits with code 1. A separate thread serves the socket.

Hidden test option: `--script-model FILE`, given to each child as it is.

### 6.4 Before the loop starts

1. Find the vault with `vault::find`. Without a vault, print the reason and exit with code 2.
2. Load the permission policy. If `git_push`, `admin` or `delete_tree` is allowed, print which one and exit with
   code 2. Auto mode runs with no user at the keyboard; these classes must stay denied.
3. Run `daily::take_answers`.
4. For each project of `backlog::projects` with `auto: on`: check that `repo` is a git repository with at least 1
   commit. A project that fails the check is skipped and gets 1 warning line in the log and in the daily note.

### 6.5 The worktree

Path: `dirs::state()/auto/worktrees/<project name>`. Branch: `llm/auto`. All git commands here are run by the
supervisor with `pipeline::git`, never by the worker.

`prepare_worktree(project)`:

1. `base` is the default branch of the main repository: the branch that `refs/remotes/origin/HEAD` names when it
   exists locally, else `main`, else `master`, else the branch that the main repository has checked out.
2. If the worktree folder does not exist:
   `git -C <repo> worktree add -B llm/auto <path> <base>` when the branch does not exist, and
   `git -C <repo> worktree add <path> llm/auto` when it does. If `.gitmodules` exists, run
   `git -C <path> submodule update --init --recursive`.
3. If the folder exists but `git -C <path> rev-parse --is-inside-work-tree` fails, run
   `git -C <repo> worktree prune`, remove the folder, and do step 2.
4. Make the worktree clean: `git -C <path> reset --hard` and `git -C <path> clean -fd`. This is safe: the folder
   belongs to the supervisor, and `clean -fd` without `-x` keeps ignored build folders.
5. Bring in the user's new work: `git -C <path> merge --no-edit <base>`.
   - "Already up to date" or a clean merge: continue.
   - A conflict: `git -C <path> merge --abort`. Park the project for this day. Add 1 item to its backlog (state
     `blocked`, `source: supervisor`) with the question: "The branch `llm/auto` conflicts with `<base>`. Discard the
     unmerged auto work, or will you merge by hand?" and the options "a) discard the auto work | b) I merge by hand".
     On the answer "discard": `git -C <path> reset --hard <base>` at the next start, and mark the item `done`.
6. Check `pipeline::exclude_own_files(<path>)`. In a linked worktree `.git` is a file. If the function writes to
   `<path>/.git/info/exclude`, change it to use the path that `git rev-parse --git-path info/exclude` returns.
   Add a test for that.

The supervisor never runs a git command that changes the main repository's checkout, index or `HEAD`. The 2 commands
above that use `-C <repo>` change only the worktree list and the branch `llm/auto`.

### 6.6 The vault and a linked worktree

Two changes in `vault.cpp`, each with tests in `tools/test_native_vault.py`:

1. Identity. In `project_folder`, `sync` and `task_note`, the project's identity (folder name and the `repo:` line of
   the overview) is the main repository: when `git rev-parse --path-format=absolute --git-common-dir` returns a
   folder that is not `<repo>/.git`, the identity is the parent of that folder. Git commands still run in the folder
   that was given. Result: the worktree and the main repository share 1 review area.
2. One commit list for both. `sync` lists the commits of `HEAD` and, when it exists, of `refs/heads/llm/auto`
   (`git log -n N HEAD refs/heads/llm/auto`). A sync from the main repository and a sync from the worktree then give
   the same checklist, and no item is dropped because "its commit left the history". A commit that is only on
   `llm/auto` gets the word `auto` before its subject in the checklist and in the overview table.
3. When the given folder is a linked worktree, `sync` does not write the "working tree" note. That note describes the
   user's checkout.

### 6.7 The loop

```
loop:
  stop requested -> finish (6.11)
  time is past --until -> finish
  the daily notes changed since the last look -> daily::take_answers
  time is past --report-at and the note of today was not written after it -> daily::write
  paused -> wait 5 s, loop
  the system is busy (6.10) -> wait 60 s, loop
  pick a project and an item (6.8)
  none -> stage 4 work if built, else wait 300 s (or until a goals, backlog or daily note changes), loop
  run the item (6.9)
```

### 6.8 Pick

1. Take the projects with `auto: on` that are not parked today, by priority (1 first). Among equal priorities, the
   project whose last run record is oldest goes first.
2. Skip a project whose runs of today used `daily_turns` turns or more (sum of `turns` in the run records with
   `source: auto`).
3. In the project, take `backlog::next_ready`. An item is not taken when it had 2 failed runs today (count the
   supervisor's records with outcome `check_failed`, `rejected`, `timeout` or `crashed` for the item).
4. If the project has no such item, go to the next project.

### 6.9 Run 1 item

1. `prepare_worktree`. Record `head_before = pipeline::head(worktree)`.
2. `backlog::update`: state `running`.
3. Write the task file `dirs::state()/auto/logs/<date>/<run>.task.md`. `<run>` is
   `<YYYYMMDD>-<HHMMSS>-<item id>`. Template:

   ```
   You work alone. No person will read your messages before the work is checked. Do 1 backlog item.

   Item <id>: <title>
   <the item's user lines>
   <"Answers of the user:" and the answer lines, when there are any>

   The harness will run this command at the repository root when you finish. The item is done only when the command
   exits with code 0:
   <check>

   Rules:
   - Change only what the item needs. Do not change the check command's meaning (do not delete or weaken a test to
     make it pass).
   - Do not run git commit, git push or a command that changes git history. The harness commits your work.
   - Run the check command yourself before you stop.
   - If you cannot go on without a decision of the user, stop and end your last message with 1 line that starts with
     "QUESTION: ". Add "OPTIONS: a) ... | b) ..." on the next line when a choice helps.

   Goals of the project:
   <the body of the goals note, at most 6000 characters>

   Lessons from earlier work on this project:
   <the newest 15 lines of the lessons note; leave the heading out when the note does not exist>
   ```

4. Start the child with `proc::run` (it gives an empty stdin, a time limit, a stop flag and a kill of the process
   tree). Its `on_output` callback appends each piece of output to `dirs::state()/auto/logs/<date>/<run>.log`:

   ```
   <self> tui <worktree> --task-file <task file> --effort auto --vault <vault path>
   ```

   Environment for the child: `LLM_RUN_ID=<run>`, `LLM_RUN_ITEM=<item id>`, `LLM_PRIORITY=background` (used in
   stage 3), `NO_COLOR=1`. `proc::run` has no environment argument and the child inherits the supervisor's
   environment. The supervisor runs 1 child at a time, so it sets these variables in its own environment before the
   start. It also calls `self_first_on_path` (in `main.cpp`) once at its start, so that a check such as
   `llm verify .` finds this `llm` executable.
5. Wait for the child. Wall-clock limit: 120 minutes (`ITEM_TIMEOUT_S = 7200`). At the limit, or on `stop_now`, kill
   the child's process tree.
6. Read the run records with this `run` value. The child may write more than 1 (the task, then "Continue ..." or
   "Fix verify after ..." tasks that the TUI queued itself). The last record is the result. `turns` of the item is
   the sum.
7. Decide:

   | Condition, first match | Supervisor outcome | Action |
   |---|---|---|
   | the child was killed at the time limit | `timeout` | reject (step 9) |
   | the child's exit code is not 0, or it wrote no record | `crashed` | reject |
   | the last report has a line that starts with `QUESTION:` | `question` | reject, then park with that question (step 10) |
   | the last outcome is not `finished`, or `verify` is `fail` | `rejected` | reject |
   | else | go to step 8 | |

8. Acceptance. The supervisor runs the check itself in the worktree, with the toolchain `PATH` that `run_contract`
   uses and a limit of `pipeline::CRITERION_TIMEOUT_S`. Take that code out of `check::run_contract` into a function
   that both use:

   ```cpp
   namespace llm::check {
   struct command_result { int exit_code = -1; bool timed_out = false; bool stopped = false; std::string tail; };
   command_result run_command(const std::filesystem::path & repo, const std::string & command, int timeout_s,
                              const std::atomic<bool> * stop = nullptr);
   }
   ```

   - Exit code 0: the tree must be clean now (`pipeline::tree_clean`), because the TUI committed the work as
     `auto: ...`. If it is not clean, commit the rest with `pipeline::checkpoint(worktree, "<id> <title>", true)`.
     If `head` equals `head_before` (nothing was committed), the outcome is `rejected` with the report "the check
     passed without a change": set the item to `blocked` with the question "The check passes without any change. Is
     the item done already, or is the check too weak?" and the options "a) it is done | b) I will change the check".
     Else: outcome `accepted`; `backlog::update` sets `[x]`, state `done`, `done: <date> commit <hash>`.
   - Any other exit code: outcome `check_failed`, keep the last 40 lines as `check_tail`, reject (step 9).
9. Reject:
   - Keep the failed work for inspection: `git -C <worktree> update-ref refs/llm/failed/<run> HEAD`, and when the
     tree is not clean, first commit it with the message `auto: failed <id>`.
   - Then `git -C <worktree> reset --hard <head_before>` and `git -C <worktree> clean -fd`.
   - `backlog::update`: `tries` plus 1; state `ready` when `tries` is below 3, else `blocked` with the question
     "The item failed 3 times. The last check output is: `<last line of check_tail or of the report>`. Change the
     item, or drop it?" and the options "a) I will change the item | b) drop the item".
10. Park with a question: `backlog::update`: state `blocked`, `question: Q-<item number>-<n> <text>`, `options` when
    the worker gave them. `<n>` is 1 plus the number of `answer` lines of the item.
11. Append the supervisor's run record. Run `vault::sync(vault, worktree, 40)`.

### 6.10 "The system is busy"

No new item starts while 1 of these is true. The check costs no model time.

- Free physical memory is below the reserve plus 2 GB (`mem::query`, `engine_settings::default_reserve_gb`).
- A file `dirs::state()/auto/hold` exists. The user makes it to keep the machine free (for example during a firmware
  build), and deletes it later. `llm auto pause` is the same switch for a running supervisor.

A CPU-load rule is not part of this stage. Stage 3 handles the model; the user's builds and the worker's builds
compete at normal priority. The child is started with a lower process priority (Windows: `BELOW_NORMAL_PRIORITY_CLASS`;
Linux: `nice` 10) so the user's own work goes first. `proc::run` has no such option today: add 1 argument with a
default that keeps every existing call as it is.

### 6.11 Finish

1. `daily::take_answers`, then `daily::write` for today.
2. Close the control socket and exit with code 0.

The supervisor does not stop the model owners. They stay loaded for the user.

### 6.12 Start at login

Document both in `docs/native-plan.md`. Do not install either from code.

Linux, `~/.config/systemd/user/llm-auto.service`:

```ini
[Unit]
Description=llm auto mode

[Service]
ExecStart=%h/.local/bin/llm auto run
Restart=on-failure
RestartSec=60

[Install]
WantedBy=default.target
```

Windows: a Task Scheduler task "At log on" that runs `llm.exe auto start`.

### 6.13 Tests (stage 2)

All with `--script-model`, a temporary vault, a temporary home, and a temporary git repository with a check command
such as `python -I check.py` that tests for a file's content.

1. `auto run --once` on a ready item whose scripted worker writes the file: the item is `done` with a commit hash, the
   commit is on `llm/auto`, the main repository's `HEAD`, index and files did not change, a daily note exists.
2. The scripted worker does nothing useful: outcome `check_failed`, `tries: 1`, state `ready`, the worktree head is
   `head_before`, and `refs/llm/failed/<run>` exists.
3. Three failures: the item is `blocked` with the "failed 3 times" question.
4. The worker's report ends with `QUESTION: ...` and `OPTIONS: ...`: the item is `blocked` with that question and the
   options; the worktree is rolled back.
5. The check passes without a change: the "passes without any change" question.
6. A second `auto run` while the first runs prints "busy" and exits with code 1.
7. `auto status`, `pause`, `resume` and `stop` work against a running supervisor (use a worker script that waits in a
   shell command).
8. `--dry-run` prints the project and the item and starts no child.
9. A project with `auto: off` is not picked. A project over its `daily_turns` is not picked.
10. Priority: with 2 projects, the one with the lower number runs first.
11. The default branch got a new commit: the next run's worktree has it. A conflict parks the project with the
    conflict question, and the other project still runs.
12. With `git_push` allowed in the permissions file, `auto run` exits with code 2.
13. The vault: after a run from the worktree, the project has 1 review area, the checklist has the auto commit with
    the word `auto`, and a later `llm vault sync` from the main repository keeps that item.
14. `exclude_own_files` works in a linked worktree.

### 6.14 Done when

- The tests pass.
- A real run: the user puts 2 small ready items into this repository's backlog; `llm auto run --once` twice; both are
  accepted or correctly rejected; the daily note is right; `git status` in the main repository shows no change.

## 7. Stage 3: priority and preemption in the model owner

### 7.1 Read first

`native/src/owner.cpp` (all), `native/src/owner.h`, `native/src/ipc.h`, `ipc.cpp`, `native/src/host.h`, `host.cpp`,
`native/src/settings.cpp` (`engine_args`), `tools/native_speed.py`, and in the llama.cpp tree the server's handling
of `--cache-ram` (search for `cache_ram` and `prompt_cache`).

### 7.2 Behaviour

- A request has a priority: `interactive` (the default) or `background`.
- Interactive requests run first, in the order of arrival.
- A background request runs only when no interactive request waits and the hold time is over.
- When an interactive request arrives while a background request runs, the owner stops the background request at the
  next token and answers it with `{"error":"preempted","preempted":true}`. Then the interactive request runs.
- Hold time: for 20 s after the end of an interactive request, no background request starts
  (`INTERACTIVE_HOLD_S = 20`). An agent turn of the user is followed by a tool call and the next request; without
  the hold, background work would run between the 2 and push the user's prompt state out of the slot.
- A preempted background client waits and sends the same request again. The agent above it sees 1 slow request.
- `status` and `stop` get an answer at once, also while a request runs.

### 7.3 Protocol change

Request: `{"op":"chat"|"complete","body":"...","prio":"background"}`. Without `prio`, the request is interactive.
The `status` reply gains `"busy":"interactive"|"background"|"idle"` and `"waiting":<number>`.

Client side (`ask_owner`, `complete_owner`): when the environment variable `LLM_PRIORITY` is `background`, send
`"prio":"background"`. On a reply with `"preempted":true`, or when the owner answers `{"wait":true}` (see below),
wait 2 s and send the request again, until the `interrupted` flag is set. There is no retry limit: the user's work
may take hours.

### 7.4 Owner change

Replace the 1-thread accept loop of `run_owner` with 2 threads.

- The accept thread accepts a connection, reads its first line with a 5 s limit, and:
  - `status`: answers and closes.
  - `stop`: answers, sets `stopping`, wakes the work thread.
  - `chat` or `complete` while memory is low: answers with the existing "free memory is below" error.
  - `chat` or `complete` with `prio: background`: if a background request already waits or runs, answer
    `{"wait":true}` and close (only 1 supervisor child exists; a second background client must retry). Else put the
    connection into the background place (a single optional).
  - any other `chat` or `complete`: push it to the interactive queue. If the running request is a background request,
    set its `preempt` flag.
- The work thread takes the next request: the front of the interactive queue; else, when
  `now - last_interactive_end >= INTERACTIVE_HOLD_S`, the background place; else it waits on a condition variable
  with a 1 s limit.
- The `should_stop` function of a background request also returns true when `preempt` is set. After the engine
  returns, a preempted request is answered with `{"error":"preempted","preempted":true}`.
- A waiting client that closed its socket (`conn::peer_closed`) is dropped when the work thread takes it.
- Keep the memory watchdog, the `evict` path and the exit codes as they are. On `stopping` or `evict`, answer each
  waiting connection with an error line before the exit.

All shared state (the queue, the background place, the flags, `last_interactive_end`) is under 1 mutex. The engine
call itself runs outside the mutex.

### 7.5 The cost of a switch, and the measurement that decides the design

The owner has 1 slot. A switch from the background conversation to the user's conversation replaces the slot's
state. The server's host prompt cache (`--cache-ram`) is expected to save the old state to RAM and to restore it when
a prompt with the same start comes back. If that works, a switch costs a state copy and not a full prefill.

Measure before the rest of the stage is accepted. Add a mode to `tools/native_speed.py` (`preempt`):

1. Send background request A: a 20K-token prompt, 200 output tokens. Record the `timings` of the reply.
2. Send A again with 1 more user message, as a background request. While it generates, send interactive request B
   (a 4K-token prompt of other text).
3. Record: the time from B's send to B's first token; then the retry of A: its `cached_tokens` and `prompt_tokens`.
4. Send B again with 1 more message; record its `cached_tokens`.

Accept when, for both models:

- B's first token comes within (B's own prefill time + 3 s) after its send.
- The retry of A reads less than 10% of its prompt again (`prompt_tokens` < 0.1 x the prompt's token count).
- The second B also reads less than 10% of its prompt again.

If the retry of A reads its whole prompt again, the prompt cache does not cover this case. Then use the fallback, and
only then:

- Start the engine with `--slot-save-path <dirs::state()>/slots`.
- Before a preempted or finished background request gives the slot to an interactive request, save the slot
  (the server's slot save action; call the route handler the way `host.cpp` calls the chat routes).
- Before the next background request, restore it. Delete the file after the restore.
- A 20K-token state with q8_0 KV is several hundred MB; check the save and restore times in the same measurement.

Write the measured numbers into `docs/native-plan.md`.

If the non-streamed reply of `host::complete` has no `timings` object, extend the reply of the `complete` op with the
same `timings` JSON that the `chat` op sends.

### 7.6 Tests (stage 3)

The owner needs a model, so the queue logic must be testable without one. Put the queue and its rules into a class
with no engine in it (`request_queue` in `owner.cpp` or a new `owner_queue.h`): `push_interactive`, `offer_background`,
`take(now)`, `on_done(now)`, `should_preempt()`. Test it through a hidden command `llm owner-test` that reads JSON
lines (the style of `llm pipeline-test`), from `tools/test_native_auto.py`:

1. Interactive requests come out in order.
2. A background request does not come out while an interactive one waits.
3. A background request does not come out during the hold time, and comes out after it.
4. `should_preempt` is true only when a background request runs and an interactive one waits.
5. A second background offer is refused.
6. `status` text for idle, interactive and background.

With a real model (run by hand, results in the docs): the `preempt` mode of `native_speed.py`, and 1 live check:
`llm auto run` works on an item, the user runs `llm ask "..."`, the answer starts without a wait for the background
turn, and the item still ends correctly.

### 7.7 Done when

- The queue tests pass, and the 4 test files of section 2.3 pass.
- The measurement meets the limits of 7.5, with the prompt cache or with the fallback.
- `llm status` answers within 1 s while a request runs.

## 8. Stage 4: work when the backlog is empty

Without this stage the supervisor waits when no item is ready. This stage gives it a ladder of 5 steps. A step either
makes backlog items, or does 1 fixed kind of work with a check that the supervisor can run.

### 8.1 Read first

Stage 2 files, `native/src/main.cpp` (`cmd_request`, `cmd_ask`: how 1 request is sent to a model without an agent),
`native/src/pipeline.h` (`route_question`), `native/src/vault.cpp` (how a commit's diff is read and cut).

### 8.2 Rules for all steps

- The ladder runs for 1 project at a time, in the order of section 6.8, when that project has no ready item.
- Each step has a limit per project and per day (the table below). The count comes from run records with
  `source: supervisor` and the field `"step":"<name>"`.
- An item that a step makes gets `source: ladder/<step>`. Its state is `ready` when the goals note has `approve: all`,
  else `proposed`.
- No step proposes while the project has 10 or more items in state `proposed`. The user must clear the list first.
- No step makes an item whose title, folded with `vault::fold`, equals the title of an item that exists in any state.
- When every project went through the ladder and no step did or made anything, the supervisor sleeps 30 minutes, or
  until a goals, backlog or daily note changes, or until the default branch of a project gets a new commit.

| Step | Order | Model | Limit per project per day |
|---|---|---|---|
| `repair` | 1 | main (as an item) | 1 |
| `review` | 2 | helper, 1 request per commit | 10 commits |
| `docs` | 3 | main (as an item) | 1 |
| `tests` | 4 | main, 1 request | 1 |
| `propose` | 5 | main, 1 request | 1 |

A "request" here is 1 model call without tools, sent with `complete_owner` and `LLM_PRIORITY=background` semantics
(set `"prio":"background"` directly). It must ask for JSON only, and the supervisor must parse the reply with
`json::parse` without exceptions; a reply that is not valid JSON, or has the wrong shape, is dropped and logged.

### 8.3 Step `repair`

1. `prepare_worktree`. Run `pipeline::verify_gate` in the worktree.
2. On PASS, the step did nothing.
3. On FAIL, append an item: title "Fix the failing build or tests", `check: llm verify .`, `why:` the last line of
   the verify output. This item is always `ready`: a broken tree blocks every other item.

### 8.4 Step `review`

For each commit on `llm/auto` that is not in the default branch and has no review record yet (keep the reviewed
hashes in `dirs::state()/auto/reviewed/<project>.txt`), newest first, up to the limit:

1. Take the commit's message and diff, cut at 40000 characters (the helper's context is 64K tokens).
2. Send 1 request to the helper model. System text: "You review 1 commit. Report only defects that you can point to
   in the diff: a wrong result, a crash, a lost error, a test that cannot fail. Do not report style." The reply must
   be `{"findings":[{"file":"...","line":N,"severity":"high|low","defect":"...","failing_input":"..."}]}`.
3. For each finding with `severity: high`: append an item "Fix: <defect, at most 80 characters>", with `why:`
   `<file>:<line>, found in the review of <hash>`, and no check. An item without a check stays `proposed` and the
   daily note asks the user for the check, or the user drops it. The review model must not invent a check command.
4. Write all findings into the commit's note in the vault, under a heading `## Review by <model>`, with
   `vault::write_note(..., append = true)`. Add the hash to the reviewed list.

When no helper model is installed, the step is skipped.

### 8.5 Step `docs`

Only when the project had an accepted item since the last `docs` run. Append and run at once 1 item:

- Title: "Bring the documentation in line with the code changes since <date>".
- Task text addition: "Change only documentation files (`*.md`, `docs/`). Correct statements that the listed commits
  made wrong. Do not add new sections." plus the subjects of those commits.
- `check: llm verify .`
- Extra acceptance rule in the supervisor for items with `source: ladder/docs`: after a passed check, if
  `git diff --name-only <head_before> HEAD` names a file that is not `*.md` and not below `docs/`, the outcome is
  `rejected`.

### 8.6 Step `tests`

1 request to the main model with the output of `llm map <worktree> --max-chars 12000` and the list of test files
(names only). The reply must be `{"items":[{"title":"...","file":"...","check":"..."}]}` with at most 3 items. Each
becomes a `proposed` item with `why: <file> has no test`. The check command that the model proposes is kept, and the
user sees it in the daily note before the item can run (this step always makes `proposed` items, also with
`approve: all`: a model-written check for a model-written test needs 1 look by a person).

### 8.7 Step `propose`

1 request to the main model with: the body of the goals note, the titles and states of all backlog items, the last
20 commit subjects, and the lessons. The reply must be `{"items":[{"title":"...","why":"...","check":"..."}]}` with
at most 3 items. System text: "Propose the next small steps toward the goals under 'Now'. Each step must be doable in
1 session of about 25 model turns and must have a command that fails now and passes when the step is done. Propose
nothing that 'Never' forbids. Propose nothing when the goals are met." Each becomes an item by the rules of 8.2.

### 8.8 Tests (stage 4)

With `--script-model` for the child and a second scripted source for the requests (`--script-requests FILE`, hidden,
1 reply per line):

1. `repair`: a repository whose verify fails gets the fix item in state `ready`.
2. `review`: a reply with 1 high and 1 low finding makes 1 proposed item without a check; the commit note gains the
   review section; a second pass does not review the same commit again.
3. `review`: a reply that is not JSON makes no item and does not stop the supervisor.
4. `docs`: a scripted worker that also changes a `.cpp` file is rejected and rolled back.
5. `tests` and `propose`: items appear as `proposed`; with `approve: all`, `propose` items are `ready` and `tests`
   items stay `proposed`.
6. No step proposes when 10 proposed items exist.
7. A duplicate title (also in another letter case) is not added.
8. The limits per day hold over 2 passes.

### 8.9 Done when

The tests pass, and 1 real night run on 1 project gives a daily note where each proposed item is sensible enough to
accept or to drop in under 30 s of reading. The user judges this; record the result in `docs/native-plan.md`.

## 9. Stage 5: numbers and lessons

### 9.1 Read first

Stage 1 and 2 files, and `tools/bench_tasks/`.

### 9.2 `llm auto stats [--days N] [--project NAME]`

Reads `runs.jsonl` (default: 7 days). Prints, per project and in total, and per model:

| Number | Definition |
|---|---|
| items tried | distinct item IDs with a supervisor record |
| accepted | supervisor records with outcome `accepted` |
| pass rate | accepted / (accepted + `check_failed` + `rejected` + `timeout` + `crashed`) |
| first-try rate | items accepted on their first run / items tried |
| questions | supervisor records with outcome `question` |
| turns per accepted item | sum of `turns` of all runs of accepted items / accepted |
| model time | sum of `seconds` |
| idle share | 1 - model time / the time the supervisor ran (the supervisor writes a record with `"outcome":"started"` and `"outcome":"stopped"`) |

The daily note's "Numbers" section gains 1 line: the pass rate of today and of the 7 days before.

### 9.3 Lessons

After the supervisor accepted an item that had `tries` above 0, or parked an item after 3 failures:

1. Send 1 background request to the helper model (the main model when there is no helper) with: the item, the
   `check_tail` values of the failed runs (at most 2000 characters each), and, for an accepted item, the diff of the
   accepting commit cut at 8000 characters.
2. System text: "Write 1 rule that would have prevented the failure. The rule must be about this project, must name
   the file, command or setting it is about, and must be at most 200 characters. Reply with JSON:
   {\"lesson\":\"...\"}. Reply {\"lesson\":\"\"} when the failure teaches nothing reusable."
3. Drop an empty lesson, a lesson over 200 characters, and a lesson whose first 60 folded characters equal those of
   a lesson that exists.
4. Add the line `- <date> (<item id>) <lesson>` at the top of the list in the lessons note. Keep 30 lines; remove
   from the end.

The lessons note is read into each task (section 6.9, step 3). The user may edit or delete lines; the harness never
restores a deleted line.

### 9.4 The rule for harness changes

A change to the task template of 6.9, to a system text of stage 4 or 5, or to `native/resources/system_prompt.md` is
kept only when the pass rate of `llm auto stats` does not get worse. Write the numbers before and after into the
commit body. This is a process rule; no code enforces it. (The Python runner of the fixed task set in
`tools/bench_tasks/` was removed with the Python harness; it is in the git history.)

### 9.5 Tests (stage 5)

1. `auto stats` on a hand-written `runs.jsonl` prints the exact numbers of a worked example (put the example in the
   test).
2. A lesson is added after a fail-then-accept sequence with a scripted request.
3. An empty, a too long and a duplicate lesson are not added.
4. The 31st lesson removes the oldest.
5. The next task file contains the lesson.

## 10. Risks

| Risk | What limits it |
|---|---|
| A night without a result (the loop does not converge) | 2 runs per item per day, 3 in total, then a question; `daily_turns` per project; a 120-minute limit per run |
| The worker makes the check pass by weakening it | the task rule in 6.9; the review step; the user's review of the commit note. Not solved by code: say so in the daily note when the diff of an accepted item touches the file that the check runs |
| A destructive command in the worktree | the default permission classes stay denied (6.4); the worker starts in the worktree; the blast-radius gate of `docs/harness-roadmap.md` (item 4.7) must be built before auto mode runs on a repository that holds data which is not in git |
| The user's checkout changes | no supervisor command touches it (6.5); stage 2 tests 1, 11 and the done check prove it |
| Two writers of the backlog | read-before-write by item ID, 3 tries, temp file and rename (4.2) |
| A proposal flood | at most 10 proposed items per project, 3 per step per day, 5 questions shown |
| The disk fills with logs and failed refs | keep 14 days of `logs/`; delete `refs/llm/failed/*` older than 14 days at supervisor start (`git for-each-ref`) |
| Heat and power over 24 hours | the hold file and `pause` (6.10); `--until`; the memory watchdog of the owner. Measure the package temperature during the first real night with `tools/telemetry.ps1` |
| The machine move to Arch | everything uses `dirs.h` paths and `std::filesystem`; stage 2 has a systemd unit; the tests run on both systems |

Add this to the daily note under "Ready to merge", for each accepted item whose commit changes a file that its check
command names or that matches `test`, `tests/` or `check` in its path: the words "changes its own check, look
closely". This is a string test on `git diff --name-only`, built in stage 2.

## 11. Built (2026-11-21)

All 5 stages are built. The code follows this document. These points differ from the text above, or were not clear in it:

- A list of items ends at the first line that starts with `## `. A checklist below such a heading belongs to the user
  and is never read as items. Use `###` for a group heading between items. The next ID is the highest `B-nnnn` anywhere
  in the file plus 1. A copied item with an ID that exists already gets a new ID. A line that is rebuilt keeps the line
  ends (`\r\n`) of the file.
- A question is named by its project and its ID, because 2 projects can both have an item B-0005. The heading of a
  question is `### Q-0005-1 <project> B-0005 <title>`. The line "N more questions wait." is not part of an answer.
- An item in state `ready` or `proposed` without a check command gets a question for its check.
- An item that llm made for itself (source `supervisor`, for a merge conflict) is settled by the answer: the state
  becomes `done`, or `dropped` for a "drop" answer. The supervisor reads the answer and, for "discard", resets
  `llm/auto` to the default branch at the next start.
- The supervisor starts `llm tui REPO --task-file F --task-title T`.
- A report is cut at its end, not at its start: the last lines hold a `QUESTION:` line.
- The `repair` item has the date in its title, so a later failure can make a new item. The `docs` and `repair` items
  are `ready` at once. An item that a model made without a check, or with a check that a model wrote (`tests`,
  `review`), is `proposed`.
- `--once` also runs the idle-work steps when no item is ready, and ends when no step has more work.
- Options for tests: `--script-model FILE`, `--script-requests FILE` (1 reply per line, the text of the model's
  answer), `--item-timeout S`. A run with `--script-model` never makes a request to a real model.
- A background request that a user request preempts after it has streamed output is not asked again (the client
  would print the output twice); the agent and the supervisor use the non-streamed `complete` request, which is asked
  again whole. `llm auto status` shows the item and its time, not its turns. The review section in a commit note is
  headed "Review by the helper model". The stale-lock rename in `backlog.cpp` is best effort.
- A project whose repository has no commit, or is not a git repository, is skipped and named in the daily note.
- `llm auto start` passes `--once`, `--project`, `--until`, `--report-at`, `--steps` and `--item-timeout` on; a dry run
  needs `llm auto run --dry-run`.
- The tests for the worktree identity of the vault (section 6.6) are in `tools/test_native_auto.py`
  (`test_run_accepts_an_item`), not in `tools/test_native_vault.py`.
- Preemption measured with the host prompt cache alone (section 7.5): see `docs/native-plan.md`. The slot file fallback
  is built, but not measured. The owner starts the engine with `--slot-save-path <dirs::state()>/slots`. When a user
  request preempts a background request, the owner saves the slot to `<socket name>-slot.bin` before the user request
  starts. The prompt tokens go to `<socket name>-slot.tokens` beside it. The owner skips the save when the prefix is
  under 2048 tokens or the disk has less than 2 GB free. Before the next background request, the owner compares its
  prompt tokens with the stored tokens. When they share 2048 tokens or more, a short probe request reads how many
  tokens the prompt cache gives. The owner loads the file only when it gives 1024 tokens more. The probe usually
  moves the user's state to the prompt cache first, but not when the 2 prompts share more than half of their tokens. The owner deletes the file when that background request ends, and at
  owner start. The owner log has 1 line per save and load, with tokens, MB and ms. A preempted chat request that
  streamed output is not saved, because its client does not ask again.
- Added 2026-11-24 for runs of several days:
  - `llm auto split [REPO] PACK.md [--check CMD]` adds 1 ready item per `## Card N` section (check `llm verify` when
    none is given). The item's `why` is `card N of <path>`; its task holds the card as the pack has it when it runs.
  - The task of section 6.9 asks for `TASK: <title> | check: <command>` lines for work outside the item. The
    supervisor adds at most 3 per report as items with source `worker`, by the rules of `add_items` (ready only with
    `approve: all` and a check).
  - Each child TUI gets `LLM_HANDOFF_FILE`. A rolled-back try leaves its last handoff note there, and the next try of
    the item gets its Facts and Decisions. An accepted item deletes the file.
  - A run that ends on the same failing command in 2 contexts in a row ends with a `QUESTION:` line, so the item is
    parked with a question instead of a retry. The supervisor start deletes session transcripts older than 14 days.

## 12. Sources

- Anthropic, "Effective harnesses for long-running agents": an initializer that writes the feature list, 1 feature per
  fresh session, state in files and git. https://anthropic.com/engineering/effective-harnesses-for-long-running-agents
- Practitioner reports on unattended "Ralph" loops: file-based continuity, testable criteria, small tasks, a person
  reviews and merges. https://blakecrosley.com/en/blog/ralph-agent-architecture and
  https://dev.to/pvhee/the-nightly-ralph-loop-14f8
- llama.cpp, KV cache reuse and slot save and restore: https://github.com/ggml-org/llama.cpp/discussions/13606
- "Sleep-time Compute" (work done between interactions): https://arxiv.org/html/2504.13171v1
- In this repository: `docs/pipeline-research.md` (stop rules, verification decides "done"), `docs/native-plan.md`
  (the TUI, the router, the vault), `docs/harness-roadmap.md` (item 4.7).
