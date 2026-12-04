"""Tests for the worker guardrails in harness/agent.py: thinking policy, truncated-call hint, hooks, allowlist.

  python -I tools/test_worker_policy.py            unit tests
  python -I tools/test_worker_policy.py --replay   also replays real worker transcripts through the policy
"""
import copy
import glob
import json
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "harness"))
import agent  # noqa: E402

FAILS = []


def check(name, got, want):
    if got != want:
        FAILS.append(name)
        print(f"FAIL {name}: got {got!r}, want {want!r}")
    else:
        print(f"ok   {name}")


TOOLS = [{"name": "Bash"}]


def req(last_content, tools=TOOLS, tool="Bash"):
    return {"tools": tools, "messages": [{"role": "user", "content": "task"},
                                          {"role": "assistant", "content": [
                                              {"type": "text", "text": "x"},
                                              {"type": "tool_use", "id": "t1", "name": tool, "input": {}},
                                              {"type": "tool_use", "id": "t2", "name": tool, "input": {}}]},
                                          {"role": "user", "content": last_content}]}


def tr(text, is_error=False, tid="t1"):
    return {"type": "tool_result", "tool_use_id": tid, "content": text, "is_error": is_error}


# The exact wrapper claude.exe 2.1.x puts around a user message sent mid-turn (the TUI's /steer).
STEER = ("<system-reminder>\nThe user sent a new message while you were working:\nstop, use the other file instead"
         "\n\nThis is how Claude Code surfaces messages the user sends mid-turn\n</system-reminder>")


def test_policy():
    k = agent.think_kwargs
    check("low: success -> off", k("low", req([tr("ok")])), ({"enable_thinking": False}, "low"))
    check("low: first turn -> off", k("low", {"tools": TOOLS, "messages": [{"role": "user", "content": "task"}]}),
          ({"enable_thinking": False}, "low"))
    check("low: failure -> thinks once (medium prefix, cache kept)", k("low", req([tr("boom", True)])),
          ({}, "low+tool-failed"))
    check("high: success -> off, xhigh kept", k("high", req([tr("12 files\nok")])),
          ({"reasoning_effort": "xhigh", "enable_thinking": False}, "tool-ok"))
    check("high: failure -> xhigh", k("high", req([tr("boom", True)])), ({"reasoning_effort": "xhigh"}, "tool-failed"))
    check("medium: success -> off", k("medium", req([tr("12 files\nok")])), ({"enable_thinking": False}, "tool-ok"))
    check("medium: is_error -> think", k("medium", req([tr("boom", True)])), ({}, "tool-failed"))
    # Real failure output whose exit code was hidden by a pipe (is_error False).
    for out in ("[1/2 build (win)] OK\n[2/2 tests (win)] OK\n\nVERIFY SUMMARY: FAIL",
                "[1/2 build (wsl)] FAILED\n  x.cpp:3: error: y",
                "50% tests passed, 1 tests failed out of 2",
                "CMake Error at CMakeLists.txt:12 (add_executable):\n-- Configuring incomplete, errors occurred!",
                "make[2]: *** [CMakeFiles/a.dir/build.make:76] Error 1",
                "ERROR tests/test_a.py - ModuleNotFoundError: No module named 'x'\n1 error during collection",
                "FAILED tests/test_a.py::test_b - assert 1 == 2",
                "exit=139 (error)", "TIMEOUT after 15s (program did not exit on the scripted input)",
                "\nvalidation issues: 3", "Segmentation fault (core dumped)",
                "src/a.cpp:10:5: error: 'x' was not declared"):
        check(f"failure via pipe -> think: {out.splitlines()[-1][:40]!r}",
              k("medium", req([tr(out)])), ({}, "tool-failed"))
    for out in ("VERIFY SUMMARY: PASS", "exit=0 (ok)", "\nvalidation issues: 0",
                "100% tests passed, 0 tests failed out of 4", "[1/2 build (win)] OK"):
        check(f"success output -> off: {out.strip()[:30]!r}", k("medium", req([tr(out)]))[1], "tool-ok")
    for src in ("    12\t    if (FAILED(hr)) return hr;", 'fprintf(stderr, "error: %s\\n", msg);',
                "#define VK_ERROR_X_FAILED 1", "x.cpp:3:1: error: this is a quoted log line in a doc"):
        check(f"Read of source text is not a failure: {src[:30]!r}",
              k("medium", req([tr(src)], tool="Read"))[1], "tool-ok")
    check("Read is_error still counts", k("medium", req([tr("File does not exist.", True)], tool="Read"))[1],
          "tool-failed")
    check("mid-run steer (system-reminder wrapper) -> think",
          k("medium", req([tr("ok"), {"type": "text", "text": STEER}])), ({}, "instruction"))
    check("medium: compiler error -> think", k("medium", req([tr("main.cpp:3:1: error: expected ';'")])),
          ({}, "tool-failed"))
    check("medium: msvc error -> think", k("medium", req([tr("main.cpp(3): error C2143: syntax")])), ({}, "tool-failed"))
    check("medium: traceback -> think",
          k("medium", req([tr("Traceback (most recent call last):\n  File x")])), ({}, "tool-failed"))
    check("medium: '0 tests failed' is success", k("medium", req([tr("100% tests passed, 0 tests failed out of 4")])),
          ({"enable_thinking": False}, "tool-ok"))
    check("medium: list content success",
          k("medium", req([{"type": "tool_result", "content": [{"type": "text", "text": "VERIFY PASSED"}]}])),
          ({"enable_thinking": False}, "tool-ok"))
    check("medium: new instruction -> think", k("medium", req("now add a test")), ({}, "instruction"))
    check("medium: steer text with results -> think",
          k("medium", req([tr("ok"), {"type": "text", "text": "also rename foo"}])), ({}, "instruction"))
    check("medium: system-reminder text is not an instruction",
          k("medium", req([tr("ok"), {"type": "text", "text": "<system-reminder>todo</system-reminder>"}])),
          ({"enable_thinking": False}, "tool-ok"))
    check("medium: one of two results failed -> think", k("medium", req([tr("ok"), tr("Exit code 2\nx", True, "t2")])),
          ({}, "tool-failed"))
    check("medium: no tools (title/summary request) untouched", k("medium", req([tr("ok")], tools=None)),
          ({}, "no-tools"))
    check("medium: OpenAI-style string user msg", k("medium", req("hello")), ({}, "instruction"))
    check("only the tail of a long result is scanned",
          k("medium", req([tr("x.cpp:1:1: error: early noise\n" + "x" * 7000 + "\nVERIFY SUMMARY: PASS")])),
          ({"enable_thinking": False}, "tool-ok"))


