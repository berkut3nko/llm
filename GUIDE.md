# How to use your local LLM

Your laptop runs **Qwen3.8-Flash-Next** (a large mixture-of-experts model with vision) offline on the Intel iGPU.
The program is `llm` (`native\build\dev\llm.exe`, on your PATH). This guide covers everyday use. Numbers and
technical details are in [README.md](README.md).

---

## 1. Is it running?

```bat
llm status
```

The model loads on the first request (about 30 s) and stays loaded. `llm status` shows the loaded models and their
memory. `llm models` lists the installed models.

---

## 2. Free the laptop for games and Gazebo

The model takes about **50 GB of RAM and most of the iGPU**. With your Vulkan engine or a Gazebo simulation at the
same time, both are slow.

```bat
llm stop      :: before a heavy game, profiling, or a big simulation
```

The next request loads the model again.

---

## 3. Quick questions

```bat
llm ask "What's the difference between VK_IMAGE_LAYOUT_GENERAL and SHADER_READ_ONLY_OPTIMAL?"
llm ask --no-web "Explain std::launder"          :: never use the web
llm ask --effort high "Why can this fence deadlock?"
llm ask --image error.png "What is wrong and how do I fix it?"
```

Expect about 10 words per second. When a question needs current information, the model searches and reads pages
itself; that takes a few minutes, because each page must be read first. Research questions belong here, not in
`llm agent`: the agent changes code in a repository.

For a question about something on the screen, save a capture first (`llm shot "TITLE" --out shot.png`, or Win+Shift+S
and save the snip), then use `--image`. Small regions are answered faster.

---

## 4. The TUI (`llm tui`)

```bat
llm tui                         :: the git repo you're in, else the last one you used
llm tui shredborne              :: a short repo name, in any case
llm repos                       :: the repo names llm knows
llm tui shredborne --effort high --max-turns 60 --task-title "[wp-8] cards 1-7" --task-file wp-8-task.md
```

**Repo names** work everywhere a repo is expected (`llm tui`, `llm agent --dir`, `llm verify`, `/repo`). llm knows
the repos you used before and the git repos in `~/Projects` (also `~/source/repos`, `~/src`, `~/dev`). A name
matches exactly, by its start (`shred`), by a part, or with 1 or 2 typos. When it fits several repos, you get the
list instead of a guess.

- **Editing:** arrows, Home/End, Delete, Ctrl+Left/Right, Ctrl+W/U/K. **Up/Down** recall earlier prompts;
  **PgUp/PgDn** jump to the oldest prompt or back. **Esc** clears the line.
- **Several lines:** Ctrl+J or a trailing `\` adds a line. Pasted text with several lines stays 1 prompt until you
  press Enter.
- **Attach files:** type `@` and part of a name, then **Tab**: `fix the crash in @scene<Tab>` becomes
  `@engine/src/scene/Scene.cppm`. The worker reads those files first. `/find <part>` lists matches.
- **Shell:** `!git status`, `!cmake --build build`. The command runs in the project and the model does not see it.
  `/abort` stops a long one.
- **Look around:** `/ls [dir]`, `/cd <dir>`; Tab completes paths after `/cd`, `/ls`, `/repo` and `!cmd`.
- **Word hints:** the likely rest of a word shows dimmed after the cursor; **Right**, **End** or **Tab** takes it.
- **Switch project:** `/repos`, then `/repo 2` or `/repo shredborne` (when idle).
- **Checks without the agent:** `/verify`, `/shader`, `/probe <exe> "1\nq\n"`, `/render <exe> <question>`, `/map`.
- **While the worker works:** `/steer <text>` adds a note to the running task; `/abort` stops it; `/tasks` shows the
  queue.
- **Sessions:** `/sessions` lists earlier conversations; `/resume N` continues one; `/continue` goes on with work
  that a closed TUI left; `/new` and `/compact` start the next task in a fresh session. `llm tui --continue` does the
  same as `/continue` at the start.
- **Long tasks:** at 48K tokens of context (`--compact-tokens N`, 0 for never), the worker writes a handoff note
  (done items, facts with their files, decisions, the next step, files to read first). The harness adds the changed
  files and the last command, clears the context, and the task goes on with the note. A task that uses all its turns
  also writes a note, and its continuation starts with it.
- **Turn budget:** a task that used all its turns goes on while it changes code, at most 3 times. A continuation that
  changes nothing, a stuck worker or a failed verify ends the task with a report.
- **Blocked tasks:** when 2 contexts in a row (2 runs of a task, or 2 compacts in 1 run) end on the same failing
  command, the task stops with a `QUESTION:` line that names the command and its last output line. A later pass of
  the same program clears the blocker.
- **Task packs:** `llm tui shredborne --cards engine/docs/llm/wp-8.md` queues 1 task per `## Card N` section, in
  order. All cards share 1 goal, so `.llm-memory.md` keeps the finished cards and the last handoff note.
- **Tasks from the worker:** a report line `TASK: <title> | check: <command>` adds a task to the queue (at most 3 per
  report, 20 per TUI). Under `llm auto` it becomes a backlog item instead.
- **Cool-down:** when the decode speed falls below 60 % of what this machine did before at the same context size
  (heat or power limits), the task waits 15 minutes. After 2 pauses without recovery the slower speed counts as
  normal. `--no-cool-down` turns it off. The speeds are in `<state>\speed.json`.
- **Old transcripts:** a TUI or `llm auto` start deletes session transcripts older than 14 days.
- **The TUI checks the work itself:** after a step that changed code it runs `llm verify`. A step only counts as
  failed when verify went from PASS to FAIL, so a project that already fails is not blamed on every step.
