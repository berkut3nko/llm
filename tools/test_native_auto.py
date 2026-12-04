"""Tests for the native auto mode: goals and backlog notes, run records and the daily note.

Every test uses a temporary vault and a temporary home folder. LLM_VAULT=off is set in each environment, so a command
without --vault cannot reach the user's own Obsidian vault.

  python -I tools/test_native_auto.py
"""
import datetime
import json
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import test_native_tui as tt  # noqa: E402  (its helpers: new_repo, git, call, say, run_tui)

LLM = tt.LLM
FAILS = []


def check(name, got, want):
    if got != want:
        FAILS.append(name)
        print(f"FAIL {name}: got {got!r}, want {want!r}")
    else:
        print(f"ok   {name}")


def env_for(home, extra=None):
    env = tt.env_with_compiler()
    env.update({"USERPROFILE": home, "HOME": home, "XDG_STATE_HOME": os.path.join(home, "state"),
                "XDG_CONFIG_HOME": os.path.join(home, "config"), "NO_COLOR": "1", "LLM_VAULT": "off"})
    env.update(extra or {})
    return env


def auto(home, vault, *args, cwd=None, extra=None):
    p = subprocess.run([LLM, "auto", *args, "--vault", vault], capture_output=True, text=True, encoding="utf-8",
                       errors="replace", env=env_for(home, extra), cwd=cwd, timeout=120)
    return p.returncode, p.stdout + p.stderr


def runs_file(home):
    return (os.path.join(home, ".llm", "state", "auto", "runs.jsonl") if os.name == "nt"
            else os.path.join(home, "state", "llm", "auto", "runs.jsonl"))


def read_runs(home):
    if not os.path.exists(runs_file(home)):
        return []
    return [json.loads(ln) for ln in open(runs_file(home), encoding="utf-8") if ln.strip()]


def project_dir(vault, repo):
    return os.path.join(vault, "llm", os.path.basename(repo))


def backlog_path(vault, repo):
    name = os.path.basename(repo)
    return os.path.join(project_dir(vault, repo), f"{name} backlog.md")


def read_bytes(path):
    with open(path, "rb") as f:
        return f.read()


def write_bytes(path, data):
    with open(path, "wb") as f:
        f.write(data)


def read(path):
    return read_bytes(path).decode("utf-8")


def today():
    return datetime.date.today().isoformat()


def item_block(n, title, state="ready", check="true", extra=()):
    lines = [f"- [{'x' if state == 'done' else ' '}] B-{n:04d} {title}", f"  - state: {state}"]
    if check:
        lines.append(f"  - check: `{check}`")
    lines += ["  - source: user", "  - tries: 0", *extra, ""]
    return "\n".join(lines)


def backlog_text(name, blocks):
    return (f"---\ntags: [llm/backlog]\n---\n# {name} backlog\n\nIntro.\n\n## Items\n\n" + "\n".join(blocks) +
            "\n## Notes\n\nMine.\n")


class Setup:
    """A repository, a vault and a home, with `llm auto add` done."""

    def __init__(self):
        self.tmp = [tempfile.TemporaryDirectory() for _ in range(3)]
        self.repo, self.vault, self.home = (t.name for t in self.tmp)
        tt.new_repo(self.repo, {"main.cpp": "int main(){return 0;}\n"})
        self.name = os.path.basename(self.repo)
        code, out = self.run("add", self.repo)
        assert code == 0, out

    def run(self, *args, **kw):
        return auto(self.home, self.vault, *args, **kw)

    @property
    def backlog(self):
        return backlog_path(self.vault, self.repo)

    def daily_path(self, date=None):
        return os.path.join(self.vault, "llm", "daily", (date or today()) + ".md")

    def close(self):
        for t in self.tmp:
            t.cleanup()


def test_add():
    s = Setup()
    try:
        goals = os.path.join(project_dir(s.vault, s.repo), f"{s.name} goals.md")
        check("add: both notes exist", (os.path.exists(goals), os.path.exists(s.backlog)), (True, True))
        before = (read_bytes(goals), read_bytes(s.backlog))
        text = read(goals)
        check("add: the goals note names the repository and the defaults",
              ("auto: on" in text, "approve: ask" in text, "daily_turns: 400" in text, "## Never" in text),
              (True,) * 4)
        code, out = s.run("add", s.repo, "--priority", "1")
        check("add: a second add succeeds", code, 0)
        check("add: a second add changes neither note", (read_bytes(goals), read_bytes(s.backlog)), before)
        code, out = s.run("list")
        check("list: one project, on, priority 5, no items", (s.name in out, "on" in out, "priority 5" in out), (True,) * 3)
        code, out = s.run("backlog", s.repo)
        check("backlog: empty", out.strip(), "no items")
    finally:
        s.close()


def test_roundtrip():
    s = Setup()
    try:
        name = s.name
        text = (f"---\ntags: [llm/backlog]\n---\n# {name} backlog\n\nIntro text before the list.\n\n## Items\n\n"
                "Text between the heading and the first item.\n\n"
                "- [ ] B-0001 First item\n  - state: ready\n  - check: `true`\n  - source: user\n  - tries: 0\n"
                "  my own note under the first item\n  - foo: bar\n\n"
                "### Later\n\n"
                "- [x] B-0002 Second item\r\n  - state: done\r\n  - check: `true`\n  - source: user\n  - tries: 1\n"
                "  - done: 2026-11-21 commit a1b2c3d4e5\n\n"
                "## Notes\n\nMy notes, `- [ ] B-0099 not an item`\n")
        write_bytes(s.backlog, text.encode("utf-8"))
        code, out = s.run("backlog", s.repo)
        check("roundtrip: both items are read", ("B-0001  ready" in out, "B-0002  done" in out), (True, True))
        check("roundtrip: a read without a change keeps every byte", read_bytes(s.backlog), text.encode("utf-8"))
        code, out = s.run("item", s.repo, "Third item", "--check", "echo ok")
        after = read(s.backlog)
        check("roundtrip: an added item gets the next ID (the notes name B-0099)", "B-0100" in out, True)
        check("roundtrip: the lines before and after the new item are unchanged",
              (after.startswith(text[:text.index("## Notes")].rstrip("\n")), after.endswith("## Notes\n\nMy notes, `- [ ] B-0099 not an item`\n"),
               "  my own note under the first item\n  - foo: bar\n" in after, "### Later" in after), (True,) * 4)
        check("roundtrip: the notes below the list keep their place", after.index("B-0100") < after.index("## Notes"), True)
        check("roundtrip: the crlf lines keep their ends", "  - state: done\r\n" in after, True)
    finally:
        s.close()


def test_user_items():
    s = Setup()
    try:
        text = backlog_text(s.name, [
            item_block(4, "Existing"),
            "- [ ] Add a pause menu\n  - check: `ctest -R pause`\n",
            "- [ ] Write the docs\n",
        ])
        write_bytes(s.backlog, text.encode("utf-8"))
        code, out = s.run("backlog", s.repo)
        check("user items: the next IDs", ("B-0005  ready" in out, "B-0006  proposed" in out), (True, True))
        check("user items: the file got the IDs and the source", read(s.backlog).count("  - source: user"), 3)
        code, out = s.run("backlog", s.repo)
        check("user items: the IDs stay", ("B-0005" in out, "B-0006" in out, "B-0007" not in out), (True, True, True))
    finally:
        s.close()


