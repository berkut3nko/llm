"""Helpers for the hidden check scripts of the agent benchmark (tools/agent_bench.py).

A check script runs as `python -I check.py WORKDIR`, prints one line per check and exits 0 only when all pass.
"""
import os
import shutil
import subprocess
import sys
import tempfile

NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


class Checks:
    def __init__(self):
        self.total = 0
        self.failed = []

    def ok(self, cond, what, detail=""):
        self.total += 1
        print(("ok   " if cond else "FAIL ") + what + ("" if cond or not detail else f"\n     {detail[:600]}"))
        if not cond:
            self.failed.append(what)
        return cond

    def done(self):
        print(f"{self.total - len(self.failed)}/{self.total} checks passed")
        sys.exit(1 if self.failed else 0)


def run(cmd, cwd=None, stdin="", timeout=180, env=None):
    """Run a command; never raises. Returns (exit code, stdout, stderr); exit -9 on timeout."""
    try:
        r = subprocess.run(cmd, cwd=cwd, input=stdin, capture_output=True, text=True, encoding="utf-8",
                           errors="replace", timeout=timeout, env=env, creationflags=NO_WINDOW)
        return r.returncode, r.stdout.replace("\r\n", "\n"), r.stderr.replace("\r\n", "\n")
    except subprocess.TimeoutExpired:
        return -9, "", f"timeout after {timeout}s"
    except OSError as ex:
        return -1, "", str(ex)


def task_dir(check_file):
    return os.path.dirname(os.path.abspath(check_file))


def unchanged(work, check_file, rel):
    """True when WORKDIR/rel has the same text as the task's original repo/rel (line endings ignored)."""
    def norm(p):
        with open(p, "rb") as f:
            return f.read().replace(b"\r\n", b"\n")
    a = os.path.join(work, rel)
    return os.path.isfile(a) and norm(a) == norm(os.path.join(task_dir(check_file), "repo", rel))


def read(work, rel):
    try:
        with open(os.path.join(work, rel), encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def gxx(sources, out, cwd, extra=()):
    """Compile with g++ -std=c++20. Returns (ok, compiler output)."""
    code, so, se = run(["g++", "-std=c++20", "-O1", *extra, *sources, "-o", out], cwd=cwd, timeout=300)
    return code == 0, (so + se)[-1500:]


def cmake_build_and_test(work):
    """Configure with Ninja + g++ in a scratch build folder, build, run ctest. Returns (ok, log)."""
    bd = tempfile.mkdtemp(prefix="bench-build-")
    try:
        steps = [["cmake", "-S", work, "-B", bd, "-G", "Ninja", "-DCMAKE_CXX_COMPILER=g++", "-DCMAKE_BUILD_TYPE=Debug"],
                 ["cmake", "--build", bd],
                 ["ctest", "--test-dir", bd, "--output-on-failure"]]
        log = ""
        for s in steps:
            code, so, se = run(s, timeout=600)
            log += f"$ {' '.join(s[:2])}\n{so}{se}"
            if code != 0:
                return False, log[-2000:]
        return True, log[-800:]
    finally:
        shutil.rmtree(bd, ignore_errors=True)


def scratch_copy(work):
    d = tempfile.mkdtemp(prefix="bench-copy-")
    dst = os.path.join(d, "w")
    shutil.copytree(work, dst, ignore=shutil.ignore_patterns(".git", "build", "__pycache__", ".scratch"))
    return d, dst


def wsl_split(path):
    """(distro, Linux path) for a \\\\wsl.localhost\\<distro>\\... or \\\\wsl$\\... path; ("", "") otherwise."""
    p = path.replace("\\", "/")
    for prefix in ("//wsl.localhost/", "//wsl$/"):
        if p.lower().startswith(prefix.lower()):
            distro, _, rest = p[len(prefix):].partition("/")
            return distro, "/" + rest
    return "", ""


def unittest_ok(work, start="tests", python=None):
    code, so, se = run([python or sys.executable, "-m", "unittest", "discover", "-s", start, "-t", "."], cwd=work)
    return code == 0, (so + se)[-1200:]
