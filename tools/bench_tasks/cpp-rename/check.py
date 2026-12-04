import os
import re
import shutil
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import benchlib as B  # noqa: E402

work = sys.argv[1]
here = B.task_dir(__file__)
c = B.Checks()
old = re.compile(r"\blen2?\s*\(")
files = ["src/vec2.hpp", "src/vec2.cpp", "src/physics.cpp", "src/main.cpp", "tests/test_vec2.cpp", "README.md"]
left = [f for f in files if old.search(B.read(work, f))]
c.ok(not left, "no len( or len2( calls left", ", ".join(left))
c.ok("lengthSquared" in B.read(work, "README.md") and "length()" in B.read(work, "README.md"), "README uses the new names")
c.ok("std::strlen(name)" in B.read(work, "src/main.cpp"), "unrelated std::strlen call untouched")
c.ok("lengthSquared" in B.read(work, "tests/test_vec2.cpp"), "tests use the new names")
ok, log = B.cmake_build_and_test(work)
c.ok(ok, "CMake build and ctest pass", log)
tmp = tempfile.mkdtemp(prefix="bench-rename-")
try:
    exe = os.path.join(tmp, "hidden.exe")
    src = [os.path.join(here, "hidden_test.cpp"), os.path.join(work, "src", "vec2.cpp"),
           os.path.join(work, "src", "physics.cpp")]
    ok, log = B.gxx(src, exe, cwd=work, extra=["-I", os.path.join(work, "src")])
    if c.ok(ok, "hidden test builds (old names gone, new names present)", log):
        code, out, err = B.run([exe], cwd=tmp, timeout=30)
        c.ok(code == 0, "hidden test passes", out + err)
finally:
    shutil.rmtree(tmp, ignore_errors=True)
c.done()
