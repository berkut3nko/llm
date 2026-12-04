"""llm tui - Concurrent Non-Blocking Claude Code-style TUI with Endless Autonomous Pipeline.

  llm tui [REPO] [--task-file FILE] [--pipeline FILE] [--profile gamedev] [--effort auto] [--ask] [--endless] [--max-turns 28]

Non-Blocking Dual-Lane Architecture & Windows Comfort Features:
  - Input prompt at the bottom NEVER blocks while the model thinks, prefills, or runs builds.
  - Live 0.5s telemetry bar with Braille spinner, elapsed [mm:ss], stage turn budget, effort badge,
    and `/slots` token progress (`prefill` / `gen`), plus Windows Terminal tab title updates.
  - Stage-Adaptive Turn Budgets & Adaptive Effort (`low` / `medium` / `high` / `auto` with automatic
    escalation on failure) so planning gets deep reasoning while routine verify passes stay fast.
  - Full Windows console comfort: UTF-8 CP65001 + VT100 mode, dynamic terminal-width horizontal
    scrolling prompt, `Tab` slash-command completion, persistent input history, multi-line paste
    protection, `Ctrl+W`/`Ctrl+U`/`Ctrl+K`/`Ctrl+Left`/`Ctrl+Right`, `Ctrl+L` screen refresh, and
    safe `Ctrl+C` (clears non-empty input line first; press on empty line or `Ctrl+Q` to exit).
"""
import argparse
import json
import os
import queue
import re
import shlex
import shutil
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import agent  # noqa: E402
import context_tools  # noqa: E402
import core  # noqa: E402
import dx as dx_mod  # noqa: E402
import lineedit  # noqa: E402
import paths  # noqa: E402
import repos  # noqa: E402
import web_tools  # noqa: E402

CRITERION_TIMEOUT_S = 600
CONTRACT_FIX_TRIES = 2
ANSI_STRIP_RE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]|\x1b\]8;[^\x07\x1b]*(?:\x07|\x1b\\)")
TUI_HISTORY_PATH = os.path.join(agent.WORKER_CONFIG, "tui_history.txt")

SLASH_COMMANDS = [
    "/help", "/pipeline", "/endless", "/stop", "/abort",
    "/effort", "/auto", "/status", "/contract", "/probe",
    "/steer", "/ask", "/interrupt", "/tasks", "/drop", "/clear",
    "/sessions", "/resume", "/new", "/compact",
    "/map", "/slice", "/shader", "/render", "/shot",
    "/web", "/lib", "/fetch", "/profile", "/quit",
    "/repo", "/cd", "/repos", "/verify", "/ls", "/find",
]

VULKAN_ENDLESS_PHASES = [
    (
        "Endless [1/5]: Build & Shader Hygiene",
        "Run `dx verify .` to compile the project and validate all shaders. "
        "Fix every compiler warning, linker error, and SPIR-V/GLSL/HLSL validation issue. "
        "If everything already builds and validates with zero warnings, report `NO_CHANGES_NEEDED`.",
    ),
    (
        "Endless [2/5]: Vulkan Validation & Runtime Safety",
        "Run the engine with Vulkan validation layers enabled (`dx render --exe <exe>`) and the tests "
        "(`dx verify .`). Eliminate any VUID validation errors, synchronization hazards, "
        "uninitialized memory, or resource leaks. If none exist, report `NO_CHANGES_NEEDED`.",
    ),
    (
        "Endless [3/5]: Visual & Headless Render Verification",
        "Verify rendering and frame output (`dx render --exe <exe> --inspect \"Check for black "
        "screen, geometry artifacts, or broken lighting/UI.\"`; Windows builds only - WSLg windows cannot be "
        "captured, so for WSL repos rely on validation output). "
        "Fix any visual or frame-output defects. If rendering is clean or not applicable, report `NO_CHANGES_NEEDED`.",
    ),
    (
        "Endless [4/5]: Test Coverage & Edge-Case Hardening",
        "Inspect existing tests and critical engine/game modules via `dx map .` and `slice`. "
        "Add targeted unit or smoke tests for untested edge cases, run verification, and ensure 100% pass rate. "
        "If coverage is already solid, report `NO_CHANGES_NEEDED`.",
    ),
    (
        "Endless [5/5]: Simplification, Performance & Architecture Docs",
        "Audit hot loops and complex functions for unnecessary allocations, redundant state binds, or dead code. "
        "Keep edits small, safe, and verified with `dx verify .`. Update `docs/ARCHITECTURE.md` if "
        "architecture changed. If no safe simplification is warranted, report `NO_CHANGES_NEEDED`.",
    ),
]

CONSOLE_ENDLESS_PHASES = [
    (
        "Endless [1/5]: Build & Compiler Hygiene",
        "Run `dx verify .` to build the project with strict warnings and run the smoke test. "
        "Fix every compiler warning, linker error, or test failure. "
        "If everything already builds and passes with zero warnings, report `NO_CHANGES_NEEDED`.",
    ),
    (
        "Endless [2/5]: Runtime Safety & Input Stress Testing",
        "Exercise the binary and test suite with edge inputs (EOF, invalid choices, boundary stats/states, flags) "
        "using `dx tui-probe <exe> --stdin \"...\"` or `verify .`. Eliminate any crashes, hangs, "
        "out-of-bounds accesses, or unreachable states. If runtime safety is solid, report `NO_CHANGES_NEEDED`.",
    ),
    (
        "Endless [3/5]: TUI Layout & Output Geometry Verification",
        "Run `dx tui-probe <exe> --stdin \"1\\n1\\nq\\n\"` (and `--no-color` / mode flags if supported) "
        "to verify uniform box widths, proper word/line wrapping, and reachable UI states. "
        "Fix any panel overflow or alignment defects. If output geometry is clean, report `NO_CHANGES_NEEDED`.",
    ),
    (
        "Endless [4/5]: Test Coverage & Edge-Case Hardening",
        "Inspect existing tests and critical modules via `dx map .` and `slice`. "
        "Add targeted unit or smoke tests for untested edge cases, run `dx verify .`, and ensure "
        "100% pass rate. If coverage is already solid, report `NO_CHANGES_NEEDED`.",
    ),
    (
        "Endless [5/5]: Simplification, Performance & Architecture Docs",
        "Audit hot loops and complex functions for unnecessary allocations, duplicate work, or dead code. "
        "Keep edits small, safe, and verified with `dx verify .`. Update `docs/ARCHITECTURE.md` if "
        "architecture changed. If no safe simplification is warranted, report `NO_CHANGES_NEEDED`.",
    ),
]


def enable_windows_console():
    """Configures Windows Console / Windows Terminal for UTF-8, VT100 escape sequences, and clean wrapping."""
    for s in (sys.stdout, sys.stderr):
        try:
            s.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass
    agent.enable_vt()
    if os.name == "nt":
        try:
            import ctypes
            k32 = ctypes.windll.kernel32
            h_out = k32.GetStdHandle(-11)
            mode = ctypes.c_uint32()
            if k32.GetConsoleMode(h_out, ctypes.byref(mode)):
                # ENABLE_PROCESSED_OUTPUT (0x1) | ENABLE_WRAP_AT_EOL_OUTPUT (0x2) | ENABLE_VIRTUAL_TERMINAL_PROCESSING (0x4)
                k32.SetConsoleMode(h_out, mode.value | 0x0007)
            ensure_windows_stdin_mode()
        except Exception:
            pass


def ensure_windows_stdin_mode():
    """Keeps CONIN$ in clean msvcrt-compatible mode (no QuickEdit stall, no VT input override)."""
    if os.name != "nt":
        return
    try:
        import ctypes
        k32 = ctypes.windll.kernel32
        h_in = k32.GetStdHandle(-10)
        in_mode = ctypes.c_uint32()
        if k32.GetConsoleMode(h_in, ctypes.byref(in_mode)):
            # Clear MOUSE_INPUT (0x0010): with it set and QuickEdit off, Windows Terminal/ConPTY route the wheel
            # to the app (which ignores it) instead of scrolling history. Clear QuickEdit (0x0040, click-freeze)
            # and VT input (0x0200); keep EXTENDED_FLAGS (0x0080) so the QuickEdit change applies.
            desired = (in_mode.value & ~0x0250) | 0x0080
            if desired != in_mode.value:
                k32.SetConsoleMode(h_in, desired)
    except Exception:
        pass


def set_window_title(title: str):
    """Updates Windows Terminal / Console tab title via OSC 0."""
    if sys.stdout.isatty():
        clean = re.sub(r"[\x00-\x1f\x7f]", "", title)[:90]
        try:
            sys.stdout.write(f"\033]0;{clean}\007")
            sys.stdout.flush()
        except Exception:
            pass


def _visible_len(text: str) -> int:
    return len(ANSI_STRIP_RE.sub("", text))


# Untracked build outputs are not "your changes": they never make the tree dirty, are never auto-committed and are
# never deleted by a rollback. Only affects untracked files - changes to tracked files always count.
ARTIFACT_PATHSPEC = tuple(":(exclude)" + p for p in (
    "*.exe", "*.dll", "*.pdb", "*.ilk", "*.exp", "*.lib", "*.obj", "*.o", "*.a", "*.so", "*.dylib", "*.out",
    "build", "out", "bin", "obj", ".vs", "x64", "cmake-build-*"))


def untracked_sources(repo: str) -> list[str]:
    """Untracked, non-ignored files that are not build outputs (repo-relative)."""
    r = context_tools.run_git(repo, "ls-files", "--others", "--exclude-standard", "-z", "--", ".", *ARTIFACT_PATHSPEC)
    if r.returncode != 0:
        return []
    return [p for p in (r.stdout or "").split("\0") if p]


def tree_clean(repo: str) -> bool:
    """No changes to tracked files and no new untracked source files (build outputs do not count)."""
    if not os.path.isdir(os.path.join(repo, ".git")):
        return False
    r = context_tools.run_git(repo, "status", "--porcelain", "--untracked-files=no")
    if r.returncode != 0 or (r.stdout or "").strip():
        return False
    u = context_tools.run_git(repo, "ls-files", "--others", "--exclude-standard", "-z", "--", ".", *ARTIFACT_PATHSPEC)
    return u.returncode == 0 and not (u.stdout or "").strip("\0").strip()


def recent_repos(limit: int = 12) -> list[str]:
    """Most recently used repos: the TUI's own list first, then repos seen in worker sessions."""
    seen, out = set(), []
    for r in (core.read_state().get("tui_recent_repos") or []) + [s.get("repo") or "" for s in agent.list_sessions(limit=40)]:
        if r and r.lower() not in seen and os.path.isdir(r) and not paths.is_unsafe_repo(r):
            seen.add(r.lower())
            out.append(r)
    return out[:limit]


def remember_repo(repo: str):
    lst = [r for r in (core.read_state().get("tui_recent_repos") or []) if r.lower() != repo.lower()]
    core.write_state(tui_recent_repos=[repo] + lst[:19])


