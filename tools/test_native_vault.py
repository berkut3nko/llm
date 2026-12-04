"""Tests for `llm vault`: the review area of a project in an Obsidian vault, and search, read and note.

Every case uses a temporary vault and a temporary git repository; the user's own vault is never touched.

  python -I tools/test_native_vault.py
"""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# LLM_TEST_EXE: another build to test, for example while native/build/dev/llm.exe runs and cannot be replaced.
LLM = os.environ.get("LLM_TEST_EXE") or os.path.join(ROOT, "native", "build", "dev",
                                                    "llm.exe" if os.name == "nt" else "llm")
FAILS = []


def check(name, got, want):
    if got != want:
        FAILS.append(name)
        print(f"FAIL {name}: got {got!r}, want {want!r}")
    else:
        print(f"ok   {name}")


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def git(repo, *args):
    return subprocess.run(["git", "-C", repo, *args], capture_output=True, text=True, encoding="utf-8", check=True)


def commit(repo, rel, text, msg):
    write(os.path.join(repo, rel), text)
    git(repo, "add", "-A")
    git(repo, "commit", "-qm", msg)


def vault(*args, stdin=None, env_extra=None):
    env = dict(os.environ)
    env.pop("LLM_VAULT", None)
    env.update(env_extra or {})
    p = subprocess.run([LLM, "vault", *args], input=stdin, capture_output=True, text=True, encoding="utf-8",
                       errors="replace", env=env, timeout=60)
    return p.returncode, p.stdout + p.stderr


def test_sync(v, repo):
    git(repo, "init", "-q")
    git(repo, "config", "user.name", "t")
    git(repo, "config", "user.email", "t@t")
    commit(repo, "main.cpp", "int main(){return 0;}\n", "init")
    commit(repo, "a.cpp", "int a(){return 1;}\n", "auto: User Task #1")
    write(os.path.join(repo, ".llm-memory.md"), "# Memory\n- step one\n")
    code, out = vault("sync", repo, "--vault", v)
    name = os.path.basename(repo)
    base = os.path.join(v, "llm", name)
    check("sync exits 0", code, 0)
    check("sync reports 2 new commit notes", "2 new commit notes" in out, True)
    commits = sorted(os.listdir(os.path.join(base, "commits")))
    check("one note per commit", len(commits), 2)
    auto = [c for c in commits if "auto" in c]
    note = read(os.path.join(base, "commits", auto[0])) if auto else ""
    check("commit note has the diff and the source", ("```diff" in note, "+int a(){return 1;}" in note,
                                                       "source: auto-checkpoint" in note), (True, True, True))
    review_path = os.path.join(base, name + " review.md")
    review = read(review_path)
    items = [ln for ln in review.splitlines() if ln.startswith("- [ ] ")]
    check("review list has both commits, newest first", (len(items), "auto: User Task #1" in items[0]), (2, True))
    check("memory copy", "step one" in read(os.path.join(base, name + " memory.md")), True)
    check("working tree note shows the untracked memory file",
          ".llm-memory.md" in read(os.path.join(base, name + " working tree.md")), True)
    overview = read(os.path.join(base, name + ".md"))
    check("overview counts reviews", "| Reviewed | 0 of the last 2 commits" in overview, True)

    # The user ticks the newest commit and writes a note under it; a new commit then arrives.
    review = review.replace(items[0], "- [x]" + items[0][5:] + "\n  - looks fine, rename a() later", 1)
    write(review_path, review)
    commit(repo, "b.cpp", "int b(){return 2;}\n", "feat: add b")
    code, out = vault("sync", repo, "--vault", v)
    review = read(review_path)
    lines = review.splitlines()
    first = [i for i, ln in enumerate(lines) if ln.startswith("- [")]
    check("new commit goes on top", "feat: add b" in lines[first[0]], True)
    check("the tick survives", lines[first[1]].startswith("- [x]"), True)
    check("the note under the item survives", lines[first[1] + 1], "  - looks fine, rename a() later")
    check("sync counts the tick", "reviewed 1 of 3" in out, True)
    check("no commit note is written twice", len(os.listdir(os.path.join(base, "commits"))), 3)
    check("overview table escapes the link aliases", "\\|the review list]]" in read(os.path.join(base, name + ".md")),
          True)

    # Own lines of the user in the list: a column-0 item, a paragraph with a blank line, a sub-heading.
    review = read(review_path)
    item_b = [ln for ln in review.splitlines() if "feat: add b" in ln][0]
    own = "- [ ] my own follow-up\n\nA paragraph at column 0.\n### My heading"
    review = review.replace(item_b, item_b + "\n" + own, 1)
    write(review_path, review)
    vault("sync", repo, "--vault", v)
    after = read(review_path)
    check("own lines in the list survive a sync", own in after, True)
    vault("sync", repo, "--vault", v)
    check("a second sync changes nothing", read(review_path), after)

    # A renamed list heading keeps the ticks instead of starting a new list.
    write(review_path, after.replace("## Commits", "### Commits to review"))
    code, out = vault("sync", repo, "--vault", v)
    check("renamed heading: the tick still counts", "reviewed 1 of 3" in out, True)
    check("renamed heading: no second copy of the list", read(review_path).count("feat: add b"), 1)

    # An amended commit leaves the history: its unticked item goes, the ticked one stays.
    git(repo, "commit", "--amend", "-qm", "feat: add b (amended)")
    vault("sync", repo, "--vault", v)
    review = read(review_path)
    check("amended: the new commit is listed", "feat: add b (amended)" in review, True)
    check("amended: the old item keeps the user's lines under it", own in review, True)

    # The vault inside the repository is refused.
    os.makedirs(os.path.join(repo, "notes", ".obsidian"), exist_ok=True)
    code, out = vault("sync", repo, "--vault", os.path.join(repo, "notes"))
    check("vault inside the repository is refused", (code, "inside the repository" in out), (1, True))


