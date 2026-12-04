"""llm agent - bidirectional Claude Code worker against the LOCAL model with live TUI streaming.

  llm agent "TASK" [--dir REPO] [--max-turns 28] [--effort auto|low|medium|high] [--resume SESSION_ID] [--sessions] [--ask] [--bare] [--profile NAME]

Key capabilities:
  - Bidirectional NDJSON streaming (`--input-format stream-json --output-format stream-json`):
    injects mid-run user questions/steering messages directly into the worker's stdin between
    tool calls while keeping `llama-server` KV prefix cache hot.
  - Adaptive Effort (`low` / `medium` / `high` / `auto`): scales `MAX_THINKING_TOKENS` and
    `CLAUDE_CODE_EFFORT_LEVEL` per task/stage so routine build/verify checks stay fast while
    architecture planning and complex debugging get deeper reasoning.
  - Mechanical Claude Code Hooks (`PreToolUse` + `Stop`) written to `~/.claude-local-worker/settings.json`:
    blocks full-file `Read` calls over 240 lines with indexed symbol hints and enforces
    `gamedev_tools.py verify .` after edits.
  - Session persistence (`logs/sessions.json` + `~/.claude-local-worker/projects/*/*.jsonl`) so
    both `llm agent --resume` and `llm tui` (`/sessions`, `/resume`) can list and continue past runs.
  - `--ask` flag + live `[a]` hotkey to toggle Auto-Ask vs Interactive Q&A mode.
"""
import argparse
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import context_tools  # noqa: E402
import core  # noqa: E402
import paths  # noqa: E402
import repos  # noqa: E402

WORKER_CONFIG = os.path.join(os.path.expanduser("~"), ".claude-local-worker")
WORKER_HOOKS_PY = os.path.join(WORKER_CONFIG, "worker_hooks.py")
SESSIONS_INDEX_PATH = os.path.join(core.LOGS, "sessions.json")
HARNESS_DIR = os.path.dirname(os.path.abspath(__file__))
DEFAULT_TOOLS = "Read,Edit,Write,Glob,Grep,Bash"
DX_PY = os.path.join(HARNESS_DIR, "dx.py")
GAMEDEV_TOOLS_PY = DX_PY  # kept for older callers; dx.py is the single tool entry point
WEB_TOOLS_PY = os.path.join(HARNESS_DIR, "web_tools.py")
# What the worker types: a tiny `dx` shell shim generated into the worker's own bin folder (see _ensure_dx_shim) and
# put on the worker's PATH only. 2 tokens instead of ~23 for `python -I "C:\...\dx.py"`, one spelling everywhere,
# and real (nothing is translated). Not on your own PATH, so WSL never sees it.
DX = "dx"

# MAX_THINKING_TOKENS is ignored by llama-server; the real control is the chat template's kwargs, injected per
# request by EffortProxy below. Within one effort every request renders the same system prefix (prompt cache
# stays warm); high adds the template's xhigh text, so moving a session between high and medium re-reads it.
EFFORT_THINKING_TOKENS = {
    "low": "0",
    "medium": "2048",
    "high": "6144",
}
EFFORT_KWARGS = {
    "low": {"enable_thinking": False},
    "medium": {},
    "high": {"reasoning_effort": "xhigh"},
}
THINK_OFF = {"enable_thinking": False}
# Signs in a Bash result that the step went wrong, so the next step deserves thinking. Only applied to Bash
# output: source text returned by Read/Grep is full of "error:" and FAILED(hr) and must not count.
# Exit codes can be hidden by pipes (`dx verify | tail -5`), so dx's own summary lines are matched too.
_FAIL_RE = re.compile(
    r"VERIFY SUMMARY: FAIL\b|Traceback \(most recent call last\)|^\S*:\d+(?::\d+)?: (?:fatal )?error\b|"
    r"\b(?:fatal )?error [A-Z]+\d+:|^\S+\(\d+\): (?:fatal )?error\b|undefined reference|Exit code [1-9]|"
    r"\bexit=[1-9]|TIMEOUT after \d|validation issues: [1-9]|Validation Error|Segmentation fault|"
    r"CMake Error|errors occurred|^make(?:\[\d+\])?: \*\*\*|^ERROR\b|\b\d+ errors? (?:in|during)\b|"
    r"\b[1-9]\d* (?:tests? )?failed\b|^FAILED\b|\bFAILED$|\] FAILED\b|InputValidationError",
    re.M)
# Claude Code delivers a user message sent mid-turn (the TUI's /steer) inside a <system-reminder> next to the
# next tool result; those are new instructions, every other reminder is housekeeping.
_STEER_MARKERS = ("sent a new message while you were working",)
TRUNCATED_HINT = (
    "\n[harness] This tool call was cut off at the output limit, so nothing was executed or written. Do not "
    "repeat it. Change an existing file with Edit on the specific lines; create a large new file in parts "
    "(Write the first ~150 lines, then append the rest with Edit)."
)
THINK_LOG = os.path.join(core.LOGS, "think-policy.log")


def _blocks(content) -> list:
    return content if isinstance(content, list) else [{"type": "text", "text": content}] if content else []


def _result_text(block: dict) -> str:
    c = block.get("content")
    if isinstance(c, list):
        return " ".join(x.get("text", "") for x in c if isinstance(x, dict))
    return str(c or "")


def think_kwargs(effort: str, body: dict) -> tuple[dict, str]:
    """chat_template_kwargs for one request, and the reason.

    low    thinks only right after a failed tool step (a short task that hits a surprise reasons once). Low and
           medium render the same system prefix (the server default is reasoning_effort=medium, which adds no
           text), so this keeps the prompt cache.
    medium thinks when a new instruction arrives or the last tool step failed, and answers straight away
           after a successful tool result.
    high   the same rule, thinking at xhigh. The patched chat template keeps the xhigh system text while one
           request has thinking off, so every request of an effort renders the same system prefix and the
           prompt cache stays warm.
    """
    if effort == "low":
        kw, why = think_kwargs("medium", body)
        return (kw, "low+tool-failed") if why == "tool-failed" else (dict(THINK_OFF), "low")
    base = dict(EFFORT_KWARGS.get(effort, {}))
    off = {**base, **THINK_OFF}
    msgs = body.get("messages") or []
    if not body.get("tools") or not msgs:
        return base, "no-tools"
    last = msgs[-1]
    if last.get("role") != "user":
        return base, "not-user"
    blocks = [b for b in _blocks(last.get("content")) if isinstance(b, dict)]
    results = [b for b in blocks if b.get("type") == "tool_result"]
    texts = []
    for b in blocks:
        t = (b.get("text") or "").strip() if b.get("type") == "text" else ""
        if t and (not t.startswith("<system-reminder>") or any(m in t for m in _STEER_MARKERS)):
            texts.append(t)
    if not results or texts:
        return base, "instruction"
    tool_names = {}
    if len(msgs) >= 2 and msgs[-2].get("role") == "assistant":
        for b in _blocks(msgs[-2].get("content")):
            if isinstance(b, dict) and b.get("type") == "tool_use":
                tool_names[b.get("id")] = b.get("name")
    for b in results:
        if b.get("is_error"):
            return base, "tool-failed"
        name = tool_names.get(b.get("tool_use_id"))
        if name in (None, "Bash") and _FAIL_RE.search(_result_text(b)[-6000:]):
            return base, "tool-failed"
    return off, "tool-ok"


def annotate_truncated(body: dict) -> int:
    """Adds TRUNCATED_HINT to every tool result reporting cut-off tool JSON. Deterministic, so the same
    history renders identically on every request and the prompt cache still matches."""
    n = 0
    for m in body.get("messages") or []:
        if m.get("role") != "user" or not isinstance(m.get("content"), list):
            continue
        for b in m["content"]:
            if not (isinstance(b, dict) and b.get("type") == "tool_result"):
                continue
            txt = _result_text(b)
            if (not b.get("is_error") or "was called with input that could not be parsed as JSON" not in txt
                    or TRUNCATED_HINT.strip() in txt):
                continue
            c = b.get("content")
            if isinstance(c, list):
                c.append({"type": "text", "text": TRUNCATED_HINT})
            else:
                b["content"] = str(c or "") + TRUNCATED_HINT
            n += 1
    return n


def _log_think(effort: str, reason: str, kw: dict, n_msgs: int):
    try:
        with open(THINK_LOG, "a", encoding="utf-8") as f:
            f.write(f"{time.strftime('%Y-%m-%d %H:%M:%S')} effort={effort} think="
                    f"{'off' if kw.get('enable_thinking') is False else kw.get('reasoning_effort', 'medium')} "
                    f"reason={reason} msgs={n_msgs}\n")
    except OSError:
        pass