def test_truncated_hint():
    msg = ("<tool_use_error>InputValidationError: Write was called with input that could not be parsed as JSON. "
           "You sent (first 200 of 17523 bytes)</tool_use_error>")
    body = req([tr(msg, True)])
    check("hint added once", agent.annotate_truncated(body), 1)
    first = json.dumps(body)
    check("idempotent", agent.annotate_truncated(body), 0)
    body2 = req([tr(msg, True)])
    agent.annotate_truncated(body2)
    check("deterministic (cache-stable)", json.dumps(body2), first)
    lst = req([{"type": "tool_result", "content": [{"type": "text", "text": msg}], "is_error": True}])
    agent.annotate_truncated(lst)
    check("list content gets a text block", lst["messages"][-1]["content"][0]["content"][-1]["text"],
          agent.TRUNCATED_HINT)
    other = req([tr("normal error", True)])
    check("other errors untouched", (agent.annotate_truncated(other), other), (0, req([tr("normal error", True)])))
    quoted = req([tr("notes: Write was called with input that could not be parsed as JSON")], tool="Read")
    check("successful result quoting the phrase untouched", agent.annotate_truncated(quoted), 0)
    check("failed truncated call still triggers thinking", agent.think_kwargs("medium", body)[1], "tool-failed")


def run_hook(hook_py, payload):
    r = subprocess.run([sys.executable, "-I", hook_py], input=json.dumps(payload), capture_output=True, text=True,
                       timeout=60)
    return r.returncode, r.stderr


