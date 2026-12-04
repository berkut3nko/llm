"""Parity test: the native `llm map` / `llm slice` against the Python harness on real repositories.

    python -I tools/test_native_parity.py [REPO ...]

Each repository is mapped by both with a budget large enough to list every file, with and without a focus text,
and a sample of symbols is sliced by both. Differences are printed line by line."""
import difflib
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "harness"))
import context_tools  # noqa: E402

EXE = next((p for p in (os.path.join(ROOT, "native", "build", "dev", n) for n in ("llm.exe", "llm")) if os.path.isfile(p)),
           None)
fails = 0


def native(*args):
    r = subprocess.run([EXE, *args], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=600)
    return r.stdout.rstrip("\n")


def compare(name, py, nat):
    global fails
    if py == nat:
        print(f"ok   {name} ({len(py.splitlines())} lines)")
        return
    fails += 1
    diff = list(difflib.unified_diff(py.splitlines(), nat.splitlines(), "python", "native", lineterm="", n=0))
    print(f"FAIL {name}: {len(diff)} diff lines")
    for ln in diff[:30]:
        print("     " + ln)


def run(repo):
    repo = os.path.abspath(repo)
    tag = os.path.basename(repo)
    context_tools._REPO_MAP_CACHE.clear()
    py = context_tools.build_repo_map(repo, max_chars=400000)
    compare(f"{tag}: map", py, native("map", repo, "--max-chars", "400000"))
    focus = "fix the bug in main.cpp and Session update"
    compare(f"{tag}: map with focus", context_tools.build_repo_map(repo, max_chars=4500, focus=focus),
            native("map", repo, "--focus", focus))
    compare(f"{tag}: map 4500", context_tools.build_repo_map(repo, max_chars=4500), native("map", repo))
    # slice: the first symbols of the first code files, by name and by line range
    picked = 0
    for line in py.splitlines()[1:]:
        if not line.startswith("- ") or ": " not in line or picked >= 12:
            continue
        rel = line[2:line.index(" (L1-")]
        first = line.split(": ", 1)[1].split(", ")[0]
        sym = first.split("[L")[0]
        if not sym or sym.startswith("..."):
            continue
        compare(f"{tag}: slice {rel} {sym}", context_tools.slice_symbol(repo, rel, sym), native("slice", rel, sym, "--dir", repo))
        compare(f"{tag}: slice {rel} 1:5", context_tools.slice_symbol(repo, rel, "1:5"), native("slice", rel, "1:5", "--dir", repo))
        picked += 1


if not EXE:
    sys.exit("build native/ first")
repos = sys.argv[1:] or [ROOT, os.path.join(ROOT, "tools", "bench_tasks", "_fixtures", "tui-game")]
for r in repos:
    run(r)
print(f"\n{fails} failure(s)")
sys.exit(1 if fails else 0)