- **Acceptance contract:** stage 1 of `/pipeline` writes criteria with a check command each
  (`.llm-contract.json`). After stage 4 the TUI runs every command and records `passed` from its exit code.
- **Git safety:** endless mode commits a checkpoint after a successful pass and rolls back a failed pass, but only
  when your tree was clean when the pass started.
- **Stuck workers:** the same failing step 3 times gets the worker a "change approach" message; 5 times stops the run.
- **Programs with a window:** the worker uses a program's own options first (Shredborne: `--headless --screenshot
  out.png --camera ...`). Else `llm launch <exe> --shot file.png` starts it detached on your second monitor and
  captures it.
- **Clickable paths:** **Ctrl+click** on a path in the worker's output opens the file.

---

## 5. One task without the TUI (`llm agent`)

Write the task into a file, then:

```bat
llm agent --task-file my-task.md --dir shredborne
llm agent --task-file my-task.md --dir shredborne --max-turns 60 --effort high
```

The run prints each tool call and ends with a line like `-- done after 12 turns, 30 tool calls (1 failed), 14.2 min`
and the transcript path. Exit code 0 is done, 3 is stuck.

Good tasks: renames and repeated edits across many files, boilerplate that follows an existing example, tests for a
described API, summaries. Keep architecture decisions, tricky bugs, security-sensitive code and vague tasks for
yourself or a cloud model.

### Notes for one repo: `.llm-worker.md`

Put a short file named `.llm-worker.md` in the repo root: the build command, the test command, where things are,
and the traps you know. The worker gets it in every session (TUI and `llm agent`). Write it yourself and keep it
under 3,000 characters (longer text is cut).

```markdown
Build: cmake --preset dev && cmake --build --preset dev
Tests: ctest --preset dev
Never edit third_party/ (vendored code).
```

---

## 6. Dev tools

One program for builds and checks, used by you, the TUI and the worker:

```bat
llm verify shredborne                  :: build + tests + shaders; last line VERIFY SUMMARY: PASS|FAIL
llm shader shredborne                  :: compile-check every shader stage
llm map tui-game --focus "input"       :: ranked symbol map with line ranges
llm slice engine/src/scene/Scene.cppm Scene --dir shredborne
llm probe build/game.exe --stdin "1\nq\n" --dir tui-game   :: scripted console run
llm render shredborne --inspect "any black screen or broken UI?"
llm x -d shredborne -- git log --oneline -5                :: a command with the repo's toolchain on PATH
llm launch build/game.exe -d shredborne --shot game.png    :: detached, second monitor, one capture
llm shot "Shredborne" --out shot.png   :: capture a window; --screen or --monitor N for a screen
llm win "Shredborne" key space         :: drive a window: wait, focus, click X Y, type, key, close, ...
```

`verify` picks the CMake preset `dev` (or `default`, or the one that builds into `build/`); `--preset NAME` overrides.

---

## 7. Unattended work (`llm auto`)

`llm auto` works through a backlog in your Obsidian vault while you do other things, in a separate git worktree on
the branch `llm/auto`. It never touches your checkout, the default branch or a remote. At the end of the day you read
1 daily note and answer at most 5 questions.

```bat
llm auto add shredborne               :: a project for unattended work (goals note)
llm auto item shredborne "Fix the camera shake on resize" --check "llm verify"
llm auto split shredborne engine/docs/llm/wp-8.md   :: 1 item per "## Card N", check `llm verify` (or --check CMD)
llm auto start                        :: the supervisor (also at login)
llm auto status | pause | resume | stop
llm auto daily                        :: today's note
```

A card item reads its card from the pack when it runs. When an item fails and its work is rolled back, the next try
gets the facts and decisions of the last try's handoff note. `TASK:` lines in a report become backlog items (ready
only with `approve: all` in the goals note and a check command). The design and the file formats are in
[docs/auto-mode.md](docs/auto-mode.md).

---

## 8. What speed to expect

| Task | Speed |
|---|---|
| Prose answers | about 10 tokens/s |
| New code (with drafting) | 11 to 13 tokens/s |
| Reading your prompt, files and images | 25 to 70 tokens/s in a session, so 10K tokens take 3 to 6 minutes |
| A long context | slower: about 8 tokens/s at 16K, 4.4 at 37K |

Long inputs are the slow part. Follow-up turns in the same conversation are faster because the start is cached.

---

## 9. Troubleshooting

| Symptom | Fix |
|---|---|
| `llm` not found | open a new terminal; or use `C:\Users\oleks\Projects\llm\native\build\dev\llm.exe` |
| `not enough free memory` | close programs, or lower the reserve with `--reserve-gb` |
| Laptop slow while gaming | `llm stop` |
| Whole PC froze (hard reset needed) | after the reboot, read the last lines of `logs\telemetry.csv`. Do not raise `-ub` above 512 |
| All Direct3D programs and Explorer crash | the Intel driver: use 32.0.101.8974 on this laptop, not 9030, 9034 or 9175 |
| `llm agent` stops with `stuck`, exit 3 | the same failing step ran 5 times. Read the last error in the transcript and give a narrower task or the missing fact |
| TUI says `verify still fails, as it did before this step` | the project failed `llm verify` before the step; run `llm verify <repo>` to see why |
| Everything about 2x slower after hours of heavy use | iGPU power or heat limits. Set the MyASUS fan mode to **Performance**, keep the vents clear, and let it cool |
