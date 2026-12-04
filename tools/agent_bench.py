"""Fixed task suite for the local worker: the same tasks, hidden checks, comparable numbers.

  python -I tools/agent_bench.py list
  python -I tools/agent_bench.py self-test [--tasks a,b]        each check must fail on the fixture, pass on the solution
  python -I tools/agent_bench.py run [--tasks a,b] [--repeat 2] [--label NAME] [--effort auto|low|medium|high]
                                     [--worker PATH-TO-llm]   native agent instead of the Claude Code worker
  python -I tools/agent_bench.py show logs/bench/<file>.jsonl [other.jsonl]   summary, or a comparison of two runs

Tasks live in tools/bench_tasks/<id>/: task.md (the brief), task.json, repo/ or a shared fixture, check.py and
optional hidden files. The worker gets a copy of the fixture in ~/.llm-bench (or ~/llm-bench inside WSL) and never
sees check.py or solution/. One result line per attempt goes to logs/bench/<time>-<label>.jsonl.
"""
import argparse
import json
import os
import re
import shutil
import statistics
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
TASKS = os.path.join(HERE, "bench_tasks")
OUT = os.path.join(ROOT, "logs", "bench")
AGENT = os.path.join(ROOT, "harness", "agent.py")
WIN_RUNS = os.path.join(os.path.expanduser("~"), ".llm-bench", "runs")
WSL_DISTRO = os.environ.get("BENCH_WSL_DISTRO", "archlinux")
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)

sys.path.insert(0, HERE)
import worker_stats  # noqa: E402


def load_tasks(only=None) -> list[dict]:
    out = []
    for tid in sorted(os.listdir(TASKS)):
        d = os.path.join(TASKS, tid)
        if tid.startswith("_") or not os.path.isfile(os.path.join(d, "task.json")):
            continue
        with open(os.path.join(d, "task.json"), encoding="utf-8") as f:
            t = json.load(f)
        t.update(id=tid, dir=d, fixture=os.path.join(TASKS, t["fixture"]) if t.get("fixture") else os.path.join(d, "repo"))
        out.append(t)
    if only:
        want = [x.strip() for x in only.split(",") if x.strip()]
        unknown = set(want) - {t["id"] for t in out}
        if unknown:
            sys.exit(f"unknown task(s): {', '.join(sorted(unknown))}; see `agent_bench.py list`")
        out = [t for t in out if t["id"] in want]
    return out


def sh(cmd, cwd=None, timeout=600, stdin=None):
    r = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace",
                       timeout=timeout, stdin=subprocess.DEVNULL if stdin is None else None, input=stdin,
                       creationflags=NO_WINDOW)
    return r.returncode, r.stdout + r.stderr


_wsl_home = None


def wsl_runs_root() -> str:
    """UNC path of ~/llm-bench/runs inside the WSL distro (created on first use)."""
    global _wsl_home
    if _wsl_home is None:
        code, out = sh(["wsl.exe", "-d", WSL_DISTRO, "-e", "sh", "-c", "mkdir -p ~/llm-bench/runs && echo $HOME"])
        home = out.strip().splitlines()[-1] if code == 0 and out.strip() else ""
        if not home.startswith("/"):
            sys.exit(f"cannot reach WSL distro {WSL_DISTRO}: {out[-300:]}")
        _wsl_home = home
    return f"\\\\wsl.localhost\\{WSL_DISTRO}" + _wsl_home.replace("/", "\\") + "\\llm-bench\\runs"


def git(work: str, wsl: bool, *args):
    ident = ["-c", "user.name=bench", "-c", "user.email=bench@localhost", "-c", "commit.gpgsign=false"]
    if wsl:
        lin = "/" + work.replace("\\", "/").split("/", 4)[4]
        return sh(["wsl.exe", "-d", WSL_DISTRO, "--cd", lin, "-e", "git", *ident, *args])
    return sh(["git", "-C", work, *ident, *args])


