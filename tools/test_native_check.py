"""Self-test for the native checks (`llm verify`, `llm probe`, `llm contract`): python -I tools/test_native_check.py

Runs the built native/build/dev/llm.exe (or native/build/dev/llm) on small cases and compares with what the
Python harness does for the same input."""
import json
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = next((p for p in (os.path.join(ROOT, "native", "build", "dev", n) for n in ("llm.exe", "llm")) if os.path.isfile(p)),
           None)
fails = 0


def check(name, ok, detail=""):
    global fails
    fails += not ok
    print(("ok  " if ok else "FAIL") + f" {name}" + ("" if ok else f": {detail[-600:]}"))


def llm(*args, timeout=600):
    r = subprocess.run([EXE, *args], capture_output=True, text=True, encoding="utf-8", errors="replace",
                       timeout=timeout)
    return r.returncode, r.stdout + r.stderr


if not EXE:
    sys.exit("build native/ first (no llm executable in native/build/dev)")
tmp = tempfile.mkdtemp()

# probe: stdin reaches the program, box widths are compared, a hang ends at the timeout
code, out = llm("probe", sys.executable, "--stdin", r"print(6*7)\nprint('|ab|')\nprint('|abcd|')\n", "--dir", tmp)
check("probe: scripted stdin", code == 0 and "42" in out, out)
check("probe: layout widths", "[layout] box lines have 2 different widths" in out, out)
code, out = llm("probe", sys.executable, "--stdin", r"import time; time.sleep(30)\n", "--timeout", "3", "--dir", tmp)
check("probe: timeout", code == 1 and out.startswith("TIMEOUT after 3s"), out)
code, out = llm("probe", "no-such-program", "--dir", tmp)
check("probe: missing program", code == 2, out)

# contract: show, then check runs every command and writes passed / checked_by back
cdir = os.path.join(tmp, "contract")
os.makedirs(cdir)
crit = [{"id": "C1", "description": "exits 0", "verify_cmd": "exit 0", "passed": False},
        {"id": "C2", "description": "fails", "verify_cmd": "exit 3", "passed": True},
        {"id": "C3", "description": "no command", "passed": False}]
with open(os.path.join(cdir, ".llm-contract.json"), "w", encoding="utf-8") as f:
    json.dump({"goal": "demo", "criteria": crit}, f)
code, out = llm("contract", "--dir", cdir)
check("contract: show", code == 0 and "marked by the worker, not checked" in out, out)
code, out = llm("contract", "check", "--dir", cdir)
with open(os.path.join(cdir, ".llm-contract.json"), encoding="utf-8") as f:
    back = json.load(f)["criteria"]
check("contract: check exit code", code == 1, out)
check("contract: results written", [c["passed"] for c in back] == [True, False, False]
      and all(c["checked_by"] == "harness" for c in back), json.dumps(back))
check("contract: worker claim reported", "1 were marked passed by the worker" in out, out)
code, out = llm("contract", "--dir", tmp)
check("contract: none", code == 2 and "No `.llm-contract.json`" in out, out)

# verify: loose C++ sources and Python tests, the same verdict as the Python harness
for task, want in (("cpp-ring-bugfix", "PASS"), ("py-stats-bugfix", "FAIL")):
    repo = os.path.join(tmp, task)
    shutil.copytree(os.path.join(ROOT, "tools", "bench_tasks", task, "repo"), repo)
    code, out = llm("verify", repo)
    check(f"verify {task}: {want}", f"VERIFY SUMMARY: {want}" in out and code == (0 if want == "PASS" else 1), out)
code, out = llm("verify", os.path.join(tmp, "contract"))
check("verify: nothing to build passes", "nothing to build" in out and code == 0, out)

print(f"\n{fails} failure(s)")
sys.exit(1 if fails else 0)
