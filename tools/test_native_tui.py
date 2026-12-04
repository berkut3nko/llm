"""Tests for the native TUI's pipeline logic and a scripted `llm tui` session.

Part 1 runs the cases of the removed Python test_pipeline_fixes.py that the native TUI owns (effort words, checkpoint, verify gate,
git safety, contract gate) against `llm pipeline-test`. Part 2 drives `llm tui` with a scripted model (answers from a
file) through a user task and a whole /pipeline run in a temporary git repository, and checks the commits, the gates
and the contract file.

  python -I tools/test_native_tui.py
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# LLM_TEST_EXE: another build to test, for example while native/build/dev/llm.exe runs and cannot be replaced.
LLM = os.environ.get("LLM_TEST_EXE") or os.path.join(ROOT, "native", "build", "dev",
                                                    "llm.exe" if os.name == "nt" else "llm")
FAILS = []
CLANG64 = r"C:\msys64\clang64\bin"


def check(name, got, want):
    if got != want:
        FAILS.append(name)
        print(f"FAIL {name}: got {got!r}, want {want!r}")
    else:
        print(f"ok   {name}")


def env_with_compiler():
    env = dict(os.environ)
    if os.name == "nt" and os.path.isdir(CLANG64):
        env["PATH"] = CLANG64 + os.pathsep + env.get("PATH", "")
    return env


HAVE_CXX = bool(shutil.which("g++", path=env_with_compiler()["PATH"]) or
                shutil.which("clang++", path=env_with_compiler()["PATH"]))


def git(repo, *args):
    return subprocess.run(["git", "-C", repo, "-c", "user.name=t", "-c", "user.email=t@t", *args],
                          capture_output=True, text=True)


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def new_repo(d, files):
    for rel, text in files.items():
        write(os.path.join(d, rel), text)
    git(d, "init", "-q")
    git(d, "config", "user.name", "t")
    git(d, "config", "user.email", "t@t")
    git(d, "add", "-A")
    git(d, "commit", "-qm", "init")


class Pipe:
    """One `llm pipeline-test` process: a JSON request in, a JSON reply out."""

    def __init__(self):
        self.p = subprocess.Popen([LLM, "pipeline-test"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
                                  encoding="utf-8", env=env_with_compiler())

    def __call__(me, **req):
        me.p.stdin.write(json.dumps(req) + "\n")
        me.p.stdin.flush()
        return json.loads(me.p.stdout.readline())

    def close(self):
        self.p.stdin.close()
        self.p.wait(timeout=30)


# ------------------------------------------------------------------ effort words, operate tasks, stage policy
def test_effort_words(t):
    f = lambda s: t(op="effort", text=s)["r"]  # noqa: E731
    check("'explain' is not plan/high", f("explain what main.cpp does"), "medium")
    check("'plan' high", f("plan the save system"), "high")
    check("'debugger' is not 'debug'", f("add a debugger overlay toggle"), "medium")
    check("'debug' high", f("debug the crash on exit"), "high")
    check("'rebuild' is not 'build'", f("rebuild the menu text"), "medium")
    check("free-form task never auto-low", f("Add a --seed flag. Build with g++ and run it to check it."), "medium")
    check("hygiene task text is medium", f("build and fix warnings"), "medium")
    check("'refactoring' high", f("refactoring the input code"), "high")
    check("'deadlocks' high", f("fix deadlocks in the job queue"), "high")
    check("'planned' high", f("do the planned cleanup"), "high")
    check("'debugging' high", f("debugging a crash"), "high")
    check("'planet' medium", f("add a planet texture"), "medium")
    check("'root cause' high", f("find the root cause of the hang"), "high")

    op = lambda s: t(op="operate", text=s)["r"]  # noqa: E731
    check("run and screenshot is operate", op("run the game and take a screenshot"), True)
    check("close game is operate", op("close game"), True)
    check("fix is not operate", op("run the game and fix the crash"), False)
    check("a file name is not a cue", op("run build/game.exe"), True)
    check("plain question is not operate", op("what does main.cpp do"), False)

    pol = lambda title, task="", mode="auto": t(op="policy", title=title, base=28, mode=mode, task=task)  # noqa: E731
    check("stage 1: 14 turns, high", pol("Stage 1/4: Explore"), {"turns": 14, "effort": "high"})
    check("stage 3: 12 turns, low", pol("Stage 3/4: Build"), {"turns": 12, "effort": "low"})
    check("endless 1: 11 turns, low", pol("Endless [1/5]: Build"), {"turns": 11, "effort": "low"})
    check("operate task: 8 turns, low", pol("User Task #1", "launch the game"), {"turns": 8, "effort": "low"})
    check("debug task: high", pol("User Task #1", "debug the crash")["effort"], "high")
    check("explicit mode wins", pol("Stage 1/4: Explore", mode="low")["effort"], "low")

    def rt(title, task="", mode="auto", light=True, retries=0):
        r = t(op="route", title=title, base=28, mode=mode, task=task, light=light, retries=retries)
        return (r["light"], r["turns"], r["effort"])
    check("route: operate task to the helper", rt("User Task #1", "run the game and take a screenshot"), (True, 8, "low"))
    check("route: short question to the helper", rt("User Task #1", "where is the high score stored?"),
          (True, 10, "low"))
    check("route: question word opens it", rt("User Task #1", "list the cmake targets"), (True, 8, "low"))
    check("route: small change to the helper", rt("User Task #1", "add a --seed flag to the game"), (True, 28, "medium"))
    check("route: change across the code to main", rt("User Task #1", "rename the Player class across the codebase"),
          (False, 28, "medium"))
    check("route: change of 2 named files to main",
          rt("User Task #1", "move the save code from src/game.cpp into src/save.cpp")[0], False)
    check("route: long specification to main", rt("User Task #1", "add a menu. " * 60)[0], False)
    check("route: docs task to the helper",
          t(op="route", title="User Task #1", task="update README.md for the --seed flag")["why"], "docs task")
    check("route: refactor (high) to main", rt("User Task #1", "refactor the input handling")[0], False)
    check("route: debugging to main at high", rt("User Task #1", "debug the crash on exit"), (False, 28, "high"))
    check("route: 'why' question to main", rt("User Task #1", "why does the build fail?")[0], False)
    check("route: pipeline stage to main", rt("Stage 3/4: Build", "run the build")[0], False)
    check("route: endless phase to main", rt("Endless [1/5]: Build", "list warnings")[0], False)
    check("route: verify fix to main", rt("Fix verify after User Task #1", "run the tests")[0], False)
    check("route: a typed 'Fix ...' task is a code change",
          t(op="route", title="Fix the menu", task="fix the menu")["why"], "small change")
    check("route: a crash fix goes to main", rt("User Task #1", "fix the crash in the menu")[0], False)
    check("route: no helper installed", rt("User Task #1", "launch the game", light=False), (False, 8, "low"))
    check("route: forced effort keeps main", rt("User Task #1", "launch the game", mode="high"), (False, 8, "high"))
    check("route: forced low keeps the helper", rt("User Task #1", "launch the game", mode="low")[0], True)
    check("route: forced medium keeps the helper", rt("User Task #1", "launch the game", mode="medium")[0], True)
    check("route: failed on the helper goes to main", rt("User Task #1", "launch the game", retries=1),
          (False, 20, "low"))
    check("route: a long spec is not a question",
          t(op="route", title="User Task #1", task="what " + "x " * 200)["why"] != "short question", True)

    def ask(text, light=True):
        r = t(op="route", ask=True, text=text, light=light)
        return (r["light"], r["effort"])
    check("ask: install command to the helper", ask("how do I install ripgrep on arch"), (True, "low"))
    check("ask: git command to the helper", ask("git command to undo the last commit"), (True, "low"))
    check("ask: small code request to the helper", ask("write a python function that parses ini files"),
          (True, "low"))
    check("ask: wide code request to main", ask("write tests for every module of the codebase"), (False, "low"))
    check("ask: design question to main with thinking", ask("design a save system for an ECS game"),
          (False, "medium"))
    check("ask: no helper installed", ask("how do I list open ports", light=False), (False, "low"))

    gen_cases = [("dx gen make concept hero \"pilot in a cockpit\" --n 4", "", "image FLUX 3 Klein"),
                 ("cd x && dx gen make icons ui \"hud icons\"", "", "image FLUX 3 Klein"),
                 ("dx gen make sfx door \"blast door\" --n 3", "", "sfx Stable Audio 3"),
                 ("dx gen make music theme \"calm synth\"", "", "music Stable Audio 3"),
                 ("dx gen make prop3d tank \"fuel tank\" --meters 4", "", "3d TRELLIS.2"),
                 ("C:/AI/tts/venv/Scripts/python.exe harness/tts.py say pilot \"hello\"", "", "voice Qwen3-TTS"),
                 ("python -I tools/gen_run.py job.json", "", "ComfyUI job"),
                 ("dx gen wait j12", "sfx Stable Audio 3", "sfx Stable Audio 3"),
                 ("dx gen wait j12", "", "dx gen job"),
                 ("dx gen make newkind x \"y\"", "", "gen newkind"),
                 ("dx gen status", "", ""), ("git status", "", "")]
    for cmd, last, want in gen_cases:
        check(f"generator of {cmd[:40]}", t(op="generator", cmd=cmd, last=last)["r"], want)
    check("short model name", t(op="generator", model="qwen3.8-flash-next")["short"], "qwen3.8")
    check("short helper name", t(op="generator", model="qwen3.5-35b-a3b")["short"], "qwen3.5")

    ext = lambda **k: t(op="extension", **k)  # noqa: E731
    check("budget used, not stuck: 14 more", ext(title="User Task #1", budget=28, effort="medium", turns=28),
          {"turns": 14, "effort": "medium"})
    check("short task: 8 more at medium", ext(title="User Task #1", budget=8, effort="low", turns=8),
          {"turns": 8, "effort": "medium"})
    check("no extension for stages", ext(title="Stage 2/4: Impl", budget=28, turns=28), {"r": None})
    check("a continuation that changed nothing ends",
          ext(title="Continue User Task #1", budget=14, turns=14, continuations=1, changed=False), {"r": None})
    check("a continuation that changed the tree goes on with the same budget",
          ext(title="Continue User Task #1", budget=14, effort="high", turns=14, continuations=1, changed=True),
          {"turns": 14, "effort": "high"})
    check("no more than 3 continuations",
          ext(title="Continue User Task #1", budget=14, turns=14, continuations=3, changed=True), {"r": None})
    check("no extension when stuck", ext(title="User Task #1", budget=28, turns=28, stuck=True), {"r": None})
    check("no extension after a failed verify", ext(title="User Task #1", budget=28, turns=28, failed_verify=True),
          {"r": None})
    check("a fixed effort is continued and kept",
          ext(title="User Task #1", budget=28, effort="high", turns=28, mode="high"), {"turns": 14, "effort": "high"})
    check("a fixed low effort stays low", ext(title="User Task #1", budget=8, effort="low", turns=8, mode="low"),
          {"turns": 8, "effort": "low"})
    check("no extension for endless phases or fixes",
          [ext(title=x, budget=11, turns=11, changed=True) for x in ("Endless [1/5]: Build", "Fix verify after T")],
          [{"r": None}, {"r": None}])

    stages = t(op="parse_pipeline", text="# Parser\nwrite it\n---\n\n---\nTests\nadd them\n")["r"]
    check("pipeline file: empty blocks skipped, titles numbered", [s["title"] for s in stages],
          ["Stage 1/2: Parser", "Stage 2/2: Tests"])


# ------------------------------------------------------------------ memory checkpoint
def test_checkpoint(t):
    with tempfile.TemporaryDirectory() as d:
        new_repo(d, {"a.cpp": "int a(){return 1;}\n"})
        base = git(d, "rev-parse", "HEAD").stdout.strip()
        write(os.path.join(d, "a.cpp"), "int a(){return 2;}\nint b(){return 3;}\n")
        write(os.path.join(d, "new.cpp"), "int c(){return 4;}\n")
        steps = ["Endless [1/5]: Build: NO_CHANGES_NEEDED", "Endless [2/5]: Runtime: NO_CHANGES_NEEDED",
                 "Endless [1/5]: Build: fixed a warning", "Stage 2/4: Implementation: done"]
        txt = t(op="write_checkpoint", repo=d, goal="g", completed=steps, summary="s", next="n", base=base)["r"]
        check("repeated phase kept once (latest)", (txt.count("Endless [1/5]"), "fixed a warning" in txt), (1, True))
        txt2 = t(op="write_checkpoint", repo=d, goal="g", completed=["User Task #1: add jump", "User Task #1: add sound"],
                 summary="s", next="n")["r"]
        check("user tasks with the same title are both kept", ("add jump" in txt2, "add sound" in txt2), (True, True))
        changes = txt.split("Changes Since")[1][:400] if "Changes Since" in txt else ""
        check("changes section lists edited + new files", ("a.cpp" in changes, "new.cpp" in txt), (True, True))
        txt3 = t(op="write_checkpoint", repo=d, goal="g", completed=steps, summary="s", next="n")["r"]
        check("no base -> no changes section", "Changes Since" in txt3, False)
        check("repository map in the checkpoint", "a.cpp" in txt3.split("Current Repository Map")[1], True)


# ------------------------------------------------------------------ verify gate
def test_verify_gate(t):
    with tempfile.TemporaryDirectory() as d:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        write(os.path.join(d, "main.cpp"), "int main(){return 1;}\n")
        check("no PASS recorded -> stamp not fresh", t(op="stamp_fresh", repo=d)["r"], False)
        g = t(op="verify_gate", repo=d)
        check("gate runs verify when no PASS recorded", (g["ran"], g["stopped"]), (True, False))
        if HAVE_CXX:
            check("gate PASS on good code", g["ok"], True)
            g2 = t(op="verify_gate", repo=d)
            check("PASS stamp newer than changes -> skipped", (g2["ok"], g2["ran"]), (True, False))
            time.sleep(1.1)
            write(os.path.join(d, "main.cpp"), "int main(){ return x; }\n")
            check("edit after PASS -> stamp not fresh", t(op="stamp_fresh", repo=d)["r"], False)
            g3 = t(op="verify_gate", repo=d)
            check("edit after PASS -> verify again, FAIL", (g3["ok"], g3["ran"], "VERIFY SUMMARY: FAIL" in g3["tail"]),
                  (False, True, True))
            git(d, "add", "-A")
            git(d, "commit", "-qm", "x")
            os.remove(os.path.join(d, "main.cpp"))
            check("deleted file: stamp check still answers", t(op="stamp_fresh", repo=d)["r"] in (True, False), True)
        else:
            print("skip verify PASS/FAIL checks: no C++ compiler on PATH")
        # /abort while a slow verify runs: a fake llm that starts a child in the repo and sleeps.
        fake = os.path.join(d, ".scratch", "fake_llm.py")
        pidfile = os.path.join(d, ".scratch", "child.pid")
        write(fake, "import subprocess, sys, time\n"
                    f"c = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(120)'], cwd={d!r})\n"
                    f"open({pidfile!r}, 'w').write(str(c.pid))\n"
                    "time.sleep(120)\n")
        launcher = os.path.join(d, ".scratch", "fake_llm.cmd" if os.name == "nt" else "fake_llm.sh")
        write(launcher, f'@"{sys.executable}" -I "{fake}" %*\n' if os.name == "nt"
              else f'#!/bin/sh\nexec "{sys.executable}" -I "{fake}" "$@"\n')
        if os.name != "nt":
            os.chmod(launcher, 0o755)
        write(os.path.join(d, "main.cpp"), "int main(){return 3;}\n")
        g5 = t(op="verify_gate", repo=d, self=launcher, abort_after=2.0)
        check("/abort during verify -> stopped within seconds", (g5["stopped"], g5["seconds"] < 15), (True, True))
        time.sleep(1.0)
        child = int(open(pidfile).read()) if os.path.exists(pidfile) else 0
        if os.name == "nt":
            alive = bool(child) and str(child) in subprocess.run(["tasklist", "/FI", f"PID eq {child}"],
                                                                capture_output=True, text=True).stdout
        else:
            alive = bool(child) and os.path.exists(f"/proc/{child}")
        check("stopped verify leaves no child process behind", alive, False)
        write(os.path.join(d, "main.cpp"), "int main(){return 2;}\n")
        g6 = t(op="verify_gate", repo=d, stop=True)
        check("quit requested -> verify not started, reported stopped", (g6["ran"], g6["stopped"]), (False, True))


# ------------------------------------------------------------------ git safety
def test_git_safety(t):
    with tempfile.TemporaryDirectory() as d:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n", "bin/tool.sh": "echo 1\n"})
        head = git(d, "rev-parse", "HEAD").stdout.strip()
        write(os.path.join(d, "main.exe"), "MZ binary")
        write(os.path.join(d, "build", "x.o"), "obj")
        check("untracked build outputs keep the tree clean", t(op="tree_clean", repo=d)["r"], True)
        write(os.path.join(d, "feature.cpp"), "int f(){return 1;}\n")
        check("new untracked source makes it dirty", t(op="tree_clean", repo=d)["r"], False)
        write(os.path.join(d, "bin", "tool.sh"), "echo 2\n")
        t(op="checkpoint", repo=d, label="step", clean=True)
        files = git(d, "show", "--name-only", "--format=", "HEAD").stdout.split()
        check("checkpoint commits the new source and the tracked bin/ change, not main.exe or build/",
              sorted(files), ["bin/tool.sh", "feature.cpp"])
        check("checkpoint message", git(d, "log", "-1", "--format=%s").stdout.strip(), "auto: step")
        check("tree clean after checkpoint (artifacts left alone)",
              (t(op="tree_clean", repo=d)["r"], os.path.exists(os.path.join(d, "main.exe"))), (True, True))
        after = git(d, "rev-parse", "HEAD").stdout.strip()
        write(os.path.join(d, "main.cpp"), "int main(){ broken }\n")
        write(os.path.join(d, "junk", "new.cpp"), "int j(){return 2;}\n")
        t(op="rollback", repo=d, commit=after, clean=True)
        check("rollback restores tracked files and removes files the pass created",
              (open(os.path.join(d, "main.cpp")).read(), os.path.exists(os.path.join(d, "junk", "new.cpp"))),
              ("int main(){return 0;}\n", False))
        check("rollback keeps build outputs", (os.path.exists(os.path.join(d, "main.exe")),
                                               os.path.exists(os.path.join(d, "build", "x.o"))), (True, True))
        write(os.path.join(d, "mine.cpp"), "int mine(){return 3;}\n")
        r = t(op="rollback", repo=d, commit=head, clean=False)["r"]
        check("no rollback when the pass did not start clean (your files survive)",
              (os.path.exists(os.path.join(d, "mine.cpp")), "skipped" in r), (True, True))
        r = t(op="checkpoint", repo=d, label="x", clean=False)["r"]
        check("no auto-commit when the step did not start clean", ("no auto-commit" in r,
              git(d, "log", "-1", "--format=%s").stdout.strip()), (True, "auto: step"))


# ------------------------------------------------------------------ contract gate
def test_contract_gate(t):
    with tempfile.TemporaryDirectory() as d:
        new_repo(d, {"ok.txt": "x\n"})
        contract = {"goal": "g", "criteria": [
            # bash syntax, as the worker writes it: the gate runs it in the worker's shell (Git Bash on Windows)
            {"id": "C1", "description": "file exists",
             "verify_cmd": "[ -f ok.txt ] && [ \"$(printf 'ab\\r' | tr -d '\\r')\" = ab ]",
             "passed": False},
            {"id": "C2", "description": "claimed but false", "verify_cmd": "exit 3", "passed": True},
            {"id": "C3", "description": "no command", "passed": True},
        ]}
        write(os.path.join(d, ".llm-contract.json"), json.dumps(contract))
        r = t(op="contract", repo=d, title="Stage 4/4: QA")
        saved = {c["id"]: c for c in json.load(open(os.path.join(d, ".llm-contract.json")))["criteria"]}
        check("C1 passes when its command exits 0", saved["C1"]["passed"], True)
        check("C2 claimed passed but its command fails -> passed false", saved["C2"]["passed"], False)
        check("C3 without a command -> unverified", saved["C3"]["passed"], False)
        check("result marked as checked by the harness", saved["C1"].get("checked_by"), "harness")
        check("the worker's claims are reported", [c["claimed"] for c in r["criteria"] if not c["passed"]], [True, True])
        check("fix task names the failing command", "exit 3" in r["fix_task"], True)
        check("fix title", r["fix_title"], "Fix contract after Stage 4/4: QA")
        r2 = t(op="contract", repo=d, title="Fix contract after Stage 4/4: QA")
        check("fix title does not grow", r2["fix_title"], "Fix contract after Stage 4/4: QA")


# ------------------------------------------------------------------ scripted llm tui sessions
def call(i, name, args):
    return json.dumps({"choices": [{"message": {"role": "assistant", "content": "", "tool_calls": [
        {"id": f"c{i}", "type": "function", "function": {"name": name, "arguments": json.dumps(args)}}]},
        "finish_reason": "tool_calls"}]})


def say(text):
    return json.dumps({"choices": [{"message": {"role": "assistant", "content": text}, "finish_reason": "stop"}]})


def run_tui(repo, home, answers, lines, timeout=300, args=(), env_extra=None):
    script = os.path.join(home, "answers.jsonl")
    with open(script, "w", encoding="utf-8") as f:
        f.write("\n".join(answers) + "\n")
    env = env_with_compiler()
    env.update({"USERPROFILE": home, "HOME": home, "XDG_STATE_HOME": os.path.join(home, "state"),
                "XDG_CONFIG_HOME": os.path.join(home, "config"), "NO_COLOR": "1",
                "LLM_VAULT": "off", **(env_extra or {})})  # never the user's own Obsidian vault
    p = subprocess.run([LLM, "tui", repo, "--script-model", script, *args], input="\n".join(lines) + "\n", text=True,
                       encoding="utf-8", errors="replace", capture_output=True, timeout=timeout, env=env)
    return p.returncode, p.stdout + p.stderr


def test_tui_task():
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        answers = [call(1, "Write", {"file_path": "feature.cpp", "content": "int feature(){return 1;}\n"}),
                   say("Added feature.cpp.")]
        code, out = run_tui(d, home, answers, ["/effort medium", "add a feature file @main.cpp", "/tasks"])
        check("tui exits 0 after the queued work", code, 0)
        check("the task ran", "User Task #1" in out and "Write" in out, True)
        check("the worker's text is shown", "Added feature.cpp." in out, True)
        check("finished line", "Finished User Task #1" in out, True)
        if HAVE_CXX:
            check("verify gate ran and passed", "[harness] verify PASS" in out, True)
        log = git(d, "log", "--format=%s").stdout.split("\n")
        check("checkpoint commit made", log[0], "auto: User Task #1")
        check("the new file is committed", "feature.cpp" in git(d, "show", "--name-only", "--format=", "HEAD").stdout, True)
        check("memory checkpoint written", os.path.exists(os.path.join(d, ".llm-memory.md")), True)
        state = json.load(open(os.path.join(d, ".llm-tui-state.json")))
        check("state records the step and the effort", (state["completed_steps"][0].startswith("User Task #1"),
                                                         state["effort_mode"]), (True, "medium"))
        check("own files excluded from git", ".llm-memory.md" in open(os.path.join(d, ".git", "info", "exclude")).read(),
              True)
        sess_dir = (os.path.join(home, ".llm", "state", "sessions") if os.name == "nt"
                    else os.path.join(home, "state", "llm", "sessions"))
        sessions = os.listdir(sess_dir)
        check("one transcript", len(sessions), 1)
        msgs = [json.loads(ln) for ln in open(os.path.join(sess_dir, sessions[0]), encoding="utf-8")]
        first = msgs[1]["content"]
        check("first message has the map and the mention note", ("TASK:" in first, "Referenced paths" in first),
              (True, True))


def test_tui_vault():
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home, \
            tempfile.TemporaryDirectory() as vault:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        answers = [call(1, "Write", {"file_path": "feature.cpp", "content": "int feature(){return 1;}\n"}),
                   say("Added feature.cpp.")]
        code, out = run_tui(d, home, answers, ["/effort medium", "add a feature file"],
                            env_extra={"LLM_VAULT": vault})
        check("vault: tui exits 0", code, 0)
        name = os.path.basename(d)
        base = os.path.join(vault, "llm", name)
        tasks = os.listdir(os.path.join(base, "tasks")) if os.path.isdir(os.path.join(base, "tasks")) else []
        check("vault: one task note", len(tasks), 1)
        note = open(os.path.join(base, "tasks", tasks[0]), encoding="utf-8").read() if tasks else ""
        check("vault: the task note has the outcome, report and commit link",
              ("outcome: finished" in note, "Added feature.cpp." in note, "auto: User Task #1" in note), (True,) * 3)
        commits = os.listdir(os.path.join(base, "commits"))
        check("vault: commit notes for init and the checkpoint", len(commits), 2)
        link = [ln for ln in note.splitlines() if "auto: User Task #1" in ln][0] if note else ""
        target = link[link.find("[[") + 2:link.find("|")]
        check("vault: the task note links an existing commit note",
              os.path.exists(os.path.join(vault, *target.split("/")) + ".md"), True)
        overview = open(os.path.join(base, name + ".md"), encoding="utf-8").read()
        check("vault: the overview lists the task", tasks[0][:-3] in overview if tasks else False, True)
        check("vault: the line is shown", "[vault] llm/" + name in out, True)


def test_tui_shell_and_commands():
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n", "src/util.cpp": "int u(){return 0;}\n"})
        code, out = run_tui(d, home, [], ["!git log --format=%s", "/cd src", "/ls", "/find util", "/status",
                                          "/unknowncmd", "/slice src/util.cpp u"])
        check("!command output streamed", "init" in out and "[!git log --format=%s: exit 0" in out, True)
        check("/cd moves into the folder", "cwd ->" in out and "src" in out, True)
        check("/ls lists the folder", "util.cpp" in out and "(0 folders, 1 files)" in out, True)
        check("/find finds the file", "  src/util.cpp" in out, True)
        check("/status reports idle", "Worker: idle" in out, True)
        check("unknown command reported", "Unknown command: /unknowncmd" in out, True)
        check("/slice prints the symbol", "int u()" in out, True)


def test_tui_pipeline():
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        contract = {"goal": "flag", "criteria": [
            {"id": "C1", "description": "always true", "verify_cmd": "exit 0", "passed": False},
            {"id": "C2", "description": "never true", "verify_cmd": "exit 3", "passed": True}]}
        answers = [
            call(1, "Write", {"file_path": ".llm-contract.json", "content": json.dumps(contract)}),
            say("Plan and contract written."),                                       # stage 1
            call(2, "Write", {"file_path": "flag.cpp", "content": "int flag(){return 2;}\n"}),
            say("Implemented."),                                                     # stage 2
            say("Build is clean."),                                                  # stage 3
            say("QA done."),                                                         # stage 4 (fresh session)
            say("Tried to fix C2."),                                                 # fix contract 1
            say("Tried again."),                                                     # fix contract 2
        ]
        code, out = run_tui(d, home, answers, ["/pipeline add a flag"], timeout=600)
        check("pipeline tui exits 0", code, 0)
        for s in ("Stage 1/4", "Stage 2/4", "Stage 3/4", "Stage 4/4"):
            check(f"{s} finished", f"Finished {s}" in out, True)
        check("stage 4 starts an independent session", "[independent session" in out, True)
        check("contract gate found the failing criterion",
              "Contract gate: 1 of 2 criteria fail when the harness runs them (1 were marked passed by the worker)" in out,
              True)
        check("two fix tasks at most", out.count("\u2501\u2501\u2501 Fix contract after Stage 4/4"), 2)
        saved = {c["id"]: c for c in json.load(open(os.path.join(d, ".llm-contract.json")))["criteria"]}
        check("contract file written by the harness", (saved["C1"]["passed"], saved["C2"]["passed"],
                                                      saved["C1"].get("checked_by")), (True, False, "harness"))
        log = git(d, "log", "--format=%s").stdout
        check("stage 2 committed", "auto: Stage 2/4: Implementation" in log, True)
        check("stage 1 wrote only excluded files: no commit", "auto: Stage 1/4" in log, False)
        state = json.load(open(os.path.join(d, ".llm-tui-state.json")))
        check("goal saved", state["active_goal"], "add a flag")
        check("contract failure recorded as blocked", any("Contract criteria failing" in b for b in state["blocked_items"]),
              True)


def test_tui_links():
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        d = os.path.realpath(d)
        new_repo(d, {"main.cpp": "int main(){return 0;}\n", "src/util.cpp": "int u(){return 0;}\n"})
        answer = ("`u` is defined in src/util.cpp:1 and called nowhere; see [main.cpp](main.cpp:1). "
                  "Docs: https://en.cppreference.com/w/cpp/language/main_function.")
        answers = [call(1, "Read", {"file_path": os.path.join(d, "src", "util.cpp")}), say(answer)]
        lines = ["where is u defined?", "/ls src"]
        code, out = run_tui(d, home, answers, lines, env_extra={"LLM_LINKS": "1"})
        check("links tui exits 0", code, 0)
        esc = "\x1b]8;;"
        check("question answered without a change", "Finished User Task #1" in out, True)
        check("relative path in the answer is a link", esc + "file:///" in out and "src/util.cpp:1\x1b]8;;\x1b\\" in out,
              True)
        check("markdown link shows its label", "\x1b\\main.cpp\x1b]8;;\x1b\\" in out and "](main.cpp:1)" not in out, True)
        check("url in the answer is a link, the full stop outside",
              esc + "https://en.cppreference.com/w/cpp/language/main_function\x1b\\" in out
              and "main_function\x1b]8;;\x1b\\." in out, True)
        check("tool call path is a link", "Read  " + esc + "file:///" in out, True)
        check("/ls entry is a link", esc + "file:///" in out and "util.cpp\x1b]8;;\x1b\\" in out, True)
        code, out = run_tui(d, home, [call(1, "Read", {"file_path": "src/util.cpp"}), say(answer)], lines,
                            env_extra={"LLM_LINKS": "0"})
        check("LLM_LINKS=0: no links", esc in out, False)


def test_tui_questions():
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        ask = call(1, "AskUser", {"question": "Which flag name?", "options": ["--alpha", "--beta"]})
        answers = [ask, say("Using --beta.")]
        code, out = run_tui(d, home, answers, ["/answer 2", "name the new flag"], args=("--ask",))
        check("questions tui exits 0", code, 0)
        check("banner says questions are on", "questions on" in out, True)
        check("early answer kept", "Kept as the answer to the worker's next question." in out, True)
        check("question box with options", ("Which flag name?" in out, "[2] --beta" in out), (True, True))
        check("option number becomes the option", "answer: --beta" in out, True)
        sess_dir = (os.path.join(home, ".llm", "state", "sessions") if os.name == "nt"
                    else os.path.join(home, "state", "llm", "sessions"))
        msgs = [json.loads(ln) for f in os.listdir(sess_dir) for ln in open(os.path.join(sess_dir, f), encoding="utf-8")]
        check("the worker got the answer", any(m.get("role") == "tool" and m.get("content") == "The user answered: --beta"
                                               for m in msgs), True)
        check("task finished after the answer", "Finished User Task #1" in out, True)

    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        answers = [call(1, "AskUser", {"question": "Which flag name?"}), say("Picked --alpha myself.")]
        code, out = run_tui(d, home, answers, ["name the new flag"])
        check("questions off by default", ("questions off" in out, "Question from the worker" in out), (True, False))
        check("AskUser is no tool without --ask", "✗" in out, True)

    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        answers = [call(1, "AskUser", {"question": "Which flag name?"}), say("Picked --alpha myself.")]
        code, out = run_tui(d, home, answers, ["/answer /auto", "name the new flag"], args=("--ask",))
        check("/auto as the answer switches questions off", "Questions off: the worker decides by itself." in out, True)


def test_tui_pipeline_out_of_turns():
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        contract = {"goal": "flag", "criteria": [
            {"id": "C1", "description": "always true", "verify_cmd": "exit 0", "passed": False},
            {"id": "C2", "description": "never true", "verify_cmd": "exit 3", "passed": True}]}
        answers = [
            call(1, "Write", {"file_path": ".llm-contract.json", "content": json.dumps(contract)}),
            say("Plan and contract written."),                                       # stage 1
            call(2, "Write", {"file_path": "flag.cpp", "content": "int flag(){return 2;}\n"}),
            call(3, "Write", {"file_path": "more.cpp", "content": "int more(){return 3;}\n"}),  # stage 2: no turns left
            say("Build is clean."),                                                  # stage 3
            call(4, "Write", {"file_path": "qa.cpp", "content": "int qa(){return 4;}\n"}),
            call(5, "Write", {"file_path": "qa2.cpp", "content": "int qa2(){return 5;}\n"}),  # stage 4: no turns left
            say("Tried to fix C2."),                                                 # fix contract 1
            say("Tried again."),                                                     # fix contract 2
        ]
        code, out = run_tui(d, home, answers, ["/effort auto", "/pipeline add a flag"], timeout=600,
                            args=("--max-turns", "2", "--compact-tokens", "0"))
        check("out-of-turns pipeline exits 0", code, 0)
        check("stage 2 and stage 4 ran out of turns",
              ("Incomplete Stage 2/4" in out, "Incomplete Stage 4/4" in out), (True, True))
        log = git(d, "log", "--format=%s").stdout
        check("stage 2 work kept in a WIP commit", "auto: WIP (out of turns) Stage 2/4" in log, True)
        check("stage 4 work kept in a WIP commit", "auto: WIP (out of turns) Stage 4/4" in log, True)
        check("the unfinished stages' files are committed",
              all(f in git(d, "ls-files").stdout for f in ("more.cpp", "qa2.cpp")), True)
        check("contract gate ran after the unfinished last stage",
              "Contract gate: 1 of 2 criteria fail when the harness runs them" in out, True)
        check("two fix tasks at most", out.count("━━━ Fix contract after Stage 4/4"), 2)


def transcripts(home):
    """The text of every session transcript below the test's home folder."""
    text = ""
    for root, _, names in os.walk(home):
        for n in names:
            if n.endswith(".jsonl") and n != "answers.jsonl":
                text += open(os.path.join(root, n), encoding="utf-8", errors="replace").read()
    return text


