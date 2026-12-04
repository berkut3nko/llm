"""Tests of `llm fetch`: SHA-256, file patterns, and (with --net) a real download that is stopped and resumed.

python -I tools/test_native_fetch.py [--net]
"""
import hashlib
import json
import os
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LLM = os.path.join(ROOT, "native", "build", "dev", "llm.exe" if os.name == "nt" else "llm")
FAILS = []

# A small LFS file (362 MB) for the network test.
NET_REPO = "incoai/Qwen3.8-Flash-Next-DFlash2-GGUF"
NET_FILE = "Qwen3.8-Flash-Next-DFlash2-Q4_K_M.gguf"


def check(name, got, want):
    ok = got == want
    print(("ok   " if ok else "FAIL ") + name + ("" if ok else f": got {got!r}, want {want!r}"))
    if not ok:
        FAILS.append(name)


class Native:
    def __init__(self):
        self.p = subprocess.Popen([LLM, "lineedit-test"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
                                  encoding="utf-8")

    def ask(self, req):
        self.p.stdin.write(json.dumps(req) + "\n")
        self.p.stdin.flush()
        return json.loads(self.p.stdout.readline())

    def close(self):
        self.p.stdin.close()
        self.p.wait(10)


def test_sha256(n):
    for s in ("", "abc", "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
              "x" * 55, "x" * 56, "x" * 63, "x" * 64, "x" * 65, "é中"):
        check(f"sha256 of {len(s)} chars", n.ask({"op": "sha256", "s": s})["r"],
              hashlib.sha256(s.encode("utf-8")).hexdigest())
    check("sha256 of a million a, in pieces of 7", n.ask({"op": "sha256", "s": "a" * 1000, "repeat": 1000, "piece": 7})["r"],
          "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0")


def test_glob(n):
    cases = [("IQ3_XXS/*.gguf", "IQ3_XXS/a-00001-of-00002.gguf", True),
             ("IQ3_XXS/*.gguf", "IQ3_XXS/sub/a.gguf", False),
             ("*.gguf", "IQ3_XXS/a.gguf", False),
             ("mmproj-*-BF16.gguf", "mmproj-Qwen-BF16.gguf", True),
             ("mmproj-*-BF16.gguf", "mmproj-Qwen-F16.gguf", False),
             ("a?c", "abc", True), ("a?c", "a/c", False),
             ("exact.txt", "exact.txt", True), ("exact.txt", "exact.txt2", False), ("*", "", True)]
    for p, s, want in cases:
        check(f"glob {p} ~ {s}", n.ask({"op": "glob", "p": p, "s": s})["r"], want)


def test_git_permissions(n):
    cases = [("git fetch --all", ["network"]), ("git -C engine fetch origin", ["network"]),
             ("git pull --ff-only", ["network"]), ("git -C engine pull --ff-only origin main", ["network"]),
             ("git pull", ["git_history"]), ("git pull --rebase", ["git_history"]),
             ("git pull --ff-only --rebase", ["git_history"]), ("git status", [])]
    for cmd, want in cases:
        check(f"classify {cmd}", n.ask({"op": "classify", "cmd": cmd})["r"], want)


def run(*args, timeout=60, env=None):
    p = subprocess.run([LLM, "fetch", *args], capture_output=True, text=True, encoding="utf-8", errors="replace",
                       timeout=timeout, env=env)
    return p.returncode, p.stdout + p.stderr


def test_cli():
    code, out = run("--list")
    check("--list names the default model", (code, "qwen3.8-flash-next" in out), (0, True))
    code, out = run("no-such-model")
    check("unknown name", (code, "no known model" in out), (2, True))
    code, out = run("--bogus")
    check("unknown option shows usage", (code, "usage: llm fetch" in out), (2, True))


def test_net():
    with tempfile.TemporaryDirectory() as d:
        code, out = run(NET_REPO, "no-such-*.gguf", "--dir", d)
        check("pattern without a match", (code, "matches" in out), (1, True))
        code, out = run("nobody-xyz/no-such-repo-xyz", "*.gguf", "--dir", d)
        check("missing repository", code, 1)

        dest = os.path.join(d, "dflash-test", NET_FILE)
        p = subprocess.Popen([LLM, "fetch", NET_REPO, NET_FILE, "--as", "dflash-test", "--dir", d],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        part = dest + ".part"
        deadline = time.time() + 120
        while time.time() < deadline and (not os.path.exists(part) or os.path.getsize(part) < 20_000_000):
            time.sleep(0.5)
        p.kill()
        p.wait()
        size_cut = os.path.getsize(part) if os.path.exists(part) else 0
        check("a part file stays after a stop", size_cut > 0, True)
        code, out = run(NET_REPO, NET_FILE, "--as", "dflash-test", "--dir", d, timeout=1800)
        check("second run resumes the part", "resuming at" in out, True)
        check("download finished with the checksum", (code, "SHA-256 checked" in out, os.path.exists(dest)),
              (0, True, True))
        check("no part file left", os.path.exists(part), False)
        code, out = run(NET_REPO, NET_FILE, "--as", "dflash-test", "--dir", d)
        check("third run has it", (code, "have " in out), (0, True))
        with open(dest, "r+b") as f:  # one changed byte
            f.seek(1000)
            b = f.read(1)
            f.seek(1000)
            f.write(bytes([b[0] ^ 0xFF]))
        code, out = run(NET_REPO, NET_FILE, "--as", "dflash-test", "--dir", d, "--verify", timeout=1800)
        check("--verify finds the changed file and fetches it again",
              ("does not match" in out, code, "SHA-256 checked" in out), (True, 0, True))


if __name__ == "__main__":
    if not os.path.exists(LLM):
        sys.exit(f"build native llm first: {LLM}")
    n = Native()
    try:
        test_sha256(n)
        test_glob(n)
        test_git_permissions(n)
    finally:
        n.close()
    test_cli()
    if "--net" in sys.argv:
        test_net()
    print(f"\n{len(FAILS)} failure(s)" + (": " + ", ".join(FAILS) if FAILS else ""))
    sys.exit(1 if FAILS else 0)