def test_hooks():
    with tempfile.TemporaryDirectory() as d:
        hook_py = os.path.join(d, "hooks.py")
        with open(hook_py, "w", encoding="utf-8") as f:
            f.write(agent.WORKER_HOOKS_TEMPLATE.replace("__HARNESS_DIR__", repr(agent.HARNESS_DIR))
                    .replace("__GAMEDEV_TOOLS__", repr(agent.GAMEDEV_TOOLS_PY)))
        repo = os.path.join(d, "repo")
        os.makedirs(os.path.join(repo, ".scratch"))
        big = os.path.join(repo, "main.cpp")
        with open(big, "w") as f:
            f.write("int x;\n" * 400)
        with open(os.path.join(repo, "small.cpp"), "w") as f:
            f.write("int y;\n" * 20)
        with open(os.path.join(repo, ".scratch", "big.py"), "w") as f:
            f.write("x = 1\n" * 400)

        def pre(tool, inp):
            return run_hook(hook_py, {"hook_event_name": "PreToolUse", "tool_name": tool, "tool_input": inp,
                                      "cwd": repo})

        rc, err = pre("Write", {"file_path": big, "content": "x"})
        check("Write over existing 400-line file blocked", (rc, "Use Edit" in err), (2, True))
        check("Write blocked (relative path)", pre("Write", {"file_path": "main.cpp", "content": "x"})[0], 2)
        check("Write small existing file allowed", pre("Write", {"file_path": "small.cpp", "content": "x"})[0], 0)
        check("Write new file allowed", pre("Write", {"file_path": "new/big.cpp", "content": "x" * 99999})[0], 0)
        check("Write in .scratch allowed", pre("Write", {"file_path": ".scratch/big.py", "content": "x"})[0], 0)
        with open(os.path.join(repo, ".llm-pipeline-plan.md"), "w") as f:
            f.write("- step\n" * 300)
        with open(os.path.join(repo, "data.json"), "w") as f:
            f.write("[" + ",".join(["1234567"] * 5000) + "]")
        check("Write over .llm-* artifact allowed",
              pre("Write", {"file_path": ".llm-pipeline-plan.md", "content": "x"})[0], 0)
        rc, err = pre("Write", {"file_path": "data.json", "content": "x"})
        check("Write over 40 KB one-line file blocked, no slice hint", (rc, "slice" in err), (2, False))
        check("Write to a missing file on another drive does not crash",
              pre("Write", {"file_path": "Z:\\proj\\main.cpp" if os.name == "nt" else "/nope/main.cpp",
                            "content": "x"})[0], 0)
        if os.name == "nt":
            other = next((f"{c}:\\" for c in "DEFGH" if os.path.isdir(f"{c}:\\") and os.access(f"{c}:\\", os.W_OK)),
                         None)
            if other:
                far = os.path.join(other, f"__hook_test_{os.getpid()}.cpp")
                try:
                    with open(far, "w") as f:
                        f.write("int z;\n" * 400)
                    check("big file on another drive blocked (no ValueError)",
                          pre("Write", {"file_path": far, "content": "x"})[0], 2)
                finally:
                    os.remove(far)
            else:
                print("skip cross-drive existing-file case (no second writable drive)")
        for hd in ("cat > f <<END-OF\nx\nEND-OF", "cat > f <<\\EOF\nx\nEOF", "cat > f <<1X\nx\n1X",
                   "cat > f <<EOF\r\nx\r\nEOF\r\n", 'cat > f <<"EOF"\nx\nEOF'):
            check(f"heredoc variant blocked: {hd.splitlines()[0]!r}", pre("Bash", {"command": hd})[0], 2)
        check("here-string <<< allowed", pre("Bash", {"command": 'grep x <<< "$VAR"'})[0], 0)
        rc, err = pre("Bash", {"command": "cat > main.cpp << 'EOF'\nint main(){}\nEOF"})
        check("heredoc blocked", (rc, "Write" in err), (2, True))
        check("python heredoc blocked", pre("Bash", {"command": "python - <<EOF\nprint(1)\nEOF\n"})[0], 2)
        check("indented <<- heredoc blocked", pre("Bash", {"command": "cat <<-END > f\n\tx\n\tEND"})[0], 2)
        check("C++ grep with << allowed", pre("Bash", {"command": 'grep -n "os << panelLine" main.cpp'})[0], 0)
        check("bit shift in python -c allowed", pre("Bash", {"command": 'python -c "print(1 << 4)"'})[0], 0)
        check("plain command allowed", pre("Bash", {"command": "g++ main.cpp && echo ok"})[0], 0)
        check("full Read of big file still blocked", pre("Read", {"file_path": big})[0], 2)
        check("ranged Read allowed", pre("Read", {"file_path": big, "offset": 1, "limit": 50})[0], 0)
        cs = os.path.join(os.path.dirname(big), "Program.cs")
        with open(cs, "w", encoding="utf-8") as f:
            f.write("namespace App {\n  class P {\n" + "".join(
                f"    static int F{i}(int x)\n    {{\n        return x + {i};\n    }}\n" for i in range(70)) + "  }\n}\n")
        rc, err = pre("Read", {"file_path": cs})
        check("full Read of a big C# file blocked with an outline", (rc, "F12[L" in err), (2, True))
        notes = os.path.join(os.path.dirname(big), "notes.md")
        with open(notes, "w", encoding="utf-8") as f:
            f.write("line\n" * 400)
        check("full Read of a long Markdown file allowed", pre("Read", {"file_path": notes})[0], 0)
        check("garbage stdin ignored", subprocess.run([sys.executable, "-I", hook_py], input="nope",
                                                      capture_output=True, text=True).returncode, 0)