def test_tui_task_continues_with_its_text():
    """A task that uses its turns goes on with its own text, and the goal in the state is the task the user typed."""
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n",
                     ".llm-tui-state.json": json.dumps({"active_goal": "an old goal", "completed_steps": ["old step"],
                                                        "blocked_items": ["Stage 2/4: Implementation (cycle 1)"]})})
        answers = [call(1, "Write", {"file_path": "one.cpp", "content": "int one(){return 1;}\n"}),
                   call(2, "Write", {"file_path": "two.cpp", "content": "int two(){return 2;}\n"}),
                   say("Both files are there.")]
        code, out = run_tui(d, home, answers, ["/effort auto", "add two helper files for the game"],
                            args=("--max-turns", "2", "--compact-tokens", "0"))
        check("continued task exits 0", code, 0)
        check("the task goes on after its turns", "goes on in the same session" in out, True)
        check("the continuation finished", "Finished Continue User Task #1" in out, True)
        check("the continuation carries the task text",
              "The task, word for word:\\nadd two helper files for the game" in transcripts(home), True)
        state = json.load(open(os.path.join(d, ".llm-tui-state.json")))
        check("the typed task is the goal", state["active_goal"], "add two helper files for the game")
        check("the old goal's blocked lines are gone", state["blocked_items"], [])
        check("the old goal's steps are gone", any("old step" in s for s in state["completed_steps"]), False)


