"""Tests for harness/lineedit.py and the TUI completion.

  python -I tools/test_lineedit.py            editor logic, VT parsing, completion, plus the real-terminal test
                                              for this OS (Windows console key injection, or a POSIX pty)
"""
import json
import os
import subprocess
import sys
import tempfile
import time
import types

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "harness"))
import lineedit  # noqa: E402

FAILS = []


def check(name, got, want):
    if got != want:
        FAILS.append(name)
        print(f"FAIL {name}: got {got!r}, want {want!r}")
    else:
        print(f"ok   {name}")


def feed(ed, keys):
    out = None
    for k in keys:
        out = ed.feed(k)
    return out


def test_editor():
    ed = lineedit.Editor(["first", "second"])
    feed(ed, list("helo"))
    feed(ed, ["left", "l"])
    check("insert at cursor", ed.text, "hello")
    feed(ed, ["home", "delete", "H", "end", "!"])
    check("home/delete/end", ed.text, "Hello!")
    feed(ed, ["up"])
    check("history up", ed.text, "second")
    feed(ed, ["up", "up"])
    check("history clamps at oldest", ed.text, "first")
    feed(ed, ["down", "down"])
    check("down returns to the draft", ed.text, "Hello!")
    feed(ed, ["pgup"])
    check("pgup -> oldest", ed.text, "first")
    feed(ed, ["pgdn"])
    check("pgdn -> draft", ed.text, "Hello!")
    feed(ed, ["ctrl-u"] + list("one two  three"))
    feed(ed, ["ctrl-left"])
    check("ctrl-left", ed.cursor, 9)
    feed(ed, ["ctrl-left", "ctrl-left", "ctrl-right"])
    check("ctrl-right", ed.cursor, 3)
    feed(ed, ["end", "ctrl-w"])
    check("ctrl-w", ed.text, "one two  ")
    feed(ed, ["home", "ctrl-k"])
    check("ctrl-k", ed.text, "")
    check("arrows on empty line are harmless", feed(ed, ["left", "right", "up", "down", "delete", "backspace"]), None)
    feed(ed, ["ctrl-u"] + list("line1") + ["newline"] + list("line2"))
    check("newline key", ed.text, "line1\nline2")
    feed(ed, ["ctrl-u"] + list("a\\") + ["enter"])
    check("backslash continuation", ed.text, "a\n")
    check("submit", feed(ed, ["b", "enter"]), ("submit", "a\nb"))
    check("history gained the line", ed.history[-1], "a\nb")
    check("buffer cleared", ed.text, "")
    feed(ed, [("paste", "x\r\ny\n")])
    check("paste keeps inner newline, drops trailing", ed.text, "x\ny")
    check("ctrl-c clears first", (feed(ed, ["ctrl-c"]), ed.text), (None, ""))
    check("ctrl-c on empty interrupts", feed(ed, ["ctrl-c"]), ("interrupt",))
    check("unknown key ignored", (feed(ed, [None, "insert"]), ed.text), (None, ""))


def test_completion_cycle():
    cands = {"/re": ["/render", "/repo", "/repos", "/resume"], "/rep": ["/repo", "/repos"], "/v": ["/verify"]}
    ed = lineedit.Editor([], lambda before: (0, cands.get(before, [])))
    feed(ed, list("/v") + ["tab"])
    check("single match completes with space", ed.text, "/verify ")
    feed(ed, ["ctrl-u"] + list("/rep"))
    check("common prefix shows list", feed(ed, ["tab"]), ("show", ["/repo", "/repos"]))
    check("extended to common prefix", ed.text, "/repo")
    ed2 = lineedit.Editor([], lambda before: (0, ["@src/a.cpp", "@src/b.cpp", "@lib/a.h"]) if before == "@a" else (0, []))
    feed(ed2, list("@a") + ["tab"])
    check("tab cycle 1", ed2.text, "@src/a.cpp")
    feed(ed2, ["tab"])
    check("tab cycle 2", ed2.text, "@src/b.cpp")
    feed(ed2, ["shift-tab", "shift-tab"])
    check("shift-tab wraps back", ed2.text, "@lib/a.h")
    feed(ed2, [" ", "x"])
    check("typing accepts the candidate", ed2.text, "@lib/a.h x")