def test_same_name(v, parent):
    a, b = os.path.join(parent, "x", "proj"), os.path.join(parent, "y", "proj")
    for r in (a, b):
        os.makedirs(r)
        git(r, "init", "-q")
        git(r, "config", "user.name", "t")
        git(r, "config", "user.email", "t@t")
        commit(r, "f.txt", r + "\n", "init " + r[-6:])
    vault("sync", a, "--vault", v)
    code, out = vault("sync", b, "--vault", v)
    folders = sorted(os.listdir(os.path.join(v, "llm")))
    check("two repositories of one name get two areas", len([f for f in folders if f.startswith("proj")]), 2)
    vault("sync", a, "--vault", v)
    check("the first keeps its area", read(os.path.join(v, "llm", "proj", "proj.md")).count(a.replace("\\", "\\\\")), 1)
    check("the second gets a hash suffix", any(f.startswith("proj ") for f in folders), True)
    dot = os.path.join(parent, ".dotfiles")
    os.makedirs(dot)
    git(dot, "init", "-q")
    git(dot, "config", "user.name", "t")
    git(dot, "config", "user.email", "t@t")
    commit(dot, "f.txt", "x\n", "init")
    vault("sync", dot, "--vault", v)
    check("a dot folder repository gets a visible area", os.path.isdir(os.path.join(v, "llm", "dotfiles")), True)


def test_notes(v):
    write(os.path.join(v, "Проєкти", "Дрон.md"), "# Дрон\nЗбірка рами та ПІД налаштування.\n")
    write(os.path.join(v, "daily", "2026-11-21.md"), "Talked about the drone frame and PID tuning.\n")
    write(os.path.join(v, "a", "Same.md"), "one\n")
    write(os.path.join(v, "b", "Same.md"), "two\n")
    write(os.path.join(v, ".obsidian", "hidden.md"), "drone frame\n")

    code, out = vault("search", "frame", "pid", "--vault", v)
    check("search finds every word, case ignored", ("daily/2026-11-21" in out, code), (True, 0))
    check("search skips .obsidian", "hidden" in out, False)
    code, out = vault("search", "під", "РАМИ", "--vault", v)
    check("search folds Cyrillic case", "Проєкти/Дрон" in out, True)
    code, out = vault("read", "[[Дрон#Збірка|alias]]", "--vault", v)
    check("read by wiki link", (code, "ПІД налаштування" in out), (0, True))
    code, out = vault("read", "Same", "--vault", v)
    check("read refuses an ambiguous name", (code, "a/Same" in out and "b/Same" in out), (1, True))
    code, out = vault("read", "b/Same", "--vault", v)
    check("read by path", "two" in out, True)

    code, out = vault("note", "llm/inbox/idea", "first line", "--vault", v)
    check("note writes", (code, read(os.path.join(v, "llm", "inbox", "idea.md"))), (0, "first line\n"))
    code, out = vault("note", "llm/inbox/idea", "again", "--vault", v)
    check("note refuses to overwrite", code, 1)
    code, out = vault("note", "llm/inbox/idea", "--append", "-", "--vault", v, stdin="second\n")
    check("note appends from stdin", read(os.path.join(v, "llm", "inbox", "idea.md")), "first line\n\nsecond\n")
    for bad in ("../outside", ".obsidian/x", os.path.join(v, "abs")):
        code, _ = vault("note", bad, "x", "--vault", v)
        check(f"note refuses {bad!r}", code, 1)
    check("nothing written outside the vault", os.path.exists(os.path.join(os.path.dirname(v), "outside.md")), False)
    code, _ = vault("note", "llm/inbox/Plan: vault", "x", "--vault", v)
    check("note refuses ':' (an NTFS stream)", code, 1)
    with tempfile.TemporaryDirectory() as outside:
        link = os.path.join(v, "linked")
        if os.name == "nt":
            made = subprocess.run(["cmd", "/c", "mklink", "/J", link, outside], capture_output=True).returncode == 0
        else:
            os.symlink(outside, link)
            made = True
        if made:
            code, out = vault("note", "linked/x", "t", "--vault", v)
            check("note refuses a path through a folder link", (code, os.listdir(outside)), (1, []))
            os.rmdir(link) if os.name == "nt" else os.unlink(link)


