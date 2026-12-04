"""Tests for pipeline fixes 4-8: lint after edit, verify gate, stuck detector, endless/checkpoint, focused repo map,
effort keywords, and dx verify on projects without a build system.

  python -I tools/test_pipeline_fixes.py
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import types

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "harness"))
import agent  # noqa: E402
import context_tools  # noqa: E402
import dx  # noqa: E402

FAILS = []
HAVE_GXX = bool(shutil.which("g++") or shutil.which("clang++"))


def check(name, got, want):
    if got != want:
        FAILS.append(name)
        print(f"FAIL {name}: got {got!r}, want {want!r}")
    else:
        print(f"ok   {name}")


def git(repo, *args):
    return subprocess.run(["git", "-C", repo, "-c", "user.name=t", "-c", "user.email=t@t", *args],
                          capture_output=True, text=True)


def make_hook(d):
    p = os.path.join(d, "hook.py")
    with open(p, "w", encoding="utf-8") as f:
        f.write(agent.WORKER_HOOKS_TEMPLATE.replace("__HARNESS_DIR__", repr(agent.HARNESS_DIR))
                .replace("__GAMEDEV_TOOLS__", repr(agent.GAMEDEV_TOOLS_PY)))
    return p


def post(hook, repo, rel, tool="Edit"):
    r = subprocess.run([sys.executable, "-I", hook], capture_output=True, text=True, timeout=90,
                       input=json.dumps({"hook_event_name": "PostToolUse", "tool_name": tool, "cwd": repo,
                                         "tool_input": {"file_path": os.path.join(repo, rel)}}))
    return r.returncode, r.stderr


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


# ------------------------------------------------------------------ fix 4: lint after edit
def test_lint():
    with tempfile.TemporaryDirectory() as d:
        hook = make_hook(d)
        loose = os.path.join(d, "loose")
        write(os.path.join(loose, "ok.py"), "x = 1\n")
        write(os.path.join(loose, "bad.py"), "def f(:\n    pass\n")
        rc, err = post(hook, loose, "bad.py")
        check("py syntax error reported", (rc, "SyntaxError" in err), (2, True))
        check("clean py passes", post(hook, loose, "ok.py")[0], 0)
        check("Read/Bash ignored by post hook", subprocess.run(
            [sys.executable, "-I", hook], capture_output=True, text=True,
            input=json.dumps({"hook_event_name": "PostToolUse", "tool_name": "Bash", "cwd": loose,
                              "tool_input": {"command": "x"}})).returncode, 0)
        if not HAVE_GXX:
            print("skip C++ lint cases (no g++/clang++)")
            return
        write(os.path.join(loose, "main.cpp"), "#include <cstdio>\nint main(){ std::puts(\"hi\"); return 0; }\n")
        check("clean loose cpp passes", post(hook, loose, "main.cpp")[0], 0)
        write(os.path.join(loose, "main.cpp"), "#include <cstdio>\nint main(){ std::puts(\"hi\") return 0; }\n")
        rc, err = post(hook, loose, "main.cpp")
        check("broken loose cpp reported", (rc, "error" in err), (2, True))
        write(os.path.join(loose, "inc.cpp"), "#include <does/not/exist.h>\nint f(){return 1;}\n")
        check("missing include is not blamed on the edit", post(hook, loose, "inc.cpp")[0], 0)
        write(os.path.join(loose, "mod.cpp"), "import std;\nint main(){ broken }\n")
        check("C++20 module file skipped", post(hook, loose, "mod.cpp")[0], 0)
        cm = os.path.join(d, "cmake")
        write(os.path.join(cm, "CMakeLists.txt"), "project(x)\n")
        write(os.path.join(cm, "a.cpp"), "int main(){ broken }\n")
        check("repo with a build system skipped (flags unknown)", post(hook, cm, "a.cpp")[0], 0)
        write(os.path.join(loose, "x.h"), "int broken(\n")
        check("headers skipped", post(hook, loose, "x.h")[0], 0)
        write(os.path.join(loose, "c99.c"),
              "#include <stdlib.h>\nint main(void){ int *p = malloc(4); free(p); return 0; }\n")
        check("valid C (void* conversion) is not linted as C++", post(hook, loose, "c99.c")[0], 0)
        with open(os.path.join(loose, "bom.py"), "wb") as f:
            f.write(b"\xef\xbb\xbfx = 1\n")
        check("python with UTF-8 BOM passes", post(hook, loose, "bom.py")[0], 0)
        write(os.path.join(loose, "frag.cpp"), "int frag_fn() { return undefined_name; }\n")
        write(os.path.join(loose, "unity.cpp"), '#include "frag.cpp"\nint main(){ return frag_fn(); }\n')
        check("fragment #included elsewhere is skipped", post(hook, loose, "frag.cpp")[0], 0)
        write(os.path.join(loose, "sys.cpp"), "#include <vulkan/vulkan.h>\nint main(){ return 0; }\n")
        check("missing <system> header is not blamed on the edit", post(hook, loose, "sys.cpp")[0], 0)
        write(os.path.join(loose, "loc.cpp"), '#include "missing_local.h"\nint main(){ return 0; }\n')
        check("missing quoted local header IS reported", post(hook, loose, "loc.cpp")[0], 2)
        sub_cm = os.path.join(d, "subcm")
        write(os.path.join(sub_cm, "engine", "CMakeLists.txt"), "project(x)\n")
        write(os.path.join(sub_cm, "tool.cpp"), "int main(){ broken }\n")
        check("CMake one level down counts as a build system", post(hook, sub_cm, "tool.cpp")[0], 0)


# ------------------------------------------------------------------ dx verify without a build system
def test_dx_loose_verify():
    if not HAVE_GXX:
        print("skip dx loose verify (no g++/clang++)")
        return
    with tempfile.TemporaryDirectory() as d:
        write(os.path.join(d, "main.cpp"), "#include <cstdio>\nint main(){ std::puts(\"hi\"); }\n")
        git(d, "init", "-q")
        r = subprocess.run([sys.executable, "-I", agent.DX_PY, "verify", d], capture_output=True, text=True,
                           timeout=300)
        check("loose project verify PASS", (r.returncode, "compile check" in r.stdout, "VERIFY SUMMARY: PASS" in r.stdout),
              (0, True, True))
        write(os.path.join(d, "main.cpp"), "int main(){ return x; }\n")
        r = subprocess.run([sys.executable, "-I", agent.DX_PY, "verify", d], capture_output=True, text=True,
                           timeout=300)
        check("loose project verify FAIL on a broken file", (r.returncode, "VERIFY SUMMARY: FAIL" in r.stdout), (1, True))
        check("module project not compiled directly", dx.loose_sources(d) == ["main.cpp"], True)
        write(os.path.join(d, "main.cpp"), "#include <cstdio>\nint main(){ std::puts(\"hi\"); }\n")
        write(os.path.join(d, "util.c"), "#include <stdlib.h>\nvoid *mk(void){ int *p = malloc(4); return p; }\n")
        r = subprocess.run([sys.executable, "-I", agent.DX_PY, "verify", d], capture_output=True, text=True,
                           timeout=300)
        check("mixed C + C++ project: C compiled as C, PASS",
              (r.returncode, "gcc -fsyntax-only" in r.stdout or "clang -fsyntax-only" in r.stdout), (0, True))
        os.remove(os.path.join(d, "util.c"))
        write(os.path.join(d, "part.cpp"), "int part(){ return 1; }\n")
        write(os.path.join(d, "main.cpp"), '#include <cstdio>\n#include "part.cpp"\nint main(){ return part(); }\n')
        check("fragment excluded from translation units", "part.cpp" in dx.loose_sources(d), False)
        os.remove(os.path.join(d, "part.cpp"))
        write(os.path.join(d, "main.cpp"), "#include <vulkan/vulkan.h>\nint main(){ return 0; }\n")
        r = subprocess.run([sys.executable, "-I", agent.DX_PY, "verify", d], capture_output=True, text=True,
                           timeout=300)
        check("missing system header -> 'not checked', not FAIL", (r.returncode, "not checked" in r.stdout), (0, True))
        write(os.path.join(d, "engine", "CMakeLists.txt"), "project(x)\n")
        check("CMake in a subdirectory -> no loose compile", dx.loose_sources(d), [])
        write(os.path.join(d, "m.cpp"), "export module m;\n")
        check("module project -> no loose sources", dx.loose_sources(d), [])


# ------------------------------------------------------------------ fix 6a: stuck detector
def new_worker():
    w = agent.BidirectionalWorker.__new__(agent.BidirectionalWorker)
    w.sent, w.aborted = [], []
    w.emit = lambda m: None
    w.send_user_message = lambda m, is_midrun_steer=False: w.sent.append(m) or True
    w.abort = lambda: w.aborted.append(1)
    w._reset_stuck()
    return w


def test_stuck():
    fail = [("Bash", "Bash:{g++ main.cpp}", "main.cpp:3:1: error: expected ';'", True)]
    w = new_worker()
    for _ in range(2):
        w._observe_step(fail)
    check("2 identical failing steps: nothing", (len(w.sent), len(w.aborted)), (0, 0))
    w._observe_step(fail)
    check("3: one nudge", (len(w.sent), len(w.aborted)), (1, 0))
    w._observe_step(fail)
    w._observe_step(fail)
    check("5: stopped as stuck", (len(w.sent), len(w.aborted), bool(w.stuck_reason)), (1, 1, True))

    w = new_worker()
    ok = [("Read", "Read:{out.txt}", "(file is empty)", False)]
    for _ in range(12):  # polling a background build's output file
        w._observe_step(ok)
    check("identical successful polls: one nudge at 4, never stopped", (len(w.sent), len(w.aborted)), (1, 0))

    w = new_worker()
    batch = [("Read", f"Read:{{missing{i}.cpp}}", "File does not exist.", True) for i in range(5)]
    w._observe_step(batch)
    check("5 parallel identical errors in ONE step: no nudge, no stop", (len(w.sent), len(w.aborted)), (0, 0))

    w = new_worker()
    for i in range(6):  # different commands, each refused by the permission system
        w._observe_step([("Bash", f"Bash:{{cmd{i}}}", "This command requires approval", True)])
    check("different refused commands are not 'stuck'", (len(w.aborted), w.stuck_reason), (0, ""))

    w = new_worker()
    lint = "Syntax check after this edit failed\nf.py:1:5: SyntaxError: '(' was never closed"
    for i in range(5):  # different edits that all leave the same syntax error
        w._observe_step([("Edit", f"Edit:{{rev{i}}}", lint, True)])
    check("edit-lint loop (different edits, same error) is stopped", bool(w.stuck_reason), True)

    w = new_worker()
    for i in range(10):  # edit, verify FAIL with the same output, edit, ... : attempts, not a loop
        w._observe_step([("Edit", f"Edit:{{rev{i}}}", "updated", False)])
        w._observe_step([("Bash", "Bash:{dx verify}", "VERIFY SUMMARY: FAIL", True)])
    check("edit/verify alternation is not stuck", (len(w.aborted), w.stuck_reason), (0, ""))


# ------------------------------------------------------------------ fix 7: checkpoint
def test_checkpoint():
    with tempfile.TemporaryDirectory() as d:
        write(os.path.join(d, "a.cpp"), "int a(){return 1;}\n")
        git(d, "init", "-q")
        git(d, "add", "-A")
        git(d, "commit", "-qm", "init")
        base = git(d, "rev-parse", "HEAD").stdout.strip()
        write(os.path.join(d, "a.cpp"), "int a(){return 2;}\nint b(){return 3;}\n")
        write(os.path.join(d, "new.cpp"), "int c(){return 4;}\n")
        mm = context_tools.MemoryManager(d)
        steps = ["Endless [1/5]: Build: NO_CHANGES_NEEDED", "Endless [2/5]: Runtime: NO_CHANGES_NEEDED",
                 "Endless [1/5]: Build: fixed a warning", "Stage 2/4: Implementation: done"]
        mm.write_checkpoint(goal="g", completed_steps=steps, blocked_items=[], last_summary="s", next_step="n",
                            base_commit=base)
        txt = open(mm.mem_path, encoding="utf-8").read()
        check("repeated phase kept once (latest)", (txt.count("Endless [1/5]"), "fixed a warning" in txt), (1, True))
        mm.write_checkpoint(goal="g", completed_steps=["User Task #1: add jump", "User Task #1: add sound"],
                            blocked_items=[], last_summary="s", next_step="n")
        txt2 = open(mm.mem_path, encoding="utf-8").read()
        check("user tasks with the same title are both kept", ("add jump" in txt2, "add sound" in txt2), (True, True))
        check("changes section lists edited + new files", ("a.cpp" in txt.split("Changes Since")[1][:400],
                                                          "new.cpp" in txt), (True, True))
        mm.write_checkpoint(goal="g", completed_steps=steps, blocked_items=[], last_summary="s", next_step="n")
        check("no base -> no changes section", "Changes Since" in open(mm.mem_path, encoding="utf-8").read(), False)


# ------------------------------------------------------------------ fix 8: focused repo map
def test_focus_map():
    with tempfile.TemporaryDirectory() as d:
        write(os.path.join(d, "core", "Engine.h"), "struct Engine { void run(); };\n")
        for i in range(8):  # popular header everyone includes: wins without focus
            write(os.path.join(d, f"src/u{i}.cpp"), '#include "Engine.h"\n#include "Util.h"\nint u%d(){return 0;}\n' % i)
        write(os.path.join(d, "core", "Util.h"), "int util();\n")
        write(os.path.join(d, "audio", "Mixer.cpp"), "class Mixer { public: void setVolume(float v); };\n")
        plain = context_tools.build_repo_map(d, max_chars=4000)
        order = [ln.split(" (")[0][2:] for ln in plain.splitlines()[1:]]
        check("unfocused: Mixer not first", order[0] != "audio/Mixer.cpp", True)
        focused = context_tools.build_repo_map(d, max_chars=4000, focus="Fix the clipping in Mixer::setVolume")
        order_f = [ln.split(" (")[0][2:] for ln in focused.splitlines()[1:]]
        check("identifier focus puts Mixer.cpp first", order_f[0], "audio/Mixer.cpp")
        by_path = context_tools.build_repo_map(d, max_chars=4000, focus="look at @core/Util.h please")
        check("path focus puts Util.h first", [ln.split(" (")[0][2:] for ln in by_path.splitlines()[1:]][0], "core/Util.h")
        check("focused map not written to the disk cache", json.load(open(os.path.join(d, ".llm-repomap-cache.json")))
              ["map"], plain)
        check("focus_terms ignores stop words", "should" in context_tools.focus_terms("it should work")[1], False)


# ------------------------------------------------------------------ effort keywords
def test_effort_words():
    f = agent.infer_task_effort
    check("'explain' no longer means plan/high", f("explain what main.cpp does"), "medium")
    check("'plan' still high", f("plan the save system"), "high")
    check("'debugger' is not 'debug'", f("add a debugger overlay toggle"), "medium")
    check("'debug' high", f("debug the crash on exit"), "high")
    check("'rebuild' is not 'build'", f("rebuild the menu text"), "medium")
    check("free-form task never auto-low (feature task with build steps)",
          f("Add a --seed flag. Build with g++ and run it to check it."), "medium")
    check("pure hygiene task text is medium, not low", f("build and fix warnings"), "medium")
    check("'refactoring' high", f("refactoring the input code"), "high")
    check("'deadlocks' high", f("fix deadlocks in the job queue"), "high")
    check("'planned' high", f("do the planned cleanup"), "high")
    check("'debugging' high", f("debugging a crash"), "high")
    check("'planet' medium", f("add a planet texture"), "medium")


# ------------------------------------------------------------------ fix 5: verify gate
def test_verify_gate():
    import tui
    with tempfile.TemporaryDirectory() as d:
        write(os.path.join(d, "main.cpp"), "int main(){return 0;}\n")
        git(d, "init", "-q")
        git(d, "add", "-A")
        git(d, "commit", "-qm", "init")
        import threading
        ui = types.SimpleNamespace(print_line=lambda *a: None, redraw_prompt=lambda: None)
        me = types.SimpleNamespace(repo=d, ui=ui, worker_action="", stop_event=threading.Event(), _verify_abort=False,
                                   _verify_proc=None, _verify_known={}, memory=context_tools.MemoryManager(d))
        me._stamp_fresh = lambda: tui.AutonomousTUI._stamp_fresh(me)
        gate = lambda: tui.AutonomousTUI._verify_gate(me)  # noqa: E731
        known = lambda: tui.AutonomousTUI._verify_known_state(me)  # noqa: E731
        write(os.path.join(d, "main.cpp"), "int main(){return 1;}\n")
        check("baseline unknown before any verify", known(), None)
        ok, tail, ran, ab = gate()
        check("gate runs verify when no PASS recorded", (ran, ab), (True, False))
        if HAVE_GXX:
            check("gate PASS on good code", ok, True)
            check("baseline now known PASS", known(), True)
            ok2, _, ran2, _ = gate()
            check("PASS stamp newer than changes -> skipped", (ok2, ran2), (True, False))
            time.sleep(1.1)
            write(os.path.join(d, "main.cpp"), "int main(){ return x; }\n")
            check("edit after PASS -> baseline unknown again", known(), None)
            ok3, tail3, ran3, _ = gate()
            check("edit after PASS -> verify again, FAIL", (ok3, ran3, "VERIFY SUMMARY: FAIL" in tail3), (False, True, True))
            check("FAIL remembered for this tree", known(), False)
            git(d, "add", "-A")
            git(d, "commit", "-qm", "x")
            os.remove(os.path.join(d, "main.cpp"))
            check("deleted file: stamp check still answers", tui.AutonomousTUI._stamp_fresh(me) in (True, False), True)
        # /abort while a slow verify runs: a fake dx that starts a "compiler" child in the repo and sleeps.
        fake = os.path.join(d, ".scratch", "fake_dx.py")
        pidfile = os.path.join(d, ".scratch", "child.pid")
        write(fake, "import subprocess, sys, time\n"
                    f"c = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(120)'], cwd={d!r})\n"
                    f"open({pidfile!r}, 'w').write(str(c.pid))\n"
                    "time.sleep(120)\n")
        write(os.path.join(d, "main.cpp"), "int main(){return 3;}\n")
        real_dx = tui.agent.DX_PY
        tui.agent.DX_PY = fake
        try:
            threading.Timer(2.0, lambda: setattr(me, "_verify_abort", True)).start()
            t0 = time.time()
            ok5, _, ran5, ab5 = gate()
            took = time.time() - t0
        finally:
            tui.agent.DX_PY = real_dx
        check("/abort during verify -> aborted within seconds", (ab5, took < 15), (True, True))
        time.sleep(1.0)
        child = int(open(pidfile).read()) if os.path.exists(pidfile) else 0
        alive = bool(child) and str(child) in subprocess.run(["tasklist", "/FI", f"PID eq {child}"], capture_output=True,
                                                            text=True).stdout if os.name == "nt" else False
        check("aborted verify leaves no child process behind", alive, False)
        me.stop_event.set()
        write(os.path.join(d, "main.cpp"), "int main(){return 2;}\n")
        ok4, _, ran4, ab4 = gate()
        check("quit requested -> verify not even started, reported aborted", (ran4, ab4), (False, True))


# ------------------------------------------------------------------ git safety: build outputs, checkpoint, rollback
def test_git_safety():
    import tui
    with tempfile.TemporaryDirectory() as d:
        write(os.path.join(d, "main.cpp"), "int main(){return 0;}\n")
        write(os.path.join(d, "bin", "tool.sh"), "echo 1\n")
        git(d, "init", "-q")
        git(d, "add", "-A")
        git(d, "commit", "-qm", "init")
        head = git(d, "rev-parse", "HEAD").stdout.strip()
        ui = types.SimpleNamespace(print_line=lambda *a: None, redraw_prompt=lambda: None)
        me = types.SimpleNamespace(repo=d, ui=ui, _step_started_clean=True)
        write(os.path.join(d, "main.exe"), "MZ binary")
        write(os.path.join(d, "build", "x.o"), "obj")
        check("untracked build outputs keep the tree clean", tui.tree_clean(d), True)
        write(os.path.join(d, "feature.cpp"), "int f(){return 1;}\n")
        check("new untracked source makes it dirty", tui.tree_clean(d), False)
        write(os.path.join(d, "bin", "tool.sh"), "echo 2\n")
        tui.AutonomousTUI._git_auto_checkpoint(me, "step")
        files = git(d, "show", "--name-only", "--format=", "HEAD").stdout.split()
        check("checkpoint commits the new source and the tracked bin/ change, not main.exe or build/",
              sorted(files), ["bin/tool.sh", "feature.cpp"])
        check("tree clean after checkpoint (artifacts left alone)", (tui.tree_clean(d), os.path.exists(
            os.path.join(d, "main.exe"))), (True, True))
        after = git(d, "rev-parse", "HEAD").stdout.strip()
        write(os.path.join(d, "main.cpp"), "int main(){ broken }\n")
        write(os.path.join(d, "junk", "new.cpp"), "int j(){return 2;}\n")
        tui.AutonomousTUI._git_rollback_to(me, after)
        check("rollback restores tracked files and removes files the pass created",
              (open(os.path.join(d, "main.cpp")).read(), os.path.exists(os.path.join(d, "junk", "new.cpp"))),
              ("int main(){return 0;}\n", False))
        check("rollback keeps build outputs", (os.path.exists(os.path.join(d, "main.exe")),
                                               os.path.exists(os.path.join(d, "build", "x.o"))), (True, True))
        me._step_started_clean = False
        write(os.path.join(d, "mine.cpp"), "int mine(){return 3;}\n")
        tui.AutonomousTUI._git_rollback_to(me, head)
        check("no rollback when the pass did not start clean (your files survive)",
              os.path.exists(os.path.join(d, "mine.cpp")), True)


def test_contract_gate():
    """The harness runs each verify_cmd itself; the worker's `passed` flag is not trusted."""
    import threading
    import tui
    with tempfile.TemporaryDirectory() as d:
        write(os.path.join(d, "ok.txt"), "x\n")
        git(d, "init", "-q")
        mem = context_tools.MemoryManager(d)
        contract = {"goal": "g", "criteria": [
            {"id": "C1", "description": "file exists", "verify_cmd": "dir ok.txt" if os.name == "nt" else "ls ok.txt",
             "passed": False},
            {"id": "C2", "description": "claimed but false", "verify_cmd": "exit 3", "passed": True},
            {"id": "C3", "description": "no command", "passed": True},
        ]}
        write(mem.contract_path, json.dumps(contract))
        lines, queued = [], []
        ui = types.SimpleNamespace(print_line=lambda s="": lines.append(s), redraw_prompt=lambda: None)
        me = types.SimpleNamespace(repo=d, ui=ui, worker_action="", stop_event=threading.Event(), memory=mem,
                                   blocked_items=[], stage_retry_counts={},
                                   enqueue=lambda t, task, front=False: queued.append((t, task, front)))
        me._run_criterion = lambda cmd: tui.AutonomousTUI._run_criterion(me, cmd)
        tui.AutonomousTUI._verify_contract_gate(me, "Stage 4/4: QA")
        saved = {c["id"]: c for c in mem.read_contract()["criteria"]}
        check("C1 passes when its command exits 0", saved["C1"]["passed"], True)
        check("C2 claimed passed but its command fails -> passed false", saved["C2"]["passed"], False)
        check("C3 without a command -> unverified", saved["C3"]["passed"], False)
        check("result marked as checked by the harness", saved["C1"].get("checked_by"), "harness")
        check("gate reports the worker's false claims", any("marked passed by the worker" in s for s in lines), True)
        check("one fix task queued in front", [(t, f) for t, _, f in queued], [("Fix contract after Stage 4/4: QA", True)])
        check("fix task names the failing command", "exit 3" in queued[0][1], True)
        tui.AutonomousTUI._verify_contract_gate(me, "Fix contract after Stage 4/4: QA")
        tui.AutonomousTUI._verify_contract_gate(me, "Fix contract after Stage 4/4: QA")
        check("fix tasks stop after 2 tries, title does not grow", [t for t, _, _ in queued],
              ["Fix contract after Stage 4/4: QA"] * 2)


if __name__ == "__main__":
    test_contract_gate()
    test_git_safety()
    test_lint()
    test_dx_loose_verify()
    test_stuck()
    test_checkpoint()
    test_focus_map()
    test_effort_words()
    test_verify_gate()
    print(f"\n{len(FAILS)} failure(s)" + (": " + ", ".join(FAILS) if FAILS else ""))
    sys.exit(1 if FAILS else 0)