def test_parse_vt():
    cases = {
        "\x1b[A": ("up", 3), "\x1b[B": ("down", 3), "\x1b[C": ("right", 3), "\x1b[D": ("left", 3),
        "\x1bOA": ("up", 3), "\x1b[H": ("home", 3), "\x1b[F": ("end", 3), "\x1b[3~": ("delete", 4),
        "\x1b[1;5C": ("ctrl-right", 6), "\x1b[1;5D": ("ctrl-left", 6), "\x1b[5~": ("pgup", 4),
        "\x1b[Z": ("shift-tab", 3), "\x1b\r": ("newline", 2), "\x1b[99;9u": (None, 7), "\x1b[": (None, 0),
        "\x1b": (None, 0), "a": ("a", 1), "\r": ("enter", 1), "\x7f": ("backspace", 1),
        "\x1b[200~hi\r\nyo\x1b[201~": (("paste", "hi\r\nyo"), 18), "\x1b[200~partial": (None, 0),
    }
    for seq, want in cases.items():
        check(f"vt {seq!r}", lineedit.parse_vt(seq), want)


def test_helpers():
    files = ["engine/src/render/Renderer.cppm", "engine/src/scene/Scene.cppm", "shaders/voxel.frag",
             "CMakeLists.txt", "tools/render_check.py"]
    check("fuzzy name prefix first", lineedit.fuzzy_files("scene", files)[0], "engine/src/scene/Scene.cppm")
    check("fuzzy substring", lineedit.fuzzy_files("render", files)[:2],
          ["tools/render_check.py", "engine/src/render/Renderer.cppm"])
    check("fuzzy subsequence", lineedit.fuzzy_files("vxfrag", files), ["shaders/voxel.frag"])
    check("fuzzy no match", lineedit.fuzzy_files("zzz", files), [])
    with tempfile.TemporaryDirectory() as d:
        os.makedirs(os.path.join(d, "src", "render"))
        os.makedirs(os.path.join(d, ".git"))
        open(os.path.join(d, "src", "main.cpp"), "w").close()
        open(os.path.join(d, "setup.py"), "w").close()
        check("path: dirs get a slash, dotfiles hidden", lineedit.complete_path("", d), ["setup.py", "src/"])
        check("path: prefix", lineedit.complete_path("s", d), ["setup.py", "src/"])
        check("path: nested", lineedit.complete_path("src/", d), ["src/main.cpp", "src/render/"])
        if os.name == "nt":
            check("path: backslash style kept", lineedit.complete_path("src\\r", d), ["src\\render\\"])
        check("path: dotfiles on request", lineedit.complete_path(".g", d), [".git/"])
        check("path: missing dir", lineedit.complete_path("nope/x", d), [])


def test_tui_completion():
    import tui
    with tempfile.TemporaryDirectory() as d:
        os.makedirs(os.path.join(d, "src"))
        open(os.path.join(d, "src", "main.cpp"), "w").close()
        open(os.path.join(d, "README.md"), "w").close()
        me = types.SimpleNamespace(repo=d, shell_cwd=d, PATH_COMMANDS=tui.AutonomousTUI.PATH_COMMANDS,
                                   MENTION_COMMANDS=tui.AutonomousTUI.MENTION_COMMANDS,
                                   _files=lambda: ["src/main.cpp", "README.md"])
        comp = lambda s: tui.AutonomousTUI._complete(me, s)  # noqa: E731
        check("tui: slash", comp("/ver"), (0, ["/verify"]))
        check("tui: @file", comp("fix @mai"), (4, ["@src/main.cpp"]))
        check("tui: /ls path", comp("/ls s"), (4, ["src/"]))
        check("tui: !cmd arg path", comp("!type READ"), (6, ["README.md"]))
        check("tui: !program not completed", comp("!gi"), (0, []))
        check("tui: plain word not completed", comp("explain sr"), (8, []))
        check("tui: path-looking word", comp("open src/m"), (5, ["src/main.cpp"]))
        exp = lambda s, n=True: tui.AutonomousTUI._expand_mentions(me, s, n)  # noqa: E731
        check("mention expanded", exp("fix @src/main.cpp, then mail a@b.c"),
              "fix src/main.cpp, then mail a@b.c\n\nReferenced paths (repo-relative; read them before acting): src/main.cpp")
        check("unknown mention kept", exp("ping @nobody"), "ping @nobody")
        check("mention without note", exp("/slice @src/main.cpp main", False), "/slice src/main.cpp main")