def test_paths_and_headings(v, parent):
    repo = os.path.join(parent, "proj2")
    os.makedirs(repo)
    git(repo, "init", "-q")
    git(repo, "config", "user.name", "t")
    git(repo, "config", "user.email", "t@t")
    commit(repo, "a.txt", "a\n", "first")
    commit(repo, "b.txt", "b\n", "second")
    vault("sync", repo, "--vault", v)
    for spelling, cwd in ((".", repo), (os.path.join("..", "proj2"), repo), (repo + os.sep, parent)):
        p = subprocess.run([LLM, "vault", "sync", spelling, "--vault", v], cwd=cwd, capture_output=True, text=True,
                           encoding="utf-8", errors="replace", env={**os.environ, "LLM_VAULT": ""})
        check(f"sync {spelling!r} uses the same area", "llm/proj2:" in p.stdout, True)
    check("one area for every spelling", sorted(f for f in os.listdir(os.path.join(v, "llm")) if "proj2" in f),
          ["proj2"])
    check("no 'untitled' area", os.path.exists(os.path.join(v, "llm", "untitled")), False)

    review_path = os.path.join(v, "llm", "proj2", "proj2 review.md")
    review = read(review_path)
    second = [ln for ln in review.splitlines() if "second" in ln and ln.startswith("- [ ]")][0]
    first = [ln for ln in review.splitlines() if " first" in ln and ln.startswith("- [ ]")][0]
    review = review.replace(second, second + "\n## Week 47", 1).replace(first, "- [x]" + first[5:], 1)
    write(review_path, review)
    code, out = vault("sync", repo, "--vault", v)
    review = read(review_path)
    items = [ln for ln in review.splitlines() if ln.startswith("- [") and " first]]" in ln]
    check("a heading between items keeps the items below it", (len(items), "reviewed 1 of 2" in out), (1, True))
    check("the heading stays", "## Week 47" in review, True)


def test_bare_name(v):
    with tempfile.TemporaryDirectory() as cwd:
        os.makedirs(os.path.join(cwd, "Notes"))
        p = subprocess.run([LLM, "vault", "show", "--vault", "Notes"], cwd=cwd, capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        check("a bare name does not pick a folder of the current directory", p.returncode, 1)


def test_off(v):
    code, out = vault("search", "x", env_extra={"LLM_VAULT": "off"})
    check("LLM_VAULT=off disables", (code, "off" in out), (1, True))
    code, out = vault("search", "frame", env_extra={"LLM_VAULT": v})
    check("LLM_VAULT picks the vault", (code, "daily/2026-11-21" in out), (0, True))


if __name__ == "__main__":
    if not os.path.exists(LLM):
        sys.exit(f"build {LLM} first")
    with tempfile.TemporaryDirectory() as v, tempfile.TemporaryDirectory() as repo:
        test_sync(v, repo)
        test_notes(v)
        test_off(v)
        test_bare_name(v)
    with tempfile.TemporaryDirectory() as v, tempfile.TemporaryDirectory() as parent:
        test_same_name(v, parent)
        test_paths_and_headings(v, parent)
    print(f"\n{len(FAILS)} failure(s)")
    sys.exit(1 if FAILS else 0)
