import ast
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import benchlib as B  # noqa: E402

work = sys.argv[1]
c = B.Checks()
c.ok(B.unchanged(work, __file__, "tests/test_shop.py"), "tests/test_shop.py unchanged")
ok, log = B.unittest_ok(work)
c.ok(ok, "unit tests pass", log)
defs = {}
for name in ("cart.py", "invoice.py", "report.py", "money.py"):
    src = B.read(work, os.path.join("shop", name))
    try:
        tree = ast.parse(src)
    except SyntaxError:
        tree = ast.parse("")
    defs[name] = {n.name for n in tree.body if isinstance(n, ast.FunctionDef)}
    if name != "money.py":
        c.ok("format_price" in src, f"shop/{name} uses format_price")
c.ok("format_price" in defs["money.py"], "shop/money.py defines format_price")
copies = [f"{m}:{f}" for m in ("cart.py", "invoice.py", "report.py")
          for f in defs[m] & {"_fmt", "format_price", "price_str"}]
c.ok(not copies, "the three private copies are gone", ", ".join(copies))
probe = ("from shop.money import format_price as f\n"
         "print([f(0), f(5), f(-50), f(123456789), f(100)])")
code, out, err = B.run([sys.executable, "-c", probe], cwd=work)
c.ok(out.strip() == "['$0.00', '$0.05', '-$0.50', '$1,234,567.89', '$1.00']", "format_price behaviour", out + err)
c.done()
