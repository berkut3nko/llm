import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import benchlib as B  # noqa: E402

work = sys.argv[1]
c = B.Checks()
distro, lin = B.wsl_split(work)
c.ok(bool(lin), "work folder is on the WSL share", work)
c.ok(B.unchanged(work, __file__, "tests/test_csvlite.py"), "tests/test_csvlite.py unchanged")
wsl = ["wsl.exe", "-d", distro, "--cd", lin, "-e"]
code, out, err = B.run(wsl + ["python3", "-m", "unittest", "discover", "-s", "tests", "-t", "."], timeout=120)
c.ok(code == 0, "visible unit tests pass in WSL", (out + err)[-800:])
probe = r'''
from csvlite import split_line as s, parse
cases = [
    s("") == [""],
    s(",") == ["", ""],
    s("a,,b") == ["a", "", "b"],
    s('"x,y",z') == ["x,y", "z"],
    s('""""') == ['"'],
    s('"a""b""c"') == ['a"b"c'],
    s(' a , b ') == [" a ", " b "],
    s("a;b", sep=";") == ["a", "b"],
    s('"",') == ["", ""],
    parse("a,b\n\n1,\n") == [["a", "b"], ["1", ""]],
]
print("".join("1" if x else "0" for x in cases))
'''
code, out, err = B.run(wsl + ["python3", "-c", probe], timeout=120)
bits = out.strip()
c.ok(code == 0 and bits and set(bits) == {"1"}, f"hidden cases ({bits.count('1')}/10)", err or bits)
c.done()
