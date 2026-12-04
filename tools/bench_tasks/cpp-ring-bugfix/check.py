import os
import shutil
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import benchlib as B  # noqa: E402

work = sys.argv[1]
here = B.task_dir(__file__)
c = B.Checks()
c.ok(B.unchanged(work, __file__, "main.cpp"), "main.cpp unchanged")
tmp = tempfile.mkdtemp(prefix="bench-ring-")
try:
    exe = os.path.join(tmp, "ring.exe")
    ok, log = B.gxx([os.path.join(work, "main.cpp")], exe, cwd=work)
    if c.ok(ok, "main.cpp builds", log):
        code, out, err = B.run([exe], cwd=tmp, timeout=30)
        c.ok(code == 0, "visible self-test passes", out + err)
    exe2 = os.path.join(tmp, "hidden.exe")
    ok, log = B.gxx([os.path.join(here, "hidden_test.cpp")], exe2, cwd=work, extra=["-I", work])
    if c.ok(ok, "hidden test builds against ring.hpp", log):
        code, out, err = B.run([exe2], cwd=tmp, timeout=30)
        c.ok(code == 0, "hidden test passes", out + err)
finally:
    shutil.rmtree(tmp, ignore_errors=True)
c.done()