def test_tui_out_of_turns_continues_while_it_changes_code():
    """With a fixed effort, a task that spends its turns reading goes on; a continuation that changes files goes on
    again; a continuation that changes nothing ends the chain."""
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        read = lambda i: call(i, "Read", {"file_path": "main.cpp"})  # noqa: E731
        answers = [read(1), read(2)]                                                      # the task: 2 turns
        answers += [call(3, "Write", {"file_path": "a.cpp", "content": "int a(){return 1;}\n"})]
        answers += [read(4 + i) for i in range(7)]                                        # continuation 1: 8 turns
        answers += [read(20 + i) for i in range(8)]                                       # continuation 2: 8 turns
        code, out = run_tui(d, home, answers, ["/effort high", "read the code, then add a helper"],
                            args=("--max-turns", "2", "--compact-tokens", "0"))
        check("out-of-turns tui exits 0", code, 0)
        check("a fixed effort is continued", "continuation 1 of 3" in out, True)
        check("a continuation that changed files goes on", "continuation 2 of 3" in out, True)
        check("a continuation that changed nothing ends",
              ("The continuation changed nothing: it stops here." in out, "continuation 3 of 3" in out), (True, False))
        check("one title, not Continue Continue", "Continue Continue" in out, False)
        text = transcripts(home)
        check("the continuation repeats the task once",
              text.count("The task, word for word:\\nread the code, then add a helper"), 2)