def test_ticks():
    s = Setup()
    try:
        write_bytes(s.backlog, backlog_text(s.name, [item_block(1, "One"), item_block(2, "Two", "done")]).encode("utf-8"))
        text = read(s.backlog).replace("- [ ] B-0001", "- [x] B-0001").replace("- [x] B-0002", "- [ ] B-0002")
        write_bytes(s.backlog, text.encode("utf-8"))
        code, out = s.run("backlog", s.repo)
        check("ticks: a ticked item is done, a cleared item is ready", ("B-0001  done" in out, "B-0002  ready" in out), (True, True))
        check("ticks: the cleared item has no tries left", "B-0002  ready  tries 0" in out, True)
        check("ticks: the file agrees", ("- [x] B-0001" in read(s.backlog), "- [ ] B-0002" in read(s.backlog)), (True, True))
    finally:
        s.close()


def test_two_writers():
    s = Setup()
    try:
        for rnd in range(10):
            procs = [subprocess.Popen([LLM, "auto", "item", s.repo, f"Item {rnd}-{k}", "--check", "true", "--vault", s.vault],
                                      stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8",
                                      env=env_for(s.home)) for k in range(2)]
            for p in procs:
                p.communicate(timeout=120)
        code, out = s.run("backlog", s.repo)
        lines = [ln for ln in out.splitlines() if ln.startswith("B-")]
        ids = [ln.split()[0] for ln in lines]
        check("two writers: all 20 items are there", len(lines), 20)
        check("two writers: every ID is different", len(set(ids)), 20)
    finally:
        s.close()


def test_cyrillic():
    s = Setup()
    try:
        title = "Додати меню паузи"
        code, out = s.run("item", s.repo, title, "--check", "true")
        check("cyrillic: the item is added", code, 0)
        check("cyrillic: the title is in the file as UTF-8", f"B-0001 {title}\n" in read(s.backlog), True)
        code, out = s.run("backlog", s.repo)
        check("cyrillic: the title is listed", title in out, True)
    finally:
        s.close()


def test_run_record_and_daily():
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as home, tempfile.TemporaryDirectory() as vault:
        tt.new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        before = tt.git(d, "rev-parse", "HEAD").stdout.strip()
        answers = [tt.call(1, "Write", {"file_path": "feature.cpp", "content": "int feature(){return 1;}\n"}),
                   tt.say("Added feature.cpp.")]
        code, out = tt.run_tui(d, home, answers, ["/effort medium", "add a feature file"], env_extra={"LLM_VAULT": vault})
        check("record: the tui exits 0", code, 0)
        recs = read_runs(home)
        check("record: one task, one record", len(recs), 1)
        r = recs[0] if recs else {}
        after = tt.git(d, "rev-parse", "HEAD").stdout.strip()
        check("record: source, outcome and title", (r.get("source"), r.get("outcome"), r.get("title")),
              ("tui", "finished", "User Task #1"))
        check("record: head before and after", (r.get("head_before"), r.get("head_after")), (before, after))
        check("record: turns and project", (r.get("turns", 0) >= 2, r.get("project")), (True, os.path.basename(d)))
        check("record: the report", "Added feature.cpp." in r.get("report", ""), True)
        if tt.HAVE_CXX:
            check("record: verify passed", r.get("verify"), "pass")
        code, out = auto(home, vault, "daily")
        check("daily: the command succeeds", code, 0)
        note = read(os.path.join(vault, "llm", "daily", today() + ".md"))
        name = os.path.basename(d)
        check("daily: the task is under your tasks today", f"- {name}: 1 task in the TUI, 1 finished." in note, True)
        check("daily: the numbers table has the project", f"| {name} | 1 |" in note, True)


def blocked(n, title, question, options="a) write a new test | b) drop the item", check="true"):
    return item_block(n, title, "blocked", check, [f"  - question: {question}", f"  - options: {options}"]).replace(
        "  - tries: 0", "  - tries: 3")


def test_questions():
    s = Setup()
    try:
        write_bytes(s.backlog, backlog_text(s.name, [blocked(5, "Fix the camera shake", "Q-0005-1 Which test covers the shake?")]).encode("utf-8"))
        code, out = s.run("daily")
        note = read(s.daily_path())
        check("questions: the question is shown with its options",
              (f"### Q-0005-1 {s.name} B-0005 Fix the camera shake" in note, "Which test covers the shake?" in note,
               "- [ ] a) write a new test" in note, "- [ ] b) drop the item" in note, "## Questions (1)" in note), (True,) * 5)
        # the user ticks a and types a line
        typed = note.replace("- [ ] a) write a new test", "- [x] a) write a new test").replace("answer:", "answer: the test is `camera`")
        write_bytes(s.daily_path(), typed.encode("utf-8"))
        code, out = s.run("daily")
        check("questions: the answer is applied", "B-0005" in out and "ready" in out, True)
        items = read(s.backlog)
        check("questions: the item has the answer, no question and is ready",
              (f"  - answer: {today()}: write a new test; the test is `camera`" in items, "question:" not in items,
               "  - state: ready" in items, "  - tries: 0" in items), (True,) * 4)
        check("questions: the new note has no question", "### Q-0005-1" not in read(s.daily_path()), True)
    finally:
        s.close()


def test_drop_and_check_answer():
    s = Setup()
    try:
        write_bytes(s.backlog, backlog_text(s.name, [
            blocked(1, "Drop me", "Q-0001-1 Keep it?"),
            item_block(2, "Needs a check", "blocked", "", ["  - question: Q-0002-1 Give a check command."]),
        ]).encode("utf-8"))
        s.run("daily")
        note = read(s.daily_path())
        note = note.replace("- [ ] b) drop the item", "- [x] b) drop the item")
        note = note.replace("### Q-0002-1", "### Q-0002-1", 1)
        head, tail = note.split("### Q-0002-1", 1)
        tail = tail.replace("answer:", "answer: run `python check.py`", 1)
        write_bytes(s.daily_path(), (head + "### Q-0002-1" + tail).encode("utf-8"))
        s.run("answers")
        items = read(s.backlog)
        b1 = items[items.index("B-0001"):items.index("B-0002")]
        b2 = items[items.index("B-0002"):]
        check("answers: a drop answer drops the item", "  - state: dropped" in b1, True)
        check("answers: a check in backticks becomes the check", ("  - check: `python check.py`" in b2, "  - state: ready" in b2), (True, True))
    finally:
        s.close()