def get_endless_phases(repo: str):
    if context_tools.repo_has_vulkan_or_shaders(repo):
        return VULKAN_ENDLESS_PHASES
    return CONSOLE_ENDLESS_PHASES


def stage_policy(title: str, base_max_turns: int, effort_mode: str = "auto", task_body: str = "") -> tuple[int, str]:
    """Computes (turn_budget, reasoning_effort) tailored to the stage or task type."""
    if title.startswith("Stage 1/"):
        turns = min(base_max_turns, max(10, base_max_turns // 2))
        auto_eff = "high"
    elif title.startswith("Stage 2/"):
        turns = base_max_turns
        auto_eff = "medium"
    elif title.startswith("Stage 3/"):
        turns = min(base_max_turns, max(8, int(base_max_turns * 0.45)))
        auto_eff = "low"
    elif title.startswith("Stage 4/"):
        turns = min(base_max_turns, max(12, int(base_max_turns * 0.65)))
        auto_eff = "medium"
    elif title.startswith("Endless [1/5]"):
        turns = min(base_max_turns, max(8, int(base_max_turns * 0.40)))
        auto_eff = "low"
    elif title.startswith("Endless [2/5]"):
        turns = min(base_max_turns, max(12, int(base_max_turns * 0.65)))
        auto_eff = "medium"
    elif title.startswith("Endless [3/5]"):
        turns = min(base_max_turns, max(10, int(base_max_turns * 0.55)))
        auto_eff = "low"
    elif title.startswith("Endless [4/5]"):
        turns = base_max_turns
        auto_eff = "medium"
    elif title.startswith("Endless [5/5]"):
        turns = min(base_max_turns, max(12, int(base_max_turns * 0.65)))
        auto_eff = "medium"
    elif agent.is_operate_task(task_body or title):
        turns = min(base_max_turns, agent.OPERATE_TURNS)
        auto_eff = "low"
    else:
        turns = base_max_turns
        auto_eff = agent.infer_task_effort(f"{title} {task_body}")

    eff = auto_eff if effort_mode == "auto" else effort_mode
    if eff not in ("low", "medium", "high"):
        eff = "medium"
    return turns, eff


def escalate_effort(effort: str) -> str:
    return {"low": "medium", "medium": "high", "high": "high"}.get(effort, "medium")


CONTINUE_PREFIX = "Continue "


def extension_for(title: str, budget: int, effort: str, turns_used: int, code: int, stuck: bool,
                  effort_mode: str, has_session: bool) -> tuple[int, str] | None:
    """(more turns, effort) when a task that ran out of turns should go on in the same session, else None.

    The first budget is a checkpoint, not the end: a task that used every turn without being stuck gets one
    continuation (a short task the same 8 again, any other half its budget). Low moves up to medium, which keeps the
    prompt cache (both render the same system prefix); medium never moves up to high mid-task, because high adds
    system text at the very start of the prompt and the whole prompt would be read again. Pipeline and endless stages
    keep their fixed budgets, a continuation is never continued again, and a failed verify or a stuck worker ends it."""
    if effort_mode != "auto" or not has_session or stuck or code == 4 or turns_used < budget:
        return None
    if title.startswith((CONTINUE_PREFIX, "Stage ", "Endless [", "Fix verify after", "Fix contract after")):
        return None
    more = agent.OPERATE_TURNS if budget <= agent.OPERATE_TURNS else max(agent.OPERATE_TURNS, budget // 2)
    return more, ("medium" if effort == "low" else effort)


def build_pipeline_stages(goal: str):
    tools = agent.GAMEDEV_TOOLS_PY
    return [
        (
            "Stage 1/4: Explore & Architecture Plan",
            f"GOAL: {goal}\n\n"
            "Inspect the RepoMap above and slice key symbols/line ranges (do not re-run `map .` on Turn 1). "
            "If parts of the goal are already implemented in this repo, audit what already works and only "
            "plan the remaining items. Write a concise plan to `.llm-pipeline-plan.md` AND a machine-verifiable "
            "acceptance contract to `.llm-contract.json` (`{\"goal\": ..., \"criteria\": [{\"id\": \"C1\", "
            "\"description\": ..., \"verify_cmd\": ..., \"passed\": false}]}`). Each verify_cmd is one shell "
            "command, run from the repo root, that exits 0 only when the criterion is met (a test, a probe, a grep): "
            "the harness runs these commands itself after the last stage. Focus on exploration and planning.",
        ),
        (
            "Stage 2/4: Implementation",
            f"GOAL: {goal}\n\n"
            "Read `.llm-pipeline-plan.md` and `.llm-contract.json` and implement all planned changes cleanly across "
            "the target files. Follow existing conventions and keep edits focused.",
        ),
        (
            "Stage 3/4: Batched Build & Validation",
            f"GOAL: {goal}\n\n"
            f"Run `dx verify .` and fix every compiler warning, linker error, and validation issue.",
        ),
        (
            "Stage 4/4: Independent QA & Runtime Verification",
            f"GOAL: {goal}\n\n"
            "You are running in a fresh, independent QA session. Read `.llm-contract.json` and `.llm-pipeline-plan.md`, "
            f"run `dx verify .` (plus `probe <exe>` or `render --exe <exe>` if applicable), run every "
            "criterion's verify_cmd from `.llm-contract.json` and fix the code until each one passes, update "
            "`.llm-pipeline-plan.md`, and summarize results. Do not edit the criteria or `passed`: the harness runs "
            "the commands again after this stage and records the result.",
        ),
    ]


def parse_pipeline_file(path: str):
    with open(path, encoding="utf-8-sig") as f:
        text = f.read().strip()
    blocks = [b.strip() for b in text.split("\n---\n") if b.strip()]
    stages = []
    for i, b in enumerate(blocks, 1):
        first_line = b.splitlines()[0].lstrip("# ").strip()
        stages.append((f"Stage {i}/{len(blocks)}: {first_line[:50]}", b))
    return stages


def current_ctx_usage():
    try:
        slots = core.http_json("/slots", timeout=1.5)
        if slots:
            s = slots[0]
            nt = (s.get("next_token") or [{}])[0]
            return (
                s.get("n_prompt_tokens", 0),
                s.get("n_ctx", 131072),
                s.get("is_processing", False),
                nt.get("n_decoded", 0),
                s.get("n_prompt_tokens_processed", 0),
            )
    except Exception:
        pass
    return 0, 131072, False, 0, 0


# --------------------------------------------------------------------------- Non-Blocking Split-Line Console UI
class NonBlockingConsole:
    """Thread-safe prompt line under scrolling output. Keys and editing live in lineedit (Windows + POSIX)."""

    HIST_NL = "\u2028"  # multi-line prompts are stored on one history line

    def __init__(self, status_provider, completer=None):
        self.status_provider = status_provider
        self.lock = threading.Lock()
        self.ed = lineedit.Editor(self._load_history(), completer)
        self.prompt_drawn = False
        self.is_tty = sys.stdout.isatty() and sys.stdin.isatty()
        self.on_clear_screen = None
        self.reader = None

    @classmethod
    def _load_history(cls) -> list[str]:
        if os.path.isfile(TUI_HISTORY_PATH):
            try:
                with open(TUI_HISTORY_PATH, encoding="utf-8") as f:
                    lines = [ln.rstrip("\r\n").replace(cls.HIST_NL, "\n") for ln in f if ln.strip()]
                return lines[-150:]
            except OSError:
                pass
        return []

    def _save_history_entry(self, line: str):
        try:
            os.makedirs(os.path.dirname(TUI_HISTORY_PATH), exist_ok=True)
            with open(TUI_HISTORY_PATH, "a", encoding="utf-8") as f:
                f.write(line.replace("\n", self.HIST_NL) + "\n")
        except OSError:
            pass

    def close(self):
        if self.reader:
            self.reader.close()
            self.reader = None

    def _render_prompt_unlocked(self):
        if not self.is_tty:
            return
        prefix = self.status_provider()
        cols = shutil.get_terminal_size((100, 24)).columns
        avail = max(16, cols - _visible_len(prefix) - 2)
        text = self.ed.text.replace("\n", "⏎")
        cursor = self.ed.cursor

        # Horizontal viewport window centered around the cursor so editing long prompts never wraps
        if len(text) <= avail:
            vis_text = text
            vis_cursor = cursor
        else:
            half = avail // 2
            start = max(0, min(cursor - half, len(text) - avail))
            vis_text = text[start:start + avail]
            vis_cursor = cursor - start
            if start > 0 and len(vis_text) > 1:
                vis_text = "‹" + vis_text[1:]
            if start + avail < len(text) and len(vis_text) > 1:
                vis_text = vis_text[:-1] + "›"

        sys.stdout.write(f"\r\033[2K{prefix}{vis_text}")
        tail_offset = len(vis_text) - vis_cursor
        ghost = self.ed.ghost() if tail_offset == 0 else ""
        if ghost and len(vis_text) + len(ghost) <= avail:
            # Dimmed hint after the cursor (a word completion or a typo fix); Right, End or Tab takes it.
            sys.stdout.write(f"\033[2m{ghost}\033[0m\033[{len(ghost)}D")
        if tail_offset > 0:
            sys.stdout.write(f"\033[{tail_offset}D")
        sys.stdout.flush()
        self.prompt_drawn = True

    def redraw_prompt(self):
        with self.lock:
            self._render_prompt_unlocked()

    def print_line(self, msg: str = ""):
        with self.lock:
            if self.prompt_drawn and self.is_tty:
                sys.stdout.write("\r\033[2K")
                self.prompt_drawn = False
            sys.stdout.write(msg + "\n")
            sys.stdout.flush()
            self._render_prompt_unlocked()

    def _show_candidates(self, cands: list[str]):
        cols = shutil.get_terminal_size((100, 24)).columns
        lines, cur = [], ""
        for c in cands:
            if cur and len(cur) + len(c) + 2 > cols - 2:
                lines.append(cur)
                cur = ""
            cur = f"{cur}  {c}" if cur else c
        if cur:
            lines.append(cur)
        more = f"  … +{len(lines) - 6} more lines, keep typing to narrow" if len(lines) > 6 else ""
        for ln in lines[:6]:
            self.print_line(agent.c_dim(ln))
        if more:
            self.print_line(agent.c_dim(more))

    def read_line_nonblocking(self, stop_event: threading.Event) -> str | None:
        """Reads one submitted line. Keys are read outside the lock so worker output never waits on input."""
        if not self.is_tty:
            line = sys.stdin.readline()
            return line.rstrip("\r\n") if line else None

        if self.reader is None:
            ensure_windows_stdin_mode()
            self.reader = lineedit.make_reader(ensure_windows_stdin_mode)
        self.redraw_prompt()
        while not stop_event.is_set():
            key = self.reader.read()
            if key is None:
                continue
            with self.lock:
                act = self.ed.feed(key)
                if act and act[0] == "submit":
                    line = act[1]
                    shown = line.replace("\n", "\n  ")
                    sys.stdout.write(f"\r\033[2K{self.status_provider()}{shown}\n")
                    sys.stdout.flush()
                    self.prompt_drawn = False
                    if line.strip() and self.ed.history and self.ed.history[-1] == line:
                        self._save_history_entry(line)
                    if self.ed.vocab is not None and not line.startswith(("/", "!")):
                        self.ed.vocab.add_text(line, 3)
                    return line
                self._render_prompt_unlocked()
            if not act:
                continue
            if act[0] == "interrupt":
                raise KeyboardInterrupt
            if act[0] == "clear_screen":
                sys.stdout.write("\033[2J\033[H")
                sys.stdout.flush()
                if self.on_clear_screen:
                    self.on_clear_screen()
                self.redraw_prompt()
            elif act[0] == "show":
                self._show_candidates(act[1])
        return None


# --------------------------------------------------------------------------- TUI Orchestrator
class AutonomousTUI:
    SPINNER_FRAMES = ["⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"]

    def __init__(
        self,
        repo: str,
        profile: str,
        auto_ask: bool,
        endless: bool,
        max_turns: int,
        bare: bool,
        effort_mode: str = "auto",
        resume_id: str | None = None,
    ):
        self.repo = paths.resolve(repo)
        self.profile = profile
        self.auto_ask = auto_ask
        self.endless = endless
        self.max_turns = max_turns
        self.bare = bare
        self.effort_mode = effort_mode if effort_mode in ("auto", "low", "medium", "high") else "auto"

        self.memory = context_tools.MemoryManager(self.repo)
        saved_state = self.memory.load_tui_state()
        self._is_vulkan_repo = context_tools.repo_has_vulkan_or_shaders(self.repo)
        self._cached_map_hash: str | None = None
        self._cached_repo_map: str = ""

        self.task_queue: list[tuple[str, str]] = []
        self.queue_lock = threading.RLock()
        self.wake_event = threading.Event()
        self.stop_event = threading.Event()

        self.active_worker: agent.BidirectionalWorker | None = None
        self.busy = False
        self.busy_t0 = 0.0
        self.spin_idx = 0
        self.live_slot_tag = ""
        self.active_gen = ""  # the generator model a running command uses ("image FLUX 3 Klein")
        self.last_gen = ""
        self.model_tag = os.path.basename(core.MODEL_DIR).split("-")[0]  # "qwen3.8": llama-server serves one model
        self.current_stage = "idle"
        self.stage_turn_budget = max_turns
        self.active_effort = "medium"
        self.worker_action = "idle"
        self.worker_turns = 0
        self.session_id: str | None = resume_id
        self.active_goal = saved_state.get("active_goal", "")
        self.goal_base = saved_state.get("goal_base", "")
        self.completed_steps: list[str] = list(saved_state.get("completed_steps") or [])
        self.blocked_items: list[str] = list(saved_state.get("blocked_items") or [])
        self.last_summary = ""
        self.endless_phase_idx = int(saved_state.get("endless_phase_idx") or 0)
        self.noop_streak = 0
        self._clean_sweep_hash = None
        self._verify_known: dict[str, bool] = {}   # source hash -> verify result, so steps are judged PASS->FAIL
        self._verify_proc = None
        self._verify_abort = False
        self.stage_retry_counts: dict[str, int] = {}
        self.extension_policy: dict[str, tuple[int, str]] = {}   # queued continuation title -> (turns, effort)

        self.awaiting_question = False
        self.question_reply_q: queue.Queue[str] = queue.Queue()

        self.shell_cwd = self.repo          # where !commands, /ls and path completion work; stays inside the repo
        self._files_cache: tuple[str, float, list[str]] = ("", 0.0, [])
        self._files_loading = False
        self._shell_proc = None
        self.ui = NonBlockingConsole(self._prompt_prefix, self._complete)
        self._files()  # start indexing files for @ completion right away
        self._build_vocabulary()
        self.ui.on_clear_screen = self.print_banner

    def _build_vocabulary(self):
        """Words for the prompt's hints, from the user's prompts and the project's text, built in the background so the
        TUI starts at once. The hints stay off until it is ready."""
        repo, history = self.repo, list(self.ui.ed.history)

        def build():
            v = lineedit.Vocabulary()
            for h in history:
                if not h.startswith(("/", "!")):
                    v.add_text(h, 3)
            budget = 2_000_000  # characters of documentation read per source
            for root in (core.ROOT, repo):
                docs = [os.path.join(root, n) for n in ("README.md", "GUIDE.md", "ROADMAP.md")]
                docs_dir = os.path.join(root, "docs")
                if os.path.isdir(docs_dir):
                    docs += [os.path.join(docs_dir, n) for n in sorted(os.listdir(docs_dir)) if n.endswith(".md")]
                used = 0
                for d in docs:
                    try:
                        with open(d, encoding="utf-8", errors="replace") as f:
                            text = f.read(max(0, budget - used))
                    except OSError:
                        continue
                    used += len(text)
                    v.add_text(text, 1)
            try:
                for rel in context_tools.iter_repo_files(repo, max_files=20000):
                    v.add_text(rel.replace("/", " ").replace("\\", " ").replace(".", " "), 2)
            except Exception:
                pass
            if self.repo == repo:  # not switched away meanwhile
                self.ui.ed.vocab = v

        threading.Thread(target=build, daemon=True).start()

    def _persist_state(self):
        self.memory.save_tui_state({
            "active_goal": self.active_goal,
            "goal_base": self.goal_base,
            "completed_steps": self.completed_steps[-30:],
            "blocked_items": self.blocked_items[-20:],
            "endless_phase_idx": self.endless_phase_idx,
            "effort_mode": self.effort_mode,
        })

    def _prompt_prefix(self) -> str:
        mode = agent.c_green("AUTO") if self.auto_ask else agent.c_yellow("ASK")
        end_tag = f"|{agent.c_mag('∞')}" if self.endless else ""
        with self.queue_lock:
            qlen = len(self.task_queue)
        q_tag = f"|Q:{qlen}" if qlen else ""
        sess_tag = f"|S:{self.session_id[:6]}" if self.session_id else ""
        if self.awaiting_question:
            return f"[{agent.c_yellow('ANSWER NEEDED')}] > "
        if self.busy:
            spin = self.SPINNER_FRAMES[self.spin_idx % len(self.SPINNER_FRAMES)]
            elapsed = int(max(0.0, time.time() - self.busy_t0))
            mm, ss = divmod(elapsed, 60)
            eff_short = self.active_effort[0].upper()
            slot_part = f" {self.live_slot_tag}" if self.live_slot_tag else ""
            return (
                f"{agent.c_cyan(spin)} [{mode}{end_tag}{q_tag}|"
                f"t{self.worker_turns}/{self.stage_turn_budget}|E:{eff_short}|"
                f"{agent.c_mag(self.active_gen) if self.active_gen else self.model_tag}|{mm:02d}:{ss:02d} "
                f"{self.worker_action}{slot_part}] > "
            )
        eff_lbl = "auto" if self.effort_mode == "auto" else self.effort_mode
        cwd_tag = f"|{agent.c_cyan(self._cwd_label())}" if self._cwd_label() else ""
        repo_tag = agent.c_bold(paths.repo_alias(self.repo))
        return f"[{repo_tag}|{self.model_tag}|{mode}{end_tag}{q_tag}|E:{eff_lbl}{sess_tag}{cwd_tag}] > "

    def _telemetry_loop(self):
        last_slot_poll = 0.0
        while not self.stop_event.is_set():
            if self.busy:
                self.spin_idx = (self.spin_idx + 1) % len(self.SPINNER_FRAMES)
                now = time.time()
                if now - last_slot_poll >= 1.5:
                    last_slot_poll = now
                    used, _, srv_busy, n_dec, n_proc = current_ctx_usage()
                    if srv_busy:
                        if n_dec > 0:
                            self.live_slot_tag = f"gen:{n_dec}"
                        elif used > 0:
                            self.live_slot_tag = f"pf:{n_proc // 1000}k/{used // 1000}k" if used >= 1000 else f"pf:{n_proc}/{used}"
                        else:
                            self.live_slot_tag = ""
                    else:
                        self.live_slot_tag = ""
                    set_window_title(
                        f"llm tui • {os.path.basename(self.repo)} • RUN t{self.worker_turns}/{self.stage_turn_budget} ({self.worker_action})"
                    )
                self.ui.redraw_prompt()
            time.sleep(0.5)

    def enqueue(self, title: str, task: str, front: bool = False):
        with self.queue_lock:
            if front:
                self.task_queue.insert(0, (title, task))
            else:
                self.task_queue.append((title, task))
        self.wake_event.set()
        self.ui.redraw_prompt()

    def print_banner(self):
        repo_kind = "Vulkan/Shader" if self._is_vulkan_repo else "C++/Console"
        set_window_title(f"llm tui • {os.path.basename(self.repo)} • IDLE")
        self.ui.print_line("\n" + agent.c_cyan("╔══════════════════════════════════════════════════════════════════════════╗"))
        self.ui.print_line(agent.c_cyan("║ ") + agent.c_bold("LLM AUTONOMOUS DEV TUI") +
                           f"  •  Model: {core.ALIAS}  •  Profile: {self.profile} ({repo_kind})")
        self.ui.print_line(agent.c_cyan("║ ") + f"Workspace : {agent.c_bold(paths.repo_alias(self.repo))}  "
                           + agent.c_dim(f"= {paths.pretty(self.repo)}  (shown as its name below)"))
        self.ui.print_line(agent.c_cyan("║ ") +
                           f"Mode      : {'AUTO' if self.auto_ask else 'ASK'}  |  "
                           f"Endless: {'ON' if self.endless else 'OFF'}  |  "
                           f"Effort: {self.effort_mode}  |  Max Turns: {self.max_turns}")
        self.ui.print_line(agent.c_cyan("╚══════════════════════════════════════════════════════════════════════════╝"))
        self.ui.print_line(agent.c_dim("Keys             : Tab complete (/cmd, @file, paths; Tab again cycles) | Ctrl+J or \\ newline | Up/Down history | Ctrl+C clear/exit"))
        self.ui.print_line(agent.c_dim("Files & shell    : @part<Tab> attach a file | !cmd run a command here | /ls [dir] | /cd <dir> | /find <name>"))
        self.ui.print_line(agent.c_dim("Mid-run commands : /steer <msg> (inject into live worker) | /interrupt <msg> (abort & redirect)"))
        self.ui.print_line(agent.c_dim("Pipeline & tools : /pipeline <goal> | /endless | /effort <auto|low|med|high> | /auto | /tasks | /compact"))
        self.ui.print_line(agent.c_dim("Sessions & QA    : /sessions | /resume <#|id> [msg] | /new | /contract | /probe <exe> [stdin]"))
        self.ui.print_line(agent.c_dim("Inspect & web    : /map | /slice <file> <sym> | /verify | /shader | /render <exe> [question] | /probe <exe> | /web <q> | /lib <pkg>"))
        self.ui.print_line(agent.c_dim("Workspace        : /repo <#|path> (C:/x, /home/oleks/x, wsl:~/x) | /repos | /quit"))

    def _on_worker_question(self, questions) -> str:
        self.ui.print_line("\n" + agent.c_yellow("┌─ Agent Question (type your answer below, or /auto for autonomous) ───────┐"))
        for idx, q in enumerate(questions, 1):
            if not isinstance(q, dict):
                continue
            self.ui.print_line(agent.c_yellow("│ ") + agent.c_bold(f"Q{idx}: {q.get('question', '')}"))
            for oi, opt in enumerate(q.get("options") or [], 1):
                if isinstance(opt, dict):
                    desc = opt.get("description", "")
                    self.ui.print_line(
                        agent.c_yellow("│   ") + agent.c_cyan(f"[{oi}] {opt.get('label', '')}") + (f" — {desc}" if desc else "")
                    )
        self.ui.print_line(agent.c_yellow("└──────────────────────────────────────────────────────────────────────────┘"))
        self.awaiting_question = True
        self.ui.redraw_prompt()
        ans = ""
        try:
            while not self.stop_event.is_set():
                try:
                    ans = self.question_reply_q.get(timeout=0.25).strip()
                    break
                except queue.Empty:
                    continue
        finally:
            self.awaiting_question = False
            self.ui.redraw_prompt()

        if ans.lower() in ("/auto", "auto"):
            self.auto_ask = True
            if self.active_worker:
                self.active_worker.auto_ask = True
            self.ui.print_line(agent.c_green("Switched to Auto mode."))
            return "Proceed autonomously using your best engineering judgment."

        if questions and isinstance(questions[0], dict):
            opts = questions[0].get("options") or []
            if ans.isdigit() and 1 <= int(ans) <= len(opts):
                chosen = opts[int(ans) - 1]
                if isinstance(chosen, dict):
                    ans = f"{chosen.get('label', ans)} ({chosen.get('description', '')})"
        return ans or "Proceed with the recommended option."

    def _git_head(self) -> str:
        if not os.path.isdir(os.path.join(self.repo, ".git")):
            return ""
        r = context_tools.run_git(self.repo, "rev-parse", "HEAD")
        return r.stdout.strip() if r.returncode == 0 else ""

    def _tree_clean(self) -> bool:
        return tree_clean(self.repo)

    def _git_rollback_to(self, commit_hash: str):
        if not commit_hash or not os.path.isdir(os.path.join(self.repo, ".git")):
            return
        if not getattr(self, "_step_started_clean", False):
            # reset --hard would also destroy the user's own uncommitted work - never do that
            self.ui.print_line(agent.c_yellow(
                "  [git rollback skipped: the tree had uncommitted changes before this pass; review `git diff`]"))
            return
        context_tools.run_git(self.repo, "reset", "--hard", commit_hash)
        # The pass started clean, so every untracked source file now was created by it: remove those too (else they
        # keep the tree "dirty" and switch off later checkpoints). Build outputs and ignored files stay.
        context_tools.run_git(self.repo, "clean", "-fd", "--", ".", *ARTIFACT_PATHSPEC)
        context_tools.invalidate_repo_cache(self.repo)
        self.ui.print_line(agent.c_yellow(f"  [git rollback: reverted failed pass to {commit_hash[:8]}]"))

    def _git_auto_checkpoint(self, label: str):
        if not os.path.isdir(os.path.join(self.repo, ".git")) or tree_clean(self.repo):
            return
        if not getattr(self, "_step_started_clean", False):
            self.ui.print_line(agent.c_dim("  [no auto-commit: the tree already had your uncommitted changes]"))
            return
        context_tools.run_git(self.repo, "add", "-u")   # changes to tracked files, whatever their type
        new = untracked_sources(self.repo)              # new files, minus build outputs (main.exe, *.o, build/)
        for i in range(0, len(new), 100):
            context_tools.run_git(self.repo, "add", "--", *new[i:i + 100])
        msg = f"auto: {label[:60]}"
        r = context_tools.run_git(self.repo, "commit", "-m", msg)
        if r.returncode == 0:
            self.ui.print_line(agent.c_dim(f"  [git checkpoint committed: {msg}]"))

    def _rotate_session_if_needed(self, next_step_desc: str, force_reset: bool = False):
        used_tok, max_ctx, _, _, _ = current_ctx_usage()
        budget = min(int(max_ctx * 0.50), 56000) if max_ctx > 0 else 56000
        if self.session_id and (force_reset or used_tok > budget):
            reason = (
                "independent session reset"
                if force_reset
                else f"context {used_tok}/{budget} tok"
            )
            self.ui.print_line(agent.c_yellow(
                f"[{reason} — writing .llm-memory.md checkpoint & starting fresh session]"
            ))
            self.memory.write_checkpoint(
                goal=self.active_goal,
                completed_steps=self.completed_steps,
                blocked_items=self.blocked_items,
                last_summary=self.last_summary,
                next_step=next_step_desc,
                base_commit=self.goal_base,
            )
            self.session_id = None

    def _prepare_prompt(self, raw_task: str, title: str = "") -> str:
        """Assembles prefix-cache-pinned context (source-hash cached RepoMap + structured memory) + task."""
        if self.session_id:
            return raw_task
        src_hash = self.memory.compute_source_hash()
        if self._cached_map_hash == src_hash and self._cached_repo_map:
            rmap = self._cached_repo_map
        else:
            self.worker_action = "Indexing workspace..."
            self.ui.redraw_prompt()
            templated = title.startswith(("Stage ", "Endless ["))
            focus = self.active_goal if templated else f"{self.active_goal}\n{raw_task}"
            rmap = context_tools.build_repo_map(self.repo, max_chars=3600, focus=focus)
            self._cached_map_hash = None  # focused on this task, so never reused for another one
            self._cached_repo_map = rmap
        mem = self.memory.read_memory()
        parts = [rmap]
        if mem:
            parts.append(mem)
        parts.append(f"TASK:\n{raw_task}")
        return "\n\n".join(parts)

    def _stamp_fresh(self) -> bool:
        """True when dx recorded a verify PASS after the newest change in the working tree."""
        try:
            stamp_t = os.path.getmtime(os.path.join(self.repo, ".scratch", ".last_verify_ok"))
        except OSError:
            return False
        r = context_tools.run_git(self.repo, "status", "--porcelain", "-z", "--untracked-files=all", "--", ".",
                                  *ARTIFACT_PATHSPEC)   # a freshly built main.exe does not invalidate a PASS
        if r.returncode != 0:
            return False
        newest, toks, i = 0.0, (r.stdout or "").split("\0"), 0
        while i < len(toks):
            tok = toks[i]
            i += 1
            if len(tok) < 4:
                continue
            st, rel = tok[:2], tok[3:]
            if st[0] in "RC":
                i += 1  # -z puts the rename source in its own entry
            if "D" in st or rel.startswith((".scratch/", ".llm-")):
                continue  # a deletion before the stamp's PASS is covered by that PASS
            try:
                newest = max(newest, os.path.getmtime(os.path.join(self.repo, rel)))
            except OSError:
                return False
        return stamp_t > newest

    def _verify_known_state(self):
        """Verify result for the tree as it is now: True/False if known, else None."""
        h = self.memory.compute_source_hash()
        if h in self._verify_known:
            return self._verify_known[h]
        return True if self._stamp_fresh() else None

    def _verify_gate(self, label: str = "the changed tree") -> tuple[bool, str, bool, bool]:
        """Runs `dx verify` unless a PASS was already recorded after the last change.
        Returns (ok, tail, ran, aborted). /abort and /quit kill a running verify."""
        if self._stamp_fresh():
            return True, "", False, False
        if self.stop_event.is_set():
            return False, "", False, True
        self.worker_action = "Verifying..."
        self.ui.redraw_prompt()
        self.ui.print_line(agent.c_dim(f"[harness] running verify on {label}..."))
        self._verify_abort = False
        try:
            p = subprocess.Popen([sys.executable, "-I", agent.DX_PY, "verify", self.repo], stdout=subprocess.PIPE,
                                 stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace",
                                 stdin=subprocess.DEVNULL, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        except OSError as ex:
            return False, f"verify could not start: {ex}", True, False
        self._verify_proc = p
        chunks: list[str] = []
        reader = threading.Thread(target=lambda: chunks.append(p.stdout.read() or ""), daemon=True)
        reader.start()
        t_end = time.time() + 1800
        try:
            while p.poll() is None:
                if self.stop_event.is_set() or self._verify_abort or time.time() > t_end:
                    timed_out = time.time() > t_end
                    core.kill_tree(p.pid)
                    p.wait(timeout=30)
                    if timed_out:
                        return False, "verify timed out after 30 min", True, False
                    self.ui.print_line(agent.c_yellow("[harness] verify stopped"))
                    return False, "", True, True
                time.sleep(0.5)
        finally:
            self._verify_proc = None
        reader.join(timeout=10)
        out = "".join(chunks).strip()
        tail = "\n".join(out.splitlines()[-40:])
        ok = p.returncode == 0
        self._verify_known[self.memory.compute_source_hash()] = ok
        self.ui.print_line((agent.c_green if ok else agent.c_yellow)(f"[harness] verify {'PASS' if ok else 'FAIL'}"))
        return ok, tail, True, False

    def _run_criterion(self, cmd: str) -> tuple[bool, str]:
        """Runs one contract verify_cmd at the repo root on the repo's side. (passed, output tail)."""
        if self.stop_event.is_set():
            return False, "not run: stopping"
        # The worker wrote and tried the command in its own shell, which is Git Bash on Windows: run it there too.
        bash = next((b for b in (r"C:\Program Files\Git\bin\bash.exe", r"C:\Program Files\Git\usr\bin\bash.exe")
                     if os.path.isfile(b)), None) if os.name == "nt" and not paths.is_wsl(self.repo) else None
        try:
            if bash:
                r = subprocess.run([bash, "-c", cmd], cwd=self.repo, capture_output=True, text=True, encoding="utf-8",
                                   errors="replace", timeout=CRITERION_TIMEOUT_S, stdin=subprocess.DEVNULL,
                                   creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            else:
                r = dx_mod._sh(self.repo, cmd, timeout=CRITERION_TIMEOUT_S)
        except subprocess.TimeoutExpired:
            return False, f"timed out after {CRITERION_TIMEOUT_S} s"
        except OSError as ex:
            return False, f"could not start: {ex}"
        out = ((r.stdout or "") + (r.stderr or "")).strip()
        return r.returncode == 0, "\n".join(out.splitlines()[-12:])

    def _verify_contract_gate(self, title: str = ""):
        """After Stage 4/4: runs every criterion's verify_cmd itself and sets `passed` from the exit code.

        The worker writes the contract and used to mark criteria passed itself; its own report is not evidence
        (agents report work they skipped as done). A criterion without verify_cmd counts as unverified."""
        contract = self.memory.read_contract()
        if not contract or not isinstance(contract.get("criteria"), list):
            return
        crits = [c for c in contract["criteria"] if isinstance(c, dict)]
        failed = []
        for c in crits:
            cmd = str(c.get("verify_cmd") or "").strip()
            claimed = bool(c.get("passed"))
            if not cmd:
                ok, tail = False, "no verify_cmd"
            else:
                self.worker_action = f"Checking {c.get('id', '?')}..."
                self.ui.redraw_prompt()
                ok, tail = self._run_criterion(cmd)
            c["passed"] = ok
            c["checked_by"] = "harness"
            if not ok:
                failed.append((c, cmd, tail, claimed))
        try:
            with open(self.memory.contract_path, "w", encoding="utf-8") as f:
                json.dump(contract, f, indent=1)
        except OSError:
            pass
        if not failed:
            self.ui.print_line(agent.c_green(f"✓ Contract gate: all {len(crits)} criteria pass (run by the harness)"))
            return
        claimed_n = sum(1 for *_, claimed in failed if claimed)
        ids = ", ".join(f"{c.get('id', '?')}: {str(c.get('description', ''))[:45]}" for c, *_ in failed[:6])
        self.ui.print_line(agent.c_yellow(
            f"⚠ Contract gate: {len(failed)} of {len(crits)} criteria fail when the harness runs them"
            + (f" ({claimed_n} were marked passed by the worker)" if claimed_n else "") + f": {ids}"))
        self.blocked_items.append(f"Contract criteria failing: {ids}")
        tries = self.stage_retry_counts.get("contract", 0)
        if tries < CONTRACT_FIX_TRIES and any(cmd for _, cmd, _, _ in failed):
            self.stage_retry_counts["contract"] = tries + 1
            lines = []
            for c, cmd, tail, _ in failed:
                lines.append(f"- {c.get('id', '?')} {c.get('description', '')}\n  command: {cmd or '(none)'}\n"
                             f"  result:\n" + "\n".join("    " + ln for ln in (tail or "(no output)").splitlines()))
            fix_title = title if title.startswith("Fix contract after") else f"Fix contract after {title or 'Stage 4/4'}"
            self.enqueue(fix_title,
                         "The harness ran the acceptance criteria in `.llm-contract.json`; these fail:\n"
                         + "\n".join(lines) + "\n\nFix the code so that each command passes. Do not edit the "
                         "criteria or their commands, and do not edit `passed`: the harness runs the commands "
                         "again and sets it.", front=True)

    def _worker_loop(self):
        while not self.stop_event.is_set():
            item = None
            with self.queue_lock:
                if self.task_queue:
                    item = self.task_queue.pop(0)

            phases = VULKAN_ENDLESS_PHASES if self._is_vulkan_repo else CONSOLE_ENDLESS_PHASES
            if item is None and self.endless:
                if self.noop_streak >= len(phases):
                    # A full sweep changed nothing: sweeping again finds nothing new either (9 such passes were
                    # recorded on tui-game). Sleep until you queue a task or the source files change.
                    if self._clean_sweep_hash is None:
                        self.memory.cleanup_scratch()
                        self._clean_sweep_hash = self.memory.compute_source_hash()
                        set_window_title(f"llm tui • {os.path.basename(self.repo)} • IDLE (clean)")
                        self.ui.print_line(agent.c_dim(
                            "[Endless] A full sweep changed nothing. Waiting until you add a task or the code "
                            "changes (/endless to turn off)."))
                    self.wake_event.wait(60.0)
                    self.wake_event.clear()
                    with self.queue_lock:
                        queued = bool(self.task_queue)
                    if not queued and self.memory.compute_source_hash() == self._clean_sweep_hash:
                        continue
                    self._clean_sweep_hash = None
                    self.noop_streak = 0
                    if not queued:
                        self.ui.print_line(agent.c_dim("[Endless] Source changed - starting a new sweep."))
                    continue
                ptitle, ptmpl = phases[self.endless_phase_idx % len(phases)]
                self.endless_phase_idx += 1
                item = (ptitle, ptmpl.format(tools=agent.GAMEDEV_TOOLS_PY))

            if item is None:
                set_window_title(f"llm tui • {os.path.basename(self.repo)} • IDLE")
                self.wake_event.wait(0.5)
                self.wake_event.clear()
                continue

            title, raw_task = item
            is_endless_step = title.startswith("Endless [")
            turn_budget, eff = stage_policy(title, self.max_turns, self.effort_mode, raw_task)
            if title in self.extension_policy:
                turn_budget, eff = self.extension_policy.pop(title)
            elif self.effort_mode == "auto" and self.stage_retry_counts.get(title, 0) > 0:
                eff = escalate_effort(eff)

            # Activate live spinner & telemetry immediately before scanning workspace / building RepoMap
            self.busy = True
            self.busy_t0 = time.time()
            self.live_slot_tag = ""
            self.current_stage = title
            self.stage_turn_budget = turn_budget
            self.active_effort = eff
            self.worker_turns = 0
            self.worker_action = "Scanning workspace..."
            self.ui.redraw_prompt()

            force_eval_reset = (
                title.startswith("Stage 4/")
                or title.startswith("Endless [2/5]")
                or title.startswith("Endless [3/5]")
            )
            self._rotate_session_if_needed(title, force_reset=force_eval_reset)
            prompt_text = self._prepare_prompt(raw_task, title)
            before_head = self._git_head() if is_endless_step else ""
            self._step_started_clean = self._tree_clean()
            before_src_hash = self.memory.compute_source_hash()
            is_fix_task = title.startswith("Fix verify after")
            # Judge a step by PASS -> FAIL, not by FAIL alone: a repo that already fails verify (broken build
            # cache, failing tests, ROS on Windows) must not get every step rolled back or blamed.
            baseline = self._verify_known_state()
            # A task that only runs or captures the project changes no code: no baseline build before it.
            is_operate = title.startswith(CONTINUE_PREFIX) or (
                not title.startswith(("Stage ", "Endless [")) and agent.is_operate_task(raw_task))
            if baseline is None and not is_fix_task and not is_operate and not self.stop_event.is_set():
                b_ok, _, _, b_aborted = self._verify_gate("the tree before this step (baseline, once)")
                baseline = None if b_aborted else b_ok

            self.worker_action = "Starting..."
            self.ui.print_line(
                "\n" + agent.c_mag(f"━━━ {title} ") + agent.c_dim(f"[budget={turn_budget} turns, effort={eff}] ━━━")
            )

            worker = agent.BidirectionalWorker(
                repo=self.repo,
                allow=agent.DEFAULT_ALLOW,
                max_turns=turn_budget,
                effort=eff,
                timeout_s=240 * 60,
                bare=self.bare,
                auto_ask=self.auto_ask,
                resume_id=self.session_id,
                emit_fn=lambda line: self.ui.print_line(paths.alias_paths(line, self.repo, link=self.ui.is_tty)),
                on_state_fn=self._on_worker_state,
                on_question_fn=self._on_worker_question,
                on_generator_fn=self._on_worker_command,
            )
            self.active_worker = worker
            res = worker.run(prompt_text)

            self.active_worker = None
            self.live_slot_tag = ""
            self.auto_ask = worker.auto_ask
            self.session_id = res.get("session_id") or self.session_id
            summary = (res.get("result") or "").strip()
            self.last_summary = summary

            code = res.get("exit_code", 1)
            turns_used = res.get("num_turns") or 0
            aborted = res.get("aborted", False)
            context_tools.invalidate_repo_cache(self.repo)
            after_src_hash = self.memory.compute_source_hash()
            source_changed = (before_src_hash != after_src_hash)
            if res.get("stuck"):
                self.ui.print_line(agent.c_yellow(f"⚠ {title}: worker was stuck ({res['stuck']})"))
            verify_tail = ""
            if code == 0 and not aborted and (source_changed or is_fix_task) and not self.stop_event.is_set():
                v_ok, verify_tail, v_ran, v_aborted = self._verify_gate()
                if v_aborted:
                    aborted = True
                elif not v_ok and (baseline is not False or is_fix_task):
                    code = 4   # this step broke verify (or a fix task did not fix it)
                    summary = (summary + "\n\n" if summary else "") + "[harness] verify FAILED after this stage:\n" + verify_tail
                    self.last_summary = summary
                elif not v_ok:
                    self.ui.print_line(agent.c_dim("[harness] verify still fails, as it did before this step - "
                                                   "not counted against it"))
            if source_changed and not self._is_vulkan_repo:
                self._is_vulkan_repo = context_tools.repo_has_vulkan_or_shaders(self.repo)

            agent.record_session(
                self.session_id,
                repo=self.repo,
                title=self.active_goal or title,
                turns=turns_used,
                exit_code=code,
            )

            extended = False
            if code == 0:
                self.stage_retry_counts.pop(title, None)
                self.ui.print_line(agent.c_green(
                    f"✓ Finished {title} (turns={turns_used}/{turn_budget}, effort={eff}, exit=0)"
                ))
            elif not aborted:
                ext = extension_for(title, turn_budget, eff, turns_used, code, bool(res.get("stuck")),
                                    self.effort_mode, bool(self.session_id))
                if ext:
                    more, eff2 = ext
                    ctitle = (CONTINUE_PREFIX + title)[:120]
                    self.extension_policy[ctitle] = (more, eff2)
                    self.enqueue(ctitle, f"You used all {turn_budget} turns of this task before it was done. Continue "
                                         f"it from where you stopped; you have {more} more turns. If something "
                                         "blocks you, stop and say exactly what.", front=True)
                    self.ui.print_line(agent.c_yellow(
                        f"⚠ {title} used its {turn_budget} turns - continuing in the same session with {more} more "
                        f"(effort {eff2})"))
                    extended = True
                else:
                    self.stage_retry_counts[title] = self.stage_retry_counts.get(title, 0) + 1
                    reason = ("verify failed" if code == 4 else f"stuck: {res['stuck']}" if res.get("stuck")
                              else f"hit budget={turn_budget}" if turns_used >= turn_budget else f"exit={code}")
                    self.ui.print_line(agent.c_yellow(
                        f"⚠ Incomplete {title} ({reason}, turns={turns_used}, effort={eff}) — continuing"
                    ))
            if summary:
                self.ui.print_line(summary)

            # Update memory, contract gate, cycle detection, rollback, and Git checkpoints
            if not aborted:
                if code == 0:
                    self.completed_steps.append(f"{title}: {summary.splitlines()[0][:90] if summary else 'done'}")
                    self._git_auto_checkpoint(title)
                    if title.startswith(("Stage 4/", "Fix verify after Stage 4/", "Fix contract after")):
                        self._verify_contract_gate(title)
                        self.memory.cleanup_scratch()
                elif not extended:
                    self.blocked_items.append(f"{title} (incomplete exit={code}, turns={turns_used}/{turn_budget})")
                    if is_endless_step and before_head:
                        self._git_rollback_to(before_head)
                        source_changed = False   # the step's changes are gone: count it as a no-op pass
                    elif code == 4 and not is_fix_task and self.stage_retry_counts.get(title, 0) <= 2:
                        # Keep the stage's work in a WIP commit so the tree is clean again (later checkpoints and
                        # rollbacks keep working), then fix the build right away in the same session.
                        self._git_auto_checkpoint(f"WIP (verify failed) {title}")
                        self.enqueue(f"Fix verify after {title}"[:120],
                                     "The harness ran `verify` after your last step and it FAILED. Fix the cause, "
                                     f"then run `{agent.DX} verify` until it passes.\n\n{verify_tail}", front=True)

                if "NO_CHANGES_NEEDED" in summary or not source_changed:
                    self.noop_streak += 1
                else:
                    self.noop_streak = 0

                shash = self.memory.compute_state_hash(summary[:200])
                if self.memory.record_and_check_cycle(shash):
                    self.ui.print_line(agent.c_yellow(
                        f"[Circuit Breaker] Repeating state hash {shash} detected — marking blocked and advancing."
                    ))
                    self.blocked_items.append(f"{title} (cycle hash {shash})")
                    self.noop_streak += 1

                self.memory.write_checkpoint(
                    goal=self.active_goal,
                    completed_steps=self.completed_steps,
                    blocked_items=self.blocked_items,
                    last_summary=self.last_summary,
                    next_step="Next queued stage or endless refinement pass",
                    base_commit=self.goal_base,
                )
                self._persist_state()

            self.busy = False   # only now: /repo is refused while a step is still being verified or committed
            self.ui.redraw_prompt()

    # ----------------------------------------------------------------- files, completion, shell
    PATH_COMMANDS = ("/repo", "/cd", "/ls", "/probe", "/render", "/shot")
    MENTION_COMMANDS = ("/steer", "/ask", "/interrupt", "/pipeline")

    def _files(self) -> list[str]:
        """Repo file list for @ completion. Loaded in the background; a stale list is served while refreshing."""
        repo, stamp, files = self._files_cache
        if (repo != self.repo or time.time() - stamp > 60) and not self._files_loading:
            self._files_loading = True
            target = self.repo

            def _load():
                try:
                    lst = context_tools.iter_repo_files(target, 20000)
                    self._files_cache = (target, time.time(), lst)
                except Exception:
                    self._files_cache = (target, time.time(), [])
                finally:
                    self._files_loading = False

            threading.Thread(target=_load, daemon=True).start()
        return files if repo == self.repo else []

    def _complete(self, before: str):
        """Tab completion: /commands, @repo-files (fuzzy), filesystem paths for path commands and !shell."""
        if before.startswith("/") and " " not in before:
            return 0, [c for c in SLASH_COMMANDS if c.startswith(before.lower())]
        start = max(before.rfind(" "), before.rfind("\n")) + 1
        tok = before[start:]
        if tok.startswith("@"):
            return start, ["@" + f for f in lineedit.fuzzy_files(tok[1:], self._files())]
        head = before.split(maxsplit=1)[0] if before.strip() else ""
        if head in ("/slice", "/find") and start > 0:
            return start, lineedit.fuzzy_files(tok, self._files())
        if before.startswith("!"):
            if start == 0:
                return 0, []  # the program name itself
            return start, lineedit.complete_path(tok, self.shell_cwd, paths.resolve)
        looks_like_path = tok.startswith(("./", "../", "~", "/", ".\\", "..\\", "wsl:")) or re.match(r"^[A-Za-z]:", tok) \
            or "/" in tok or "\\" in tok
        if (head in self.PATH_COMMANDS and start > 0) or looks_like_path:
            return start, lineedit.complete_path(tok, self.shell_cwd, paths.resolve)
        return start, []

    def _expand_mentions(self, text: str, add_note: bool) -> str:
        """Turns @path tokens that exist in the repo into plain repo-relative paths (+ a note telling the worker)."""
        refs = []

        def _repl(m):
            raw_p = m.group(1)
            p = raw_p.rstrip(".,;:)!?")
            if p and os.path.exists(os.path.join(self.repo, p.replace("/", os.sep))):
                refs.append(p)
                return p + raw_p[len(p):]
            return m.group(0)

        out = re.sub(r"(?<!\S)@(\S+)", _repl, text)
        if refs and add_note:
            out += "\n\nReferenced paths (repo-relative; read them before acting): " + ", ".join(dict.fromkeys(refs))
        return out

    def _in_repo(self, p: str) -> bool:
        a, b = os.path.normcase(os.path.normpath(p)), os.path.normcase(os.path.normpath(self.repo))
        return a == b or a.startswith(b.rstrip("\\/") + os.sep)

    def _cwd_label(self) -> str:
        rel = os.path.relpath(self.shell_cwd, self.repo) if self._in_repo(self.shell_cwd) else self.shell_cwd
        return "" if rel == "." else rel.replace("\\", "/")

    def _cd(self, arg: str):
        if not arg:
            self.ui.print_line(f"cwd: {paths.pretty(self.shell_cwd)}   (repo: {paths.pretty(self.repo)})")
            return
        target = paths.resolve(arg, self.shell_cwd)
        if not os.path.isdir(target):
            self.ui.print_line(agent.c_red(f"Not a directory: {arg} -> {paths.pretty(target)}"))
        elif self._in_repo(target):
            self.shell_cwd = target
            self.ui.print_line(agent.c_dim(f"cwd -> {paths.pretty(target)}"))
            self.ui.redraw_prompt()
        else:
            self._switch_repo(target)   # leaving the repo means switching project

    def _ls(self, arg: str):
        target = paths.resolve(arg, self.shell_cwd) if arg else self.shell_cwd
        try:
            names = sorted(os.listdir(target), key=str.lower)
        except OSError as ex:
            self.ui.print_line(agent.c_red(f"ls: {ex}"))
            return
        dirs = [n + "/" for n in names if os.path.isdir(os.path.join(target, n))]
        files = [n for n in names if not os.path.isdir(os.path.join(target, n))]
        self.ui.print_line(agent.c_dim(f"{paths.pretty(target)}  ({len(dirs)} dirs, {len(files)} files)"))
        cols = shutil.get_terminal_size((100, 24)).columns
        items = dirs + files
        width = min(max((len(i) for i in items), default=1) + 2, max(20, cols - 2))
        per_row = max(1, (cols - 2) // width)
        for i in range(0, min(len(items), 240), per_row):
            row = items[i:i + per_row]
            self.ui.print_line("  " + "".join(
                (agent.c_cyan(it.ljust(width)) if it.endswith("/") else it.ljust(width)) for it in row).rstrip())
        if len(items) > 240:
            self.ui.print_line(agent.c_dim(f"  … {len(items) - 240} more"))

    def _run_shell(self, line: str):
        """`!command`: runs on the repo's own side (bash in WSL, cmd on Windows, bash on Linux) in the current
        subdirectory and streams the output. Nothing is sent to the model."""
        line = line.strip()
        if not line:
            self.ui.print_line("Usage: !<command>   e.g. !git status   !ls src   !cd engine/src")
            return
        if line == "cd" or line.startswith("cd "):
            self._cd(line[2:].strip())
            return
        if self._shell_proc and self._shell_proc.poll() is None:
            self.ui.print_line(agent.c_yellow("A !command is still running - /abort stops it."))
            return
        cwd = self.shell_cwd
        if paths.is_wsl(cwd):
            distro, lp = paths.wsl_parts(cwd)
            argv, run_cwd = ["wsl.exe", "-d", distro, "--cd", lp, "--exec", "bash", "-lc", line], None
        elif os.name == "nt":
            argv, run_cwd = ["cmd", "/d", "/s", "/c", "chcp 65001>nul & " + line], cwd
        else:
            argv, run_cwd = ["bash", "-lc", line], cwd

        def _bg():
            t0 = time.time()
            try:
                p = subprocess.Popen(argv, cwd=run_cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     stdin=subprocess.DEVNULL, text=True, encoding="utf-8", errors="replace",
                                     creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
                self._shell_proc = p
                n = 0
                for ln in p.stdout:
                    n += 1
                    if n <= 400:
                        self.ui.print_line(ANSI_STRIP_RE.sub("", ln.rstrip("\r\n")) if not self.ui.is_tty else ln.rstrip("\r\n"))
                    elif n == 401:
                        self.ui.print_line(agent.c_dim("… output truncated at 400 lines (command keeps running)"))
                rc = p.wait()
                color = agent.c_dim if rc == 0 else agent.c_yellow
                self.ui.print_line(color(f"[exit {rc} • {time.time() - t0:.1f}s]"))
            except Exception as ex:
                self.ui.print_line(agent.c_red(f"!{line.split()[0]} failed: {ex}"))
            finally:
                self._shell_proc = None

        threading.Thread(target=_bg, daemon=True).start()

    def _run_dx(self, *args):
        """Runs a dx subcommand in the background and prints its output through the UI (never over the prompt)."""
        label = " ".join(str(a) for a in args[:2])
        self.ui.print_line(agent.c_dim(f"[dx {label} ...]"))

        def _bg():
            try:
                r = subprocess.run([sys.executable, "-I", agent.DX_PY, *map(str, args)], capture_output=True,
                                   text=True, encoding="utf-8", errors="replace", stdin=subprocess.DEVNULL,
                                   timeout=3600, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
                out = ((r.stdout or "") + ("\n" + r.stderr if r.stderr.strip() else "")).rstrip()
                color = agent.c_green if r.returncode == 0 else agent.c_yellow
                self.ui.print_line(color(f"[dx {label}] exit {r.returncode}"))
                for ln in out.splitlines()[-80:]:
                    self.ui.print_line(ln)
            except Exception as ex:
                self.ui.print_line(agent.c_red(f"[dx {label}] failed: {ex}"))

        threading.Thread(target=_bg, daemon=True).start()

    def _switch_repo(self, arg: str):
        if not arg:
            self.ui.print_line(f"Current repo: {paths.pretty(self.repo)}   Usage: /repo <#|name|path>  (see /repos)")
            return
        if self.busy:
            self.ui.print_line(agent.c_yellow("A task is running - /abort it first, then switch repos."))
            return
        recents = recent_repos()
        if arg.isdigit() and 1 <= int(arg) <= len(recents):
            target = recents[int(arg) - 1]
        elif repos.looks_like_path(arg) or os.path.isdir(paths.resolve(arg, self.repo)):
            target = paths.resolve(arg, self.repo)
        else:
            try:
                target = repos.resolve(arg)  # a short repo name, in any case, small typos allowed
            except SystemExit as ex:
                self.ui.print_line(agent.c_red(str(ex)))
                return
        if not os.path.isdir(target):
            self.ui.print_line(agent.c_red(f"Not found: {arg} -> {target}"))
            return
        target = paths.find_repo_root(target) or target
        why = paths.is_unsafe_repo(target)
        if why:
            self.ui.print_line(agent.c_red(f"Refusing: {why}"))
            return
        with self.queue_lock:
            dropped = len(self.task_queue)
            self.task_queue.clear()
        self.repo = target
        self.shell_cwd = target
        self._files()
        self.memory = context_tools.MemoryManager(self.repo)
        saved = self.memory.load_tui_state()
        self.active_goal = saved.get("active_goal", "")
        self.goal_base = saved.get("goal_base", "")
        self.completed_steps = list(saved.get("completed_steps") or [])
        self.blocked_items = list(saved.get("blocked_items") or [])
        self.endless_phase_idx = int(saved.get("endless_phase_idx") or 0)
        self._is_vulkan_repo = context_tools.repo_has_vulkan_or_shaders(self.repo)
        self._cached_map_hash, self._cached_repo_map = None, ""
        self._verify_known = {}
        self.session_id = None
        remember_repo(self.repo)
        self._build_vocabulary()
        self.ui.print_line(agent.c_green(f"✓ Workspace ->{paths.repo_alias(self.repo)} = {paths.pretty(self.repo)}"
                                         f"{'  (cleared ' + str(dropped) + ' queued task(s))' if dropped else ''}"))
        set_window_title(f"llm tui • {os.path.basename(self.repo)} • IDLE")

    def _on_worker_state(self, action: str, turns: int):
        self.worker_action = action
        self.worker_turns = turns
        if action != "Tool:gen":
            self.active_gen = ""  # the generator command ended
        self.ui.redraw_prompt()

    def _on_worker_command(self, command: str):
        gen = agent.generator_of(command, self.last_gen)
        if gen:
            self.active_gen = self.last_gen = gen
            self.ui.redraw_prompt()

    def _handle_command(self, raw: str):
        if self.awaiting_question:
            self.question_reply_q.put(raw)
            return

        if raw.startswith("!"):
            self._run_shell(raw[1:])
            return
        if "@" in raw:
            head = raw.split(maxsplit=1)[0]
            raw = self._expand_mentions(raw, add_note=not raw.startswith("/") or head in self.MENTION_COMMANDS)

        if raw in ("/quit", "/exit"):
            self.endless = False
            self.stop_event.set()
            if self.active_worker:
                self.active_worker.abort()
            return
        elif raw == "/help":
            self.print_banner()
        elif raw == "/auto":
            self.auto_ask = not self.auto_ask
            if self.active_worker:
                self.active_worker.auto_ask = self.auto_ask
            st = agent.c_green("ON (autonomous)") if self.auto_ask else agent.c_yellow("OFF (ask user)")
            self.ui.print_line(f"Auto-Ask mode -> {st}")
        elif raw == "/effort" or raw.startswith("/effort "):
            arg = raw[len("/effort"):].strip().lower()
            aliases = {"med": "medium", "hi": "high", "lo": "low"}
            arg = aliases.get(arg, arg)
            if arg in ("auto", "low", "medium", "high"):
                self.effort_mode = arg
                self._persist_state()
                self.ui.print_line(agent.c_cyan(f"Reasoning effort mode -> {arg}"))
                self.ui.redraw_prompt()
            else:
                self.ui.print_line(f"Current effort mode: {self.effort_mode}  |  Usage: /effort <auto|low|medium|high>")
        elif raw == "/endless":
            self.endless = not self.endless
            self.noop_streak = 0
            self._clean_sweep_hash = None
            if self.endless:
                self.wake_event.set()
            st = agent.c_mag("ON (5-phase continuous refinement)") if self.endless else agent.c_dim("OFF")
            self.ui.print_line(f"Endless Autonomous Loop -> {st}")
        elif raw == "/stop":
            self.endless = False
            self.ui.print_line("Endless mode disabled (current step will finish; use /abort to kill immediately).")
        elif raw == "/abort":
            self.endless = False
            if self._shell_proc and self._shell_proc.poll() is None:
                core.kill_tree(self._shell_proc.pid)
                self.ui.print_line(agent.c_red("Stopped the running !command."))
            elif self._verify_proc is not None:
                self._verify_abort = True
                self.ui.print_line(agent.c_red("Stopping the running verify..."))
            elif self.active_worker:
                self.ui.print_line(agent.c_red("Aborting active worker & erasing slot 0..."))
                self.active_worker.abort()
            else:
                self.ui.print_line("No active worker running.")
        elif raw == "/new":
            self.session_id = None
            self.ui.print_line("Cleared session ID (next task starts fresh with .llm-memory.md + RepoMap).")
            self.ui.redraw_prompt()
        elif raw in ("/sessions", "/history"):
            sessions = agent.list_sessions(repo=self.repo, limit=15)
            if not sessions:
                self.ui.print_line("No previous sessions found.")
                return
            self.ui.print_line("Previous sessions (use /resume <#> or /resume <session_id> [next_prompt]):")
            norm_here = os.path.abspath(self.repo).lower()
            for idx, s in enumerate(sessions, 1):
                s_repo = s.get("repo") or ""
                repo_lbl = (
                    agent.c_green("this repo")
                    if s_repo and os.path.abspath(s_repo).lower() == norm_here
                    else os.path.basename(s_repo) or "?"
                )
                sid_short = (s.get("session_id") or "")[:8]
                active_mark = agent.c_cyan(" *active*") if s.get("session_id") == self.session_id else ""
                self.ui.print_line(
                    f"  [{idx}] {s.get('updated_at', '?')} | t={s.get('turns', 0)} | {repo_lbl} | "
                    f"{s.get('title', '')[:58]} ({sid_short}){active_mark}"
                )
        elif raw == "/resume" or raw.startswith("/resume "):
            arg = raw[len("/resume"):].strip()
            if not arg:
                self.ui.print_line("Usage: /resume <number_from_/sessions_or_session_id> [optional_continuation_prompt]")
                return
            parts = arg.split(maxsplit=1)
            target = parts[0]
            follow_up = parts[1].strip() if len(parts) > 1 else ""
            sessions = agent.list_sessions(repo=self.repo, limit=30)
            chosen = None
            if target.isdigit() and 1 <= int(target) <= len(sessions):
                chosen = sessions[int(target) - 1]
            else:
                for s in sessions:
                    sid = s.get("session_id") or ""
                    if sid == target or sid.startswith(target):
                        chosen = s
                        break
            if not chosen:
                chosen = {"session_id": target, "title": "", "repo": self.repo}
            self.session_id = chosen["session_id"]
            if chosen.get("title") and chosen["title"] != self.active_goal:
                self.active_goal = chosen["title"]
                self.goal_base = ""
            self.ui.print_line(agent.c_green(
                f"✓ Attached previous session {self.session_id[:12]}... ({chosen.get('title', '')[:60]})"
            ))
            self.ui.redraw_prompt()
            if follow_up:
                self.enqueue("Resumed Session Task", follow_up, front=True)
                self.ui.print_line(agent.c_cyan("+ Queued continuation prompt in resumed session."))
        elif raw == "/compact":
            self.memory.write_checkpoint(
                goal=self.active_goal,
                completed_steps=self.completed_steps,
                blocked_items=self.blocked_items,
                last_summary=self.last_summary,
                next_step="Continue queued work",
                base_commit=self.goal_base,
            )
            self.session_id = None
            self.ui.print_line(agent.c_green("Wrote .llm-memory.md checkpoint and rotated to a clean session."))
            self.ui.redraw_prompt()
        elif raw == "/contract":
            contract = self.memory.read_contract()
            if not contract:
                self.ui.print_line("No `.llm-contract.json` found in this repository yet.")
                return
            self.ui.print_line(f"Contract Goal: {contract.get('goal', '(unspecified)')}")
            for c in contract.get("criteria") or []:
                if isinstance(c, dict):
                    mark = agent.c_green("PASS") if c.get("passed") else agent.c_yellow("PENDING")
                    self.ui.print_line(f"  [{mark}] {c.get('id', '?')}: {c.get('description', '')}")
        elif raw == "/repo" or raw.startswith("/repo "):
            self._switch_repo(raw.split(maxsplit=1)[1].strip() if " " in raw else "")
        elif raw == "/cd" or raw.startswith("/cd "):
            self._cd(raw[3:].strip())
        elif raw == "/ls" or raw.startswith("/ls "):
            self._ls(raw[3:].strip())
        elif raw == "/find" or raw.startswith("/find "):
            frag = raw[5:].strip()
            hits = lineedit.fuzzy_files(frag, self._files(), limit=40) if frag else []
            if not frag:
                self.ui.print_line("Usage: /find <part of a file name>   (or type @part and press Tab in a prompt)")
            elif not hits:
                self.ui.print_line(agent.c_dim("no match" + (" (file index still loading - retry)" if self._files_loading else "")))
            for h in hits:
                self.ui.print_line("  " + h)
        elif raw == "/repos":
            for i, r in enumerate(recent_repos(), 1):
                mark = agent.c_cyan(" *current*") if r.lower() == self.repo.lower() else ""
                self.ui.print_line(f"  [{i}] {paths.pretty(r)}{mark}")
            self.ui.print_line(agent.c_dim("Switch with /repo <#|path>  (C:/x, /home/oleks/x, wsl:~/x all work)"))
        elif raw == "/probe" or raw.startswith("/probe "):
            parts = shlex.split(raw[len("/probe"):].strip(), posix=False)
            if not parts:
                self.ui.print_line("Usage: /probe <exe> [stdin_script, e.g. \"1\\nq\\n\"]")
                return
            script = parts[1].strip('"') if len(parts) >= 2 else "q\\n"
            self._run_dx("probe", parts[0], "--stdin", script, "-d", self.repo)
        elif raw == "/status":
            used, ctx, busy, n_dec, n_proc = current_ctx_usage()
            with self.queue_lock:
                qlen = len(self.task_queue)
            self.ui.print_line(
                f"Worker: {'BUSY (' + self.current_stage + ', ' + self.worker_action + ')' if self.busy else 'IDLE'}  |  "
                f"Turns: {self.worker_turns}/{self.stage_turn_budget}  |  Effort: {self.active_effort} (mode={self.effort_mode})  |  "
                f"Queue: {qlen}  |  Endless: {'ON' if self.endless else 'OFF'}"
            )
            self.ui.print_line(
                f"Server: busy={busy} | prompt={n_proc}/{used} (ctx={ctx}) | decoded={n_dec} | session={self.session_id or '(none)'}"
            )
        elif raw == "/tasks":
            with self.queue_lock:
                items = list(self.task_queue)
            self.ui.print_line(f"Queued tasks ({len(items)}):")
            for i, (t, body) in enumerate(items, 1):
                first = body.splitlines()[0][:70] if body else ""
                self.ui.print_line(f"  [{i}] {t}: {first}")
        elif raw == "/drop" or raw.startswith("/drop "):
            arg = raw[len("/drop"):].strip()
            removed = None
            with self.queue_lock:
                if arg.isdigit() and 1 <= int(arg) <= len(self.task_queue):
                    removed = self.task_queue.pop(int(arg) - 1)
            if removed is not None:
                self.ui.print_line(f"Removed task [{arg}]: {removed[0]}")
            else:
                self.ui.print_line("Usage: /drop <task_number>")
        elif raw == "/clear":
            with self.queue_lock:
                self.task_queue.clear()
            self.ui.print_line("Cleared task queue.")
        elif raw in ("/steer", "/ask") or raw.startswith("/steer ") or raw.startswith("/ask "):
            parts = raw.split(maxsplit=1)
            msg = parts[1].strip() if len(parts) > 1 else ""
            if not msg:
                self.ui.print_line(f"Usage: {parts[0]} <message_to_inject_into_worker>")
                return
            if self.busy and self.active_worker and self.active_worker.send_user_message(msg, is_midrun_steer=True):
                self.ui.print_line(agent.c_cyan(
                    "⇄ Injected mid-run message into active worker's stdin (applies right after current tool call)."
                ))
            else:
                self.enqueue("Interactive Question / Step", msg, front=True)
                self.ui.print_line(agent.c_cyan("+ Queued immediate step (worker was idle)."))
        elif raw == "/interrupt" or raw.startswith("/interrupt "):
            msg = raw[len("/interrupt"):].strip()
            if not msg:
                self.ui.print_line("Usage: /interrupt <priority_instruction>")
                return
            self.enqueue("Interrupted Priority Task", msg, front=True)
            if self.busy and self.active_worker:
                self.ui.print_line(agent.c_yellow("⚡ Aborting current generation and redirecting to priority task..."))
                self.active_worker.abort()
        elif raw.startswith("/pipeline"):
            goal = raw[len("/pipeline"):].strip()
            if not goal:
                self.ui.print_line("Usage: /pipeline <high-level feature or milestone goal>")
                return
            self.active_goal = goal
            self.goal_base = self._git_head()
            if self.session_id:
                self._rotate_session_if_needed("Stage 1/4: Explore & Architecture Plan", force_reset=True)
            stages = build_pipeline_stages(goal)
            for st_title, st_body in stages:
                self.enqueue(st_title, st_body)
            self._persist_state()
            self.ui.print_line(agent.c_cyan(f"+ Queued {len(stages)} adaptive pipeline stages for: {goal}"))
        elif raw == "/map":
            def _bg_map():
                context_tools.invalidate_repo_cache(self.repo)
                self.ui.print_line("\n" + context_tools.build_repo_map(self.repo, max_chars=4500))

            threading.Thread(target=_bg_map, daemon=True).start()
        elif raw == "/slice" or raw.startswith("/slice "):
            parts = shlex.split(raw[len("/slice"):].strip())
            if len(parts) < 2:
                self.ui.print_line("Usage: /slice <file> <symbol_or_start:end>")
                return
            self.ui.print_line(context_tools.slice_symbol(self.repo, parts[0], parts[1]))
        elif raw.startswith("/shader"):
            self._run_dx("shader", paths.resolve(raw[len("/shader"):].strip(), self.repo) if raw[7:].strip() else self.repo)
        elif raw.startswith("/verify"):
            self._run_dx("verify", self.repo, *shlex.split(raw[len("/verify"):].strip()))
        elif raw == "/render" or raw.startswith("/render "):
            parts = raw[len("/render"):].strip().split(maxsplit=1)
            args = ["render", self.repo]
            if parts:
                args += ["--exe", parts[0]]
            if len(parts) > 1:
                args += ["--inspect", parts[1].strip('"')]
            self._run_dx(*args)
        elif raw.startswith("/shot"):
            q = raw[len("/shot"):].strip() or (
                "Analyze this game engine / RenderDoc screenshot for rendering bugs, shader artifacts, or UI issues."
            )
            import clip
            import llm
            llm.ask(q, image_b64=clip.clipboard_png_b64(), max_tokens=1500)
        elif raw in ("/web", "/search") or raw.startswith("/web ") or raw.startswith("/search "):
            parts = raw.split(maxsplit=1)
            q = parts[1].strip() if len(parts) > 1 else ""
            if not q:
                self.ui.print_line(f"Usage: {parts[0]} <search_query>")
                return
            self.ui.print_line(agent.c_dim(f"[Searching web in background: {q} ...]"))

            def _bg_search(query_str):
                res = web_tools.search_web(query_str, max_results=5, fetch_top=1)
                self.ui.print_line("\n" + web_tools.format_search_report(query_str, res))

            threading.Thread(target=_bg_search, args=(q,), daemon=True).start()
        elif raw == "/lib" or raw.startswith("/lib "):
            pkg = raw[len("/lib"):].strip()
            if not pkg:
                self.ui.print_line("Usage: /lib <package_or_owner/repo>")
                return
            self.ui.print_line(agent.c_dim(f"[Checking latest release/version for {pkg} ...]"))

            def _bg_lib(pkg_name):
                report = web_tools.check_lib(pkg_name)
                self.ui.print_line("\n" + report)

            threading.Thread(target=_bg_lib, args=(pkg,), daemon=True).start()
        elif raw == "/fetch" or raw.startswith("/fetch "):
            parts = shlex.split(raw[len("/fetch"):].strip())
            if not parts:
                self.ui.print_line("Usage: /fetch <url> [focus_keywords]")
                return
            url = parts[0]
            focus = " ".join(parts[1:]) if len(parts) > 1 else None
            self.ui.print_line(agent.c_dim(f"[Fetching {url} ...]"))

            def _bg_fetch(target_url, q_focus):
                try:
                    pg = web_tools.fetch_page(target_url, max_chars=5000, query=q_focus)
                    self.ui.print_line(
                        f"\n=== Fetched: {pg['url']} ({pg['total_chars']} total chars) ===\n{pg['content']}"
                    )
                except Exception as ex:
                    self.ui.print_line(agent.c_red(f"Fetch failed: {ex}"))

            threading.Thread(target=_bg_fetch, args=(url, focus), daemon=True).start()
        elif raw.startswith("/profile"):
            parts = raw.split(maxsplit=1)
            if len(parts) < 2:
                self.ui.print_line("Available profiles: " + ", ".join(core.list_profiles()))
            else:
                prof = parts[1].strip()
                import llm
                llm.stop()
                time.sleep(2)
                if not llm.start(prof):
                    self.ui.print_line(agent.c_red("Profile not started; see the reason above."))
                    return
                self.profile = prof
                self.session_id = None
        elif raw.startswith("/"):
            self.ui.print_line(agent.c_yellow(f"Unknown command: {raw.split()[0]} (type /help for commands)"))
        else:
            with self.queue_lock:
                idx = len(self.task_queue) + 1
            self.enqueue(f"User Task #{idx}", raw)
            state_note = "will run right after current task" if self.busy else "starting now"
            self.ui.print_line(agent.c_green(f"+ Added to Task Queue (#{idx}, {state_note})"))

    def run(self, initial_stages=None):
        self.print_banner()
        if initial_stages:
            for t, b in initial_stages:
                self.enqueue(t, b)

        wt = threading.Thread(target=self._worker_loop, daemon=True)
        tt = threading.Thread(target=self._telemetry_loop, daemon=True)
        wt.start()
        tt.start()

        try:
            while not self.stop_event.is_set():
                line = self.ui.read_line_nonblocking(self.stop_event)
                if line is None:
                    break
                stripped = line.strip()
                if stripped:
                    self._handle_command(stripped)
        except KeyboardInterrupt:
            self.ui.print_line("\nInterrupted — shutting down TUI...")
        finally:
            self.endless = False
            self.stop_event.set()
            self.ui.close()
            set_window_title(f"llm tui • {os.path.basename(self.repo)} • CLOSED")
            if self.active_worker:
                self.active_worker.abort()
            wt.join(timeout=2.0)
            tt.join(timeout=1.0)


def main(argv):
    enable_windows_console()
    ap = argparse.ArgumentParser(prog="llm tui")
    ap.add_argument("dir", nargs="?", help="repo (any spelling); default: enclosing git repo, else last used")
    ap.add_argument("--task-file", help="initial task markdown file")
    ap.add_argument("--pipeline", help="multi-stage pipeline markdown file (stages separated by ---)")
    ap.add_argument("--resume", help="resume a previous session ID or number from /sessions")
    ap.add_argument("--profile", default="gamedev" if "gamedev" in core.list_profiles() else "balanced")
    ap.add_argument("--effort", choices=["auto", "low", "medium", "high"], default="auto",
                    help="reasoning effort policy (default: auto per stage)")
    ap.add_argument("--ask", action="store_true", help="start with Auto-Ask OFF (interactive questions enabled)")
    ap.add_argument("--endless", action="store_true", help="enable Endless Autonomous Refinement Loop")
    ap.add_argument("--max-turns", type=int, default=28, help="base max turns per stage")
    ap.add_argument("--bare", action="store_true", help="use minimal Claude prompt")
    a = ap.parse_args(argv)

    if a.dir:
        repo = repos.resolve(a.dir)  # any path spelling, or a short repo name
        if not os.path.isdir(repo):
            sys.exit(f"Directory not found: {a.dir} -> {repo}")
        repo = paths.find_repo_root(repo) or repo
    else:
        repo = paths.find_repo_root(os.getcwd()) or next(iter(recent_repos()), "")
        if not repo:
            sys.exit("No repo here and none used before. Run: llm tui <path>  (C:/x, /home/oleks/x, wsl:~/x)")
    why = paths.is_unsafe_repo(repo)
    if why:
        sys.exit(f"Refusing: {why}. Run: llm tui <project path>")
    remember_repo(repo)

    agent.ensure_server(a.profile)

    resume_id = None
    if a.resume:
        sessions = agent.list_sessions(repo=repo, limit=30)
        if a.resume.isdigit() and 1 <= int(a.resume) <= len(sessions):
            resume_id = sessions[int(a.resume) - 1]["session_id"]
        else:
            match = next((s["session_id"] for s in sessions if (s.get("session_id") or "").startswith(a.resume)), None)
            resume_id = match or a.resume

    initial = []
    if a.pipeline:
        initial = parse_pipeline_file(a.pipeline)
    elif a.task_file:
        with open(a.task_file, encoding="utf-8-sig") as f:
            initial = [("Initial Task File", f.read().strip())]

    app = AutonomousTUI(
        repo=repo,
        profile=a.profile,
        auto_ask=not a.ask,
        endless=a.endless,
        max_turns=a.max_turns,
        bare=a.bare,
        effort_mode=a.effort,
        resume_id=resume_id,
    )
    app.run(initial_stages=initial)


if __name__ == "__main__":
    main(sys.argv[1:])