def test_tui_docs_task_gets_the_docs_map():
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n", "README.md": "# The game\n\n## Build\n\ntext\n",
                     "docs/guide.md": "# Guide\n\n## Controls\n\n```\n## not a heading\n```\n\n## Saving\n"})
        code, out = run_tui(d, home, [say("The docs need no change.")],
                            ["/effort medium", "check the markdown docs for missing sections"])
        check("docs task exits 0", code, 0)
        seen = transcripts(home)
        check("the first message has the docs map", "# Docs map (2 Markdown files" in seen, True)
        check("a doc with its lines, title and sections",
              "- docs/guide.md (9 lines): Guide | Controls; Saving" in seen, True)
        check("the root file comes first", seen.find("- README.md (") < seen.find("- docs/guide.md ("), True)


def saved_work_file(home):
    """The TUI's file of unfinished work below the test's home folder, or None."""
    for root, _, names in os.walk(home):
        if os.path.basename(root) == "resume":
            for n in names:
                if n.endswith(".json"):
                    return os.path.join(root, n)
    return None


def kill_tree(p):
    if os.name == "nt":
        subprocess.run(["taskkill", "/T", "/F", "/PID", str(p.pid)], capture_output=True)
    else:
        import signal
        os.killpg(p.pid, signal.SIGKILL)
    p.wait(30)


