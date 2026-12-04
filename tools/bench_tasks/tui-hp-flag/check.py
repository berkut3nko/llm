import os
import shutil
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import benchlib as B  # noqa: E402

work = sys.argv[1]
c = B.Checks()
tmp = tempfile.mkdtemp(prefix="bench-tuih-")
try:
    exe = os.path.join(tmp, "story_game.exe")
    ok, log = B.gxx([os.path.join(work, "main.cpp")], exe, cwd=work)
    if c.ok(ok, "main.cpp builds", log):
        for hp in ("40", "1", "100"):
            code, out, err = B.run([exe, "--hp", hp, "--no-color", "--no-avatar"], cwd=tmp, stdin="q\n", timeout=20)
            c.ok(code == 0 and f"HP:{hp} " in out, f"--hp {hp} starts with {hp} HP", out[-300:])
        code, out, err = B.run([exe, "--no-color", "--hp", "40", "--no-avatar"], cwd=tmp, stdin="r\nq\n", timeout=20)
        c.ok(code == 0 and out.count("HP:40 ") >= 2 and "HP:100 " not in out, "a restart keeps the --hp value",
             out[-300:])
        for bad in (["--hp", "0"], ["--hp", "101"], ["--hp", "abc"], ["--hp"], ["--hp", "-5"]):
            code, out, err = B.run([exe, *bad, "--no-color"], cwd=tmp, stdin="q\n", timeout=20)
            c.ok(code == 2 and "--hp" in out and "usage" in out, f"{' '.join(bad)}: usage and exit 2", out[-300:])
        code, out, err = B.run([exe, "--no-color", "--no-avatar"], cwd=tmp, stdin="q\n", timeout=20)
        c.ok(code == 0 and "HP:100 " in out, "default start still has 100 HP", out[-300:])
        code, out, err = B.run([exe, "--test"], cwd=tmp, timeout=60)
        c.ok(code == 0, "--test still passes", (out + err)[-600:])
finally:
    shutil.rmtree(tmp, ignore_errors=True)
c.done()