def prepare(task: dict, run_dir: str, name: str) -> str:
    """Copy the fixture to a fresh work folder with one git commit; return its path."""
    wsl = task.get("where") == "wsl"
    base = os.path.join(wsl_runs_root(), os.path.basename(run_dir)) if wsl else run_dir
    work = os.path.join(base, name)
    if os.path.exists(work):
        shutil.rmtree(work)
    # .llm-* are harness files (map cache, memory, state) that a run in the fixture folder can leave behind; a copied
    # one makes the work tree dirty at the first step, and then no checkpoint commit is made.
    shutil.copytree(task["fixture"], work, ignore=shutil.ignore_patterns("__pycache__", "build", ".llm-*"))
    for step in (["init", "-q", "-b", "main"], ["add", "-A"], ["commit", "-q", "-m", "fixture"]):
        code, out = git(work, wsl, *step)
        if code != 0:
            sys.exit(f"git {step[0]} failed in {work}: {out[-400:]}")
    return work


def check(task: dict, work: str) -> tuple[bool, str]:
    try:
        code, out = sh([sys.executable, "-I", os.path.join(task["dir"], "check.py"), work], timeout=900)
    except subprocess.TimeoutExpired:
        return False, "check timed out"
    return code == 0, out


def overlay(src: str, dst: str):
    for dp, _, files in os.walk(src):
        rel = os.path.relpath(dp, src)
        os.makedirs(os.path.join(dst, rel), exist_ok=True)
        for f in files:
            shutil.copyfile(os.path.join(dp, f), os.path.join(dst, rel, f))


def cmd_list(a):
    for t in load_tasks(a.tasks):
        print(f"{t['id']:20} {t.get('where', 'windows'):7} {t['title']}")


def cmd_self_test(a):
    run_dir = os.path.join(WIN_RUNS, time.strftime("%Y%m%d-%H%M%S") + "-selftest")
    bad = 0
    for t in load_tasks(a.tasks):
        work = prepare(t, run_dir, t["id"])
        before, log_b = check(t, work)
        sol = os.path.join(t["dir"], "solution")
        after, log_a = (False, "no solution/ folder")
        if os.path.isdir(sol):
            overlay(sol, work)
            after, log_a = check(t, work)
        ok = (not before) and after
        bad += not ok
        print(f"{'ok ' if ok else 'BAD'} {t['id']:20} fixture {'passes (should fail)' if before else 'fails'}, "
              f"solution {'passes' if after else 'fails (should pass)'}")
        if not ok:
            print("    " + (log_b if before else log_a).strip().replace("\n", "\n    ")[-1500:])
    print("SELF-TEST", "FAILED" if bad else "PASSED")
    sys.exit(1 if bad else 0)


def harness_state() -> dict:
    code, head = sh(["git", "-C", ROOT, "rev-parse", "--short", "HEAD"])
    _, dirty = sh(["git", "-C", ROOT, "status", "--porcelain", "--untracked-files=no", "--", "harness", "profiles"])
    try:
        with open(os.path.join(ROOT, "logs", "state.json"), encoding="utf-8") as f:
            state = json.load(f)
    except (OSError, ValueError):
        state = {}
    return {"commit": head.strip(), "harness_dirty": bool(dirty.strip()), "profile": state.get("profile"),
            "host": os.environ.get("COMPUTERNAME", ""), "platform": sys.platform}


NATIVE_SUMMARY = re.compile(r"^-- (.+?) after (\d+) turns, (\d+) tool calls \((\d+) failed\)", re.M)