class _EffortProxy:
    """Tiny in-process HTTP proxy: http://127.0.0.1:PORT/e/<effort>/v1/... -> llama-server, adding
    `chat_template_kwargs` for that effort to every JSON request body. Started once per process."""

    _port = None
    _lock = threading.Lock()

    @classmethod
    def base_url(cls, effort: str) -> str:
        with cls._lock:
            if cls._port is None:
                cls._port = cls._start()
        return f"http://127.0.0.1:{cls._port}/e/{effort if effort in EFFORT_KWARGS else 'medium'}"

    @staticmethod
    def _start() -> int:
        import http.client
        import http.server
        upstream_host, upstream_port = core.HOST, core.PORT

        class H(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.0"  # body ends at connection close: streams pass through unbuffered

            def log_message(self, *a):
                pass

            def _forward(self):
                path, eff = self.path, "medium"
                m = re.match(r"^/e/(\w+)(/.*)$", path)
                if m:
                    eff, path = m.group(1), m.group(2)
                body = self.rfile.read(int(self.headers.get("Content-Length") or 0)) if self.command == "POST" else None
                if body and path.split("?")[0].endswith(("/messages", "/chat/completions")):
                    try:
                        obj = json.loads(body)
                        annotate_truncated(obj)
                        kw, why = think_kwargs(eff, obj)
                        if kw:
                            obj.setdefault("chat_template_kwargs", {}).update(kw)
                        _log_think(eff, why, kw, len(obj.get("messages") or []))
                        body = json.dumps(obj).encode()
                    except (ValueError, AttributeError, TypeError):
                        pass
                hdrs = {k: v for k, v in self.headers.items()
                        if k.lower() not in ("host", "content-length", "connection", "accept-encoding")}
                if body is not None:
                    hdrs["Content-Length"] = str(len(body))
                conn = http.client.HTTPConnection(upstream_host, upstream_port, timeout=3600)
                try:
                    conn.request(self.command, path, body=body, headers=hdrs)
                    resp = conn.getresponse()
                    self.send_response(resp.status)
                    for k, v in resp.getheaders():
                        if k.lower() not in ("transfer-encoding", "content-length", "connection"):
                            self.send_header(k, v)
                    self.send_header("Connection", "close")
                    self.end_headers()
                    while True:
                        chunk = resp.read1(65536) if hasattr(resp, "read1") else resp.read(65536)
                        if not chunk:
                            break
                        self.wfile.write(chunk)
                        self.wfile.flush()
                except (ConnectionError, OSError) as ex:
                    try:
                        self.send_error(502, f"upstream: {ex}")
                    except OSError:
                        pass
                finally:
                    conn.close()

            do_GET = do_POST = do_HEAD = _forward

        srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
        srv.daemon_threads = True
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        return srv.server_address[1]


def resolve_repo(dir_arg: str | None, allow_plain_dir: bool = True) -> str:
    """Repo to work in: --dir (any path spelling) or the git repo enclosing the current dir.
    Never a home folder, drive root or system dir - those produced whole-home scans before."""
    if dir_arg:
        repo = repos.resolve(dir_arg)  # any path spelling, or a short repo name
        if not os.path.isdir(repo):
            sys.exit(f"--dir {dir_arg!r} -> {repo} does not exist")
        root = paths.find_repo_root(repo) if not os.path.exists(os.path.join(repo, ".git")) else repo
        repo = root or repo
        if not root and not allow_plain_dir:
            sys.exit(f"{paths.pretty(repo)} is not inside a git repository")
    else:
        repo = paths.find_repo_root(os.getcwd())
        if not repo:
            sys.exit(
                f"No project here ({os.getcwd()} is not inside a git repository).\n"
                "  - coding task:  llm agent --dir <repo> ...   (C:/x, /home/oleks/x and wsl:~/x all work)\n"
                "  - question / research / news:  llm ask \"...\"   (it can search the web)")
    why = paths.is_unsafe_repo(repo)
    if why:
        sys.exit(f"Refusing to run the worker there: {why}. Pass --dir <project folder>.")
    return repo

DEFAULT_ALLOW = ",".join([
    "Read", "Edit", "Write", "Glob", "Grep",
    "Bash(git status*)", "Bash(git diff*)", "Bash(git log*)", "Bash(git show*)", "Bash(git ls-files*)",
    "Bash(cmake *)", "Bash(ninja*)", "Bash(ctest*)", "Bash(make *)", "Bash(msbuild *)",
    "Bash(g++ *)", "Bash(clang++ *)", "Bash(cl *)",
    "Bash(colcon build*)", "Bash(colcon test*)",
    "Bash(glslc *)", "Bash(glslangValidator *)", "Bash(spirv-val *)", "Bash(spirv-cross *)", "Bash(dxc *)",
    f"Bash(python -I \"{DX_PY}\"*)", f"Bash(python \"{DX_PY}\"*)", f"Bash(python {DX_PY}*)",
    f"Bash(python -I \"{WEB_TOOLS_PY}\"*)", f"Bash(python \"{WEB_TOOLS_PY}\"*)", f"Bash(python {WEB_TOOLS_PY}*)",
    "Bash(dx *)", "Bash(dx.cmd *)",
    "Bash(python *)", "Bash(python -I *)", "Bash(py *)",
    "Bash(wsl *)", "Bash(wsl.exe *)",
    "Bash(./*)", "Bash(.\\*)", "Bash(main.exe*)", "Bash(story_game*)", "Bash(llm *)",
    "Bash(ls*)", "Bash(cat *)", "Bash(wc *)", "Bash(tasklist*)",
    # Read-only helpers the model chains onto commands (`cmd && echo "exit=$?"`, `... | head -40`). Claude Code
    # checks every part of a compound command, so each needs its own rule; missing ones cost 9 failed calls.
    # The space before * matters: "Bash(echo *)" matches `echo x` but not `echoserver`. Left out on purpose:
    # sed (its w/e commands write files / run programs), git grep (-O runs a program), xxd (-r writes files);
    # Claude Code's own read-only checks already allow plain `sed -n 1,20p file`.
    "Bash(echo *)", "Bash(printf *)", "Bash(head *)", "Bash(tail *)", "Bash(grep *)", "Bash(rg *)",
    "Bash(sort *)", "Bash(uniq *)", "Bash(cut *)", "Bash(tr *)", "Bash(diff *)", "Bash(cmp *)", "Bash(file *)",
    "Bash(which *)", "Bash(where *)", "Bash(type *)", "Bash(pwd)", "Bash(cd *)", "Bash(true)",
    "Bash(test *)", "Bash(stat *)", "Bash(du *)", "Bash(basename *)", "Bash(dirname *)", "Bash(realpath *)",
    "Bash(od *)", "Bash(sleep *)", "Bash(git rev-parse *)", "Bash(git branch --show-current)", "Bash(git blame *)",
    # Updating from the remote. fetch only moves remote-tracking refs. pull only as --ff-only: a plain pull follows
    # the user's pull.rebase setting and can rebase or merge. -C for submodules (git -C engine fetch).
    "Bash(git fetch*)", "Bash(git pull --ff-only*)", "Bash(git -C * fetch*)", "Bash(git -C * pull --ff-only*)",
    "Bash(git submodule status*)",
])

# For a WSL repo the worker runs in bypassPermissions (see _build_cmd), where only deny rules stop a command.
# These are the git and delete steps DEFAULT_ALLOW never allowed whose effect cannot be undone or leaves the
# machine; deny rules are also checked against every part of a compound command.
WSL_BYPASS_DENY = ",".join([
    "Bash(git -C *)", "Bash(git push*)", "Bash(git commit*)", "Bash(git reset*)", "Bash(git clean*)",
    "Bash(git rebase*)", "Bash(git checkout*)", "Bash(git switch*)", "Bash(git restore*)", "Bash(git stash*)",
    "Bash(git merge*)", "Bash(git pull*)", "Bash(git cherry-pick*)", "Bash(git revert*)",
    "Bash(rm -r*)", "Bash(rm -R*)", "Bash(rm -f*)", "Bash(curl *)", "Bash(wget *)",
])

# Static prefix kept byte-identical across turns so llama-server --cache-ram hits ~99% LCP similarity.
# It is fixed per repo: system_prompt() leaves out the asset-generator line where it cannot apply and adds the
# repo's own notes file.
_PREFIX_HEAD = (
    "You are an economical local software engineering worker (~12 tok/s). "
    "RULES TO SAVE TOKENS & TIME:\n"
    "1. Turn 1 already includes a fresh RepoMap above - skip `map` unless files were added/renamed. "
    "Do NOT read entire large files (>240 lines); inspect exact ranges with:\n"
    f"   {DX} slice <file> <symbol_or_start:end>\n"
    "2. Build + tests + shader checks in ONE command (CMake presets, colcon/ROS, pytest; runs where the repo lives):\n"
    f"   {DX} verify\n"
    "   Other checks: "
    f"`{DX} shader`, `{DX} probe <exe> --stdin \"1\\nq\\n\"` (console/TUI programs), "
    f"`{DX} render --exe <exe> --inspect \"<what to look for>\"` (validation layers + screenshot + vision).\n"
    f"   Any other build/run command: `{DX} x -- <command>` runs it at the repo root on the repo's side "
    "(inside WSL for Linux repos), and paths may use either slash style.\n"
    "   Screenshots, camera positions and scripted actions: first use the program's own options that the project's "
    "docs (CLAUDE.md, README) or its --help name, for example a headless run with --screenshot: they need no window "
    "and no mouse. Drive a window only when the task asks for the window or the program has no such option.\n"
    "   Start a GUI program, game or server with `dx launch <exe> [--shot <file.png>] [-- <args>]`: one command starts "
    "it detached (it keeps running after your reply) on the second monitor, waits for its window and can screenshot "
    "it; address it as `pid:<N>` from then on. A game that waits for \"Click to play\" needs "
    "`dx win pid:<N> click <x> <y>` inside its window, not a key. Do not start "
    "programs with `&` or run_in_background: background tasks are stopped when your reply ends. Read a screenshot "
    "only when the task asks what it shows; dx warns when a capture is blank. Give file paths in full.\n"
    "   Windows on screen: `dx shot --list`; `dx shot \"<title>\" --out <file.png> [--inspect \"<question>\"]` "
    "(or `--screen`); `dx win \"<title>\" focus|click X Y|type \"text\"|key ctrl+s|controls|press \"<button name>\"|"
    "close|wait`; prefer `controls` + `press` over pixel clicks. Word files: `dx docx <file.docx> --heading \"..\" "
    "--text \"..\" --image <png> --caption \"..\"` (appends; `--at \"{{MARKER}}\"` replaces a marker paragraph).\n"
)
_ASSETS_LINE = (
    "   Game assets: `dx gen recipes` lists them; `dx gen make concept|icons|sfx|music|avatar <id> \"<what it is, no "
    "style words>\" [--n 4]` then `dx gen wait <job>`, look at the files, `dx gen pick <job> A` (writes "
    "assets/gen/<kind>/<id>.* + provenance); `dx gen redo <job> \"<what to fix>\"`. `prop3d` only queues: never run "
    "`dx gen batch` (it stops you), tell the user instead.\n"
)
_PREFIX_TAIL = (
    "3. For latest library versions, release notes, or web docs, use:\n"
    f"   python -I \"{WEB_TOOLS_PY}\" lib <name_or_owner/repo>\n"
    f"   python -I \"{WEB_TOOLS_PY}\" search \"<query>\" --fetch 2\n"
    f"   python -I \"{WEB_TOOLS_PY}\" fetch \"<url>\" --query \"<focus>\"\n"
    "4. Never use bash heredocs (`python - <<'EOF'`); write temporary scripts under `.scratch/` and run "
    "`python -I .scratch/<script>.py`. Always pass `input=...` or `stdin=subprocess.DEVNULL` with `timeout=` so "
    "child processes never hang on open stdin. In Python subprocess calls give the program as an absolute path "
    "(`os.path.abspath(\"main.exe\")`): a bare `main.exe` is not found here, and a relative path ignores `cwd=`.\n"
    "5. Change existing files only with Edit on the lines that change; never rewrite them with Write or a "
    "heredoc (whole-file output gets cut off at the output limit and is lost). Create a large new file in "
    "parts: Write the first ~150 lines, then append with Edit. Do not commit/push/branch. To update from the "
    "remote: `git fetch` and `git pull --ff-only` (a plain `git pull` is not allowed).\n"
    "6. End with a terse summary: changed files, verification commands run, and any remaining issues."
)
# Hand-written notes for one repo (build and test commands, layout, traps). Never generated: model-written context
# files measured no gain and 20-23 % more cost; short developer-written ones a small gain (arXiv 2602.11988).
REPO_NOTES_FILE = ".llm-worker.md"
REPO_NOTES_MAX_CHARS = 3000


def system_prompt(repo: str) -> str:
    """The worker's appended system prompt for one repo."""
    text = _PREFIX_HEAD + (_ASSETS_LINE if os.path.isdir(os.path.join(repo, "assets")) else "") + _PREFIX_TAIL
    try:
        with open(os.path.join(repo, REPO_NOTES_FILE), encoding="utf-8", errors="replace") as f:
            notes = f.read(REPO_NOTES_MAX_CHARS + 1).strip()
    except OSError:
        notes = ""
    if len(notes) > REPO_NOTES_MAX_CHARS:
        notes = notes[:REPO_NOTES_MAX_CHARS].rsplit("\n", 1)[0] + "\n[... cut here: keep this file under 3000 characters]"
    if notes:
        text += f"\n\nNotes for this repo (from {REPO_NOTES_FILE}, written by the user):\n{notes}"
    return text

WORKER_HOOKS_TEMPLATE = r'''"""Mechanical PreToolUse and Stop guardrails for local Claude Code worker."""
import json
import os
import re
import sys

HARNESS_DIR = __HARNESS_DIR__
GAMEDEV_TOOLS_PY = __GAMEDEV_TOOLS__

if HARNESS_DIR not in sys.path:
    sys.path.insert(0, HARNESS_DIR)
import context_tools  # noqa: E402

# Whole-file Reads of these are blocked above 240 lines with a symbol outline instead (C# files were the largest
# reads in the recorded sessions: up to 51K characters, about 4 minutes of prompt reading each).
CODE_EXTS = context_tools.CODE_EXTS - {".spv", ".cmake"}
MAX_REWRITE_LINES = 150
MAX_REWRITE_BYTES = 24_000  # ~6K tokens: also catches long files with few lines (minified JSON, generated code)
# `<<WORD`, `<<-WORD`, `<<'WORD'`, `<<"WORD"`, `<<\WORD`; the lookbehind skips `<<<` here-strings.
HEREDOC_RE = re.compile(r"(?<!<)<<-?[ \t]*\\?(['\"]?)([^\s'\"<>;|&()\\]+)\1")
SOURCE_EXTS = {
    ".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl",
    ".glsl", ".vert", ".frag", ".comp", ".hlsl", ".slang",
}


def is_heredoc(cmd: str) -> bool:
    """True only for a real heredoc: `<<WORD` followed later by a line holding just WORD.
    `grep "os << panelLine"` (C++ stream code) has no such closing line and is allowed."""
    for m in HEREDOC_RE.finditer(cmd):
        if re.search(r"^[ \t]*" + re.escape(m.group(2)) + r"[ \t\r]*$", cmd[m.end():], re.M):
            return True
    return False


def _rel(full: str, cwd: str) -> str:
    try:
        return os.path.relpath(full, cwd).replace("\\", "/")
    except ValueError:  # different drive or UNC share than cwd
        return full.replace("\\", "/")


def _count_lines(path: str, stop_after: int) -> int:
    n = 0
    with open(path, "rb") as f:
        for _ in f:
            n += 1
            if n > stop_after:
                break
    return n


def handle_pre_tool(data: dict):
    tname = data.get("tool_name", "")
    tinp = data.get("tool_input") or {}
    cwd = data.get("cwd") or os.getcwd()

    if tname == "Write":
        fpath = tinp.get("file_path") or ""
        if not fpath:
            return
        full = fpath if os.path.isabs(fpath) else os.path.join(cwd, fpath)
        rel = _rel(full, cwd)
        name = os.path.basename(full)
        # .scratch/ is the worker's own space; .llm-* files are pipeline artifacts the stages regenerate.
        if not os.path.isfile(full) or rel.startswith(".scratch/") or name.startswith(".llm-"):
            return
        try:
            size = os.path.getsize(full)
            n_lines = _count_lines(full, MAX_REWRITE_LINES)
        except OSError:
            return
        if n_lines > MAX_REWRITE_LINES or size > MAX_REWRITE_BYTES:
            what = f"{MAX_REWRITE_LINES}+ lines" if n_lines > MAX_REWRITE_LINES else f"{size // 1000} KB"
            hint = (f' Locate code with `dx slice {rel} <symbol>`.'
                    if os.path.splitext(full)[1].lower() in CODE_EXTS else "")
            sys.stderr.write(
                f"Blocked: Write would rewrite all of existing {rel} ({what}). Use Edit on the lines that change "
                f"(several small Edits are fine). Whole-file output is slow and gets cut off at the output limit.{hint}\n")
            sys.exit(2)
        return

    if tname == "Bash":
        cmd = tinp.get("command") or ""
        if is_heredoc(cmd):
            sys.stderr.write(
                "Blocked: heredocs (<<EOF) break on this Windows shell and rewrite whole files. Create a new file "
                "with Write, change an existing one with Edit, and put helper scripts in `.scratch/<name>.py` "
                "(Write) then run `python -I .scratch/<name>.py`.\n")
            sys.exit(2)
        return

    if tname == "Read":
        fpath = tinp.get("file_path") or tinp.get("path") or ""
        if tinp.get("offset") is None and tinp.get("limit") is None and fpath:
            full = fpath if os.path.isabs(fpath) else os.path.join(cwd, fpath)
            ext = os.path.splitext(full)[1].lower()
            if ext in CODE_EXTS and os.path.isfile(full):
                try:
                    with open(full, encoding="utf-8", errors="replace") as f:
                        src = f.read()
                    lines = src.splitlines()
                    if len(lines) > 240:
                        rel = _rel(full, cwd)
                        syms = context_tools.extract_symbols(src, rel)
                        sym_hint = ", ".join(f"{s['name']}[L{s['start']}-{s['end']}]" for s in syms[:22])
                        sys.stderr.write(
                            f"Blocked full-file Read on {rel} ({len(lines)} lines > 240). "
                            f'Use `dx slice {rel} <symbol_or_start:end>` '
                            "or pass offset/limit to Read.\n"
                            + (f"Indexed symbols: {sym_hint}\n" if sym_hint else "")
                        )
                        sys.exit(2)
                except OSError:
                    pass


LOOSE_CPP_EXTS = {".c", ".cc", ".cpp", ".cxx"}
BUILD_FILES = ("CMakeLists.txt", "meson.build", "Makefile", "makefile", "GNUmakefile", "BUILD", "BUILD.bazel",
               "package.xml", "premake5.lua", "xmake.lua", "SConstruct", "build.bat", "build.sh", "build.ps1",
               "Cargo.toml", "conanfile.txt", "conanfile.py", "vcpkg.json")
MISSING_INC_RE = re.compile(r"fatal error: (?:'([^']+)' file not found|([^:\s]+): No such file or directory)")
MODULE_RE = re.compile(r"^\s*(?:export\s+)?(?:module|import)\s+[\w.:<\"]", re.M)


def _compiler(is_c: bool):
    import shutil
    for exe in (("gcc", "clang") if is_c else ("g++", "clang++")):
        if shutil.which(exe):
            return exe
    return None


def has_build_system(root: str) -> bool:
    """A build file at the root or one directory down (CMakeLists.txt in engine/, a .sln, ...)."""
    try:
        names = os.listdir(root)
    except OSError:
        return False
    if any(n in BUILD_FILES or n.endswith((".sln", ".vcxproj")) for n in names):
        return True
    for n in names:
        sub = os.path.join(root, n)
        if n.startswith(".") or not os.path.isdir(sub):
            continue
        if os.path.isfile(os.path.join(sub, "CMakeLists.txt")) or os.path.isfile(os.path.join(sub, "meson.build")):
            return True
    return False


def only_missing_system_includes(out: str, src_text: str) -> bool:
    """True when every error is a missing <system/third-party> header: an environment gap, not a broken edit.
    A missing "local.h" (quotes) is a real error and is reported."""
    errs = [ln for ln in out.splitlines() if " error" in ln or "fatal error" in ln]
    if not errs:
        return False
    for ln in errs:
        m = MISSING_INC_RE.search(ln)
        if not m:
            return False
        name = m.group(1) or m.group(2)
        if f'"{name}"' in src_text and f"<{name}>" not in src_text:
            return False
    return True


def included_elsewhere(full: str, root: str, limit: int = 300) -> bool:
    """True if another source in the project #includes this .c/.cpp (a fragment, not a translation unit)."""
    base = os.path.basename(full)
    pat = re.compile(r'#\s*include\s*[<"](?:[^">]*/)?' + re.escape(base) + r'[">]')
    seen = 0
    for dirpath, dirs, files in os.walk(root):
        dirs[:] = [d for d in dirs if not d.startswith(".") and d not in ("build", "out", "bin", "obj", "node_modules")]
        for fn in files:
            if os.path.splitext(fn)[1].lower() not in (".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl"):
                continue
            p = os.path.join(dirpath, fn)
            if os.path.normcase(p) == os.path.normcase(full):
                continue
            seen += 1
            if seen > limit:
                return False
            try:
                with open(p, encoding="utf-8", errors="replace") as f:
                    if pat.search(f.read(400_000)):
                        return True
            except OSError:
                pass
    return False


def lint_file(full: str, cwd: str):
    """Fast syntax check of one edited file. Returns error text, or None when clean or not checkable.
    Python: compile(). Loose C/C++ (no build system at the repo root, no C++20 modules, Windows side):
    `g++ -fsyntax-only`. Everything else is left to `verify`, which knows the real flags."""
    ext = os.path.splitext(full)[1].lower()
    try:
        with open(full, "rb") as f:
            raw = f.read()
    except OSError:
        return None
    if ext == ".py":
        try:
            compile(raw, full, "exec")  # bytes: BOM and coding cookies are handled like the interpreter does
        except SyntaxError as ex:
            return f"{os.path.basename(full)}:{ex.lineno}:{ex.offset}: SyntaxError: {ex.msg}\n  {(ex.text or '').rstrip()}"
        except ValueError:
            return None
        return None
    src = raw.decode("utf-8", errors="replace")
    if ext not in LOOSE_CPP_EXTS or full.startswith(("\\\\", "//")) or MODULE_RE.search(src):
        return None
    if has_build_system(cwd) or included_elsewhere(full, cwd):
        return None
    is_c = ext == ".c"
    cc = _compiler(is_c)
    if not cc:
        return None
    import subprocess
    std = ["-std=c17"] if is_c else ["-std=c++20"]
    try:
        r = subprocess.run([cc, *std, "-fsyntax-only", "-w", "-fmax-errors=8", "-I", cwd,
                            "-I", os.path.dirname(full), full], capture_output=True, text=True,
                           encoding="utf-8", errors="replace", timeout=25, stdin=subprocess.DEVNULL,
                           cwd=cwd, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    except (OSError, subprocess.TimeoutExpired):
        return None
    if r.returncode == 0:
        return None
    out = (r.stderr or r.stdout or "").strip()
    if only_missing_system_includes(out, src):
        return None  # e.g. <vulkan/vulkan.h> without include paths: verify knows the real flags
    lines = [ln for ln in out.splitlines() if ln.strip()]
    return "\n".join(lines[:20])


def handle_post_tool(data: dict):
    if data.get("tool_name") not in ("Edit", "Write", "MultiEdit"):
        return
    tinp = data.get("tool_input") or {}
    cwd = data.get("cwd") or os.getcwd()
    fpath = tinp.get("file_path") or ""
    if not fpath:
        return
    full = fpath if os.path.isabs(fpath) else os.path.join(cwd, fpath)
    err = lint_file(full, cwd)
    if err:
        sys.stderr.write(f"Syntax check after this edit failed - fix it before moving on:\n{err}\n")
        sys.exit(2)


def handle_stop(data: dict):
    if data.get("stop_hook_active"):
        sys.exit(0)
    cwd = data.get("cwd") or os.getcwd()
    stamp = os.path.join(cwd, ".scratch", ".last_verify_ok")
    last_ok = os.path.getmtime(stamp) if os.path.isfile(stamp) else 0.0
    if last_ok <= 0.0:
        sys.exit(0)

    dirty = []
    for root, dirs, files in os.walk(cwd):
        dirs[:] = [d for d in dirs if not d.startswith(".") and d not in {"build", "builds", "out", "bin", "obj"}]
        for fn in files:
            ext = os.path.splitext(fn)[1].lower()
            if ext in SOURCE_EXTS or fn == "CMakeLists.txt":
                full = os.path.join(root, fn)
                try:
                    if os.path.getmtime(full) > last_ok + 0.5:
                        dirty.append(os.path.relpath(full, cwd).replace("\\", "/"))
                except OSError:
                    pass
    if dirty:
        sys.stderr.write(
            f"Modified source/shader files have not passed verification yet ({', '.join(dirty[:6])}). "
            f'Run `dx verify` before finishing.\n'
        )
        sys.exit(2)


def main():
    for s in (sys.stdout, sys.stderr):  # Claude Code reads hook output as UTF-8; the console code page is cp1251
        try:
            s.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass
    try:
        data = json.load(sys.stdin)
    except Exception:
        sys.exit(0)
    ev = data.get("hook_event_name", "")
    try:
        if ev == "PreToolUse":
            handle_pre_tool(data)
        elif ev == "PostToolUse":
            handle_post_tool(data)
        elif ev == "Stop":
            handle_stop(data)
    except SystemExit:
        raise
    except Exception:
        pass  # a guardrail bug must never block or crash the worker; exit 0 lets the call through
    sys.exit(0)


if __name__ == "__main__":
    main()
'''


def infer_task_effort(task_text: str) -> str:
    """Effort for a free-form task: high for design/debugging cues, otherwise medium.

    Never "low": low means no thinking at all, not even on the first turn, and good task briefs end with build or
    verify steps, so a cue like "build" put feature tasks on low (a recorded run then searched blindly for 20 turns).
    Medium already skips thinking after every successful tool step (think_kwargs), so it costs little. Low remains
    for the hygiene stages that stage_policy names explicitly, and for an explicit --effort low / /effort low."""
    high_cues = (
        "architect", "architecture", "design", "plan", "root cause", "debug", "race condition",
        "deadlock", "synchronization", "refactor", "pipeline", "contract",
    )
    txt = (task_text or "").lower()

    suffix = r"(?:s|es|ed|d|ing|ning|ging|ned|ged|ment|ments)?"

    def has(cues):
        for c in cues:
            stem = re.escape(c)
            if c.endswith("e"):  # compile -> compiling
                stem = f"(?:{stem}|{re.escape(c[:-1])}(?=ing))"
            if re.search(r"(?<![a-z0-9_])" + stem + suffix + r"(?![a-z0-9_])", txt):
                return True
        return False

    return "high" if has(high_cues) else "medium"


OPERATE_TURNS = 8
_OPERATE_CUES = ("run", "launch", "start", "open", "screenshot", "capture", "close", "stop", "kill", "show", "list",
                 "take", "save", "print", "link")
_CHANGE_CUES = ("fix", "add", "implement", "change", "edit", "write", "refactor", "rename", "remove", "delete",
                "update", "create", "make", "build", "compile", "port", "support", "optimize", "improve", "bug",
                "feature", "error", "fail", "crash", "why", "test", "plan", "design", "debug", "review")


def is_operate_task(task_text: str) -> bool:
    """A task that only operates the project (run it, screenshot it, close it, show something) and changes no code.
    It needs a few turns and no thinking; any cue of a code change, a build or an investigation makes it a normal task."""
    # Paths and file names are not cues: build/game.exe names a file, it does not ask for a build.
    txt = re.sub(r"\S*[\\/]\S*|\S+\.[a-z0-9]{1,5}\b", " ", (task_text or "").lower())

    def has(cues):
        return any(re.search(r"(?<![a-z0-9_])" + re.escape(c) + r"[a-z]*", txt) for c in cues)

    return has(_OPERATE_CUES) and not has(_CHANGE_CUES)


def ensure_worker_hooks():
    """Writes PreToolUse & Stop guardrails into ~/.claude-local-worker/settings.json."""
    try:
        os.makedirs(WORKER_CONFIG, exist_ok=True)
        hook_code = (
            WORKER_HOOKS_TEMPLATE
            .replace("__HARNESS_DIR__", repr(HARNESS_DIR))
            .replace("__GAMEDEV_TOOLS__", repr(GAMEDEV_TOOLS_PY))
        )
        with open(WORKER_HOOKS_PY, "w", encoding="utf-8") as f:
            f.write(hook_code)

        hook_cmd = f'"{sys.executable}" -I "{WORKER_HOOKS_PY}"'
        settings_path = os.path.join(WORKER_CONFIG, "settings.json")
        cfg = {}
        if os.path.isfile(settings_path):
            try:
                with open(settings_path, encoding="utf-8") as f:
                    cfg = json.load(f)
            except Exception:
                cfg = {}

        cfg["hooks"] = {
            "PreToolUse": [
                {
                    "matcher": "Read|Write|Bash",
                    "hooks": [{"type": "command", "command": hook_cmd, "timeout": 10}],
                }
            ],
            "PostToolUse": [
                {
                    "matcher": "Edit|Write|MultiEdit",
                    "hooks": [{"type": "command", "command": hook_cmd, "timeout": 40}],
                }
            ],
            "Stop": [
                {
                    "hooks": [{"type": "command", "command": hook_cmd, "timeout": 10}],
                }
            ],
        }
        with open(settings_path, "w", encoding="utf-8") as f:
            json.dump(cfg, f, indent=2)
    except Exception:
        pass


def record_session(session_id: str | None, repo: str, title: str, turns: int = 0, exit_code: int = 0):
    """Persists session metadata so `llm tui` and `llm agent` can list and resume previous sessions."""
    if not session_id:
        return
    try:
        os.makedirs(core.LOGS, exist_ok=True)
        entries = []
        if os.path.isfile(SESSIONS_INDEX_PATH):
            try:
                with open(SESSIONS_INDEX_PATH, encoding="utf-8") as f:
                    entries = json.load(f)
            except Exception:
                entries = []
        norm_repo = os.path.abspath(repo)
        prev = next((e for e in entries if e.get("session_id") == session_id), {})
        entries = [e for e in entries if e.get("session_id") != session_id]
        clean_title = (title or prev.get("title") or "(untitled)").strip().splitlines()[0][:100]
        entries.insert(0, {
            "session_id": session_id,
            "repo": norm_repo,
            "title": clean_title,
            "turns": prev.get("turns", 0) + (turns or 0),
            "exit_code": exit_code,
            "updated_at": time.strftime("%Y-%m-%d %H:%M"),
            "ts": time.time(),
        })
        with open(SESSIONS_INDEX_PATH, "w", encoding="utf-8") as f:
            json.dump(entries[:100], f, indent=1)
    except Exception:
        pass


def list_sessions(repo: str | None = None, limit: int = 15) -> list[dict]:
    """Returns recent worker/TUI sessions merged from sessions.json and Claude worker JSONLs."""
    by_id: dict[str, dict] = {}
    if os.path.isfile(SESSIONS_INDEX_PATH):
        try:
            with open(SESSIONS_INDEX_PATH, encoding="utf-8") as f:
                for item in json.load(f):
                    sid = item.get("session_id")
                    if sid:
                        by_id[sid] = dict(item)
        except Exception:
            pass

    for jpath in glob.glob(os.path.join(WORKER_CONFIG, "projects", "*", "*.jsonl")):
        sid = os.path.splitext(os.path.basename(jpath))[0]
        if sid in by_id:
            continue
        try:
            st = os.stat(jpath)
            first_msg = ""
            cwd = ""
            msg_turns = 0
            with open(jpath, encoding="utf-8", errors="replace") as f:
                for ln in f:
                    obj = json.loads(ln)
                    if not cwd and obj.get("cwd"):
                        cwd = obj["cwd"]
                    if obj.get("type") == "assistant":
                        msg_turns += 1
                    elif obj.get("type") == "user" and not first_msg:
                        c = (obj.get("message") or {}).get("content", "")
                        if isinstance(c, str):
                            for candidate in c.splitlines():
                                s = candidate.strip()
                                if s and not s.startswith(("# RepoMap", "- ", "TASK:", "GOAL:", "# Autonomous")):
                                    first_msg = s[:100]
                                    break
            by_id[sid] = {
                "session_id": sid,
                "repo": os.path.abspath(cwd) if cwd else "",
                "title": first_msg or "(claude session)",
                "turns": msg_turns,
                "exit_code": 0,
                "updated_at": time.strftime("%Y-%m-%d %H:%M", time.localtime(st.st_mtime)),
                "ts": st.st_mtime,
            }
        except Exception:
            pass

    norm_repo = os.path.abspath(repo).lower() if repo else ""
    items = list(by_id.values())
    items.sort(
        key=lambda x: (
            0 if (norm_repo and os.path.abspath(x.get("repo") or "").lower() == norm_repo) else 1,
            -(x.get("ts") or 0),
        )
    )
    return items[:limit]


def enable_vt():
    # With stdout in a file or pipe (a background `llm agent > log`), Python encodes with the ANSI code page
    # (cp1251 here), which has no box-drawing characters: the first banner line raised UnicodeEncodeError.
    for s in (sys.stdout, sys.stderr):
        try:
            s.reconfigure(encoding="utf-8", errors="replace")
        except (AttributeError, ValueError):
            pass
    if os.name == "nt":
        try:
            import ctypes
            k32 = ctypes.windll.kernel32
            k32.SetConsoleOutputCP(65001)
            k32.SetConsoleCP(65001)
            for hid in (-11, -12):
                h = k32.GetStdHandle(hid)
                mode = ctypes.c_uint32()
                if k32.GetConsoleMode(h, ctypes.byref(mode)):
                    k32.SetConsoleMode(h, mode.value | 0x0004)
        except Exception:
            pass


def _c(code, text):
    if os.environ.get("NO_COLOR"):
        return str(text)
    return f"\033[{code}m{text}\033[0m"


def c_dim(t):    return _c("2;37", t)
def c_bold(t):   return _c("1", t)
def c_cyan(t):   return _c("1;36", t)


_GEN_LABELS = {"concept": "image FLUX 3 Klein", "edit": "image FLUX 3 Klein", "icons": "image FLUX 3 Klein",
               "avatar": "image FLUX 3 Klein", "sfx": "sfx Stable Audio 3", "music": "music Stable Audio 3",
               "prop3d": "3d TRELLIS.2"}


def generator_of(command: str, last: str = "") -> str:
    """The generator model a shell command runs, for the status line ("image FLUX 3 Klein"); "" for other commands.
    `dx gen wait`, `redo` and `post` return `last`, the label of the job made before. Same rules as the native TUI."""
    c = (command or "").lower()
    if "tts.py" in c:
        return "voice Qwen3-TTS"
    if "gen_run.py" in c:
        return "ComfyUI job"
    g = c.find("dx gen ")
    if g < 0:
        return ""
    words = c[g + 7:].split()
    verb = words[0] if words else ""
    recipe = words[1] if len(words) > 1 else ""
    if verb in ("wait", "redo", "post"):
        return last or "dx gen job"
    if verb != "make":
        return ""
    return _GEN_LABELS.get(recipe) or (f"gen {recipe}" if recipe else "dx gen job")
def c_green(t):  return _c("1;32", t)
def c_yellow(t): return _c("1;33", t)
def c_red(t):    return _c("1;31", t)
def c_mag(t):    return _c("1;35", t)


def find_claude():
    exe = shutil.which("claude")
    if exe:
        return exe
    cands = glob.glob(os.path.join(os.environ.get("LOCALAPPDATA", ""), "Claude-Data", "*", "claude-code", "*", "*", "claude.exe"))
    if not cands:
        sys.exit("claude CLI not found (install Claude Code CLI or the desktop app)")

    def ver(p):
        v = p.split(os.sep)[-3]
        return tuple(int(x) for x in v.split(".") if x.isdigit())
    return max(cands, key=ver)


def instruction_files_above(repo: str) -> list[str]:
    """CLAUDE.md files in the folders above the repo (a home folder, a workspace hub). Claude Code loads them for
    every repo below; they are written for interactive sessions, and each costs the worker minutes of prefill."""
    found = []
    d = os.path.dirname(os.path.abspath(repo).rstrip("\\/"))
    while d:
        for name in ("CLAUDE.md", "CLAUDE.local.md"):
            p = os.path.join(d, name)
            if os.path.isfile(p):
                found.append(p.replace("\\", "/"))
        parent = os.path.dirname(d)
        if parent == d:
            break
        d = parent
    return found


def worker_env(effort: str = "medium", repo: str | None = None):
    eff = effort if effort in EFFORT_THINKING_TOKENS else "medium"
    env = dict(os.environ)
    for k in list(env):
        if k.startswith(("ANTHROPIC_", "CLAUDE_CODE_", "CLAUDECODE")):
            env.pop(k)
    env.update({
        "CLAUDE_CONFIG_DIR": WORKER_CONFIG,
        "ANTHROPIC_BASE_URL": _EffortProxy.base_url(eff),
        "ANTHROPIC_API_KEY": "local-dummy",
        "ANTHROPIC_MODEL": core.ALIAS,
        "ANTHROPIC_DEFAULT_HAIKU_MODEL": core.ALIAS,
        "ANTHROPIC_DEFAULT_SONNET_MODEL": core.ALIAS,
        "ANTHROPIC_DEFAULT_OPUS_MODEL": core.ALIAS,
        "CLAUDE_CODE_SUBAGENT_MODEL": core.ALIAS,
        "CLAUDE_CODE_SUBAGENT_MODEL_FORCE": "1",
        "CLAUDE_CODE_DISABLE_NONESSENTIAL_TRAFFIC": "1",
        "DISABLE_TELEMETRY": "1",
        "DISABLE_AUTOUPDATER": "1",
        "CLAUDE_CODE_DISABLE_EXPERIMENTAL_BETAS": "1",
        "ENABLE_TOOL_SEARCH": "false",
        "CLAUDE_CODE_SIMPLE_SYSTEM_PROMPT": "1",
        # The memory section names a per-repo folder, so it also split the shared prompt prefix between repos.
        "CLAUDE_CODE_DISABLE_AUTO_MEMORY": "1",
        "API_TIMEOUT_MS": "1800000",
        "CLAUDE_CODE_MAX_OUTPUT_TOKENS": "8192",
        "MAX_THINKING_TOKENS": EFFORT_THINKING_TOKENS[eff],
        "CLAUDE_CODE_EFFORT_LEVEL": eff,
        "BASH_DEFAULT_TIMEOUT_MS": "1800000",
        "BASH_MAX_TIMEOUT_MS": "3600000",
        # Every Bash call starts at the repo root, so a `cd` can never leave later relative paths (or `dx verify`)
        # pointing at the wrong folder - the drift Anthropic cites as the reason agents need absolute paths.
        "CLAUDE_BASH_MAINTAIN_PROJECT_WORKING_DIR": "1",
        # Git Bash rewrites a leading /home/... argument to C:/Program Files/Git/home/... before it reaches a
        # Windows program, which breaks `wsl -e bash /home/...`. No Windows-side tool wants these converted.
        "MSYS2_ARG_CONV_EXCL": "/home/;/mnt/;/opt/;/srv/;/root/;/usr/local/",
    })
    if repo and paths.is_wsl(repo):
        # Files on the WSL share belong to the Linux user, so Windows git refuses them as "dubious ownership".
        # Trust the distro this worker was started in (it also covers the main repo of a worktree).
        distro = paths.wsl_parts(repo)[0]
        env.update({"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "safe.directory",
                    "GIT_CONFIG_VALUE_0": f"//wsl.localhost/{distro}/*"})
    env["PATH"] = _ensure_dx_shim() + os.pathsep + env.get("PATH", "")
    if repo:
        # The worker builds and starts the repo's programs straight from Bash too, not only through dx.
        env = paths.with_toolchain(env, repo)
    return env


def _ensure_dx_shim() -> str:
    """Writes <worker config>/bin/dx (a POSIX shell script for the worker's Git Bash) that runs harness/dx.py with
    this exact Python. Returns the folder to put on the worker's PATH."""
    bin_dir = os.path.join(WORKER_CONFIG, "bin")
    script = ("#!/bin/sh\n"
              "# Generated by harness/agent.py for the local worker's shell - edits are overwritten.\n"
              f'exec "{sys.executable.replace(os.sep, "/")}" -I "{DX_PY.replace(os.sep, "/")}" "$@"\n')
    path = os.path.join(bin_dir, "dx")
    try:
        with open(path, encoding="utf-8", newline="") as f:
            if f.read() == script:
                return bin_dir
    except OSError:
        pass
    try:
        os.makedirs(bin_dir, exist_ok=True)
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(script)
        os.chmod(path, 0o755)
    except OSError:
        pass
    return bin_dir


def ensure_server(preferred_profile=None, wait_s=900):
    if core.healthy(timeout=3):
        return
    prof = preferred_profile or core.read_state().get("requested_profile") or (
        "gamedev" if "gamedev" in core.list_profiles() else "balanced"
    )
    print(c_yellow(f"[server not running - starting profile={prof}]"), file=sys.stderr, flush=True)
    import llm
    if not llm.start(prof):
        sys.exit(1)
    t0 = time.time()
    while time.time() - t0 < wait_s:
        if core.healthy(timeout=3):
            return
        time.sleep(3)
    sys.exit("local server did not become ready; see `llm logs`")


def abort_active_slot():
    """Asks llama-server to immediately erase/cancel active generation on slot 0."""
    try:
        req = urllib.request.Request(core.BASE_URL + "/slots/0?action=erase", b"", method="POST")
        with urllib.request.urlopen(req, timeout=3):
            return True
    except Exception:
        return False


def git(repo, *args):
    r = context_tools.run_git(repo, *args)
    return r.stdout.strip() if r.returncode == 0 else ""


def snapshot_files(repo, max_files=20000):
    """mtime/size snapshot for non-git folders; capped so a wrong folder can never walk a whole disk."""
    skip = {".git", "build", "builds", "out", "bin", "obj", "__pycache__", "node_modules", "AppData"}
    snap = {}
    for root, dirs, files in os.walk(repo):
        if len(snap) >= max_files:
            break
        dirs[:] = [d for d in dirs if d not in skip and not d.startswith(".")]
        for f in files:
            full = os.path.join(root, f)
            try:
                st = os.stat(full)
                rel = os.path.relpath(full, repo).replace("\\", "/")
                snap[rel] = (st.st_mtime_ns, st.st_size)
            except OSError:
                pass
    return snap


def diff_snapshots(before, after):
    changed = []
    for k, v in after.items():
        if k not in before:
            changed.append(f"A  {k}")
        elif before[k] != v:
            changed.append(f"M  {k}")
    for k in before:
        if k not in after:
            changed.append(f"D  {k}")
    return sorted(changed)


def format_tool_call(name, inp):
    if not isinstance(inp, dict):
        return f"{name}({str(inp)[:80]})"
    if name in ("Read", "Write", "Edit"):
        p = inp.get("file_path") or inp.get("path") or ""
        return f"{name}({p})"
    if name == "Bash":
        cmd = (inp.get("command") or "").strip().replace("\n", " ; ")
        return f"Bash({cmd[:100]}{'...' if len(cmd) > 100 else ''})"
    if name in ("Glob", "Grep"):
        pat = inp.get("pattern") or ""
        path = inp.get("path") or "."
        return f"{name}(pattern={pat!r}, path={path})"
    if name == "AskUserQuestion":
        qs = inp.get("questions") or []
        first = qs[0].get("question", "") if qs and isinstance(qs[0], dict) else ""
        return f"AskUserQuestion({first[:90]})"
    return f"{name}({json.dumps(inp)[:90]})"


def _clean_hook_error(joined: str) -> str:
    """Strips verbose Python interpreter hook command prefixes so the real error reason is immediately visible."""
    cleaned = re.sub(
        r"^(?:PreToolUse|PostToolUse|Stop)(?::\w+)?\s+hook error:\s*",
        "",
        joined,
    )
    cleaned = re.sub(
        r'^\[?"[^"]*python(?:\.exe)?"[^\]]*\]?\s*(?:-\s*)?',
        "",
        cleaned,
        flags=re.I,
    )
    return (cleaned.strip() or joined or "(error)")[:180]


# Runs in a DETACHED_PROCESS wrapper so claude.exe and MSYS2 bash.exe have no path back to the TUI's CONIN$.
_WIN_DETACHED_TRAMPOLINE = (
    "import ctypes, json, subprocess, sys\n"
    "cmd = json.loads(sys.argv[1])\n"
    "job = None\n"
    "try:\n"
    "    k32 = ctypes.windll.kernel32\n"
    "    job = k32.CreateJobObjectW(None, None)\n"
    "    if job:\n"
    "        sz = 144 if ctypes.sizeof(ctypes.c_void_p) == 8 else 112\n"
    "        buf = ctypes.create_string_buffer(sz)\n"
    "        ctypes.c_uint32.from_buffer(buf, 16).value = 0x2000\n"
    "        k32.SetInformationJobObject(job, 9, buf, sz)\n"
    "except Exception:\n"
    "    job = None\n"
    # Pass our pipe handles explicitly: without them CREATE_NO_WINDOW gives claude.exe a fresh hidden console
    # whose stdin/stdout are NOT our pipes, so it never saw the task and exited 1 with no output.
    "p = subprocess.Popen(cmd, stdin=0, stdout=1, stderr=2, creationflags=subprocess.CREATE_NO_WINDOW)\n"
    "if job:\n"
    "    try:\n"
    "        ctypes.windll.kernel32.AssignProcessToJobObject(job, int(p._handle))\n"
    "    except Exception:\n"
    "        pass\n"
    "sys.exit(p.wait())\n"
)


# --------------------------------------------------------------------------- Bidirectional Worker Process
class BidirectionalWorker:
    """Manages a live `claude -p --input-format stream-json --output-format stream-json` process.

    Supports sending mid-run user steering messages or Q&A answers directly to `stdin` between
    tool calls without restarting the subprocess or losing the `llama-server` KV prefix cache.
    """

    def __init__(
        self,
        repo: str,
        allow: str = DEFAULT_ALLOW,
        max_turns: int = 28,
        effort: str = "medium",
        timeout_s: int = 240 * 60,
        bare: bool = False,
        auto_ask: bool = True,
        resume_id: str | None = None,
        emit_fn=None,
        on_state_fn=None,
        on_question_fn=None,
        on_generator_fn=None,
    ):
        self.repo = os.path.abspath(repo)
        self.allow = allow
        self.max_turns = max_turns
        self.effort = effort if effort in EFFORT_THINKING_TOKENS else "medium"
        self.timeout_s = timeout_s
        self.bare = bare
        self.auto_ask = auto_ask
        self.session_id = resume_id
        self.emit = emit_fn or (lambda msg: print(msg, flush=True))
        self.on_state = on_state_fn or (lambda action, turns: None)
        self.on_question = on_question_fn
        self.on_generator = on_generator_fn  # gets each Bash command, to show the generator model it runs

        self.proc: subprocess.Popen | None = None
        self._stdin_lock = threading.Lock()
        self._sent_msgs = 0
        self._replayed_msgs = 0
        self._aborted = False
        self.turns = 0
        self.stderr_lines: list[str] = []
        self.stuck_reason = ""

    def _build_cmd(self) -> list[str]:
        ensure_worker_hooks()
        if self.auto_ask:
            sys_append = system_prompt(self.repo) + "\nWork autonomously without asking questions."
            disallowed = "mcp__*,WebFetch,WebSearch,Agent,AskUserQuestion"
            eff_allow = self.allow
        else:
            sys_append = (
                system_prompt(self.repo)
                + "\nInteractive Q&A is ON: if requirements are ambiguous or you face a major architectural "
                  "choice, call AskUserQuestion with concise numbered options."
            )
            disallowed = "mcp__*,WebFetch,WebSearch,Agent"
            eff_allow = self.allow if "AskUserQuestion" in self.allow else f"{self.allow},AskUserQuestion"

        mode = "acceptEdits"
        if paths.is_wsl(self.repo):
            # Claude Code treats every \\wsl.localhost\ path (also through a mapped drive) as a sensitive file:
            # Edit/Write ask for approval, which -p turns into an error, and no allow rule or hook lifts it.
            # Only bypassPermissions does. The allowlist then no longer limits Bash (it already allowed
            # `wsl *` and `python *`), so the steps it never allowed and that cannot be undone are denied here.
            mode = "bypassPermissions"
            disallowed += "," + WSL_BYPASS_DENY

        cmd = [
            find_claude(), "-p",
            "--input-format", "stream-json",
            "--output-format", "stream-json",
            "--verbose",
            "--max-turns", str(self.max_turns),
            "--permission-mode", mode,
            "--allowedTools", eff_allow,
            "--disallowedTools", disallowed,
            "--append-system-prompt", sys_append,
            "--disable-slash-commands",
            # Echoes every stdin message back (isReplay) at the moment it is consumed, mid-turn or as a new turn:
            # the only reliable way to know whether a /steer or nudge is still queued when a result arrives.
            "--replay-user-messages",
            # PostToolUse lint failures reach the model outside the tool_result; this puts them in the stream.
            "--include-hook-events",
        ]
        cmd += ["--bare"] if self.bare else ["--tools", DEFAULT_TOOLS]
        outside = instruction_files_above(self.repo)
        if outside:
            cmd += ["--settings", json.dumps({"claudeMdExcludes": outside})]
        if self.session_id:
            cmd += ["--resume", self.session_id]
        return cmd

    def send_user_message(self, content: str, is_midrun_steer: bool = False) -> bool:
        """Writes an NDJSON user message to the running worker's stdin."""
        with self._stdin_lock:
            if not self.proc or self.proc.poll() is not None or not self.proc.stdin:
                return False
            payload = {
                "type": "user",
                "message": {"role": "user", "content": content},
            }
            if self.session_id:
                payload["session_id"] = self.session_id
            try:
                self.proc.stdin.write(json.dumps(payload) + "\n")
                self.proc.stdin.flush()
                self._sent_msgs += 1
                return True
            except OSError:
                return False

    def close_stdin(self):
        with self._stdin_lock:
            if self.proc and self.proc.stdin:
                try:
                    self.proc.stdin.close()
                except OSError:
                    pass

    def abort(self):
        """Immediately aborts active slot generation and terminates the worker subprocess."""
        self._aborted = True
        abort_active_slot()
        if self.proc and self.proc.poll() is None:
            try:
                self.proc.kill()
            except OSError:
                pass

    # Stuck detection (after OpenHands). One observation per assistant message (parallel calls are one step).
    #  - the same failing step (same calls, same results) or the same meaningful error from every call of a step
    #    3 times in a row: nudge through stdin; 5 times: stop the run, exit code 3, res["stuck"].
    #  - the same successful step 4 times (e.g. re-reading the same file): nudge once, never stop - polling a
    #    background build legitimately repeats an identical call.
    STUCK_NUDGE_AT = 3
    STUCK_STOP_AT = 5
    STUCK_OK_NUDGE_AT = 4
    # Errors that say "not allowed" rather than "this does not work": different commands hitting them are the model
    # exploring, and the hook/permission text already tells it what to do instead.
    GENERIC_ERRORS = ("requires approval", "Blocked:", "No such tool available", "was blocked", "permission")

    def _reset_stuck(self):
        self.stuck_reason = ""
        self._last_pair, self._same_pair, self._last_err, self._same_err, self._nudged = None, 0, None, 0, False

    def _observe_step(self, items: list):
        """items: [(tool_name, call_sig, result_text, is_error)] for all calls of one assistant message."""
        if not items or self.stuck_reason:
            return
        items = sorted(items, key=lambda i: i[1])
        pair = ("\n".join(i[1] for i in items), "\n".join(i[2][-3000:] for i in items))
        self._same_pair = self._same_pair + 1 if pair == self._last_pair else 1
        self._last_pair = pair
        any_err = any(i[3] for i in items)
        meaningful = [i for i in items if i[3] and not any(g in i[2] for g in self.GENERIC_ERRORS)]
        if meaningful and len(meaningful) == len(items):
            esig = "\n".join(f"{i[0]}:{i[2][-3000:]}" for i in meaningful)
            self._same_err = self._same_err + 1 if esig == self._last_err else 1
            self._last_err = esig
        else:
            self._same_err, self._last_err = 0, None
        err_streak = max(self._same_err, self._same_pair if any_err else 0)
        ok_streak = 0 if any_err else self._same_pair
        if err_streak >= self.STUCK_STOP_AT:
            what = "the same failing step" if self._same_pair >= self._same_err else "the same error"
            self.stuck_reason = f"{what} {err_streak} times in a row"
            self.emit(c_red(f"  [stuck] {self.stuck_reason} - stopping this run"))
            self.abort()
        elif not self._nudged and (err_streak >= self.STUCK_NUDGE_AT or ok_streak >= self.STUCK_OK_NUDGE_AT):
            self._nudged = True
            n = err_streak or ok_streak
            self.emit(c_yellow(f"  [stuck?] same step {n} times - telling the worker to change approach"))
            self.send_user_message(
                f"You have now repeated the same step {n} times with the same outcome. Do not run it again. Read "
                "the output carefully, change the approach (different command, different edit, smaller step), or if "
                "you are blocked, stop and report exactly what blocks you.", is_midrun_steer=True)

    # Claude Code keeps a headless session open while a background task it started runs (a game started with
    # run_in_background stays up for good), and then answers that task's notification with another model turn.
    # The worker's turn is over at that point: stop it after this grace time.
    LINGER_S = 10.0
    _BG_STARTED_RE = re.compile(r"Command running in background with ID: (\w+)")
    _BG_DONE_RE = re.compile(r"<task-notification>\s*<task-id>(\w+)</task-id>")

    def _end_if_lingering(self, bg_tasks: set):
        """Called when the worker's turn ended: if a background task still holds the session, stop it soon."""
        if not bg_tasks or self._linger_timer is not None:
            return

        def fire():
            if not bg_tasks or self._replayed_msgs < self._sent_msgs or not self.proc or self.proc.poll() is not None:
                self._linger_timer = None
                return
            self._lingered = sorted(bg_tasks)
            self.emit(c_dim(f"[harness] the reply is done, but background task {', '.join(self._lingered)} kept the "
                            "worker open; stopped it (and what that task runs). Use dx launch for programs that "
                            "should keep running."))
            abort_active_slot()
            try:
                self.proc.kill()
            except OSError:
                pass

        self._linger_timer = threading.Timer(self.LINGER_S, fire)
        self._linger_timer.daemon = True
        self._linger_timer.start()

    def run(self, initial_prompt: str) -> dict:
        self._aborted = False
        self._reset_stuck()
        self._sent_msgs = 0       # user messages written to stdin
        self._replayed_msgs = 0   # ... and acknowledged (consumed) by claude.exe
        self.turns = 0
        self.stderr_lines = []
        self._linger_timer = None
        self._lingered: list[str] = []
        bg_tasks: set[str] = set()
        last_text = ""

        raw_cmd = self._build_cmd()
        popen_kwargs = {}
        if os.name == "nt":
            # Break parent-console inheritance completely: DETACHED_PROCESS ensures the wrapper has no
            # console, so MSYS2 bash.exe / claude.exe cannot AttachConsole(ATTACH_PARENT_PROCESS) and
            # steal keystrokes from the TUI's CONIN$ handle.
            pyw = os.path.join(os.path.dirname(sys.executable), "pythonw.exe")
            launcher = pyw if os.path.isfile(pyw) else sys.executable
            launch_cmd = [launcher, "-I", "-c", _WIN_DETACHED_TRAMPOLINE, json.dumps(raw_cmd)]
            popen_kwargs["creationflags"] = (
                subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP
            )
        else:
            launch_cmd = raw_cmd

        self.proc = subprocess.Popen(
            launch_cmd,
            cwd=self.repo,
            env=worker_env(self.effort, self.repo),
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            bufsize=1,
            **popen_kwargs,
        )

        def _drain_err():
            assert self.proc is not None and self.proc.stderr is not None
            for ln in self.proc.stderr:
                self.stderr_lines.append(ln)

        err_t = threading.Thread(target=_drain_err, daemon=True)
        err_t.start()

        timed_out = False
        stop_wd = threading.Event()

        def _watchdog():
            nonlocal timed_out
            if stop_wd.wait(self.timeout_s):
                return
            if self.proc and self.proc.poll() is None:
                timed_out = True
                self.abort()

        wd_t = threading.Thread(target=_watchdog, daemon=True)
        wd_t.start()

        self.on_state("Prefilling prompt...", self.turns)
        self.send_user_message(initial_prompt, is_midrun_steer=False)

        final_res = {}
        pending_questions = None
        tool_labels: dict[str, str] = {}
        tool_sigs: dict[str, tuple[str, str]] = {}       # tool_use id -> (tool name, call signature)
        step_of: dict[str, str] = {}                     # tool_use id -> assistant message id
        step_tools: dict[str, list[str]] = {}            # assistant message id -> its tool_use ids
        step_results: dict[str, list] = {}               # assistant message id -> observations so far
        post_hook_errors: list[str] = []                 # PostToolUse failures waiting for their tool_result
        seen_msg_ids: set = set()

        assert self.proc.stdout is not None
        for raw_line in self.proc.stdout:
            line = raw_line.strip()
            if not line:
                continue
            try:
                ev = json.loads(line)
            except json.JSONDecodeError:
                self.emit(c_dim(line[:140]))
                continue

            etype = ev.get("type")
            if etype == "system":
                sub = ev.get("subtype") or ""
                if sub == "init":
                    self.session_id = ev.get("session_id") or self.session_id
                    self.on_state("Prefilling RepoMap...", self.turns)
                elif sub == "hook_response" and ev.get("hook_event") == "Stop" and ev.get("exit_code") in (0, None):
                    self._end_if_lingering(bg_tasks)
                elif sub == "hook_response" and ev.get("hook_event") == "PostToolUse" and ev.get("exit_code") == 2:
                    txt = (ev.get("stderr") or ev.get("output") or "").replace("\r\n", "\n").strip()
                    post_hook_errors.append(txt)
                    first = next((ln for ln in txt.splitlines()[1:] if ln.strip()), txt[:120])
                    self.emit(f"  {c_red('⎿  [lint]')} {first[:140]}")
            elif etype == "assistant":
                msg = ev.get("message") or {}
                mid = msg.get("id") or f"_anon{len(seen_msg_ids)}"
                if mid not in seen_msg_ids:  # parallel tool calls arrive as several events of one message
                    seen_msg_ids.add(mid)
                    self.turns += 1
                self.on_state("Responding...", self.turns)
                for block in msg.get("content") or []:
                    if not isinstance(block, dict):
                        continue
                    btype = block.get("type")
                    if btype == "thinking":
                        t_txt = (block.get("thinking") or "").strip().replace("\n", " ")
                        preview = (t_txt[:78] + "...") if len(t_txt) > 78 else t_txt
                        self.emit(f"  {c_dim('∴ Thinking:')} {c_dim(preview)}")
                        self.on_state("Thinking...", self.turns)
                    elif btype == "text":
                        txt = (block.get("text") or "").strip()
                        if txt:
                            last_text = txt
                            self.emit("")
                            for tln in txt.splitlines():
                                self.emit(f"  {tln}")
                    elif btype == "tool_use":
                        tname = block.get("name", "Tool")
                        tid = block.get("id") or ""
                        tinp = block.get("input") or {}
                        formatted = format_tool_call(tname, tinp)
                        short_lbl = tname
                        if tname == "Bash":
                            cmd_s = (tinp.get("command") or "").strip().split()
                            if "slice" in cmd_s:
                                short_lbl = "slice"
                            elif "verify" in cmd_s:
                                short_lbl = "verify"
                            elif "tui-probe" in cmd_s:
                                short_lbl = "tui-probe"
                            elif generator_of(tinp.get("command") or ""):
                                short_lbl = "gen"
                            elif cmd_s:
                                short_lbl = os.path.basename(cmd_s[0])[:18]
                        elif tname in ("Read", "Edit", "Write"):
                            short_lbl = f"{tname}:{os.path.basename(tinp.get('file_path') or tinp.get('path') or '')}"
                        if tid:
                            tool_labels[tid] = short_lbl
                            tool_sigs[tid] = (tname, tname + ":" + json.dumps(tinp, sort_keys=True)[:2000])
                            step_of[tid] = mid
                            step_tools.setdefault(mid, []).append(tid)
                        self.emit(f"\n{c_cyan('⏺')} {c_bold(formatted)}")
                        self.on_state(f"Tool:{short_lbl}", self.turns)
                        if self.on_generator and tname == "Bash":
                            self.on_generator(tinp.get("command") or "")
                        if tname == "AskUserQuestion":
                            pending_questions = tinp.get("questions") or []
            elif etype == "user":
                msg = ev.get("message") or {}
                content_all = msg.get("content")
                done_ids = self._BG_DONE_RE.findall(content_all if isinstance(content_all, str)
                                                    else json.dumps(content_all or ""))
                bg_tasks.difference_update(done_ids)
                if ev.get("isReplay"):
                    if not done_ids:  # a task notification is Claude Code's own message, not one of ours
                        self._replayed_msgs += 1   # one of our stdin messages was consumed
                    continue
                for block in (content_all if isinstance(content_all, list) else []):
                    if isinstance(block, dict) and block.get("type") == "tool_result":
                        is_err = bool(block.get("is_error"))
                        tid = block.get("tool_use_id") or ""
                        lbl = f"[{tool_labels[tid]}] " if tid in tool_labels else ""
                        content = block.get("content")
                        if isinstance(content, list):
                            text_out = " ".join(x.get("text", "") for x in content if isinstance(x, dict))
                        else:
                            text_out = str(content or "")
                        if not is_err:
                            bg_tasks.update(self._BG_STARTED_RE.findall(text_out))
                        clean_lines = [ln.strip() for ln in text_out.strip().splitlines() if ln.strip()]
                        lines_cnt = len(text_out.splitlines())
                        tname_r, call_sig = tool_sigs.get(tid, ("?", tid))
                        obs_text, obs_err = text_out.strip(), is_err
                        if tname_r in ("Edit", "Write", "MultiEdit") and post_hook_errors and not is_err:
                            obs_text, obs_err = post_hook_errors.pop(0), True   # the edit "succeeded" but broke the file
                        mid_r = step_of.get(tid) or f"_single{tid}"
                        step_results.setdefault(mid_r, []).append((tname_r, call_sig, obs_text, obs_err))
                        if len(step_results[mid_r]) >= len(step_tools.get(mid_r, [tid])):
                            self._observe_step(step_results.pop(mid_r))
                        if is_err:
                            err_preview = _clean_hook_error(" ".join(clean_lines))
                            self.emit(f"  {c_red(f'⎿  {lbl}Error:')} {err_preview}")
                        else:
                            first_line = (clean_lines or ["(empty)"])[0][:110]
                            self.emit(f"  {c_dim(f'⎿  {lbl}OK ({lines_cnt} ln):')} {c_dim(first_line)}")
                        self.on_state("Waiting for model...", self.turns)
            elif etype == "result":
                final_res = ev
                self.session_id = ev.get("session_id") or self.session_id

                if self._replayed_msgs < self._sent_msgs:
                    # A /steer or nudge is still queued: claude.exe runs another turn for it and emits another
                    # result. (Messages it folded into this turn were already acknowledged.)
                    self.on_state("Mid-run steer...", self.turns)
                    continue

                if pending_questions and not self.auto_ask and self.on_question:
                    qs = pending_questions
                    pending_questions = None
                    reply = self.on_question(qs)
                    if reply:
                        self.send_user_message(f"User answered:\n{reply}\n\nContinue the task.", is_midrun_steer=False)
                        continue

                self.close_stdin()
                self._end_if_lingering(bg_tasks)

        stop_wd.set()
        code = self.proc.wait()
        err_t.join(timeout=1.0)
        if self._linger_timer is not None:
            self._linger_timer.cancel()
        if self._lingered and not timed_out and not self.stuck_reason and not self._aborted:
            code = 1 if final_res.get("is_error") else 0  # the reply was complete; only its background task was cut
            final_res = final_res or {"result": last_text, "num_turns": self.turns}
        if timed_out:
            code = -1
            self.stderr_lines.append(f"\ntimeout after {self.timeout_s // 60} min")
        elif self.stuck_reason:
            code = 3
            self.stderr_lines.append(f"\nstopped: stuck ({self.stuck_reason})")
        elif self._aborted:
            code = 130

        return {
            "exit_code": code,
            "session_id": self.session_id,
            "result": final_res.get("result", ""),
            "num_turns": final_res.get("num_turns", self.turns),
            "is_error": final_res.get("is_error", code != 0),
            "raw": final_res,
            "stderr": "".join(self.stderr_lines),
            "aborted": self._aborted and not self.stuck_reason and not timed_out,
            "stuck": self.stuck_reason,
        }


# --------------------------------------------------------------------------- Standalone CLI Live Monitor
class StandaloneMonitor:
    def __init__(self, worker: BidirectionalWorker):
        self.worker = worker
        self.stop_event = threading.Event()
        self.lock = threading.Lock()
        self.t0 = time.time()
        self.action = "Starting..."
        self.turns = 0
        self.slot_info = ""
        self.has_status = False
        self._thread = None

    def start(self):
        self._thread = threading.Thread(target=self._loop, daemon=True)
        self._thread.start()

    def stop(self):
        self.stop_event.set()
        if self._thread:
            self._thread.join(timeout=1.5)
        self.clear_status()

    def clear_status(self):
        with self.lock:
            if self.has_status:
                sys.stdout.write("\r\033[2K")
                sys.stdout.flush()
                self.has_status = False

    def emit(self, line: str):
        with self.lock:
            if self.has_status:
                sys.stdout.write("\r\033[2K")
                self.has_status = False
            sys.stdout.write(line + "\n")
            sys.stdout.flush()

    def set_state(self, action: str, turns: int):
        with self.lock:
            self.action = action
            self.turns = turns

    def _poll_keys(self):
        if os.name != "nt":
            return
        try:
            import msvcrt
            while msvcrt.kbhit():
                ch = msvcrt.getwch()
                if ch in ("a", "A"):
                    self.worker.auto_ask = not self.worker.auto_ask
                    st = c_green("ON (autonomous)") if self.worker.auto_ask else c_yellow("OFF (interactive Q&A)")
                    self.emit(f"  {c_mag('⇄')} Auto-Ask toggled -> {st}")
        except Exception:
            pass

    def _poll_slots(self):
        try:
            slots = core.http_json("/slots", timeout=1.5)
            if not slots:
                return
            s = slots[0]
            busy = s.get("is_processing", False)
            n_prompt = s.get("n_prompt_tokens", 0)
            n_proc = s.get("n_prompt_tokens_processed", 0)
            n_cache = s.get("n_prompt_tokens_cache", 0)
            nt = (s.get("next_token") or [{}])[0]
            n_dec = nt.get("n_decoded", 0)
            if busy:
                self.slot_info = (
                    f"gen {n_dec} tok | ctx {n_prompt}" if n_dec > 0
                    else f"prefill {n_proc}/{n_prompt} (cache {n_cache})"
                )
            else:
                self.slot_info = "idle"
        except Exception:
            pass

    def _loop(self):
        frames = ["⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"]
        i = 0
        last_poll = 0.0
        while not self.stop_event.is_set():
            self._poll_keys()
            now = time.time()
            if now - last_poll >= 1.5:
                self._poll_slots()
                last_poll = now
            if sys.stdout.isatty():
                elapsed = int(now - self.t0)
                mm, ss = divmod(elapsed, 60)
                mode_tag = "Auto:ON" if self.worker.auto_ask else "Ask:ON"
                spin = frames[i % len(frames)]
                i += 1
                bar = (
                    f"\033[2;36m{spin} [{mm:02d}:{ss:02d}] turn {self.turns}/{self.worker.max_turns} | "
                    f"E:{self.worker.effort} | {self.action} | {self.slot_info} | [{mode_tag}] ('a' toggle)\033[0m"
                )
                with self.lock:
                    sys.stdout.write("\r\033[2K" + bar[:128])
                    sys.stdout.flush()
                    self.has_status = True
            time.sleep(0.2)


def prompt_questions_cli(questions, monitor: StandaloneMonitor) -> str:
    monitor.clear_status()
    print("\n" + c_yellow("┌─ Agent Question ───────────────────────────────────────────────────────┐"))
    for idx, q in enumerate(questions, 1):
        if not isinstance(q, dict):
            continue
        print(c_yellow("│ ") + c_bold(f"Q{idx}: {q.get('question', '')}"))
        for oi, opt in enumerate(q.get("options") or [], 1):
            if isinstance(opt, dict):
                desc = opt.get("description", "")
                print(c_yellow("│   ") + c_cyan(f"[{oi}] {opt.get('label', '')}") + (f" — {desc}" if desc else ""))
    print(c_yellow("└────────────────────────────────────────────────────────────────────────┘"))
    print(c_dim("Type your answer (or option number), or /auto to switch to autonomous mode:"))
    try:
        ans = input(c_cyan("Answer > ")).strip()
    except EOFError:
        ans = "/auto"
    if ans.lower() in ("/auto", "auto"):
        monitor.worker.auto_ask = True
        print(c_green("Switched to Auto mode."))
        return "Proceed autonomously using your best engineering judgment."
    if questions and isinstance(questions[0], dict):
        opts = questions[0].get("options") or []
        if ans.isdigit() and 1 <= int(ans) <= len(opts):
            chosen = opts[int(ans) - 1]
            if isinstance(chosen, dict):
                ans = f"{chosen.get('label', ans)} ({chosen.get('description', '')})"
    return ans or "Proceed with the recommended option."


def main(argv):
    enable_vt()
    ap = argparse.ArgumentParser(prog="llm agent")
    ap.add_argument("task", nargs="?", help="brief text (prefer --task-file)")
    ap.add_argument("--task-file", help="read the brief from this UTF-8 file")
    ap.add_argument("--dir", help="repo (any spelling: C:/x, /home/oleks/x, wsl:~/x); default: enclosing git repo")
    ap.add_argument("--max-turns", type=int, default=28)
    ap.add_argument("--effort", choices=["auto", "low", "medium", "high"], default="auto",
                    help="reasoning effort level (default: auto)")
    ap.add_argument("--resume", help="continue a previous worker session (ID or index from --sessions)")
    ap.add_argument("--sessions", action="store_true", help="list previous sessions and exit")
    ap.add_argument("--bare", action="store_true", help="minimal prompt, Bash/Read/Edit only, no CLAUDE.md")
    ap.add_argument("--allow", default=DEFAULT_ALLOW, help="comma list for --allowedTools")
    ap.add_argument("--timeout-min", type=int, default=240)
    ap.add_argument("--ask", action="store_true", help="allow agent to ask clarifying questions interactively")
    ap.add_argument("--profile", help="ensure server starts with this profile (e.g. gamedev, balanced, long)")
    a = ap.parse_args(argv)

    if a.sessions:
        repo = paths.resolve(a.dir) if a.dir else (paths.find_repo_root(os.getcwd()) or os.getcwd())
    else:
        repo = resolve_repo(a.dir)
    if a.sessions:
        sessions = list_sessions(repo=repo, limit=20)
        if not sessions:
            print("No previous sessions found.")
            return
        norm_here = repo.lower()
        print("Previous sessions (pass --resume <#> or --resume <session_id>):")
        for idx, s in enumerate(sessions, 1):
            s_repo = s.get("repo") or ""
            repo_lbl = "this repo" if (s_repo and os.path.abspath(s_repo).lower() == norm_here) else (os.path.basename(s_repo) or "?")
            print(f"  [{idx}] {s.get('updated_at', '?')} | t={s.get('turns', 0)} | {repo_lbl} | {s.get('title', '')[:58]} ({s.get('session_id', '')})")
        return

    if a.task_file:
        with open(a.task_file, encoding="utf-8-sig") as f:
            a.task = f.read().strip()
    if not a.task:
        ap.error("give the brief as TASK or --task-file FILE (or use --sessions)")

    resume_id = None
    if a.resume:
        sessions = list_sessions(repo=repo, limit=30)
        if a.resume.isdigit() and 1 <= int(a.resume) <= len(sessions):
            resume_id = sessions[int(a.resume) - 1]["session_id"]
        else:
            match = next((s["session_id"] for s in sessions if (s.get("session_id") or "").startswith(a.resume)), None)
            resume_id = match or a.resume

    ensure_server(a.profile)

    is_git = os.path.isdir(os.path.join(repo, ".git"))
    before_git = git(repo, "status", "--porcelain") if is_git else ""
    before_snap = None if is_git else snapshot_files(repo)

    rmap = context_tools.build_repo_map(repo, max_chars=3200) if not resume_id else ""
    initial_prompt = f"{rmap}\n\nTASK:\n{a.task}" if rmap else a.task
    eff = infer_task_effort(a.task) if a.effort == "auto" else a.effort

    t0 = time.time()
    worker = BidirectionalWorker(
        repo=repo,
        allow=a.allow,
        max_turns=a.max_turns,
        effort=eff,
        timeout_s=a.timeout_min * 60,
        bare=a.bare,
        auto_ask=not a.ask,
        resume_id=resume_id,
    )
    monitor = StandaloneMonitor(worker)
    worker.emit = monitor.emit
    worker.on_state = monitor.set_state
    worker.on_question = lambda qs: prompt_questions_cli(qs, monitor)

    mode_lbl = c_yellow("Ask:ON (interactive)") if a.ask else c_green("Auto:ON (autonomous)")
    print(c_cyan("╭─ Local Claude Code Worker (Bidirectional Stream) ──────────────────────╮"))
    print(c_cyan("│ ") + f"Repo: {c_bold(repo)}")
    print(c_cyan("│ ") + f"Mode: {mode_lbl}  |  Max turns: {a.max_turns}  |  Effort: {eff}  |  Hotkey: [a] toggle")
    print(c_cyan("╰────────────────────────────────────────────────────────────────────────╯"))

    monitor.start()
    try:
        res = worker.run(initial_prompt)
    finally:
        monitor.stop()

    record_session(
        res.get("session_id"),
        repo=repo,
        title=a.task,
        turns=res.get("num_turns") or 0,
        exit_code=res.get("exit_code", 1),
    )

    minutes = (time.time() - t0) / 60
    if is_git:
        after_git = git(repo, "status", "--porcelain")
        changed = sorted(set(after_git.splitlines()) - set(before_git.splitlines()))
        diff_stat = git(repo, "diff", "--stat")
    else:
        changed = diff_snapshots(before_snap, snapshot_files(repo))
        diff_stat = ""

    report = {
        "task": a.task,
        "dir": repo,
        "exit_code": res.get("exit_code", 1),
        "minutes": round(minutes, 1),
        "session_id": res.get("session_id"),
        "num_turns": res.get("num_turns"),
        "effort": eff,
        "is_error": res.get("is_error"),
        "result": res.get("result"),
        "changed_files": changed,
        "diff_stat": diff_stat,
        "stderr_tail": (res.get("stderr") or "")[-1500:],
    }
    os.makedirs(os.path.join(core.LOGS, "agent"), exist_ok=True)
    path = os.path.join(core.LOGS, "agent", time.strftime("%Y%m%d-%H%M%S") + ".json")
    with open(path, "w", encoding="utf-8") as f:
        json.dump({**report, "raw": res.get("raw", {})}, f, indent=1)

    print("\n" + c_cyan("╭─ Worker Report ────────────────────────────────────────────────────────╮"))
    print(c_cyan("│ ") + f"Exit: {report['exit_code']}  |  Time: {report['minutes']} min  |  "
          f"Turns: {report['num_turns']}  |  Effort: {eff}  |  Session: {report['session_id']}")
    print(c_cyan("╰────────────────────────────────────────────────────────────────────────╯"))
    print(c_bold("Changed files:"))
    print("\n".join(f"  {c}" for c in report["changed_files"]) or "  (none)")
    if report["diff_stat"]:
        print(c_bold("\nDiff stat:"))
        print(report["diff_stat"])
    print(c_bold("\nSummary:"))
    print(report["result"] or "(no result)")
    if report["exit_code"] != 0 and report["stderr_tail"]:
        print(c_red("\nStderr:"))
        print(report["stderr_tail"])
    print(c_dim(f"\nFull report: {path}"))
    sys.exit(0 if report["exit_code"] == 0 else 1)


if __name__ == "__main__":
    main(sys.argv[1:])