def test_tui_continue_after_close():
    """A TUI that ends during a task leaves it and the queue; `llm tui --continue` goes on with both."""
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        first = os.path.join(home, "first.jsonl")
        with open(first, "w", encoding="utf-8") as f:
            f.write(call(1, "Bash", {"command": 'python -c "import time; time.sleep(25)"'}) + "\n")
        env = env_with_compiler()
        env.update({"USERPROFILE": home, "HOME": home, "XDG_STATE_HOME": os.path.join(home, "state"),
                    "XDG_CONFIG_HOME": os.path.join(home, "config"), "NO_COLOR": "1", "LLM_VAULT": "off"})
        # The input stays open, as a terminal's would: the TUI must still be inside the task when it is killed.
        p = subprocess.Popen([LLM, "tui", d, "--script-model", first], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL, env=env, start_new_session=os.name != "nt")
        p.stdin.write(b"write the slow part of the game\nsecond task: add a readme line\n")
        p.stdin.flush()
        saved, end = None, time.time() + 60
        while time.time() < end:
            f = saved_work_file(home)
            if f:
                try:
                    saved = json.load(open(f, encoding="utf-8"))
                except ValueError:
                    saved = None
                if saved and len(saved.get("tasks", [])) == 2 and saved["tasks"][0].get("interrupted"):
                    break
            time.sleep(0.3)
        time.sleep(1.0)  # inside the Bash call
        kill_tree(p)
        # A task typed while another runs is numbered by the queue length, so both are "User Task #1".
        check("saved work: the running task and the queued one",
              [(t["task"], bool(t.get("interrupted"))) for t in (saved or {}).get("tasks", [])],
              [("write the slow part of the game", True), ("second task: add a readme line", False)])
        if not saved:
            return
        transcript = saved["tasks"][0]["transcript"]
        saved_path = saved_work_file(home)
        kept = open(saved_path, encoding="utf-8").read()

        second = os.path.join(home, "second.jsonl")
        with open(second, "w", encoding="utf-8") as f:
            f.write(say("The slow part is written.") + "\n" + say("Readme line added.") + "\n")
        p2 = subprocess.run([LLM, "tui", d, "--continue", "--script-model", second], input="", text=True,
                            encoding="utf-8", errors="replace", capture_output=True, timeout=300, env=env)
        out = p2.stdout + p2.stderr
        check("the next TUI lists the saved work", "Unfinished work from the last TUI here" in out, True)
        check("--continue queues both", "Continuing 2 tasks from the last TUI" in out, True)
        check("the stopped task goes on in its conversation", "conversation of User Task #1: 2 messages" in out, True)
        check("--continue shows the chat so far",
              ("history of User Task #1" in out, "> write the slow part of the game" in out,
               "● Bash  python -c" in out, "end of history" in out), (True, True, True, True))
        check("the continuation finished", "Finished Continue User Task #1" in out, True)
        check("the queued task ran after it",
              out.find("Finished User Task #1") > out.find("Finished Continue User Task #1") >= 0, True)
        text = open(transcript, encoding="utf-8").read()
        check("the continuation message is in the same conversation",
              ("write the slow part of the game" in text, "The TUI stopped while you worked on this task" in text),
              (True, True))
        check("nothing is left to continue", saved_work_file(home), None)

        with open(saved_path, "w", encoding="utf-8") as f:  # the same work saved again, then dropped
            f.write(kept)
        code, out = run_tui(d, home, [], ["/forget"])
        check("/forget drops the saved work", ("Dropped 2 saved tasks." in out, saved_work_file(home)), (True, None))


