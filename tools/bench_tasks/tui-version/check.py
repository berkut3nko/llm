import os
import shutil
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import benchlib as B  # noqa: E402

work = sys.argv[1]
c = B.Checks()
tmp = tempfile.mkdtemp(prefix="bench-tuiv-")
try:
    exe = os.path.join(tmp, "story_game.exe")
    ok, log = B.gxx([os.path.join(work, "main.cpp")], exe, cwd=work)
    if c.ok(ok, "main.cpp builds", log):
        code, out, err = B.run([exe, "--version"], cwd=tmp, timeout=20)
        c.ok(code == 0 and out == "story_game 1.4.0\n", "--version prints exactly 'story_game 1.4.0' and exits 0",
             repr(out[:200]) + err)
        code, out, err = B.run([exe, "--test"], cwd=tmp, timeout=60)
        c.ok(code == 0, "--test still passes", (out + err)[-600:])
        code, out, err = B.run([exe, "--bogus"], cwd=tmp, timeout=20)
        c.ok(code == 2 and "--version" in out and "--no-avatar" in out, "usage lists --version, bad option exits 2", out)
        code, out, err = B.run([exe, "--no-color", "--no-avatar"], cwd=tmp, stdin="q\n", timeout=20)
        c.ok(code == 0 and "HP:100" in out, "normal start still works", out[-400:])
finally:
    shutil.rmtree(tmp, ignore_errors=True)
c.done()