# --------------------------------------------------------------------------- real terminals
WIN_CHILD = r'''
import ctypes, json, sys, time
from ctypes import wintypes
sys.path.insert(0, sys.argv[1])
import lineedit
k32 = ctypes.windll.kernel32

class KEY(ctypes.Structure):
    _fields_ = [("bKeyDown", wintypes.BOOL), ("wRepeatCount", wintypes.WORD), ("wVirtualKeyCode", wintypes.WORD),
                ("wVirtualScanCode", wintypes.WORD), ("uChar", wintypes.WCHAR), ("dwControlKeyState", wintypes.DWORD)]
class REC(ctypes.Structure):
    _fields_ = [("EventType", wintypes.WORD), ("pad", wintypes.WORD), ("Key", KEY)]

h = k32.CreateFileW("CONIN$", 0xC0000000, 3, None, 3, 0, None)
def press(vk, scan, ch="\0", state=0):
    recs = (REC * 2)()
    for i, down in enumerate((1, 0)):
        recs[i].EventType = 1
        recs[i].Key = KEY(down, 1, vk, scan, ch, state)
    n = wintypes.DWORD()
    k32.WriteConsoleInputW(h, recs, 2, ctypes.byref(n))

ENH, CTRL = 0x100, 0x8
keys = [("up", 0x26, 0x48, "\0", ENH), ("down", 0x28, 0x50, "\0", ENH), ("left", 0x25, 0x4B, "\0", ENH),
        ("right", 0x27, 0x4D, "\0", ENH), ("home", 0x24, 0x47, "\0", ENH), ("end", 0x23, 0x4F, "\0", ENH),
        ("delete", 0x2E, 0x53, "\0", ENH), ("pgup", 0x21, 0x49, "\0", ENH), ("pgdn", 0x22, 0x51, "\0", ENH),
        ("ctrl-left", 0x25, 0x4B, "\0", ENH | CTRL), ("ctrl-right", 0x27, 0x4D, "\0", ENH | CTRL),
        ("a", 0x41, 0x1E, "a", 0), ("tab", 0x09, 0x0F, "\t", 0), ("backspace", 0x08, 0x0E, "\b", 0),
        ("enter", 0x0D, 0x1C, "\r", 0), ("esc", 0x1B, 0x01, "\x1b", 0)]
rd = lineedit.WindowsKeyReader()
out = []
for want, vk, scan, ch, st in keys:
    press(vk, scan, ch, st)
    got, t_end = None, time.time() + 3.0   # generous: a fresh console under CPU load can be slow to deliver
    while got is None and time.time() < t_end:
        got = rd.read(0.01)
    time.sleep(0.05)
    extra = rd.read(0.01)          # nothing may be left over (the old bug left the scan-code letter)
    out.append([want, got, extra])
# a pasted block: Enter in the middle and at the end of a burst must not submit
for c in "line one\rline two\r":
    press(0x0D if c == "\r" else 0x41, 0x1C if c == "\r" else 0x1E, c, 0)
ed = lineedit.Editor()
acts, t_end = [], time.time() + 1.0
while time.time() < t_end:
    k = rd.read(0.01)
    if k is not None:
        a = ed.feed(k)
        if a:
            acts.append(list(a))
out.append(["paste text", ed.text, acts])
json.dump(out, open(sys.argv[2], "w"))
'''


def test_windows_console():
    with tempfile.TemporaryDirectory() as d:
        child, res = os.path.join(d, "child.py"), os.path.join(d, "res.json")
        with open(child, "w", encoding="utf-8") as f:
            f.write(WIN_CHILD)
        subprocess.run([sys.executable, "-I", child, os.path.join(ROOT, "harness"), res],
                       creationflags=subprocess.CREATE_NEW_CONSOLE, timeout=120)
        if not os.path.exists(res):
            check("windows console child produced results", False, True)
            return
        rows = json.load(open(res))
    for want, got, extra in rows[:-1]:
        check(f"win console key {want}", (got, extra), (want, None))
    check("win console paste keeps both lines, no submit", rows[-1][1:], ["line one\nline two\n", []])