def test_proposals():
    s = Setup()
    try:
        prop = item_block(8, "Cover the tile loader", "proposed", "ctest -R tile", ["  - why: no test"])
        write_bytes(s.backlog, backlog_text(s.name, [prop]).encode("utf-8"))
        s.run("daily")
        note = read(s.daily_path())
        line = f"- [ ] {s.name} B-0008 Cover the tile loader (check: `ctest -R tile`)"
        check("proposals: the item is listed", ("## Proposed items (1)" in note, line in note), (True, True))
        write_bytes(s.daily_path(), note.replace(line, line.replace("- [ ]", "- [x]")).encode("utf-8"))
        code, out = s.run("answers")
        check("proposals: a tick makes the item ready", "  - state: ready" in read(s.backlog), True)
        s.run("daily")
        check("proposals: the accepted item leaves the list", "## Proposed items" not in read(s.daily_path()), True)
    finally:
        s.close()


def test_no_check_asks():
    s = Setup()
    try:
        s.run("item", s.repo, "Something vague")
        s.run("daily")
        note = read(s.daily_path())
        check("no check: the note asks for one", "### Q-0001-1" in note and "no check command" in note, True)
        check("no check: the item is blocked", "  - state: blocked" in read(s.backlog), True)
    finally:
        s.close()


def test_rewrite_keeps_input():
    s = Setup()
    try:
        old = (datetime.date.today() - datetime.timedelta(days=8)).isoformat()
        write_bytes(s.backlog, backlog_text(s.name, [blocked(3, "Old question", "Q-0003-1 Which one?")]).encode("utf-8"))
        s.run("daily", "--date", old)
        path = s.daily_path(old)
        write_bytes(path, read(path).replace("answer:", "answer: half an answer").encode("utf-8"))
        s.run("daily", "--date", old)
        again = read(path)
        check("rewrite: the typed answer stays under its question", "answer: half an answer" in again, True)
        check("rewrite: the item was not touched (the note is too old)", "question: Q-0003-1" in read(s.backlog), True)
    finally:
        s.close()


def test_many_questions():
    s = Setup()
    try:
        blocks = [blocked(n, f"Item {n}", f"Q-{n:04d}-1 Question {n}?") for n in range(1, 8)]
        write_bytes(s.backlog, backlog_text(s.name, blocks).encode("utf-8"))
        s.run("daily")
        note = read(s.daily_path())
        check("many: the heading counts all 7", "## Questions (7)" in note, True)
        check("many: 5 are shown", note.count("### Q-"), 5)
        check("many: the rest is counted", "2 more questions wait." in note, True)
    finally:
        s.close()


def test_off_vault_is_not_touched():
    with tempfile.TemporaryDirectory() as home, tempfile.TemporaryDirectory() as cwd:
        p = subprocess.run([LLM, "auto", "list"], capture_output=True, text=True, encoding="utf-8", errors="replace",
                           env=env_for(home), cwd=cwd, timeout=60)
        check("off: no vault, exit 1 and the reason", (p.returncode, "vault access is off" in p.stderr), (1, True))
        check("off: nothing was created", os.listdir(cwd), [])

def test_list_ends_at_a_heading():
    s = Setup()
    try:
        text = backlog_text(s.name, [item_block(1, "One")]).replace(
            "Mine.\n", "Mine.\n\n- [ ] call the dentist\n- [ ] B-0042 an old item in my notes\n")
        write_bytes(s.backlog, text.encode("utf-8"))
        code, out = s.run("backlog", s.repo)
        check("heading: only the item above the heading is listed", [ln.split()[0] for ln in out.splitlines()], ["B-0001"])
        check("heading: the checklist below it is kept as it is", read_bytes(s.backlog), text.encode("utf-8"))
        s.run("item", s.repo, "Two", "--check", "true")
        code, out = s.run("backlog", s.repo)
        check("heading: the next ID counts the ID in the notes", [ln.split()[0] for ln in out.splitlines()], ["B-0001", "B-0043"])
        after = read(s.backlog)
        check("heading: the notes below the list are unchanged",
              after.endswith("Mine.\n\n- [ ] call the dentist\n- [ ] B-0042 an old item in my notes\n"), True)
    finally:
        s.close()


def test_crlf_and_duplicates():
    s = Setup()
    try:
        crlf = backlog_text(s.name, [item_block(1, "One"), "- [ ] B-0001 A copy of the first\n  - check: `true`\n"]).replace("\n", "\r\n")
        write_bytes(s.backlog, crlf.encode("utf-8"))
        s.run("backlog", s.repo)
        data = read_bytes(s.backlog)
        check("crlf: a rebuilt block keeps the line ends", (b"\r\n" in data, data.replace(b"\r\n", b"").count(b"\n")), (True, 0))
        code, out = s.run("backlog", s.repo)
        ids = [ln.split()[0] for ln in out.splitlines()]
        check("duplicates: the copy gets an ID of its own", ids, ["B-0001", "B-0002"])
        s.run("item", s.repo, "Three", "--check", "true")
        data = read_bytes(s.backlog)
        check("crlf: an added item has crlf too", data.replace(b"\r\n", b"").count(b"\n"), 0)
    finally:
        s.close()


def test_same_item_number_in_two_projects():
    a = Setup()
    b = None
    try:
        b = Setup()
        b.vault = a.vault  # one vault, two projects
        code, out = auto(b.home, a.vault, "add", b.repo)
        check("two projects: both added", code, 0)
        for s in (a, b):
            write_bytes(backlog_path(a.vault, s.repo), backlog_text(
                s.name, [blocked(5, "Same number", "Q-0005-1 Which one?")]).encode("utf-8"))
        a.run("daily")
        note = read(a.daily_path())
        check("two projects: both questions are in the note",
              (f"### Q-0005-1 {a.name} B-0005 Same number\n" in note, f"### Q-0005-1 {b.name} B-0005" in note), (True, True))
        old = f"### Q-0005-1 {a.name} B-0005 Same number\nWhich one?\n- [ ] a) write a new test\n- [ ] b) drop the item\nanswer:"
        check("two projects: the block of the first project is as expected", old in note, True)
        write_bytes(a.daily_path(), note.replace(old, old + " use the camera test").encode("utf-8"))
        a.run("answers")
        check("two projects: only the project that was answered changes",
              ("question:" not in read(backlog_path(a.vault, a.repo)), "question: Q-0005-1" in read(backlog_path(a.vault, b.repo))),
              (True, True))
    finally:
        a.close()
        if b:
            b.close()


def test_more_line_is_not_an_answer():
    s = Setup()
    try:
        blocks = [blocked(n, f"Item {n}", f"Q-{n:04d}-1 Question {n}?") for n in range(1, 8)]
        write_bytes(s.backlog, backlog_text(s.name, blocks).encode("utf-8"))
        s.run("daily")
        s.run("daily")  # a rewrite reads the note it wrote
        s.run("answers")
        items = read(s.backlog)
        check("more line: every question is still open", items.count("question: Q-"), 7)
        check("more line: the note still says it once", read(s.daily_path()).count("more questions wait"), 1)
    finally:
        s.close()


# ---------------------------------------------------------------------------------------------- the supervisor