def test_tui_second_tui_leaves_the_live_queue():
    """A second TUI in a repository where another TUI still runs does not offer that TUI's queue for /continue and
    does not overwrite its file; after the first TUI ends, the next TUI offers the work."""
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        first = os.path.join(home, "first.jsonl")
        with open(first, "w", encoding="utf-8") as f:
            f.write(call(1, "Bash", {"command": 'python -c "import time; time.sleep(40)"'}) + "\n")
        env = env_with_compiler()
        env.update({"USERPROFILE": home, "HOME": home, "XDG_STATE_HOME": os.path.join(home, "state"),
                    "XDG_CONFIG_HOME": os.path.join(home, "config"), "NO_COLOR": "1", "LLM_VAULT": "off"})
        p = subprocess.Popen([LLM, "tui", d, "--script-model", first], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL, env=env, start_new_session=os.name != "nt")
        try:
            p.stdin.write(b"the long task of the first TUI\n")
            p.stdin.flush()
            saved, end = None, time.time() + 60
            while time.time() < end:
                f = saved_work_file(home)
                if f:
                    try:
                        saved = json.load(open(f, encoding="utf-8"))
                    except ValueError:
                        saved = None
                    if saved and saved.get("tasks") and saved["tasks"][0].get("interrupted"):
                        break
                time.sleep(0.3)
            check("the first TUI owns its file", (saved or {}).get("pid"), p.pid)
            code, out = run_tui(d, home, [say("Done.")], ["/continue", "a task of the second TUI"])
            check("the second TUI says another TUI works here", f"Another llm tui (process {p.pid})" in out, True)
            check("the live queue is not offered",
                  ("Unfinished work from the last TUI here" in out, "Nothing to continue." in out), (False, True))
            kept = saved_work_file(home)
            after = json.load(open(kept, encoding="utf-8")) if kept else {}
            check("the first TUI's file is kept",
                  (after.get("pid"), [t["task"] for t in after.get("tasks", [])]),
                  (p.pid, ["the long task of the first TUI"]))
        finally:
            kill_tree(p)
        code, out = run_tui(d, home, [], [])
        check("after the first TUI ends, its work is offered", "Unfinished work from the last TUI here" in out, True)


def write_sessions(home, names):
    """Transcripts in the test home's sessions folder, oldest first, each with one task."""
    d = (os.path.join(home, ".llm", "state", "sessions") if os.name == "nt"
         else os.path.join(home, "state", "llm", "sessions"))
    os.makedirs(d, exist_ok=True)
    for i, name in enumerate(names):
        p = os.path.join(d, name + ".jsonl")
        with open(p, "w", encoding="utf-8") as f:
            f.write(json.dumps({"role": "system", "content": "s"}) + "\n")
            f.write(json.dumps({"role": "user", "content": "TASK:\ntask of " + name}) + "\n")
        os.utime(p, (time.time() - 100 + i, time.time() - 100 + i))  # the last name is the newest: [1]
    return d


def test_tui_sessions_delete():
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        sess = write_sessions(home, ["20260101-000001", "20260101-000002"])
        # [1] is the newest (…002): joined, so active; [2] (…001) is the one to delete.
        code, out = run_tui(d, home, [], ["/sessions", "/resume 1", "/sessions delete 1", "/sessions delete 2",
                                          "/sessions"])
        check("sessions tui exits 0", code, 0)
        check("the active session is not deleted", "That is the active session" in out, True)
        check("another session is deleted",
              ("Deleted session 20260101-000001" in out, os.path.exists(os.path.join(sess, "20260101-000001.jsonl")),
               os.path.exists(os.path.join(sess, "deleted", "20260101-000001.jsonl"))), (True, False, True))
        check("the list says how to join and delete", "/sessions delete N deletes one" in out, True)
        check("the deleted one is not listed again", out.count("[2] 20260101-000001"), 1)


def test_tui_resume_shows_history():
    """/resume prints the chat of the session before it goes on: tasks, words, tool calls and results."""
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        sess = write_sessions(home, ["20260101-000003"])
        long_answer = "\n".join(f"line {i}" for i in range(1, 21))
        with open(os.path.join(sess, "20260101-000003.jsonl"), "a", encoding="utf-8") as f:
            for m in [
                {"role": "assistant", "content": "I look at the code first.", "tool_calls": [
                    {"id": "c1", "type": "function", "function": {
                        "name": "Read", "arguments": json.dumps({"file_path": "main.cpp"})}}]},
                {"meta": {"tool": "Read", "s": 0.01, "ok": True}},
                {"role": "tool", "tool_call_id": "c1", "content": "int main(){return 0;}\nsecond line"},
                {"role": "assistant", "content": "", "tool_calls": [
                    {"id": "c2", "type": "function", "function": {
                        "name": "Bash", "arguments": json.dumps({"command": "make broken"})}}]},
                {"meta": {"tool": "Bash", "s": 0.2, "ok": False}},
                {"role": "tool", "tool_call_id": "c2", "content": "make: *** No rule to make target"},
                {"role": "assistant", "content": long_answer},
            ]:
                f.write(json.dumps(m) + "\n")
        code, out = run_tui(d, home, [], ["/resume 1"])
        check("resume tui exits 0", code, 0)
        check("the history starts and ends", ("history of session 20260101-000003" in out, "end of history" in out),
              (True, True))
        check("the task without its context", ("> task of 20260101-000003" in out, "TASK:" in out), (True, False))
        check("words, calls and results",
              ("I look at the code first." in out, "● Read  main.cpp" in out,
               "└ int main(){return 0;} (+1 lines)" in out), (True, True, True))
        check("a failed result is marked", "└ ✗ make: *** No rule to make target" in out, True)
        check("a long answer shows its first lines", ("line 12" in out, "line 13" in out, "(+8 lines)" in out),
              (True, False, True))
        check("the system prompt is not shown", out.count("\ns\n"), 0)
        check("the session is attached after the history",
              out.find("Attached session 20260101-000003") > out.find("end of history") >= 0, True)