def test_posix_pty():
    import pty
    master, slave = pty.openpty()
    sink = open(os.devnull, "w")
    rd = lineedit.PosixKeyReader(fd=slave, out=sink)

    def keys_for(data: bytes, wait=0.4):
        os.write(master, data)
        got, t_end = [], time.time() + wait
        while time.time() < t_end:
            k = rd.read(0.02)
            if k is not None:
                got.append(k)
        return got

    check("pty arrows", keys_for(b"\x1b[A\x1b[B\x1b[C\x1b[D"), ["up", "down", "right", "left"])
    check("pty home/end/del", keys_for(b"\x1b[H\x1b[F\x1b[3~\x1bOH"), ["home", "end", "delete", "home"])
    check("pty ctrl arrows", keys_for(b"\x1b[1;5D\x1b[1;5C"), ["ctrl-left", "ctrl-right"])
    check("pty text + enter", keys_for("hi пр\r".encode()), ["h", "i", " ", "п", "р", "enter"])
    check("pty ctrl-c is a key, not a signal", keys_for(b"\x03"), ["ctrl-c"])
    check("pty lone esc", keys_for(b"\x1b"), ["esc"])
    check("pty alt-enter", keys_for(b"\x1b\r"), ["newline"])
    check("pty split sequence", keys_for(b"\x1b[") + keys_for(b"A"), ["up"])
    check("pty bracketed paste", keys_for(b"\x1b[200~a\rb\x1b[201~x"), [("paste", "a\rb"), "x"])
    check("pty unknown sequence swallowed", keys_for(b"\x1b[99;9uz"), ["z"])
    rd.close()


def test_suggestions():
    v = lineedit.Vocabulary()
    v.add_text("Add the voxel importer to Shredborne. The voxel palette and the voxel editor. Vulkan validation.", 1)
    v.add_text("roadmap roadmap feature feature feature", 3)
    check("complete: most frequent word for the prefix", v.complete("vox"), "el")
    check("complete keeps the known spelling", v.complete("Shred"), "borne")
    check("complete: under 3 letters nothing", v.complete("vo"), "")
    check("correct: swapped letters", v.correct("raodmap"), "roadmap")
    check("correct: one letter missing", v.correct("featre"), "feature")
    check("correct: capital kept", v.correct("Shredbone"), "Shredborne")
    check("correct: a known word stays", v.correct("voxel"), "")
    check("correct: short words left alone", v.correct("teh"), "")
    check("correct: nothing close", v.correct("zebrafish"), "")

    ed = lineedit.Editor()
    ed.vocab = v
    feed(ed, list("add vox"))
    check("ghost completes the word being typed", ed.ghost(), "el")
    feed(ed, ["right"])
    check("Right at the end takes the completion", ed.text, "add voxel")
    feed(ed, list(" to the raodmap "))
    check("ghost proposes a fix after a finished word", ed.ghost(), "→ roadmap")
    feed(ed, ["tab"])
    check("Tab applies the fix and keeps the space", ed.text, "add voxel to the roadmap ")
    ed2 = lineedit.Editor()
    ed2.vocab = v
    feed(ed2, list("!git sta"))
    check("no hints in a shell line", ed2.ghost(), "")
    ed3 = lineedit.Editor()
    ed3.vocab = v
    feed(ed3, list("see @src/vox"))
    check("no hints in a path word", ed3.ghost(), "")
    ed4 = lineedit.Editor()
    ed4.vocab = v
    feed(ed4, list("featre") + ["left", "right"])
    check("Right in the middle only moves the cursor", ed4.text, "featre")
    feed(ed4, list(" more"))
    check("typing on drops the hint", ed4.text, "featre more")


if __name__ == "__main__":
    test_suggestions()
    test_editor()
    test_completion_cycle()
    test_parse_vt()
    test_helpers()
    test_tui_completion()
    if os.name == "nt":
        test_windows_console()
    else:
        test_posix_pty()
    print(f"\n{len(FAILS)} failure(s)" + (": " + ", ".join(FAILS) if FAILS else ""))
    sys.exit(1 if FAILS else 0)