CHECK_PY = "import os, sys\nsys.exit(0 if os.path.exists('feature.txt') else 1)\n"
OK_PY = "import sys\nsys.exit(0)\n"


def state_dir(home):
    return os.path.join(home, ".llm", "state") if os.name == "nt" else os.path.join(home, "state", "llm")


def config_dir(home):
    return os.path.join(home, ".llm", "config") if os.name == "nt" else os.path.join(home, "config", "llm")


class Sup(Setup):
    """A project with a check script, one ready item B-0001 and a scripted worker."""

    def __init__(self, check_cmd="python check.py", tries=0, priority=None):
        self.tmp = [tempfile.TemporaryDirectory() for _ in range(3)]
        self.repo, self.vault, self.home = (t.name for t in self.tmp)
        tt.new_repo(self.repo, {"main.cpp": "int main(){return 0;}\n", "check.py": CHECK_PY, "ok.py": OK_PY})
        self.name = os.path.basename(self.repo)
        extra = ["--priority", str(priority)] if priority else []
        code, out = self.run("add", self.repo, *extra)
        assert code == 0, out
        self.add_item("Add the feature file", check_cmd, tries)

    def add_item(self, title, check_cmd, tries=0, number=None):
        code, out = self.run("item", self.repo, title, "--check", check_cmd)
        assert code == 0, out
        if tries:
            text = read(self.backlog).replace("  - tries: 0", f"  - tries: {tries}", 1)
            write_bytes(self.backlog, text.encode("utf-8"))

    def script(self, answers):
        path = os.path.join(self.home, "answers.jsonl")
        with open(path, "w", encoding="utf-8") as f:
            f.write("\n".join(answers) + "\n")
        return path

    def go(self, answers, *args, timeout=600):
        return self.run("run", "--once", "--script-model", self.script(answers), *args, timeout_s=timeout)

    def run(self, *args, timeout_s=120, **kw):
        p = subprocess.run([LLM, "auto", *args, "--vault", self.vault], capture_output=True, text=True, encoding="utf-8",
                           errors="replace", env=env_for(self.home, kw.get("extra")), cwd=kw.get("cwd"), timeout=timeout_s)
        return p.returncode, p.stdout + p.stderr

    def worktree(self):
        return os.path.join(state_dir(self.home), "auto", "worktrees", self.name)

    def item_text(self, item_id="B-0001"):
        text = read(self.backlog)
        start = text.index("- [")  # the first item
        parts = text[start:].split("\n- [")
        for i, part in enumerate(parts):
            block = part if i == 0 else "- [" + part
            if f" {item_id} " in block.split("\n")[0]:
                return block
        return ""

    def supervisor_records(self):
        return [r for r in read_runs(self.home) if r.get("source") == "supervisor"]


WRITE_FEATURE = [tt.call(1, "Write", {"file_path": "feature.txt", "content": "feature\n"}), tt.say("Added feature.txt.")]


def test_run_accepts_an_item():
    s = Sup()
    try:
        main_head = tt.git(s.repo, "rev-parse", "HEAD").stdout.strip()
        main_status = tt.git(s.repo, "status", "--porcelain").stdout
        main_branch = tt.git(s.repo, "rev-parse", "--abbrev-ref", "HEAD").stdout.strip()
        code, out = s.go(WRITE_FEATURE)
        check("run: exit 0", code, 0)
        item = s.item_text()
        check("run: the item is done, with the commit", ("state: done" in item, "- [x] B-0001" in item, "commit " in item), (True,) * 3)
        auto_head = tt.git(s.repo, "rev-parse", "llm/auto").stdout.strip()
        check("run: llm/auto has a new commit", (auto_head != main_head, len(auto_head)), (True, 40))
        subject = tt.git(s.repo, "log", "-1", "--format=%s", "llm/auto").stdout.strip()
        check("run: the commit names the item", subject.startswith("auto: B-0001 Add the feature file"), True)
        check("run: the main checkout did not change",
              (tt.git(s.repo, "rev-parse", "HEAD").stdout.strip(), tt.git(s.repo, "status", "--porcelain").stdout,
               tt.git(s.repo, "rev-parse", "--abbrev-ref", "HEAD").stdout.strip(), os.path.exists(os.path.join(s.repo, "feature.txt"))),
              (main_head, main_status, main_branch, False))
        recs = s.supervisor_records()
        accepted = [r for r in recs if r.get("outcome") == "accepted"]
        check("run: one accepted record", (len(accepted), accepted[0].get("item") if accepted else ""), (1, "B-0001"))
        note = read(s.daily_path())
        check("run: the daily note lists the work and the merge command",
              ("## Ready to merge" in note, "merge llm/auto" in note, "1 item accepted" in note), (True,) * 3)
        wt = s.worktree()
        check("run: the worktree is clean (own files excluded)", tt.git(wt, "status", "--porcelain").stdout.strip(), "")
        areas = [d for d in os.listdir(os.path.join(s.vault, "llm")) if d != "daily"]
        check("run: one review area for the project and its worktree", areas, [s.name])
        review = read(os.path.join(s.vault, "llm", s.name, f"{s.name} review.md"))
        check("run: the checklist has the auto commit", (auto_head[:10] in review, " auto " in review), (True, True))
        # a sync from the main repository keeps what the user ticked
        write_bytes(os.path.join(s.vault, "llm", s.name, f"{s.name} review.md"),
                    review.replace("- [ ] [[", "- [x] [[", 1).encode("utf-8"))
        subprocess.run([LLM, "vault", "sync", s.repo, "--vault", s.vault], capture_output=True, env=env_for(s.home), timeout=120)
        after = read(os.path.join(s.vault, "llm", s.name, f"{s.name} review.md"))
        check("run: a sync from the main repository keeps the tick and the auto commit", (after.count("- [x] [["), auto_head[:10] in after), (1, True))
    finally:
        s.close()


SPLIT_PACK = """# [wp-9] pack

## Card 1: Feature file

Write feature.txt with the word feature.

## Card 2: Second part

Something later.
"""