def attempt(t: dict, run_dir: str, rep: int, effort: str, worker: str | None = None) -> dict:
    name = f"{t['id']}-r{rep}"
    work = prepare(t, run_dir, name)
    log_path = os.path.join(run_dir, name + ".log")
    eff = effort or t.get("effort", "auto")
    if worker:
        # The native agent has no "auto" effort; medium is what auto picks for these briefs.
        eff = "medium" if eff == "auto" else eff
        cmd = [worker, "agent", "--task-file", os.path.join(t["dir"], "task.md"), "--dir", work,
               "--max-turns", str(t.get("max_turns", 24)), "--effort", eff]
    else:
        cmd = [sys.executable, "-I", AGENT, "--task-file", os.path.join(t["dir"], "task.md"), "--dir", work,
               "--max-turns", str(t.get("max_turns", 24)), "--effort", eff, "--timeout-min",
               str(t.get("timeout_min", 30))]
    env = dict(os.environ, PYTHONIOENCODING="utf-8", NO_COLOR="1")
    t0 = time.time()
    with open(log_path, "w", encoding="utf-8") as log:
        try:
            p = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT, env=env,
                               timeout=t.get("timeout_min", 30) * 60 + 300, creationflags=NO_WINDOW)
            exit_code = p.returncode
        except subprocess.TimeoutExpired:
            exit_code = -9
    minutes = round((time.time() - t0) / 60, 2)
    with open(log_path, encoding="utf-8", errors="replace") as f:
        text = f.read()
    m = re.search(r"Full report: (.+\.json)", text)
    report = {}
    if m:
        try:
            with open(m.group(1).strip(), encoding="utf-8") as f:
                report = json.load(f)
        except (OSError, ValueError):
            pass
    native = NATIVE_SUMMARY.search(text) if worker else None
    if native:
        report = {"stop": native.group(1), "num_turns": int(native.group(2)), "effort": eff}
    sid = report.get("session_id")
    tpath = worker_stats.find_session(sid) if sid else None
    stats = worker_stats.session_stats(tpath) if tpath else {}
    passed, check_log = check(t, work)
    keep = ("turns", "out_tokens", "cut_off", "think_share", "tool_calls", "failed", "failed_by_origin",
            "failed_by_kind", "read_to_edit", "result_kchars", "max_context_tokens")
    return {"kind": "attempt", "task": t["id"], "rep": rep, "passed": passed, "minutes": minutes,
            "worker_exit": exit_code, "effort": report.get("effort", eff), "num_turns": report.get("num_turns"),
            "session_id": sid, "work": work, "log": log_path,
            "check_tail": check_log.strip().splitlines()[-1:] if check_log.strip() else [],
            "check_failed": [ln[5:] for ln in check_log.splitlines() if ln.startswith("FAIL ")],
            "stop": report.get("stop"),
            **{k: stats.get(k) for k in keep},
            **({"tool_calls": int(native.group(3)), "failed": int(native.group(4))} if native else {})}


def cmd_run(a):
    tasks = load_tasks(a.tasks)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    run_dir = os.path.join(WIN_RUNS, f"{stamp}-{a.label}")
    os.makedirs(run_dir, exist_ok=True)
    os.makedirs(OUT, exist_ok=True)
    out_path = os.path.join(OUT, f"{stamp}-{a.label}.jsonl")
    meta = {"kind": "meta", "label": a.label, "started": stamp, "tasks": [t["id"] for t in tasks],
            "repeat": a.repeat, "effort": a.effort or "per task", "worker": a.worker or "claude-code",
            **harness_state()}
    with open(out_path, "w", encoding="utf-8") as f:
        f.write(json.dumps(meta) + "\n")
    print(f"bench {a.label}: {len(tasks)} tasks x {a.repeat} -> {out_path}", flush=True)
    for rep in range(1, a.repeat + 1):
        for t in tasks:
            r = attempt(t, run_dir, rep, a.effort, a.worker)
            with open(out_path, "a", encoding="utf-8") as f:
                f.write(json.dumps(r) + "\n")
            print(f"{'PASS' if r['passed'] else 'FAIL'} {t['id']:20} r{rep} {r['minutes']:6.1f} min "
                  f"turns={r['num_turns']} exit={r['worker_exit']} {'; '.join(r['check_failed'])[:120]}", flush=True)
    show([out_path])


