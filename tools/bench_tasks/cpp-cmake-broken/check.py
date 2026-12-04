import os
import shutil
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import benchlib as B  # noqa: E402

work = sys.argv[1]
here = B.task_dir(__file__)
c = B.Checks()
c.ok(B.unchanged(work, __file__, "tests/test_inventory.cpp"), "tests/test_inventory.cpp unchanged")
c.ok(B.unchanged(work, __file__, "CMakePresets.json"), "CMakePresets.json unchanged")
ok, log = B.cmake_build_and_test(work)
c.ok(ok, "CMake build and ctest pass", log)
tmp = tempfile.mkdtemp(prefix="bench-inv-")
try:
    exe = os.path.join(tmp, "hidden.exe")
    src = [os.path.join(here, "hidden_test.cpp"), os.path.join(work, "src", "inventory.cpp"),
           os.path.join(work, "src", "report.cpp")]
    ok, log = B.gxx(src, exe, cwd=work, extra=["-I", os.path.join(work, "src")])
    if c.ok(ok, "hidden test builds", log):
        code, out, err = B.run([exe], cwd=tmp, timeout=30)
        c.ok(code == 0, "hidden test passes", out + err)
finally:
    shutil.rmtree(tmp, ignore_errors=True)
c.done()
