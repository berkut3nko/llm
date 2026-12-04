import os
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import benchlib as B  # noqa: E402

# Each mutant breaks one docstring rule; good tests fail on it.
MUTANTS = {
    "accents dropped instead of removed": ('unicodedata.normalize("NFKD", title)', 'title'),
    "no strip at the edges": ('re.sub(r"[^a-z0-9]+", sep, s).strip(sep)', 're.sub(r"[^a-z0-9]+", sep, s)'),
    "cut splits words": ("        if sep in cut:\n            cut = cut[:cut.rfind(sep)]\n", ""),
    "empty slug allowed": ('raise ValueError("title has no letters or digits")', 'return s'),
    "sep ignored": ('re.sub(r"[^a-z0-9]+", sep, s)', 're.sub(r"[^a-z0-9]+", "-", s)'),
    "lower case missing": ('.decode("ascii").lower()', '.decode("ascii")'),
}

work = sys.argv[1]
c = B.Checks()
c.ok(B.unchanged(work, __file__, "slug.py"), "slug.py unchanged")
c.ok(os.path.isfile(os.path.join(work, "tests", "test_slug.py")), "tests/test_slug.py exists")
ok, log = B.unittest_ok(work)
c.ok(ok, "tests pass on the original slug.py", log)
orig = B.read(work, "slug.py").replace("\r\n", "\n")
killed = []
for name, (a, b) in MUTANTS.items():
    d, w = B.scratch_copy(work)
    try:
        with open(os.path.join(w, "slug.py"), "w", encoding="utf-8") as f:
            f.write(orig.replace(a, b, 1))
        if not B.unittest_ok(w)[0]:
            killed.append(name)
    finally:
        shutil.rmtree(d, ignore_errors=True)
missed = [m for m in MUTANTS if m not in killed]
c.ok(len(killed) >= 5, f"tests catch at least 5 of {len(MUTANTS)} broken versions ({len(killed)})",
     "missed: " + ", ".join(missed))
c.done()