def test_split_runs_a_card_with_the_earlier_try():
    """`llm auto split` makes 1 item per card; the item's task holds its card and what a rolled-back try learned; the
    worker's TASK: lines become backlog items."""
    s = Sup()
    try:
        pack = os.path.join(s.home, "wp-9.md")
        write_bytes(pack, SPLIT_PACK.encode("utf-8"))
        code, out = s.run("split", s.repo, pack, "--check", "python check.py")
        check("split: 2 items", (code, "B-0002  ready  wp-9 card 1: Feature file" in out,
                                 "B-0003  ready  wp-9 card 2: Second part" in out), (0, True, True))
        check("split: the item names its card", "card 1 of " in s.item_text("B-0002"), True)
        # B-0001 is done already: the next ready item is card 1.
        done = read(s.backlog).replace("- [ ] B-0001", "- [x] B-0001", 1).replace("state: ready", "state: done", 1)
        write_bytes(s.backlog, done.encode("utf-8"))
        handoffs = os.path.join(state_dir(s.home), "auto", "handoffs")
        os.makedirs(handoffs, exist_ok=True)
        earlier = os.path.join(handoffs, f"{s.name}-B-0002.md")
        write_bytes(earlier, b"HANDOFF\n\n## Done\n- nothing\n\n## Facts\n- `flock` is missing: tools/lock.sh waits\n\n"
                             b"## Next step\nWrite it\n")
        answers = [WRITE_FEATURE[0], tt.say("Added feature.txt.\nTASK: add a readme | check: python check.py")]
        code, out = s.go(answers)
        check("split: card 1 accepted", "state: done" in s.item_text("B-0002"), True)
        logs = os.path.join(state_dir(s.home), "auto", "logs", today())
        task = "".join(read(os.path.join(logs, f)) for f in os.listdir(logs) if f.endswith("B-0002.task.md"))
        check("split: the task holds the card and the earlier facts",
              ("Implement card 1 of the task pack" in task, "Write feature.txt with the word feature." in task,
               "Something later." in task, "- `flock` is missing: tools/lock.sh waits" in task, "Write it" in task),
              (True, True, False, True, False))
        check("split: the note of an accepted item is removed", os.path.exists(earlier), False)
        text = read(s.backlog)
        check("split: the TASK: line is a proposed item", ("add a readme" in text, "source: worker" in text), (True, True))
    finally:
        s.close()


def test_run_rejects_failed_work():
    s = Sup()
    try:
        main_head = tt.git(s.repo, "rev-parse", "HEAD").stdout.strip()
        other = [tt.call(1, "Write", {"file_path": "other.txt", "content": "other\n"}), tt.say("Added other.txt.")]
        code, out = s.go(other)
        item = s.item_text()
        check("reject: tries 1 and ready again", ("tries: 1" in item, "state: ready" in item), (True, True))
        check("reject: the worktree is back at the base", tt.git(s.worktree(), "rev-parse", "HEAD").stdout.strip(), main_head)
        refs = tt.git(s.repo, "for-each-ref", "refs/llm/failed/").stdout
        check("reject: the failed work stays as a ref", ("refs/llm/failed/" in refs, "B-0001" in refs), (True, True))
        recs = s.supervisor_records()
        check("reject: the record says check_failed", [r.get("outcome") for r in recs if r.get("item") == "B-0001"], ["check_failed"])
    finally:
        s.close()


def test_run_parks_after_three_failures():
    s = Sup(tries=2)
    try:
        other = [tt.call(1, "Write", {"file_path": "other.txt", "content": "other\n"}), tt.say("Added other.txt.")]
        s.go(other)
        item = s.item_text()
        check("three: the item is blocked with the question",
              ("state: blocked" in item, "tries: 3" in item, "The item failed 3 times" in item, "options: a) I will change the item | b) drop the item" in item),
              (True,) * 4)
    finally:
        s.close()


def test_run_question():
    s = Sup()
    try:
        main_head = tt.git(s.repo, "rev-parse", "HEAD").stdout.strip()
        ask = [tt.call(1, "Write", {"file_path": "feature.txt", "content": "half\n"}),
               tt.say("I need a decision.\nQUESTION: Which database?\nOPTIONS: a) sqlite | b) postgres")]
        s.go(ask)
        item = s.item_text()
        check("question: the item is blocked with the worker's question and options",
              ("state: blocked" in item, "question: Q-0001-1 Which database?" in item, "options: a) sqlite | b) postgres" in item,
               "tries: 0" in item), (True,) * 4)
        check("question: the worktree is rolled back", tt.git(s.worktree(), "rev-parse", "HEAD").stdout.strip(), main_head)
        s.run("daily")
        note = read(s.daily_path())
        check("question: the daily note shows it", f"### Q-0001-1 {s.name} B-0001 Add the feature file" in note, True)
    finally:
        s.close()


def test_run_check_passes_without_change():
    s = Sup(check_cmd="python ok.py")
    try:
        s.go([tt.say("Nothing to change.")])
        item = s.item_text()
        check("no change: the item asks whether the check is too weak",
              ("state: blocked" in item, "The check passes without any change" in item), (True, True))
    finally:
        s.close()


def test_run_dry_run_off_and_budget():
    s = Sup()
    try:
        code, out = s.run("run", "--dry-run")
        check("dry run: it names the item and starts nothing",
              (code, "would run" in out and "B-0001" in out, s.supervisor_records()), (0, True, []))
        goals = os.path.join(project_dir(s.vault, s.repo), f"{s.name} goals.md")
        text = read(goals)
        write_bytes(goals, text.replace("auto: on", "auto: off").encode("utf-8"))
        code, out = s.run("run", "--dry-run")
        check("off: a project with auto off is not picked", "nothing to run" in out, True)
        write_bytes(goals, text.replace("daily_turns: 400", "daily_turns: 1").encode("utf-8"))
        with open(runs_file(s.home), "a", encoding="utf-8") as f:
            f.write(json.dumps({"time": today() + "T01:00:00", "source": "auto", "project": s.name, "turns": 5}) + "\n")
        code, out = s.run("run", "--dry-run")
        check("budget: a project over its daily turns is not picked", "nothing to run" in out, True)
    finally:
        s.close()


def test_run_priority():
    a = Sup(priority=3)
    b = None
    try:
        b = Sup(priority=1)
        b.vault = a.vault
        code, out = auto(b.home, a.vault, "add", b.repo, "--priority", "1")
        b.add_item("Second project item", "python check.py")
        code, out = a.run("run", "--dry-run")
        check("priority: the project with the lower number goes first", f"would run {b.name} B-0001" in out, True)
    finally:
        a.close()
        if b:
            b.close()


def test_run_refuses_push_permission():
    s = Sup()
    try:
        os.makedirs(config_dir(s.home), exist_ok=True)
        with open(os.path.join(config_dir(s.home), "permissions.json"), "w", encoding="utf-8") as f:
            json.dump({"shell": True, "git_push": True}, f)
        code, out = s.run("run", "--once")
        check("permissions: git_push allowed means exit 2", (code, "git_push" in out), (2, True))
    finally:
        s.close()


def test_run_takes_new_work_and_parks_a_conflict():
    s = Sup()
    try:
        s.go(WRITE_FEATURE)
        # the user commits to the default branch: the next run starts from it
        tt.write(os.path.join(s.repo, "later.txt"), "later\n")
        tt.git(s.repo, "add", "-A")
        tt.git(s.repo, "commit", "-qm", "later")
        s.add_item("Add a second file", "python ok.py")
        write_second = [tt.call(1, "Write", {"file_path": "second.txt", "content": "second\n"}), tt.say("Added second.txt.")]
        s.go(write_second)
        check("merge: the worktree has the user's new commit", os.path.exists(os.path.join(s.worktree(), "later.txt")), True)
        # a conflict: both sides change one file
        tt.write(os.path.join(s.repo, "feature.txt"), "from the user\n")
        tt.git(s.repo, "add", "-A")
        tt.git(s.repo, "commit", "-qm", "user feature")
        s.add_item("Another item", "python ok.py")
        code, out = s.go(write_second)
        text = read(s.backlog)
        check("conflict: the project is parked with the merge question",
              ("source: supervisor" in text, "conflicts with" in text, "a) discard the auto work | b) I merge by hand" in text), (True,) * 3)
        check("conflict: the worktree has no merge in progress",
              tt.git(s.worktree(), "status", "--porcelain").stdout.strip(), "")
    finally:
        s.close()