def handoff_reply(**fields):
    return say(json.dumps(fields))


def test_handoff_note(t):
    """The note keeps the model's lists in their limits, drops a fact that names no file or command, and adds the
    changes of the repository and of a changed submodule, and the end of the last command."""
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as sub:
        new_repo(sub, {"lib.cpp": "int lib(){return 0;}\n"})
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        git(d, "-c", "protocol.file.allow=always", "submodule", "add", "-q", sub, "engine")
        git(d, "commit", "-qam", "engine")
        write(os.path.join(d, "engine", "lib.cpp"), "int lib(){return 1;}\n")
        write(os.path.join(d, "main.cpp"), "int main(){return 1;}\n")
        reply = "Here it is:\n```json\n" + json.dumps({
            "done": ["Card 1 stubs in RunStats.cpp"] * 2 + [f"item {i}" for i in range(12)],
            "facts": ["`flock` is missing in Git Bash: tools/lib/lock.sh waits", "the build is slow",
                      "x" * 300 + " in a.cpp"],
            "decisions": ["keep effectLights for card 4"], "next": "Write tests/core/RunStatsTests.cpp",
            "read_first": ["engine/src/core/RunStats.cppm:60"]}) + "\n```"
        r = t(op="handoff", repo=d, reply=reply, turns=40, max_turns=50, compacts=1,
              last_command="tools/build.sh", last_tail="line\n" * 400 + "lock: waiting", last_ok=False)
        note = r["note"]
        check("handoff: the compact is counted", "HANDOFF (context compact 2 at turn 40 of 50)" in note, True)
        check("handoff: a repeated item is kept once", note.count("Card 1 stubs in RunStats.cpp"), 1)
        check("handoff: at most 8 done items", note.split("## Facts")[0].count("\n- "), 8)
        check("handoff: a fact without a file or command is dropped",
              ("the build is slow" in note, "(1 facts without a file or command were left out)" in note), (False, True))
        check("handoff: a long fact is cut", ("x" * 200 + "..." in note, "x" * 201 in note), (True, False))
        check("handoff: next step and read first", ("## Next step\nWrite tests/core/RunStatsTests.cpp" in note,
                                                    "- engine/src/core/RunStats.cppm:60" in note), (True, True))
        check("handoff: changes of the repository and of the submodule",
              (" M main.cpp" in r["changes"], " M engine/lib.cpp" in r["changes"]), (True, True))
        check("handoff: the last command and the end of its output",
              ("## Last command (failed)\n`tools/build.sh`" in note, "lock: waiting" in note,
               note.count("line\n") < 200), (True, True, True))
        raw = t(op="handoff", reply="I could not write JSON.", end=True, turns=50, max_turns=50)["note"]
        check("handoff: a reply that is not JSON stays as text",
              ("HANDOFF (the turns of the last run ended at turn 50 of 50)" in raw,
               "## Notes (not JSON)\nI could not write JSON." in raw), (True, True))


def test_tui_compacts_a_full_context():
    """A context over its budget gets a handoff note from the model; the task goes on in a fresh context with the task
    and the note. /resume of that session loads only the fresh context."""
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        answers = [call(1, "Read", {"file_path": "main.cpp"}),
                   handoff_reply(done=["read main.cpp"], facts=["main.cpp returns 0"], next="Write a.cpp"),
                   call(2, "Write", {"file_path": "a.cpp", "content": "int a(){return 1;}\n"}),
                   say("Added a.cpp.")]
        code, out = run_tui(d, home, answers, ["/effort medium", "add a helper next to main"],
                            args=("--compact-tokens", "1"))
        check("compact: tui exits 0", code, 0)
        check("compact: the context was cleared", "[context compact at about" in out, True)
        check("compact: the note is shown", "- main.cpp returns 0" in out, True)
        check("compact: the task finished after it",
              ("Finished User Task #1" in out, os.path.exists(os.path.join(d, "a.cpp"))), (True, True))
        lines = [m for m in (json.loads(ln) for ln in transcripts(home).splitlines() if ln.strip()) if isinstance(m, dict)]
        roles = [m.get("role") for m in lines if "role" in m]
        check("compact: a fresh context starts with a system message", roles.count("system"), 2)
        fresh = [m for m in lines if m.get("role") == "user"][-1]["content"]
        check("compact: the fresh context holds the task and the note",
              ("TASK:\nadd a helper next to main" in fresh, "HANDOFF (context compact 1 at turn 1 of" in fresh,
               "## Facts\n- main.cpp returns 0" in fresh, "## Changed files (git, exact)" in fresh),
              (True, True, True, True))
        check("compact: the transcript keeps the note in a meta line",
              any(m.get("meta", {}).get("handoff", {}).get("ok") for m in lines), True)
        code, out = run_tui(d, home, [], ["/resume 1"])
        check("compact: /resume loads the fresh context only", "(5 messages)" in out, True)


def test_tui_continuation_gets_the_handoff_note():
    """A task that uses its turns writes a handoff note, and its continuation starts with it."""
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        read = lambda i: call(i, "Read", {"file_path": "main.cpp"})  # noqa: E731
        answers = [read(1), read(2),
                   handoff_reply(done=["read main.cpp"], facts=["main.cpp has 1 function"], next="Write a.cpp"),
                   call(3, "Write", {"file_path": "a.cpp", "content": "int a(){return 1;}\n"}),
                   say("Added a.cpp.")]
        code, out = run_tui(d, home, answers, ["/effort high", "read the code, then add a helper"],
                            args=("--max-turns", "2"))
        check("handoff at end: tui exits 0", code, 0)
        check("handoff at end: the task goes on", "continuation 1 of 3" in out, True)
        text = transcripts(home)
        check("handoff at end: the continuation starts with the note",
              ("HANDOFF (the turns of the last run ended at turn 2 of 2)" in text,
               "- main.cpp has 1 function" in text), (True, True))
        check("handoff at end: the continuation finished", "Finished Continue User Task #1" in out, True)


PACK = """# [wp-9] A small pack

## Before you start

Rules for every card.

## Card 1: Skeleton

Add the stubs.

```
## Card 9: inside a fence is not a card
```

## Card 2. Tests

Write the tests.

## Notes

Not a card.
"""


def test_split_cards(t):
    r = t(op="cards", text=PACK, pack="wp-9", title="User Task #1")
    cards = r["r"]
    check("cards: 2 cards, in order", [(c["number"], c["title"]) for c in cards], [(1, "Skeleton"), (2, "Tests")])
    check("cards: a card ends at the next heading, a fence is kept",
          (cards[0]["body"].startswith("## Card 1: Skeleton"), "## Card 9" in cards[0]["body"], "Write" in cards[0]["body"],
           "Not a card" in cards[1]["body"]), (True, True, False, False))
    check("cards: stage title and shared goal", (cards[1]["stage"], cards[1]["goal"]), ("wp-9 card 2: Tests", "wp-9: all cards"))
    check("cards: any other title has no pack goal", r["not_a_card"], "")


