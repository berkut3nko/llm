"""Self-test for small-task handling: python -I tools/test_operate.py

Operate-task budget, terminal links for repo paths, CLAUDE.md files above a repo, and the end of a worker turn
that a background task holds open."""
import json
import os
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "harness"))
import agent  # noqa: E402
import paths  # noqa: E402
import tui  # noqa: E402

fails = 0


def check(name, got, want):
    global fails
    ok = got == want
    fails += not ok
    print(("ok  " if ok else "FAIL") + f" {name}: {got!r}" + ("" if ok else f" (want {want!r})"))


# operate classifier
for text, want in [
    ("run game, take screenshot, save to game dir, give link to that file", True),
    ("close game", True),
    ("run build/Shredborne.exe, wait for its window, save a screenshot with dx shot to screenshots/game.png "
     "in this repo, print the full path", True),
    ("show me the window list", True),
    ("fix the crash when the game starts", False),
    ("add a --hp flag and run the game", False),
    ("build and run the game", False),
    ("run the tests", False),
    ("why does it start slowly", False),
    ("Rename two methods of Vec2 everywhere", False),
]:
    check(f"operate {text[:40]}", agent.is_operate_task(text), want)
check("stage_policy operate", tui.stage_policy("User Task #1", 28, "auto", "close game"), (8, "low"))
check("stage_policy normal", tui.stage_policy("User Task #1", 28, "auto", "fix the jump bug"), (28, "medium"))
check("stage_policy forced effort", tui.stage_policy("User Task #1", 28, "high", "close game"), (8, "high"))

# a task that ran out of turns: one continuation in the same session
ext = tui.extension_for
check("extend short task: +8, low -> medium", ext("User Task #1", 8, "low", 9, 1, False, "auto", True), (8, "medium"))
check("extend normal task: +14, effort kept", ext("User Task #2", 28, "medium", 28, 1, False, "auto", True),
      (14, "medium"))
check("extend high stays high", ext("User Task #3", 28, "high", 29, 1, False, "auto", True), (14, "high"))
check("no extension when stuck", ext("User Task #1", 8, "low", 8, 3, True, "auto", True), None)
check("no extension when turns were left", ext("User Task #1", 8, "low", 5, 1, False, "auto", True), None)
check("no extension after failed verify", ext("User Task #1", 28, "medium", 28, 4, False, "auto", True), None)
check("no extension of a continuation", ext(tui.CONTINUE_PREFIX + "User Task #1", 8, "medium", 8, 1, False, "auto", True),
      None)
check("no extension for pipeline stages", ext("Stage 2/4: Implement", 28, "medium", 28, 1, False, "auto", True), None)
check("no extension with a fixed effort", ext("User Task #1", 8, "low", 8, 1, False, "low", True), None)
check("no extension without a session", ext("User Task #1", 8, "low", 8, 1, False, "auto", False), None)

# links
repo = r"C:\Users\oleks\Projects\Shredborne"
line = r"Screenshot saved: C:\Users\oleks\Projects\Shredborne\screenshots\game.png."
out = paths.alias_paths(line, repo, link=True)
want = ("Screenshot saved: \x1b]8;;file:///C:/Users/oleks/Projects/Shredborne/screenshots/game.png\x1b\\"
        "Shredborne\\screenshots\\game.png\x1b]8;;\x1b\\.")
check("link sentence", out, want)
check("link visible text", tui.ANSI_STRIP_RE.sub("", out), r"Screenshot saved: Shredborne\screenshots\game.png.")
check("plain alias unchanged", paths.alias_paths(line, repo), r"Screenshot saved: Shredborne\screenshots\game.png.")
check("link forward slashes",
      tui.ANSI_STRIP_RE.sub("", paths.alias_paths("Read(C:/Users/oleks/Projects/Shredborne/src/main.cpp)", repo,
                                                  link=True)),
      "Read(Shredborne/src/main.cpp)")
check("no link for other repo", paths.alias_paths(r"C:\Users\oleks\Projects\Shredborne2\x.png", repo, link=True),
      r"C:\Users\oleks\Projects\Shredborne2\x.png")
check("file url with space", paths.file_url(r"C:\My Files\a b.png"), "file:///C:/My%20Files/a%20b.png")
check("file url unc", paths.file_url(r"\\wsl.localhost\archlinux\home\oleks\x.png"),
      "file://wsl.localhost/archlinux/home/oleks/x.png")

# CLAUDE.md files above the repo are excluded; the repo's own is not
tmp = tempfile.mkdtemp()
os.makedirs(os.path.join(tmp, "ws", "proj"))
for p in (os.path.join(tmp, "CLAUDE.md"), os.path.join(tmp, "ws", "proj", "CLAUDE.md")):
    open(p, "w").close()
above = agent.instruction_files_above(os.path.join(tmp, "ws", "proj"))
check("CLAUDE.md above the repo, nearest first", above[:1], [os.path.join(tmp, "CLAUDE.md").replace("\\", "/")])
check("the repo's own CLAUDE.md stays", any(p.endswith("/proj/CLAUDE.md") for p in above), False)


def fake_worker(events, tail):
    path = os.path.join(tempfile.mkdtemp(), "fake_claude.py")
    with open(path, "w", encoding="utf-8") as f:
        f.write("import json, sys, time\n")
        f.write(f"for e in json.loads({json.dumps(json.dumps(events))}):\n")
        f.write("    print(json.dumps(e), flush=True)\n")
        f.write(tail + "\n")
    w = agent.BidirectionalWorker(ROOT, emit_fn=lambda m: None, on_state_fn=lambda *a: None)
    w.LINGER_S = 2.0
    w._build_cmd = lambda: [sys.executable, "-I", path]
    return w


# a background task holds the session open after the reply: the harness ends the turn
events = [
    {"type": "system", "subtype": "init", "session_id": "s1"},
    {"type": "user", "isReplay": True, "message": {"role": "user", "content": "hello"}},
    {"type": "assistant", "message": {"id": "m1", "content": [
        {"type": "tool_use", "id": "t1", "name": "Bash", "input": {"command": "./game.exe", "run_in_background": True}}]}},
    {"type": "user", "message": {"content": [
        {"type": "tool_result", "tool_use_id": "t1", "content": "Command running in background with ID: bgabc. Output is"}]}},
    {"type": "assistant", "message": {"id": "m2", "content": [{"type": "text", "text": "Done, saved the file."}]}},
    {"type": "system", "subtype": "hook_response", "hook_event": "Stop", "exit_code": 0},
    {"type": "result", "result": "Done, saved the file.", "num_turns": 2, "session_id": "s1", "is_error": False},
]
w = fake_worker(events, "time.sleep(120)")
t0 = time.time()
res = w.run("hello")
check("linger: exit code", res["exit_code"], 0)
check("linger: result kept", res["result"], "Done, saved the file.")
check("linger: task named", w._lingered, ["bgabc"])
check("linger: ended fast", time.time() - t0 < 15, True)

# the background task finished before the reply ended: nothing is stopped
events2 = events[:4] + [{"type": "user", "message": {
    "content": "<task-notification>\n<task-id>bgabc</task-id>\n</task-notification>"}}] + events[4:]
w2 = fake_worker(events2, "sys.stdin.read()")
res2 = w2.run("hello")
check("no linger: exit code", res2["exit_code"], 0)
check("no linger: nothing stopped", w2._lingered, [])

print(f"\n{fails} failure(s)")
sys.exit(1 if fails else 0)
