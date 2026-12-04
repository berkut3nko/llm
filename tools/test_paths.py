"""Self-test for harness/paths.py: python -I tools/test_paths.py"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "harness"))
import paths as P  # noqa: E402

WIN = r"C:\Users\oleks\Projects\llm"
WSL = r"\\wsl.localhost\archlinux\home\oleks\Shredborne"
cases = [
    (r"C:\Users\oleks\Projects\llm", WIN), ("C:/Users/oleks/Projects/llm", WIN), ("/c/Users/oleks/Projects/llm", WIN),
    ("/mnt/c/Users/oleks/Projects/llm", WIN), ('"C:/Users/oleks/Projects/llm/"', WIN), ("~/Projects/llm", WIN),
    (r"%USERPROFILE%\Projects\llm", WIN), ("/home/oleks/Shredborne", WSL), ("wsl:~/Shredborne", WSL),
    (r"\\wsl$\archlinux\home\oleks\Shredborne", WSL), ("//wsl.localhost/archlinux/home/oleks/Shredborne/", WSL),
]
fails = 0
for raw, want in cases:
    got = P.resolve(raw)
    ok = got.lower() == want.lower()
    fails += not ok
    print(f"{'ok ' if ok else 'BAD'} {raw:52} -> {got}  [{P.side(got)}]")
checks = [
    ("relative in wsl", P.resolve("src/../docs", WSL), WSL + r"\docs"),
    ("to_linux win", P.to_linux("C:/Users/oleks"), "/mnt/c/Users/oleks"),
    ("to_linux wsl", P.to_linux("wsl:~/Shredborne"), "/home/oleks/Shredborne"),
    ("pretty", P.pretty("/home/oleks/Shredborne"), "wsl:~/Shredborne"),
    ("translate", P.translate_args(["cmake", "-S", r"C:\x\y", "-B", "/mnt/c/b", "-DFOO=1"], "wsl"),
     ["cmake", "-S", "/mnt/c/x/y", "-B", "/mnt/c/b", "-DFOO=1"]),
]
for name, got, want in checks:
    ok = (got == want) if not isinstance(got, str) else got.lower() == want.lower()
    fails += not ok
    print(f"{'ok ' if ok else 'BAD'} {name:16} {got}")
print("git root wsl  :", P.find_repo_root("wsl:~/Shredborne"))
r = P.run("wsl:~/Shredborne", "git rev-parse --short HEAD")
print("run in wsl    :", r.returncode, r.stdout.strip(), r.stderr.strip()[:80])
r = P.run(WIN, "python --version")
print("run on win    :", r.returncode, r.stdout.strip())
for u in ["~", "C:/", "wsl:~", "/home", WIN]:
    print(f"unsafe {u:32} -> {P.is_unsafe_repo(u)}")
print("FAILURES:", fails)
sys.exit(1 if fails else 0)
