import os
import shutil
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import benchlib as B  # noqa: E402

work = sys.argv[1]
c = B.Checks()
tmp = tempfile.mkdtemp(prefix="bench-todo-")
env = dict(os.environ, TODO_FILE=os.path.join(tmp, "t.json"))
todo = os.path.join(work, "todo.py")


def t(*args):
    return B.run([sys.executable, todo, *args], cwd=tmp, env=env)


try:
    c.ok(t("add", "alpha")[1].strip() == "added 1", "add still works")
    t("add", "beta")
    t("add", "gamma")
    code, out, err = t("done", "2")
    c.ok(code == 0 and out.strip() == "done 2", "done 2 prints 'done 2' and exits 0", out + err)
    code, out, _ = t("list")
    c.ok(out.splitlines() == ["[ ] 1 alpha", "[x] 2 beta", "[ ] 3 gamma"], "list shows all items", out)
    code, out, _ = t("list", "--pending")
    c.ok(code == 0 and out.splitlines() == ["[ ] 1 alpha", "[ ] 3 gamma"], "list --pending hides done items", out)
    code, out, err = t("done", "9")
    c.ok(code == 1 and "no item 9" in err and "no item" not in out, "unknown id: stderr message, exit 1", out + err)
    code, out, _ = t("done", "2")
    c.ok(code == 0, "done on a done item is not an error")
    code, out, _ = t("list", "--pending")
    c.ok(out.splitlines() == ["[ ] 1 alpha", "[ ] 3 gamma"], "state unchanged after a repeated done", out)
    readme = B.read(work, "README.md")
    c.ok("done" in readme and "--pending" in readme, "README usage mentions done and --pending")
finally:
    shutil.rmtree(tmp, ignore_errors=True)
c.done()
