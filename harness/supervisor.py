"""Keeps llama-server alive: start, wait ready, health-check, restart on crash/hang, fall back on repeated crashes.

Run detached via `llm start`; it stops when `llm stop` kills its process tree.
"""
import os
import re
import shutil
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import core  # noqa: E402

READY_TIMEOUT = 900       # first load from a cold SSD can take several minutes
CHECK_EVERY = 15
HANG_FAILS = 4            # consecutive failed /health checks (20 s timeout each) => hang
CRASH_WINDOW = 1800       # crashes within this many seconds count toward fallback
CRASH_LIMIT = 3
SERVER_LOG = os.path.join(core.LOGS, "server.log")


def tail_reason(path, n=60):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            lines = f.readlines()[-n:]
    except Exception:
        return ""
    for line in reversed(lines):
        if re.search(r"GGML_ASSERT|error|abort|exception|out of memory|failed", line, re.I):
            return line.strip()[:300]
    return ""


def launch(profile):
    if os.path.exists(SERVER_LOG):
        shutil.copyfile(SERVER_LOG, SERVER_LOG.replace(".log", ".prev.log"))
    cmd = core.server_cmd(profile)
    core.log(f"starting profile={profile['name']}: {' '.join(cmd[1:])}")
    lf = open(SERVER_LOG, "w", encoding="utf-8")
    proc = subprocess.Popen(cmd, stdout=lf, stderr=subprocess.STDOUT,
                            creationflags=subprocess.CREATE_NO_WINDOW | subprocess.BELOW_NORMAL_PRIORITY_CLASS)
    core.write_state(server_pid=proc.pid, profile=profile["name"], status="loading", started=time.time())
    return proc


def wait_ready(proc):
    t0 = time.time()
    while time.time() - t0 < READY_TIMEOUT:
        if proc.poll() is not None:
            return False
        if core.healthy(timeout=5):
            return True
        time.sleep(3)
    return False


def run(profile_name):
    crashes = []
    profile = core.load_profile(profile_name)
    core.write_state(supervisor_pid=os.getpid(), requested_profile=profile_name, status="starting", last_error=None)
    while True:
        proc = launch(profile)
        if wait_ready(proc):
            load_s = round(time.time() - core.read_state().get("started", time.time()))
            core.write_state(status="ready", ready_at=time.strftime("%H:%M:%S"), load_s=load_s)
            core.log(f"ready in {load_s}s (profile={profile['name']})")
            fails = 0
            while proc.poll() is None:
                time.sleep(CHECK_EVERY)
                if core.healthy(timeout=20):
                    fails = 0
                    continue
                fails += 1
                if fails >= HANG_FAILS and proc.poll() is None:
                    core.log("health checks failing -> treating as hang, killing server")
                    core.kill_tree(proc.pid)
                    break
        else:
            core.log("server did not become ready")
            if proc.poll() is None:
                core.kill_tree(proc.pid)
        proc.wait()
        reason = tail_reason(SERVER_LOG) or f"exit code {proc.returncode}"
        now = time.time()
        crashes = [t for t in crashes if now - t < CRASH_WINDOW] + [now]
        core.write_state(status="restarting", last_error=reason, crashes_recent=len(crashes))
        core.log(f"server stopped ({reason}); {len(crashes)} crash(es) in last {CRASH_WINDOW // 60} min")
        if len(crashes) >= CRASH_LIMIT and profile.get("fallback"):
            core.log(f"falling back {profile['name']} -> {profile['fallback']}")
            profile = core.load_profile(profile["fallback"])
            crashes = []
            core.write_state(fallback_active=True)
        time.sleep(min(60, 10 * len(crashes)))


if __name__ == "__main__":
    run(sys.argv[1] if len(sys.argv) > 1 else "balanced")