def test_run_control_socket():
    s = Sup()
    try:
        slow = [tt.call(1, "Bash", {"command": "python -c \"import time; time.sleep(8)\""}),
                tt.call(2, "Write", {"file_path": "feature.txt", "content": "feature\n"}), tt.say("Done.")]
        script = s.script(slow)
        p = subprocess.Popen([LLM, "auto", "run", "--once", "--script-model", script, "--vault", s.vault], stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace", env=env_for(s.home))
        import time
        status = ""
        for _ in range(100):
            time.sleep(0.3)
            code, status = s.run("status")
            if "working on" in status:
                break
        check("control: status shows the item", ("supervisor runs" in status, "B-0001" in status), (True, True))
        code, out = s.run("run", "--once")
        check("control: a second supervisor is refused", (code, "busy" in out), (1, True))
        s.run("pause")
        check("control: pause shows in the status", "paused" in s.run("status")[1], True)
        s.run("resume")
        check("control: resume clears it", "paused" in s.run("status")[1], False)
        s.run("stop")
        out, _ = p.communicate(timeout=300)
        check("control: the supervisor ends after the item", p.returncode, 0)
        check("control: no supervisor runs now", "no supervisor runs" in s.run("status")[1], True)
    finally:
        s.close()


def test_run_stop_now():
    s = Sup()
    try:
        slow = [tt.call(1, "Bash", {"command": "python -c \"import time; time.sleep(60)\""}), tt.say("Done.")]
        script = s.script(slow)
        p = subprocess.Popen([LLM, "auto", "run", "--script-model", script, "--vault", s.vault], stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace", env=env_for(s.home))
        import time
        for _ in range(100):
            time.sleep(0.3)
            if "working on" in s.run("status")[1]:
                break
        s.run("stop", "--now")
        p.communicate(timeout=120)
        check("stop now: the supervisor ends", p.returncode, 0)
        item = s.item_text()
        check("stop now: the item is ready again with no try counted", ("state: ready" in item, "tries: 0" in item), (True, True))
    finally:
        s.close()


def test_exclude_in_a_linked_worktree():
    with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as parent:
        tt.new_repo(d, {"main.cpp": "int main(){return 0;}\n"})
        wt = os.path.join(parent, "wt")
        tt.git(d, "worktree", "add", "-q", "-b", "side", wt)
        tt.write(os.path.join(wt, ".llm-memory.md"), "x\n")
        os.makedirs(os.path.join(wt, ".scratch"))
        tt.write(os.path.join(wt, ".scratch", "a"), "x\n")
        # a TUI start excludes the harness files first
        with tempfile.TemporaryDirectory() as home:
            code, out = tt.run_tui(wt, home, [tt.say("ok")], ["nothing to do"], env_extra={"LLM_VAULT": "off"})
        check("worktree: own files are excluded", tt.git(wt, "status", "--porcelain").stdout.strip(), "")


# ------------------------------------------------------------------------------------- the owner's request queue

class QueuePipe:
    """One `llm owner-test` process: a JSON request in, a JSON reply out."""

    def __init__(self):
        self.p = subprocess.Popen([LLM, "owner-test"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
                                  encoding="utf-8")

    def __call__(self, **req):
        self.p.stdin.write(json.dumps(req) + "\n")
        self.p.stdin.flush()
        return json.loads(self.p.stdout.readline())

    def take(self, now):
        r = self(op="take", now=now)
        return r["id"] if r["got"] else None

    def close(self):
        self.p.stdin.close()
        self.p.wait(timeout=30)


def test_owner_queue():
    q = QueuePipe()
    try:
        q(op="new", hold=20)
        for i in "abc":
            q(op="interactive", id=i)
        order = []
        for _ in range(3):
            order.append(q.take(0))
            q(op="done", now=0)
        check("queue: interactive requests come out in order", order, ["a", "b", "c"])

        q(op="new", hold=20)
        check("queue: a background request runs at once when nothing else came", (q(op="background", id="x")["ok"], q.take(0)), (True, "x"))
        q(op="done", now=0)

        q(op="new", hold=20)
        q(op="background", id="x")
        q(op="interactive", id="a")
        check("queue: a background request does not come out while an interactive one waits", q.take(100), "a")
        q(op="done", now=100)
        check("queue: it does not come out during the hold time", (q.take(101), q.take(119.9)), (None, None))
        check("queue: it comes out after the hold time", q.take(120), "x")
        q(op="done", now=130)

        q(op="new", hold=20)
        q(op="background", id="x")
        q.take(0)
        check("queue: no preempt while only the background request runs", q(op="preempt")["r"], False)
        q(op="interactive", id="a")
        check("queue: preempt when an interactive request waits", q(op="preempt")["r"], True)
        q(op="done", now=1)
        check("queue: no preempt after the background request ended", q(op="preempt")["r"], False)
        check("queue: the interactive request goes next", q.take(1), "a")
        check("queue: no preempt while an interactive request runs", q(op="preempt")["r"], False)
        q(op="done", now=2)

        q(op="new", hold=20)
        check("queue: a background request is accepted", q(op="background", id="x")["ok"], True)
        check("queue: a second one that waits is refused", q(op="background", id="y")["ok"], False)
        q.take(0)
        check("queue: a second one while the first runs is refused", q(op="background", id="y")["ok"], False)
        q(op="done", now=1)
        check("queue: it is accepted after the first ended", q(op="background", id="y")["ok"], True)

        q(op="new", hold=20)
        check("status: idle", q(op="status"), {"busy": "idle", "waiting": 0})
        q(op="background", id="x")
        q(op="interactive", id="a")
        check("status: waiting counts both kinds", q(op="status"), {"busy": "idle", "waiting": 2})
        q.take(0)
        check("status: interactive runs", q(op="status"), {"busy": "interactive", "waiting": 1})
        q(op="done", now=1)
        q.take(30)
        check("status: background runs", q(op="status"), {"busy": "background", "waiting": 0})
    finally:
        q.close()


# ------------------------------------------------------------------------------------ the idle-work ladder, lessons

BROKEN_CPP = "int main(){ return 0 \n"  # a syntax error: llm verify fails


def lad_requests(s, lines):
    path = os.path.join(s.home, "requests.jsonl")
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    return path


def lad_run(s, steps, lines, answers=None, extra=()):
    args = ["run", "--once", "--steps", steps, "--script-requests", lad_requests(s, lines)]
    if answers is not None:
        args += ["--script-model", s.script(answers)]
    return s.run(*args, *extra, timeout_s=600)


class Ladder(Sup):
    """A project with no ready item, for the steps that make work."""

    def __init__(self, files=None, approve_all=False):
        self.tmp = [tempfile.TemporaryDirectory() for _ in range(3)]
        self.repo, self.vault, self.home = (t.name for t in self.tmp)
        tt.new_repo(self.repo, files or {"main.cpp": "int main(){return 0;}\n", "check.py": CHECK_PY, "ok.py": OK_PY})
        self.name = os.path.basename(self.repo)
        code, out = self.run("add", self.repo)
        assert code == 0, out
        if approve_all:
            goals = os.path.join(project_dir(self.vault, self.repo), f"{self.name} goals.md")
            write_bytes(goals, read(goals).replace("approve: ask", "approve: all").encode("utf-8"))

    def items(self):
        return read(self.backlog)


def accept_one(s):
    """One accepted item on llm/auto, so that review and docs have something to work on."""
    s.add_item("Add the feature file", "python check.py")
    code, out = s.go(WRITE_FEATURE)
    assert "state: done" in s.item_text(), out


def test_ladder_repair():
    s = Ladder({"main.cpp": BROKEN_CPP, "check.py": CHECK_PY})
    try:
        if not tt.HAVE_CXX:
            return
        other = [tt.say("I cannot fix it.")]
        code, out = lad_run(s, "repair", ["{}"], answers=other)
        text = s.items()
        check("repair: a failing build makes a ready fix item",
              (f"Fix the failing build or tests ({today()})" in text, "check: `llm verify .`" in text, "source: ladder/repair" in text),
              (True, True, True))
    finally:
        s.close()


def test_ladder_review():
    s = Sup()
    try:
        s.go(WRITE_FEATURE)
        high = '{"findings":[{"file":"a.cpp","line":3,"severity":"high","defect":"size_t underflow on an empty string","failing_input":"empty"},{"file":"b.cpp","line":1,"severity":"low","defect":"a long line"}]}'
        code, out = lad_run(s, "review", [high])
        text = read(s.backlog)
        check("review: a high finding makes an item, a low one does not",
              ("Fix: size_t underflow on an empty string" in text, "a long line" not in text.split("## Notes")[0]), (True, True))
        check("review: the item names the place and the commit", ("a.cpp:3, found in the review of" in text, "source: ladder/review" in text), (True, True))
        commits = os.path.join(s.vault, "llm", s.name, "commits")
        notes = [open(os.path.join(commits, f), encoding="utf-8").read() for f in os.listdir(commits) if "auto" in f]
        check("review: the commit note has the review", any("## Review by the helper model" in n and "a.cpp:3" in n for n in notes), True)
        before = read(s.backlog).count("Fix: size_t underflow")
        lad_run(s, "review", [high])
        check("review: the same commit is not reviewed again", read(s.backlog).count("Fix: size_t underflow"), before)
    finally:
        s.close()


def test_ladder_review_bad_reply():
    s = Sup()
    try:
        s.go(WRITE_FEATURE)
        code, out = lad_run(s, "review", ["this is not json"])
        check("review: a reply that is not JSON makes no item and the supervisor goes on", (code, read(s.backlog).count("source: ladder")), (0, 0))
        recs = [r for r in s.supervisor_records() if r.get("step") == "review"]
        check("review: the record says dropped", [r.get("outcome") for r in recs], ["dropped"])
    finally:
        s.close()


def test_ladder_docs():
    s = Sup()
    try:
        s.go(WRITE_FEATURE)
        base = tt.git(s.repo, "rev-parse", "llm/auto").stdout.strip()
        wrong = [tt.call(1, "Write", {"file_path": "code.cpp", "content": "int f(){return 1;}\n"}), tt.say("Changed code.")]
        code, out = lad_run(s, "docs", [], answers=wrong)
        text = read(s.backlog)
        item = text[text.index("Bring the documentation"):]
        check("docs: the item is made and run", "source: ladder/docs" in item, True)
        check("docs: a change to a file that is not documentation is rejected", ("tries: 1" in item, "state: ready" in item), (True, True))
        check("docs: and rolled back", tt.git(s.repo, "rev-parse", "llm/auto").stdout.strip(), base)
    finally:
        s.close()


def test_ladder_tests_and_propose():
    s = Ladder(approve_all=True)
    try:
        tests = '{"items":[{"title":"Test the tile loader","file":"tiles.cpp","check":"python check.py"}]}'
        propose = '{"items":[{"title":"Add a pause menu","why":"goal","check":"python check.py"}]}'
        feature = [tt.call(1, "Write", {"file_path": "feature.txt", "content": "feature\n"}), tt.say("Added.")]
        code, out = lad_run(s, "tests,propose", [tests, propose], answers=feature)
        text = s.items()
        t_block = text[text.index("Test the tile loader"):text.index("Test the tile loader") + 300]
        p_block = text[text.index("Add a pause menu"):text.index("Add a pause menu") + 300]
        check("tests: an item made by the tests step stays proposed, also with approve all",
              ("state: proposed" in t_block, "tiles.cpp has no test" in t_block), (True, True))
        check("propose: with approve all the item ran without a tick", ("source: ladder/propose" in p_block, "state: done" in p_block), (True, True))
    finally:
        s.close()


def test_ladder_proposed_limits():
    s = Ladder()
    try:
        blocks = [item_block(n, f"Proposed {n}", "proposed", "python ok.py") for n in range(1, 11)]
        write_bytes(s.backlog, backlog_text(s.name, blocks).encode("utf-8"))
        code, out = lad_run(s, "tests,propose", ['{"items":[{"title":"One more","check":"python ok.py"}]}'] * 2)
        check("limits: no step proposes while 10 items wait", "One more" not in s.items(), True)
    finally:
        s.close()


def test_ladder_duplicates_and_day_limit():
    s = Ladder()
    try:
        s.add_item("Add a pause menu", "python ok.py")
        write_bytes(s.backlog, read(s.backlog).replace("state: ready", "state: dropped").encode("utf-8"))
        code, out = lad_run(s, "propose", ['{"items":[{"title":"ADD A PAUSE MENU","check":"python ok.py"},{"title":"Other thing","check":"python ok.py"}]}'])
        text = s.items()
        check("duplicates: a title that exists is not added, in any letter case", (text.count("ADD A PAUSE MENU"), "Other thing" in text), (0, True))
        lad_run(s, "propose", ['{"items":[{"title":"Third thing","check":"python ok.py"}]}'])
        check("limits: propose runs once a day", "Third thing" in s.items(), False)
    finally:
        s.close()


def stats_text(home, *extra):
    p = subprocess.run([LLM, "auto", "stats", *extra], capture_output=True, text=True, encoding="utf-8", errors="replace",
                       env=env_for(home), timeout=60)
    return p.stdout


def test_stats():
    with tempfile.TemporaryDirectory() as home:
        os.makedirs(os.path.dirname(runs_file(home)), exist_ok=True)
        d = today()

        def rec(time, source, **kw):
            return json.dumps({"time": f"{d}T{time}", "source": source, **kw})

        lines = [
            rec("08:00:00", "supervisor", outcome="started"),
            rec("08:10:00", "auto", run="r1", project="P", item="B-0001", model="m1", turns=5, seconds=100),
            rec("08:11:40", "supervisor", run="r1", project="P", item="B-0001", outcome="check_failed", turns=5, seconds=100),
            rec("09:10:00", "auto", run="r2", project="P", item="B-0001", model="m1", turns=4, seconds=200),
            rec("09:13:20", "supervisor", run="r2", project="P", item="B-0001", outcome="accepted", turns=4, seconds=200),
            rec("10:10:00", "auto", run="r3", project="P", item="B-0002", model="m2", turns=6, seconds=300),
            rec("10:15:00", "supervisor", run="r3", project="P", item="B-0002", outcome="accepted", turns=6, seconds=300),
            rec("11:10:00", "auto", run="r4", project="P", item="B-0003", model="m2", turns=3, seconds=50),
            rec("11:11:00", "supervisor", run="r4", project="P", item="B-0003", outcome="rejected", turns=3, seconds=50),
            rec("12:10:00", "auto", run="r5", project="P", item="B-0004", model="m1", turns=1, seconds=10),
            rec("12:10:20", "supervisor", run="r5", project="P", item="B-0004", outcome="question", turns=1, seconds=10),
            rec("18:00:00", "supervisor", outcome="stopped"),
        ]
        with open(runs_file(home), "w", encoding="utf-8") as f:
            f.write("\n".join(lines) + "\nnot json\n")
        out = stats_text(home)
        check("stats: the totals of the worked example",
              "  all: 4 items tried, 2 accepted, pass rate 50%, first-try rate 25%, 1 questions, 7.5 turns for each accepted item, model time 11 min" in out,
              True)
        check("stats: the idle share", "the supervisor ran 10 h 0 min, model time 11 min, idle share 98%" in out, True)
        check("stats: a line per project and per model", ("  project P: 4 items tried" in out, "  model m1:" in out, "  model m2:" in out), (True,) * 3)
        check("stats: a project filter", "no item was tried" in stats_text(home, "--project", "Q"), True)


def lesson_run(s, n, lesson_line, tries=1):
    s.add_item(f"Lesson item {n}", "python ok.py", tries=0)
    text = read(s.backlog)
    start = text.index(f"Lesson item {n}")
    text = text[:start] + text[start:].replace("  - tries: 0", f"  - tries: {tries}", 1)
    write_bytes(s.backlog, text.encode("utf-8"))
    write = [tt.call(1, "Write", {"file_path": f"f{n}.txt", "content": "x\n"}), tt.say("Done.")]
    code, out = s.run("run", "--once", "--script-model", s.script(write), "--script-requests", lad_requests(s, [lesson_line]), timeout_s=600)
    return out


def lessons_of(s):
    path = os.path.join(project_dir(s.vault, s.repo), f"{s.name} lessons.md")
    return [ln for ln in read(path).splitlines() if ln.startswith("- ")] if os.path.exists(path) else []


def test_lessons():
    s = Sup()
    try:
        write_bytes(s.backlog, backlog_text(s.name, []).encode("utf-8"))
        lesson_run(s, 1, '{"lesson":"The check is `python ok.py` and needs no setup."}')
        lines = lessons_of(s)
        check("lessons: a lesson is added after a fail-then-accept", (len(lines), lines[0].startswith(f"- {today()} (B-0001) The check") if lines else False), (1, True))
        lesson_run(s, 2, '{"lesson":""}')
        lesson_run(s, 3, '{"lesson":"' + "x" * 201 + '"}')
        lesson_run(s, 4, '{"lesson":"The check is `python ok.py` and needs no setup."}')
        check("lessons: an empty, a too long and a repeated lesson are not added", len(lessons_of(s)), 1)
        lesson_run(s, 5, '{"lesson":"A second, different rule about ok.py."}')
        check("lessons: the newest is on top", lessons_of(s)[0].endswith("A second, different rule about ok.py."), True)
        lesson_run(s, 6, '{"lesson":""}')
        logs = os.path.join(state_dir(s.home), "auto", "logs", today())
        tasks = sorted(f for f in os.listdir(logs) if f.endswith(".task.md"))
        last = read(os.path.join(logs, tasks[-1]))
        check("lessons: the next task file carries the lessons", ("Lessons from earlier work on this project" in last, "A second, different rule" in last), (True, True))
    finally:
        s.close()


def test_lessons_keep_thirty():
    s = Sup()
    try:
        write_bytes(s.backlog, backlog_text(s.name, []).encode("utf-8"))
        note = os.path.join(project_dir(s.vault, s.repo), f"{s.name} lessons.md")
        old = [f"- 2026-01-01 (B-{n:04d}) Old rule number {n} about file{n}.py" for n in range(1, 31)]
        write_bytes(note, ("---\ntags: [llm/lessons]\n---\n# lessons\n\n" + "\n".join(old) + "\n").encode("utf-8"))
        lesson_run(s, 40, '{"lesson":"The 31st rule about ok.py."}')
        lines = lessons_of(s)
        check("lessons: the 31st lesson removes the oldest", (len(lines), lines[0].endswith("The 31st rule about ok.py."), any("Old rule number 30 " in x for x in lines), any("Old rule number 1 " in x for x in lines)), (30, True, False, True))
    finally:
        s.close()


if __name__ == "__main__":
    if not os.path.exists(LLM):
        sys.exit(f"build native llm first: {LLM}")
    test_owner_queue()
    test_add()
    test_roundtrip()
    test_user_items()
    test_ticks()
    test_two_writers()
    test_cyrillic()
    test_run_record_and_daily()
    test_questions()
    test_drop_and_check_answer()
    test_proposals()
    test_no_check_asks()
    test_rewrite_keeps_input()
    test_many_questions()
    test_off_vault_is_not_touched()
    test_list_ends_at_a_heading()
    test_crlf_and_duplicates()
    test_same_item_number_in_two_projects()
    test_more_line_is_not_an_answer()
    test_exclude_in_a_linked_worktree()
    test_run_accepts_an_item()
    test_split_runs_a_card_with_the_earlier_try()
    test_run_rejects_failed_work()
    test_run_parks_after_three_failures()
    test_run_question()
    test_run_check_passes_without_change()
    test_run_dry_run_off_and_budget()
    test_run_priority()
    test_run_refuses_push_permission()
    test_run_takes_new_work_and_parks_a_conflict()
    test_run_control_socket()
    test_run_stop_now()
    test_ladder_repair()
    test_ladder_review()
    test_ladder_review_bad_reply()
    test_ladder_docs()
    test_ladder_tests_and_propose()
    test_ladder_proposed_limits()
    test_ladder_duplicates_and_day_limit()
    test_stats()
    test_lessons()
    test_lessons_keep_thirty()
    print(f"\n{len(FAILS)} failure(s)" + (": " + ", ".join(FAILS) if FAILS else ""))
    sys.exit(1 if FAILS else 0)