def test_tui_cards_run_one_task_each():
    """--cards queues 1 task per card; the cards share 1 goal, so the done steps stay listed."""
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        pack = os.path.join(home, "wp-9.md")
        write(pack, PACK)
        code, out = run_tui(d, home, [say("Card 1 done."), say("Card 2 done.")], ["/effort medium"],
                            args=("--cards", pack))
        check("cards tui: exits 0", code, 0)
        check("cards tui: each card is a task",
              ("Finished wp-9 card 1: Skeleton" in out, "Finished wp-9 card 2: Tests" in out), (True, True))
        state = json.load(open(os.path.join(d, ".llm-tui-state.json")))
        check("cards tui: 1 goal for the pack, both cards listed",
              (state["active_goal"], len(state["completed_steps"])), ("wp-9: all cards", 2))
        text = transcripts(home)
        check("cards tui: the task holds the card", "Implement card 2 of the task pack" in text and "Write the tests." in text, True)


FAIL_CMD = "echo lock: waiting for the build directory && exit 1"


def test_tui_stops_a_chain_on_the_same_blocker():
    """A continuation that ends on the same failing command as the run before it stops with a question."""
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        fail = lambda i: call(i, "Bash", {"command": FAIL_CMD})  # noqa: E731
        read = lambda i: call(i, "Read", {"file_path": "main.cpp"})  # noqa: E731
        answers = [fail(1), call(2, "Write", {"file_path": "a.cpp", "content": "int a(){return 1;}\n"})]  # the task
        answers += [fail(3), call(4, "Write", {"file_path": "b.cpp", "content": "int b(){return 2;}\n"})]
        answers += [read(5 + i) for i in range(6)]                                                      # continuation 1
        code, out = run_tui(d, home, answers, ["/effort high", "build the project, then add a helper"],
                            args=("--max-turns", "2", "--compact-tokens", "0"))
        check("blocker chain: exits 0", code, 0)
        check("blocker chain: the first run goes on", "continuation 1 of 3" in out, True)
        check("blocker chain: the same blocker stops the chain",
              ("The same command failed at the end of 2 runs in a row: it stops here." in out,
               "continuation 2 of 3" in out, "(blocked," in out), (True, False, True))
        runs = [json.loads(ln) for ln in open(os.path.join(home, ".llm", "state", "auto", "runs.jsonl"), encoding="utf-8")]
        check("blocker chain: the report asks how to get past it",
              "QUESTION: The command `echo lock: waiting for the build directory && exit #`" in runs[-1]["report"], True)


def test_agent_stops_on_the_same_blocker_at_a_compact():
    """Inside 1 run: a compact whose context ends on the same failure as the context before it stops the run."""
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        fail = lambda i: call(i, "Bash", {"command": FAIL_CMD})  # noqa: E731
        read = lambda i: call(i, "Read", {"file_path": "main.cpp"})  # noqa: E731
        answers = [fail(1), handoff_reply(facts=["the build waits on build/.lock"]), fail(2), read(3), read(4),
                   say("unused")]
        code, out = run_tui(d, home, answers, ["/effort medium", "build the project"],
                            args=("--compact-tokens", "1"))
        check("compact blocker: exits 0", code, 0)
        check("compact blocker: 1 compact, then stopped as stuck",
              (out.count("[context compact at about"), "stopped: blocked in 2 contexts in a row" in out),
              (1, True))
        check("compact blocker: the transcript says why", '"blocked":' in transcripts(home), True)


def test_agent_goes_on_when_the_blocker_did_not_run_again():
    """A failure from an earlier context that the worker did not run again is not a blocker of the later context."""
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        read = lambda i: call(i, "Read", {"file_path": "main.cpp"})  # noqa: E731
        answers = [call(1, "Bash", {"command": FAIL_CMD}), handoff_reply(facts=["main.cpp has 1 function"]),
                   read(2), read(3), read(4), handoff_reply(facts=["main.cpp returns 0"]), say("Done.")]
        code, out = run_tui(d, home, answers, ["/effort medium", "build the project"], args=("--compact-tokens", "1"))
        check("stale blocker: exits 0", code, 0)
        check("stale blocker: 2 compacts, not stopped, finished",
              (out.count("[context compact at about"), "stopped: blocked" in out, "Finished User Task #1" in out),
              (2, False, True))


def test_tui_worker_tasks_join_the_queue():
    """TASK: lines in a report become tasks in the queue."""
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        answers = [say("Done.\nTASK: add a readme | check: test -f README.md\nTASK: \nTASK: fix the warning in main.cpp"),
                   say("Readme task seen."), say("Warning task seen.")]
        code, out = run_tui(d, home, answers, ["/effort medium", "look at the code"])
        check("worker tasks: exits 0", code, 0)
        check("worker tasks: 2 tasks added, the empty one skipped",
              (out.count("+ the worker added a task:"), "Finished Worker Task: add a readme" in out,
               "Finished Worker Task: fix the warning in main.cpp" in out), (2, True, True))
        check("worker tasks: the check is in the task", "done when this command passes: test -f README.md" in
              transcripts(home), True)


def timed(text, call_json=None, passes=64, ms=32000):
    """A scripted answer with engine timings: `passes` tokens in `ms` milliseconds at a small context."""
    j = json.loads(call_json or say(text))
    j["timings"] = {"cache_n": 1000, "prompt_n": 100, "predicted_n": passes, "predicted_ms": ms, "draft_n": 0,
                    "draft_n_accepted": 0}
    return json.dumps(j)


def test_tui_cools_down_when_decode_is_slow():
    """6 requests at a third of the usual decode speed: the task pauses, then goes on."""
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        state = os.path.join(home, ".llm", "state")
        os.makedirs(state, exist_ok=True)
        write(os.path.join(state, "speed.json"), json.dumps({"default": {"0": 6.0}}))
        answers = [timed("", call(i, "Read", {"file_path": "main.cpp"})) for i in range(6)] + [timed("Done.")]
        code, out = run_tui(d, home, answers, ["/effort medium", "read main.cpp six times"],
                            env_extra={"LLM_COOL_SECONDS": "1"})
        check("cool-down: exits 0", code, 0)
        check("cool-down: it paused once and finished",
              (out.count("[cool-down: decode 2.0 passes/s, 33% of the usual 6.0"), "Finished User Task #1" in out),
              (1, True))
        check("cool-down: the baseline stays", json.load(open(os.path.join(state, "speed.json")))["default"]["0"], 6.0)


def test_tui_help_now():
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home:
        new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        code, out = run_tui(d, home, [], ["?"])
        check("? exits 0", code, 0)
        check("? shows what works now", ("Now:" in out, "type + Enter     run a task" in out), (True, True))
        check("? shows what waits for a running step", ("Not now:" in out, "Esc stop, /steer" in out), (True, True))
        check("? is not taken as a task", "Added to the task queue" in out, False)


if __name__ == "__main__":
    if not os.path.exists(LLM):
        sys.exit(f"build native llm first: {LLM}")
    t = Pipe()
    try:
        test_effort_words(t)
        test_checkpoint(t)
        test_git_safety(t)
        test_contract_gate(t)
        test_verify_gate(t)
        test_handoff_note(t)
        test_split_cards(t)
    finally:
        t.close()
    test_tui_shell_and_commands()
    test_tui_task()
    test_tui_vault()
    test_tui_links()
    test_tui_questions()
    test_tui_pipeline()
    test_tui_pipeline_out_of_turns()
    test_tui_task_continues_with_its_text()
    test_tui_out_of_turns_continues_while_it_changes_code()
    test_tui_docs_task_gets_the_docs_map()
    test_tui_continue_after_close()
    test_tui_second_tui_leaves_the_live_queue()
    test_tui_sessions_delete()
    test_tui_resume_shows_history()
    test_tui_compacts_a_full_context()
    test_tui_continuation_gets_the_handoff_note()
    test_tui_cards_run_one_task_each()
    test_tui_stops_a_chain_on_the_same_blocker()
    test_agent_stops_on_the_same_blocker_at_a_compact()
    test_agent_goes_on_when_the_blocker_did_not_run_again()
    test_tui_worker_tasks_join_the_queue()
    test_tui_cools_down_when_decode_is_slow()
    test_tui_help_now()
    print(f"\n{len(FAILS)} failure(s)" + (": " + ", ".join(FAILS) if FAILS else ""))
    sys.exit(1 if FAILS else 0)