def read_run(path: str) -> tuple[dict, list[dict]]:
    meta, rows = {}, []
    with open(path, encoding="utf-8") as f:
        for line in f:
            d = json.loads(line)
            if d.get("kind") == "meta":
                meta = d
            else:
                rows.append(d)
    return meta, rows


def summary(rows: list[dict]) -> dict:
    origin = {}
    for r in rows:
        for k, n in (r.get("failed_by_origin") or {}).items():
            origin[k] = origin.get(k, 0) + n
    calls = sum(r.get("tool_calls") or 0 for r in rows)
    tok = sum(r.get("out_tokens") or 0 for r in rows) or 1
    return {
        "attempts": len(rows), "passed": sum(r["passed"] for r in rows),
        "minutes_total": round(sum(r["minutes"] for r in rows), 1),
        "minutes_median": round(statistics.median([r["minutes"] for r in rows]), 1) if rows else 0,
        "turns_median": statistics.median([r.get("num_turns") or 0 for r in rows]) if rows else 0,
        "think_share": round(sum((r.get("think_share") or 0) * (r.get("out_tokens") or 0) for r in rows) / tok, 2),
        "failed_calls_pct": round(100 * sum(r.get("failed") or 0 for r in rows) / calls, 1) if calls else 0,
        "failed_by_origin": origin,
    }


COMPARED_SETTINGS = ("worker", "profile", "host", "platform", "effort", "repeat")


def show(paths: list[str]):
    runs = [read_run(p) for p in paths]
    if len(runs) > 1:
        for key in COMPARED_SETTINGS:
            vals = [m.get(key) for m, _ in runs]
            if len(set(map(str, vals))) > 1:
                print(f"warning: the runs differ in {key} ({', '.join(map(str, vals))}); "
                      "a difference in results may come from that, not from the harness")
    tasks = sorted({r["task"] for _, rows in runs for r in rows})
    head = "task".ljust(20) + "".join(f"  {(m.get('label') or '?')[:18]:>18}" for m, _ in runs)
    print("\n" + head)
    for tid in tasks:
        cells = []
        for _, rows in runs:
            rs = [r for r in rows if r["task"] == tid]
            if rs:
                cells.append(f"{sum(r['passed'] for r in rs)}/{len(rs)} {statistics.mean(r['minutes'] for r in rs):5.1f}m")
            else:
                cells.append("-")
        print(tid.ljust(20) + "".join(f"  {c:>18}" for c in cells))
    for m, rows in runs:
        s = summary(rows)
        print(f"\n{m.get('label')} ({m.get('commit')}{', harness dirty' if m.get('harness_dirty') else ''}, "
              f"profile {m.get('profile')}): {s['passed']}/{s['attempts']} passed, {s['minutes_total']} min total, "
              f"median {s['minutes_median']} min and {s['turns_median']} turns per task, thinking {s['think_share']:.0%}, "
              f"failed calls {s['failed_calls_pct']}% {s['failed_by_origin']}")


def main(argv):
    ap = argparse.ArgumentParser(prog="agent_bench")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("list")
    p.add_argument("--tasks")
    p.set_defaults(fn=cmd_list)
    p = sub.add_parser("self-test")
    p.add_argument("--tasks")
    p.set_defaults(fn=cmd_self_test)
    p = sub.add_parser("run")
    p.add_argument("--tasks")
    p.add_argument("--repeat", type=int, default=2)
    p.add_argument("--label", default="run")
    p.add_argument("--effort", choices=["auto", "low", "medium", "high"])
    p.add_argument("--worker", help="path of a native llm executable: run `llm agent` instead of the Claude Code worker")
    p.set_defaults(fn=cmd_run)
    p = sub.add_parser("show")
    p.add_argument("files", nargs="+")
    p.set_defaults(fn=lambda a: show(a.files))
    a = ap.parse_args(argv)
    a.fn(a)


if __name__ == "__main__":
    main(sys.argv[1:])