def test_allowlist():
    allow = agent.DEFAULT_ALLOW.split(",")
    for rule in ("Bash(echo *)", "Bash(head *)", "Bash(tail *)", "Bash(grep *)", "Bash(sort *)", "Bash(pwd)"):
        check(f"allow {rule}", rule in allow, True)
    for bad in ("Bash(sed *)", "Bash(sed -i*)", "Bash(sed -n *)", "Bash(rm *)", "Bash(git commit*)",
                "Bash(git push*)", "Bash(find *)", "Bash(awk *)", "Bash(xargs *)", "Bash(tee *)", "Bash(git -C *)",
                "Bash(git grep *)", "Bash(xxd *)", "Bash(echo*)", "Bash(head*)", "Bash(tail*)"):
        check(f"not allowed {bad}", bad in allow, False)


def replay():
    """Runs the thinking policy over every request in the recorded worker transcripts (no model calls)."""
    root = os.path.join(os.path.expanduser("~"), ".claude-local-worker", "projects")
    stats, msgs = {}, []
    for f in sorted(glob.glob(os.path.join(root, "*", "*.jsonl")), key=os.path.getmtime):
        seen, msgs = set(), []
        for ln in open(f, encoding="utf-8"):
            try:
                e = json.loads(ln)
            except ValueError:
                continue
            if e.get("type") == "user" and isinstance(e.get("message"), dict):
                msgs.append(copy.deepcopy(e["message"]))
            elif e.get("type") == "assistant":
                mid = e["message"].get("id")
                if mid in seen or not msgs or msgs[-1].get("role") != "user":
                    msgs.append(e["message"])
                    continue
                seen.add(mid)
                _, why = agent.think_kwargs("medium", {"tools": TOOLS, "messages": msgs})
                think_chars = sum(len(c.get("thinking") or "") for c in e["message"].get("content") or []
                                  if c.get("type") == "thinking")
                s = stats.setdefault(why, [0, 0])
                s[0] += 1
                s[1] += think_chars
                msgs.append(e["message"])
    total_n = sum(v[0] for v in stats.values())
    total_t = sum(v[1] for v in stats.values())
    print("\nreplay of recorded worker requests (policy at effort=medium):")
    for why, (n, t) in sorted(stats.items(), key=lambda x: -x[1][0]):
        print(f"  {why:12} {n:4} requests ({100 * n / max(1, total_n):.0f}%)  "
              f"thinking they produced: {t // 1000}K chars ({100 * t / max(1, total_t):.0f}%)")


if __name__ == "__main__":
    test_policy()
    test_truncated_hint()
    test_hooks()
    test_allowlist()
    if "--replay" in sys.argv:
        replay()
    print(f"\n{len(FAILS)} failure(s)" + (": " + ", ".join(FAILS) if FAILS else ""))
    sys.exit(1 if FAILS else 0)
