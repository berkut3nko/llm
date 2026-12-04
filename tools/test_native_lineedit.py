"""The line-editor tests of tools/lineedit_cases.py, run against the native editor (`llm lineedit-test`).

  python -I tools/test_native_lineedit.py

The test functions of lineedit_cases.py run unchanged: their `lineedit` module is replaced by adapters that send each
call to the native program. The native key reader is checked in a real terminal: a new Windows console with injected
key records, or a POSIX pty.
"""
import json
import os
import queue
import subprocess
import sys
import tempfile
import threading
import time
import types

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import lineedit_cases as T  # noqa: E402  (the tests, and their check() and FAILS)

# LLM_TEST_EXE: another build to test, for example while native/build/dev/llm.exe runs and cannot be replaced.
LLM = os.environ.get("LLM_TEST_EXE") or os.path.join(ROOT, "native", "build", "dev",
                                                    "llm.exe" if os.name == "nt" else "llm")


def enc_key(k):
    return list(k) if isinstance(k, tuple) else k


def dec_key(k):
    return tuple(k) if isinstance(k, list) else k


class Native:
    """One `llm lineedit-test` process; requests and replies are JSON lines."""

    def __init__(self, completer=None):
        self.completer = completer
        self.p = subprocess.Popen([LLM, "lineedit-test"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
                                  encoding="utf-8", bufsize=1)

    def ask(self, req):
        self.p.stdin.write(json.dumps(req) + "\n")
        self.p.stdin.flush()
        while True:
            r = json.loads(self.p.stdout.readline())
            if "ask" not in r:
                return r
            start, cands = self.completer(r["ask"])
            self.p.stdin.write(json.dumps({"start": start, "cands": cands}) + "\n")
            self.p.stdin.flush()


_SHARED = None


def shared():
    global _SHARED
    if _SHARED is None:
        _SHARED = Native()
    return _SHARED


class NativeVocabulary:
    def __init__(self):
        self.adds = []

    def add_text(self, text, weight=1):
        self.adds.append([text, weight])

    def complete(self, prefix):
        return shared().ask({"op": "word", "fn": "complete", "add": self.adds, "w": prefix})["r"]

    def correct(self, word):
        return shared().ask({"op": "word", "fn": "correct", "add": self.adds, "w": word})["r"]


class NativeEditor:
    def __init__(self, history=None, completer=None):
        self.n = Native(completer)
        self.n.ask({"op": "new", "history": list(history or []), "complete": completer is not None})
        self.state = {"text": "", "cursor": 0, "history": list(history or []), "ghost": ""}
        self._vocab = None

    @property
    def vocab(self):
        return self._vocab

    @vocab.setter
    def vocab(self, v):
        self._vocab = v
        self.n.ask({"op": "vocab", "add": v.adds if v else None})

    def feed(self, key):
        self.state = self.n.ask({"op": "feed", "keys": [enc_key(key)]})
        a = self.state["action"]
        if a is None:
            return None
        return (a[0], a[1]) if len(a) > 1 else (a[0],)

    def ghost(self):
        self.state = self.n.ask({"op": "feed", "keys": []})
        return self.state["ghost"]

    text = property(lambda self: self.state["text"])
    cursor = property(lambda self: self.state["cursor"])
    history = property(lambda self: self.state["history"])


def parse_vt(s):
    r = shared().ask({"op": "vt", "s": s})
    return dec_key(r["key"]), r["used"]


def fuzzy_files(query, files, limit=30):
    return shared().ask({"op": "fuzzy", "q": query, "files": files, "limit": limit})["r"]


def complete_path(fragment, base_dir, resolve=None, limit=60):
    return shared().ask({"op": "path", "fragment": fragment, "base": base_dir})["r"][:limit]


NATIVE = types.SimpleNamespace(Editor=NativeEditor, Vocabulary=NativeVocabulary, parse_vt=parse_vt,
                               fuzzy_files=fuzzy_files, complete_path=complete_path)


def test_mouse_vt():
    """SGR mouse reports (after CSI ?1006h): a left press is a click, everything else no key, and all are used up."""
    cases = {
        "\x1b[<0;12;5M": (("click", 12, 5), 10), "\x1b[<16;3;40M": (("click", 3, 40), 11),  # Ctrl+click
        "\x1b[<0;12;5m": (None, 10),   # release
        "\x1b[<2;12;5M": (None, 10),   # right button
        "\x1b[<32;12;5M": (None, 11),  # motion with the button down
        "\x1b[<64;12;5M": (None, 11),  # wheel
        "\x1b[<0;12M": (None, 8), "\x1b[<0;x;5M": (None, 6),  # the letter ends the sequence
        "\x1b[<0;12;5": (None, 0),
    }
    for seq, want in cases.items():
        T.check(f"native vt mouse {seq[1:]!r}", parse_vt(seq), want)


# --------------------------------------------------------------------------- the native key reader in a terminal
WIN_CHILD = r'''
import ctypes, json, queue, subprocess, sys, threading, time
from ctypes import wintypes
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

p = subprocess.Popen([sys.argv[1], "lineedit-test", "--read", "--idle", "6"], stdout=subprocess.PIPE, text=True,
                     encoding="utf-8")
got = queue.Queue()
threading.Thread(target=lambda: [got.put(json.loads(l)) for l in p.stdout], daemon=True).start()
first = got.get(timeout=30)
def take(wait):
    try:
        return got.get(timeout=wait)["k"]
    except queue.Empty:
        return None

ENH, CTRL, SHIFT, ALT = 0x100, 0x8, 0x10, 0x2
keys = [("up", 0x26, 0x48, "\0", ENH), ("down", 0x28, 0x50, "\0", ENH), ("left", 0x25, 0x4B, "\0", ENH),
        ("right", 0x27, 0x4D, "\0", ENH), ("home", 0x24, 0x47, "\0", ENH), ("end", 0x23, 0x4F, "\0", ENH),
        ("delete", 0x2E, 0x53, "\0", ENH), ("pgup", 0x21, 0x49, "\0", ENH), ("pgdn", 0x22, 0x51, "\0", ENH),
        ("ctrl-left", 0x25, 0x4B, "\0", ENH | CTRL), ("ctrl-right", 0x27, 0x4D, "\0", ENH | CTRL),
        ("delete-word", 0x2E, 0x53, "\0", ENH | CTRL), ("shift-tab", 0x09, 0x0F, "\t", SHIFT),
        ("a", 0x41, 0x1E, "a", 0), ("п", 0x47, 0x22, "п", 0), ("tab", 0x09, 0x0F, "\t", 0),
        ("backspace", 0x08, 0x0E, "\b", 0), ("ctrl-c", 0x43, 0x2E, "\x03", CTRL), ("enter", 0x0D, 0x1C, "\r", 0),
        ("newline", 0x0D, 0x1C, "\r", ALT), ("esc", 0x1B, 0x01, "\x1b", 0)]
out = [first]
for want, vk, scan, ch, st in keys:
    press(vk, scan, ch, st)
    k = take(5)
    time.sleep(0.05)
    out.append([want, k, take(0.1)])   # nothing may be left over
for c in "line one\rline two\r":       # a paste: Enter inside and at the end of a burst is not a submit
    press(0x0D if c == "\r" else 0x41, 0x1C if c == "\r" else 0x1E, c, 0)
paste = []
while True:
    k = take(1.0)
    if k is None:
        break
    paste.append(k)
out.append(["paste keys", paste])
p.kill()

class MOUSE(ctypes.Structure):
    _fields_ = [("x", wintypes.SHORT), ("y", wintypes.SHORT), ("buttons", wintypes.DWORD),
                ("state", wintypes.DWORD), ("flags", wintypes.DWORD)]
class MREC(ctypes.Structure):
    _fields_ = [("EventType", wintypes.WORD), ("pad", wintypes.WORD), ("Mouse", MOUSE)]
class INFO(ctypes.Structure):
    _fields_ = [("size", wintypes._COORD), ("cursor", wintypes._COORD), ("attr", wintypes.WORD),
                ("window", wintypes.SMALL_RECT), ("max", wintypes._COORD)]
cout = k32.CreateFileW("CONOUT$", 0xC0000000, 3, None, 3, 0, None)
info = INFO()
k32.GetConsoleScreenBufferInfo(cout, ctypes.byref(info))
def mouse(x, y, buttons, flags=0):
    r = MREC()
    r.EventType = 2
    r.Mouse = MOUSE(x, y, buttons, 0, flags)
    n = wintypes.DWORD()
    k32.WriteConsoleInputW(h, ctypes.byref(r), 1, ctypes.byref(n))
for mode in ("--mouse", None):
    args = [sys.argv[1], "lineedit-test", "--read", "--idle", "4"] + ([mode] if mode else [])
    p = subprocess.Popen(args, stdout=subprocess.PIPE, text=True, encoding="utf-8")
    got = queue.Queue()
    threading.Thread(target=lambda: [got.put(json.loads(l)) for l in p.stdout], daemon=True).start()
    got.get(timeout=30)
    time.sleep(0.3)
    top = info.window.Top
    mouse(7, top + 3, 1)      # left press: column 8, row 4 of the window
    mouse(7, top + 3, 0)      # release
    mouse(9, top + 3, 2)      # right press
    mouse(7, top + 3, 1, 1)   # a move with the button down
    press(0x41, 0x1E, "a", 0)
    keys = []
    while True:
        k = take(1.0)
        if k is None:
            break
        keys.append(k)
    p.kill()
    out.append(["mouse " + (mode or "off"), keys])
json.dump(out, open(sys.argv[2], "w", encoding="utf-8"))
'''


def test_windows_console():
    with tempfile.TemporaryDirectory() as d:
        child, res = os.path.join(d, "child.py"), os.path.join(d, "res.json")
        with open(child, "w", encoding="utf-8") as f:
            f.write(WIN_CHILD)
        subprocess.run([sys.executable, "-I", child, LLM, res], creationflags=subprocess.CREATE_NEW_CONSOLE, timeout=180)
        if not os.path.exists(res):
            T.check("native console child produced results", False, True)
            return
        rows = json.load(open(res, encoding="utf-8"))
    T.check("native reader starts in a console", rows[0], {"ready": True})
    mouse = {r[0]: r[1] for r in rows if isinstance(r, list) and str(r[0]).startswith("mouse ")}
    rows = [r for r in rows if not (isinstance(r, list) and str(r[0]).startswith("mouse "))]
    for want, got, extra in rows[1:-1]:
        T.check(f"native console key {want}", (got, extra), (want, None))
    T.check("native console left press is a click in window rows", mouse.get("mouse --mouse"), [["click", 8, 4], "a"])
    T.check("native console mouse records are dropped without --mouse", mouse.get("mouse off"), ["a"])
    ed = NativeEditor()
    acts = [a for a in (ed.feed(k) for k in rows[-1][1]) if a]
    T.check("native console paste keeps both lines, no submit", (ed.text, acts), ("line one\nline two\n", []))


def test_posix_pty():
    import pty
    master, slave = pty.openpty()
    p = subprocess.Popen([LLM, "lineedit-test", "--read", "--idle", "30"], stdin=slave, stdout=subprocess.PIPE,
                         text=True, encoding="utf-8")
    got = queue.Queue()
    threading.Thread(target=lambda: [got.put(json.loads(ln)) for ln in p.stdout], daemon=True).start()
    T.check("native reader starts on a pty", got.get(timeout=30), {"ready": True})

    def keys_for(data: bytes, wait=0.4):
        os.write(master, data)
        out, t_end = [], time.time() + wait
        while time.time() < t_end:
            try:
                out.append(dec_key(got.get(timeout=0.05)["k"]))
            except queue.Empty:
                pass
        return out

    T.check("pty arrows", keys_for(b"\x1b[A\x1b[B\x1b[C\x1b[D"), ["up", "down", "right", "left"])
    T.check("pty home/end/del", keys_for(b"\x1b[H\x1b[F\x1b[3~\x1bOH"), ["home", "end", "delete", "home"])
    T.check("pty ctrl arrows", keys_for(b"\x1b[1;5D\x1b[1;5C"), ["ctrl-left", "ctrl-right"])
    T.check("pty text + enter", keys_for("hi пр\r".encode()), ["h", "i", " ", "п", "р", "enter"])
    T.check("pty ctrl-c is a key, not a signal", keys_for(b"\x03"), ["ctrl-c"])
    T.check("pty lone esc", keys_for(b"\x1b"), ["esc"])
    T.check("pty alt-enter", keys_for(b"\x1b\r"), ["newline"])
    T.check("pty split sequence", keys_for(b"\x1b[") + keys_for(b"A"), ["up"])
    T.check("pty bracketed paste", keys_for(b"\x1b[200~a\rb\x1b[201~x"), [("paste", "a\rb"), "x"])
    T.check("pty unknown sequence swallowed", keys_for(b"\x1b[99;9uz"), ["z"])
    T.check("pty a UTF-8 character split over two reads", keys_for(b"\xd0") + keys_for(b"\xbf"), ["п"])
    T.check("pty a click is dropped without --mouse", keys_for(b"\x1b[<0;4;2Mz"), ["z"])
    p.kill()
    p = subprocess.Popen([LLM, "lineedit-test", "--read", "--idle", "30", "--mouse"], stdin=slave,
                         stdout=subprocess.PIPE, text=True, encoding="utf-8")
    got = queue.Queue()
    threading.Thread(target=lambda: [got.put(json.loads(ln)) for ln in p.stdout], daemon=True).start()
    got.get(timeout=30)
    T.check("pty a click with --mouse", keys_for(b"\x1b[<0;4;2M\x1b[<0;4;2mz"), [("click", 4, 2), "z"])
    p.kill()


# --------------------------------------------------------------------------- llm tui in a terminal
TUI_KEYS = list("hi") + ["\r"] + list("@no") + ["\t", "\r", "UP", "\r"] + list("/exit") + ["\r"]


def tui_repo(d):
    """A folder for `llm tui` with a file to complete and a scripted model that answers every task with "ok"."""
    open(os.path.join(d, "notes.txt"), "w").close()
    answers = os.path.join(d, "answers.jsonl")
    with open(answers, "w", encoding="utf-8") as f:
        for _ in range(4):
            f.write(json.dumps({"choices": [{"message": {"role": "assistant", "content": "ok"},
                                             "finish_reason": "stop"}]}) + "\n")
    return answers


def check_tui_output(raw: str, code, history_file: str):
    import re
    text = re.sub(r"\x1b\][^\x07]*\x07|\x1b\[[0-9;?]*[A-Za-z]", "", raw).replace("\r", "\n")
    hist = []
    if os.path.exists(history_file):
        hist = [json.loads(ln).strip() for ln in open(history_file, encoding="utf-8") if ln.strip()]
    T.check("tui exits on /exit", code, 0)
    T.check("tui takes the typed line as a task", hist[:1] == ["hi"] and "Added to the task queue (#" in text, True)
    T.check("tui completes @file with Tab", hist[1:2], ["@notes.txt"])
    T.check("tui Up recalls the last line", hist[2:4], ["@notes.txt", "/exit"])
    T.check("tui runs a task with the model before /exit stops it", "Finished User Task #1" in text, True)


WIN_TUI_CHILD = r'''
import ctypes, os, subprocess, sys, threading, time
from ctypes import wintypes
k32 = ctypes.windll.kernel32
class KEY(ctypes.Structure):
    _fields_ = [("bKeyDown", wintypes.BOOL), ("wRepeatCount", wintypes.WORD), ("wVirtualKeyCode", wintypes.WORD),
                ("wVirtualScanCode", wintypes.WORD), ("uChar", wintypes.WCHAR), ("dwControlKeyState", wintypes.DWORD)]
class REC(ctypes.Structure):
    _fields_ = [("EventType", wintypes.WORD), ("pad", wintypes.WORD), ("Key", KEY)]
h = k32.CreateFileW("CONIN$", 0xC0000000, 3, None, 3, 0, None)
def press(vk, ch="\0", state=0):
    recs = (REC * 2)()
    for i, down in enumerate((1, 0)):
        recs[i].EventType = 1
        recs[i].Key = KEY(down, 1, vk, 0, ch, state)
    n = wintypes.DWORD()
    k32.WriteConsoleInputW(h, recs, 2, ctypes.byref(n))
llm, repo, out_file, keys, answers = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4].split("\x1f"), sys.argv[5]
env = dict(os.environ, USERPROFILE=repo, LLM_VAULT="off")  # never the user's own vault
p = subprocess.Popen([llm, "tui", repo, "--script-model", answers], stdout=subprocess.PIPE, env=env)
chunks = []
threading.Thread(target=lambda: [chunks.append(b) for b in iter(lambda: p.stdout.read(1), b"")], daemon=True).start()
time.sleep(2.0)
for k in keys:
    if k == "UP":
        press(0x26, "\0", 0x100)
    elif k == "\r":
        press(0x0D, "\r")
    elif k == "\t":
        press(0x09, "\t")
    else:
        press(ord(k.upper()) if k.isalnum() else 0, k)
    time.sleep(0.25)   # a person's pace: no Enter is taken for a paste
try:
    code = p.wait(60)
except subprocess.TimeoutExpired:
    p.kill()
    code = "timeout"
time.sleep(0.3)
open(out_file, "w", encoding="utf-8").write(repr(code) + "\n" + b"".join(chunks).decode("utf-8", "replace"))
'''


def test_windows_tui():
    with tempfile.TemporaryDirectory() as d:
        answers = tui_repo(d)
        child, res = os.path.join(d, "child.py"), os.path.join(d, "res.txt")
        with open(child, "w", encoding="utf-8") as f:
            f.write(WIN_TUI_CHILD)
        subprocess.run([sys.executable, "-I", child, LLM, d, res, "\x1f".join(TUI_KEYS), answers],
                       creationflags=subprocess.CREATE_NEW_CONSOLE, timeout=120)
        if not os.path.exists(res):
            T.check("tui console child produced results", False, True)
            return
        code, _, raw = open(res, encoding="utf-8").read().partition("\n")
        check_tui_output(raw, eval(code), os.path.join(d, ".llm", "state", "tui-history.jsonl"))


WIN_CLICK_CHILD = r"""
import ctypes, os, subprocess, sys, time
from ctypes import wintypes
k32 = ctypes.windll.kernel32
class KEY(ctypes.Structure):
    _fields_ = [("bKeyDown", wintypes.BOOL), ("wRepeatCount", wintypes.WORD), ("wVirtualKeyCode", wintypes.WORD),
                ("wVirtualScanCode", wintypes.WORD), ("uChar", wintypes.WCHAR), ("dwControlKeyState", wintypes.DWORD)]
class REC(ctypes.Structure):
    _fields_ = [("EventType", wintypes.WORD), ("pad", wintypes.WORD), ("Key", KEY)]
class MOUSE(ctypes.Structure):
    _fields_ = [("x", wintypes.SHORT), ("y", wintypes.SHORT), ("buttons", wintypes.DWORD),
                ("state", wintypes.DWORD), ("flags", wintypes.DWORD)]
class MREC(ctypes.Structure):
    _fields_ = [("EventType", wintypes.WORD), ("pad", wintypes.WORD), ("Mouse", MOUSE)]
class INFO(ctypes.Structure):
    _fields_ = [("size", wintypes._COORD), ("cursor", wintypes._COORD), ("attr", wintypes.WORD),
                ("window", wintypes.SMALL_RECT), ("max", wintypes._COORD)]
cin = k32.CreateFileW("CONIN$", 0xC0000000, 3, None, 3, 0, None)
cout = k32.CreateFileW("CONOUT$", 0xC0000000, 3, None, 3, 0, None)
def type_text(text):
    for ch in text:
        recs = (REC * 2)()
        for i, down in enumerate((1, 0)):
            recs[i].EventType = 1
            recs[i].Key = KEY(down, 1, 0x0D if ch == "\r" else 0, 0, ch, 0)
        n = wintypes.DWORD()
        k32.WriteConsoleInputW(cin, recs, 2, ctypes.byref(n))
        time.sleep(0.05)
def screen():
    info = INFO()
    k32.GetConsoleScreenBufferInfo(cout, ctypes.byref(info))
    rows = []
    for y in range(info.window.Top, info.window.Bottom + 1):
        buf = ctypes.create_unicode_buffer(info.size.X)
        n = wintypes.DWORD()
        k32.ReadConsoleOutputCharacterW(cout, buf, info.size.X, wintypes._COORD(0, y), ctypes.byref(n))
        rows.append((y, buf.value[:n.value].rstrip()))
    return rows
llm, repo, answers, out_file = sys.argv[1:5]
env = dict(os.environ, USERPROFILE=repo, LLM_VAULT="off", LLM_NOTIFY="0")
p = subprocess.Popen([llm, "tui", repo, "--ask", "--script-model", answers], env=env)   # this console is its terminal
time.sleep(2.0)
type_text("name the new flag\r")
target = None
end = time.time() + 30
while time.time() < end and target is None:
    time.sleep(0.3)
    # The options above the prompt: "   [2] --beta" (the scrollback box line starts with "|").
    hits = [y for y, line in screen() if line.startswith("   [2] --beta")]
    target = hits[-1] if hits else None
log = ["option row %r" % target]
if target is not None:
    time.sleep(0.5)          # the TUI turns clicks on within 0.1 s of drawing the options
    for buttons in (1, 0):   # press and release on the option
        r = MREC()
        r.EventType = 2
        r.Mouse = MOUSE(6, target, buttons, 0, 0)
        n = wintypes.DWORD()
        k32.WriteConsoleInputW(cin, ctypes.byref(r), 1, ctypes.byref(n))
    end = time.time() + 30
    while time.time() < end and not any("Finished User Task #1" in line for _, line in screen()):
        time.sleep(0.3)
log += [line for _, line in screen()]
type_text("/exit\r")
try:
    code = p.wait(30)
except subprocess.TimeoutExpired:
    p.kill()
    code = "timeout"
open(out_file, "w", encoding="utf-8").write(repr(code) + "\n" + "\n".join(log))
"""


def test_windows_tui_click():
    """A click on an option above the prompt answers the worker's question, in a real console."""
    with tempfile.TemporaryDirectory() as d:
        answers = os.path.join(d, "answers.jsonl")
        with open(answers, "w", encoding="utf-8") as f:
            ask = {"id": "c1", "type": "function", "function": {
                "name": "AskUser", "arguments": json.dumps({"question": "Which flag name?",
                                                            "options": ["--alpha", "--beta", "--gamma"]})}}
            f.write(json.dumps({"choices": [{"message": {"role": "assistant", "content": "", "tool_calls": [ask]},
                                             "finish_reason": "tool_calls"}]}) + "\n")
            f.write(json.dumps({"choices": [{"message": {"role": "assistant", "content": "Using it."},
                                             "finish_reason": "stop"}]}) + "\n")
        child, res = os.path.join(d, "child.py"), os.path.join(d, "res.txt")
        with open(child, "w", encoding="utf-8") as f:
            f.write(WIN_CLICK_CHILD)
        subprocess.run([sys.executable, "-I", child, LLM, d, answers, res],
                       creationflags=subprocess.CREATE_NEW_CONSOLE, timeout=150)
        if not os.path.exists(res):
            T.check("tui click child produced results", False, True)
            return
        code, _, text = open(res, encoding="utf-8").read().partition("\n")
        T.check("tui click: the options are drawn above the prompt", "option row None" not in text, True)
        T.check("tui click: the clicked option is the answer", "answer: --beta" in text, True)
        T.check("tui click: the task finishes after the answer", "Finished User Task #1" in text, True)
        T.check("tui click: exits on /exit", code, "0")
        if "answer: --beta" not in text:
            print(text[-3000:])


WIN_SESSIONS_CHILD = r"""
import ctypes, os, subprocess, sys, time
from ctypes import wintypes
k32 = ctypes.windll.kernel32
class KEY(ctypes.Structure):
    _fields_ = [("bKeyDown", wintypes.BOOL), ("wRepeatCount", wintypes.WORD), ("wVirtualKeyCode", wintypes.WORD),
                ("wVirtualScanCode", wintypes.WORD), ("uChar", wintypes.WCHAR), ("dwControlKeyState", wintypes.DWORD)]
class REC(ctypes.Structure):
    _fields_ = [("EventType", wintypes.WORD), ("pad", wintypes.WORD), ("Key", KEY)]
class MOUSE(ctypes.Structure):
    _fields_ = [("x", wintypes.SHORT), ("y", wintypes.SHORT), ("buttons", wintypes.DWORD),
                ("state", wintypes.DWORD), ("flags", wintypes.DWORD)]
class MREC(ctypes.Structure):
    _fields_ = [("EventType", wintypes.WORD), ("pad", wintypes.WORD), ("Mouse", MOUSE)]
class INFO(ctypes.Structure):
    _fields_ = [("size", wintypes._COORD), ("cursor", wintypes._COORD), ("attr", wintypes.WORD),
                ("window", wintypes.SMALL_RECT), ("max", wintypes._COORD)]
cin = k32.CreateFileW("CONIN$", 0xC0000000, 3, None, 3, 0, None)
cout = k32.CreateFileW("CONOUT$", 0xC0000000, 3, None, 3, 0, None)
def type_text(text):
    for ch in text:
        recs = (REC * 2)()
        for i, down in enumerate((1, 0)):
            recs[i].EventType = 1
            recs[i].Key = KEY(down, 1, 0x0D if ch == "\r" else 0, 0, ch, 0)
        n = wintypes.DWORD()
        k32.WriteConsoleInputW(cin, recs, 2, ctypes.byref(n))
        time.sleep(0.05)
def screen():
    info = INFO()
    k32.GetConsoleScreenBufferInfo(cout, ctypes.byref(info))
    rows = []
    for y in range(info.window.Top, info.window.Bottom + 1):
        buf = ctypes.create_unicode_buffer(info.size.X)
        n = wintypes.DWORD()
        k32.ReadConsoleOutputCharacterW(cout, buf, info.size.X, wintypes._COORD(0, y), ctypes.byref(n))
        rows.append((y, buf.value[:n.value].rstrip()))
    return rows
def click(x, y):
    for buttons in (1, 0):
        r = MREC()
        r.EventType = 2
        r.Mouse = MOUSE(x, y, buttons, 0, 0)
        n = wintypes.DWORD()
        k32.WriteConsoleInputW(cin, ctypes.byref(r), 1, ctypes.byref(n))
def button_of(row_label, label):
    # A pinned row starts with " [N] " and has the buttons; a scrollback row starts with "  [N] ".
    for y, line in reversed(screen()):
        if line.startswith(" " + row_label + " ") and label in line:
            return line.index(label) + 1, y
    return None
def wait_for(text, seconds=20):
    end = time.time() + seconds
    while time.time() < end:
        if any(text in line for _, line in screen()):
            return True
        time.sleep(0.3)
    return False
llm, repo, out_file = sys.argv[1:4]
env = dict(os.environ, USERPROFILE=repo, LLM_VAULT="off", LLM_NOTIFY="0")
p = subprocess.Popen([llm, "tui", repo], env=env)   # this console is its terminal
time.sleep(2.0)
log = []
type_text("/sessions\r")
time.sleep(1.5)
at = button_of("[3]", "[delete]")
log.append("delete at %r" % (at,))
if at:
    time.sleep(0.5)   # clicks are on within 0.1 s of drawing the list
    click(*at)
    log.append("deleted %r" % wait_for("Deleted session 20260101-000001"))
    time.sleep(1.0)
at = button_of("[1]", "[join]")
log.append("join at %r" % (at,))
if at:
    click(*at)
    log.append("joined %r" % wait_for("Attached session 20260101-000003"))
log += [line for _, line in screen()]
type_text("/exit\r")
try:
    code = p.wait(30)
except subprocess.TimeoutExpired:
    p.kill()
    code = "timeout"
open(out_file, "w", encoding="utf-8").write(repr(code) + "\n" + "\n".join(log))
"""


def test_windows_tui_sessions_click():
    """/sessions pins the sessions with [join] and [delete]; clicks on them work, in a real console."""
    with tempfile.TemporaryDirectory() as d:
        sess = os.path.join(d, ".llm", "state", "sessions")
        os.makedirs(sess)
        # Answered already: a fresh home asks the permission questions first, and the typed /sessions would answer one.
        os.makedirs(os.path.join(d, ".llm", "config"))
        with open(os.path.join(d, ".llm", "config", "permissions.json"), "w", encoding="utf-8") as f:
            json.dump({"shell": True}, f)
        for i, name in enumerate(["20260101-000001", "20260101-000002", "20260101-000003"]):
            p = os.path.join(sess, name + ".jsonl")
            with open(p, "w", encoding="utf-8") as f:
                f.write(json.dumps({"role": "system", "content": "s"}) + "\n")
                f.write(json.dumps({"role": "user", "content": "TASK:\ntask of " + name}) + "\n")
            os.utime(p, (time.time() - 100 + i, time.time() - 100 + i))
        child, res = os.path.join(d, "child.py"), os.path.join(d, "res.txt")
        with open(child, "w", encoding="utf-8") as f:
            f.write(WIN_SESSIONS_CHILD)
        subprocess.run([sys.executable, "-I", child, LLM, d, res], creationflags=subprocess.CREATE_NEW_CONSOLE,
                       timeout=150)
        if not os.path.exists(res):
            T.check("tui sessions child produced results", False, True)
            return
        code, _, text = open(res, encoding="utf-8").read().partition("\n")
        T.check("tui sessions: the rows have [delete]", "delete at None" not in text, True)
        T.check("tui sessions: a click on [delete] deletes that session",
                ("deleted True" in text, os.path.exists(os.path.join(sess, "deleted", "20260101-000001.jsonl"))),
                (True, True))
        T.check("tui sessions: a click on [join] joins that session", "joined True" in text, True)
        T.check("tui sessions: exits on /exit", code, "0")
        if "joined True" not in text:
            print(text[-3000:])


WIN_ESC_CHILD = r"""
import ctypes, os, subprocess, sys, time
from ctypes import wintypes
k32 = ctypes.windll.kernel32
class KEY(ctypes.Structure):
    _fields_ = [("bKeyDown", wintypes.BOOL), ("wRepeatCount", wintypes.WORD), ("wVirtualKeyCode", wintypes.WORD),
                ("wVirtualScanCode", wintypes.WORD), ("uChar", wintypes.WCHAR), ("dwControlKeyState", wintypes.DWORD)]
class REC(ctypes.Structure):
    _fields_ = [("EventType", wintypes.WORD), ("pad", wintypes.WORD), ("Key", KEY)]
class INFO(ctypes.Structure):
    _fields_ = [("size", wintypes._COORD), ("cursor", wintypes._COORD), ("attr", wintypes.WORD),
                ("window", wintypes.SMALL_RECT), ("max", wintypes._COORD)]
cin = k32.CreateFileW("CONIN$", 0xC0000000, 3, None, 3, 0, None)
cout = k32.CreateFileW("CONOUT$", 0xC0000000, 3, None, 3, 0, None)
def key(vk, ch):
    recs = (REC * 2)()
    for i, down in enumerate((1, 0)):
        recs[i].EventType = 1
        recs[i].Key = KEY(down, 1, vk, 0, ch, 0)
    n = wintypes.DWORD()
    k32.WriteConsoleInputW(cin, recs, 2, ctypes.byref(n))
    time.sleep(0.05)
def type_text(text):
    for ch in text:
        key(0x0D if ch == "\r" else 0, ch)
def screen():
    info = INFO()
    k32.GetConsoleScreenBufferInfo(cout, ctypes.byref(info))
    rows = []
    for y in range(info.window.Top, info.window.Bottom + 1):
        buf = ctypes.create_unicode_buffer(info.size.X)
        n = wintypes.DWORD()
        k32.ReadConsoleOutputCharacterW(cout, buf, info.size.X, wintypes._COORD(0, y), ctypes.byref(n))
        rows.append(buf.value[:n.value].rstrip())
    return rows
def wait_for(text, seconds=30):
    end = time.time() + seconds
    while time.time() < end:
        if any(text in line for line in screen()):
            return True
        time.sleep(0.3)
    return False
llm, repo, answers, out_file = sys.argv[1:5]
env = dict(os.environ, USERPROFILE=repo, LLM_VAULT="off", LLM_NOTIFY="0")
p = subprocess.Popen([llm, "tui", repo, "--script-model", answers], env=env)   # this console is its terminal
log = ["idle hint %r" % wait_for("Enter run a task", 20)]
type_text("wait for the slow command\r")
log.append("busy hint %r" % wait_for("Esc stop this step"))
time.sleep(1.0)
key(0x1B, "\x1b")
log.append("stopping %r" % wait_for("Stopping the current step (Esc)", 10))
log.append("stopped %r" % wait_for("Stopped: User Task #1", 40))
log += screen()
type_text("/exit\r")
try:
    code = p.wait(30)
except subprocess.TimeoutExpired:
    p.kill()
    code = "timeout"
open(out_file, "w", encoding="utf-8").write(repr(code) + "\n" + "\n".join(log))
"""


WIN_CONTINUE_CHILD = WIN_ESC_CHILD[:WIN_ESC_CHILD.index("llm, repo, answers, out_file")] + r"""
llm, repo, answers, out_file = sys.argv[1:5]
env = dict(os.environ, USERPROFILE=repo, LLM_VAULT="off", LLM_NOTIFY="0")
p = subprocess.Popen([llm, "tui", repo, "--script-model", answers], env=env)   # this console is its terminal
log = ["idle %r" % wait_for("Enter run a task", 20)]
type_text("/continue\r")
log.append("nothing %r" % wait_for("Nothing to continue.", 10))
type_text("/status\r")
log.append("alive %r" % wait_for("Worker: idle", 10))
log += screen()
type_text("/exit\r")
try:
    code = p.wait(20)
except subprocess.TimeoutExpired:
    p.kill()
    code = "timeout"
open(out_file, "w", encoding="utf-8").write(repr(code) + "\n" + "\n".join(log))
"""


def test_windows_tui_continue_with_nothing_saved():
    """/continue with no saved work answers and the TUI stays alive: its message was printed under the queue lock,
    and in a terminal the redraw of the prompt took that lock again."""
    with tempfile.TemporaryDirectory() as d:
        os.makedirs(os.path.join(d, ".llm", "config"))
        with open(os.path.join(d, ".llm", "config", "permissions.json"), "w", encoding="utf-8") as f:
            json.dump({"shell": True}, f)
        answers = os.path.join(d, "answers.jsonl")
        open(answers, "w", encoding="utf-8").close()
        child, res = os.path.join(d, "child.py"), os.path.join(d, "res.txt")
        with open(child, "w", encoding="utf-8") as f:
            f.write(WIN_CONTINUE_CHILD)
        subprocess.run([sys.executable, "-I", child, LLM, d, answers, res], creationflags=subprocess.CREATE_NEW_CONSOLE,
                       timeout=120)
        if not os.path.exists(res):
            T.check("tui continue child produced results", False, True)
            return
        code, _, text = open(res, encoding="utf-8").read().partition("\n")
        T.check("tui /continue: says there is nothing", "nothing True" in text, True)
        T.check("tui /continue: the TUI still answers", "alive True" in text, True)
        T.check("tui /continue: exits on /exit", code, "0")
        if "alive True" not in text:
            print(text[-2000:])


def test_windows_tui_hints_and_esc():
    """The hint line shows the keys of the state, and Esc on an empty prompt stops a running step."""
    with tempfile.TemporaryDirectory() as d:
        os.makedirs(os.path.join(d, ".llm", "config"))
        with open(os.path.join(d, ".llm", "config", "permissions.json"), "w", encoding="utf-8") as f:
            json.dump({"shell": True}, f)
        answers = os.path.join(d, "answers.jsonl")
        slow = {"id": "c1", "type": "function", "function": {
            "name": "Bash", "arguments": json.dumps({"command": 'python -c "import time; time.sleep(20)"'})}}
        with open(answers, "w", encoding="utf-8") as f:
            f.write(json.dumps({"choices": [{"message": {"role": "assistant", "content": "", "tool_calls": [slow]},
                                             "finish_reason": "tool_calls"}]}) + "\n")
            f.write(json.dumps({"choices": [{"message": {"role": "assistant", "content": "done"},
                                             "finish_reason": "stop"}]}) + "\n")
        child, res = os.path.join(d, "child.py"), os.path.join(d, "res.txt")
        with open(child, "w", encoding="utf-8") as f:
            f.write(WIN_ESC_CHILD)
        subprocess.run([sys.executable, "-I", child, LLM, d, answers, res], creationflags=subprocess.CREATE_NEW_CONSOLE,
                       timeout=180)
        if not os.path.exists(res):
            T.check("tui esc child produced results", False, True)
            return
        code, _, text = open(res, encoding="utf-8").read().partition("\n")
        T.check("tui hints: the idle hint line", "idle hint True" in text, True)
        T.check("tui hints: the hint line while a step runs", "busy hint True" in text, True)
        T.check("tui esc: Esc stops the running step", ("stopping True" in text, "stopped True" in text), (True, True))
        T.check("tui esc: exits on /exit", code, "0")
        if "stopped True" not in text:
            print(text[-3000:])


def test_posix_tui():
    import pty
    with tempfile.TemporaryDirectory() as d:
        answers = tui_repo(d)
        master, slave = pty.openpty()
        p = subprocess.Popen([LLM, "tui", d, "--script-model", answers], stdin=slave, stdout=subprocess.PIPE,
                             env=dict(os.environ, XDG_STATE_HOME=d, LLM_VAULT="off"))
        chunks = []
        threading.Thread(target=lambda: [chunks.append(b) for b in iter(lambda: p.stdout.read(1), b"")], daemon=True).start()
        time.sleep(1.5)
        for k in TUI_KEYS:
            os.write(master, b"\x1b[A" if k == "UP" else k.encode())
            time.sleep(0.25)
        try:
            code = p.wait(60)
        except subprocess.TimeoutExpired:
            p.kill()
            code = "timeout"
        time.sleep(0.3)
        check_tui_output(b"".join(chunks).decode("utf-8", "replace"), code, os.path.join(d, "llm", "tui-history.jsonl"))


# --------------------------------------------------------------------------- OSC 8 links
def link(url, text):
    return f"\x1b]8;;{url}\x1b\\{text}\x1b]8;;\x1b\\"


def test_links():
    import tempfile
    check = T.check
    with tempfile.TemporaryDirectory() as d:
        d = os.path.realpath(d)
        os.makedirs(os.path.join(d, "src", "sub"))
        for f in ("src/main.cpp", "src/sub/a b.txt", "README.md"):
            open(os.path.join(d, f), "w").close()
        n = shared()

        def lk(text, cwd=""):
            return n.ask({"op": "links", "text": text, "root": d, "cwd": cwd})["r"]

        def url(p):
            return n.ask({"op": "links", "file": p})["url"]

        main_url = url(os.path.join(d, "src", "main.cpp"))
        check("file url form", main_url.startswith("file:///") and main_url.endswith("/src/main.cpp")
              and "\\" not in main_url, True)
        check("file url escapes a space", url(os.path.join(d, "src", "sub", "a b.txt")).endswith("/a%20b.txt"), True)
        if os.name == "nt":
            check("file url of a drive path", url(r"C:\x\y.txt"), "file:///C:/x/y.txt")
            check("file url of a wsl path", url(r"\\wsl.localhost\archlinux\home\u\x"),
                  "file://wsl.localhost/archlinux/home/u/x")
        else:
            check("file url of a posix path", url("/home/u/x"), "file:///home/u/x")

        check("relative path with a line suffix",
              lk("see src/main.cpp:42 now"), "see " + link(main_url, "src/main.cpp:42") + " now")
        check("line and column, sentence full stop stays outside",
              lk("at src/main.cpp:42:7."), "at " + link(main_url, "src/main.cpp:42:7") + ".")
        check("backticks around a path", lk("`src/main.cpp`"), "`" + link(main_url, "src/main.cpp") + "`")
        check("file name at the root", lk("read README.md first"),
              "read " + link(url(os.path.join(d, "README.md")), "README.md") + " first")
        check("relative to the cwd before the root", lk("main.cpp", cwd=os.path.join(d, "src")),
              link(main_url, "main.cpp"))
        absp = os.path.join(d, "src", "main.cpp")
        check("absolute path kept as written", lk(f"wrote {absp}"), f"wrote {link(main_url, absp)}")
        check("@mention", lk("@src/main.cpp"), "@" + link(main_url, "src/main.cpp"))
        check("missing file is not linked", lk("see src/nothing.cpp and e.g. 1.5"), "see src/nothing.cpp and e.g. 1.5")
        check("plain words and slash commands are not linked", lk("/pipeline <goal> | src"), "/pipeline <goal> | src")
        check("url", lk("docs: https://example.com/a?b=1&c=2."),
              "docs: " + link("https://example.com/a?b=1&c=2", "https://example.com/a?b=1&c=2") + ".")
        check("url in parentheses", lk("(see https://x.org/w/A_(b))"),
              "(see " + link("https://x.org/w/A_(b)", "https://x.org/w/A_(b)") + ")")
        check("url inside a word is not linked", lk("xhttps://a.b"), "xhttps://a.b")
        check("markdown link to a path", lk("open [main.cpp](src/main.cpp:3) here"),
              "open " + link(main_url, "main.cpp") + " here")
        check("markdown link to a url", lk("[docs](https://example.com)"), link("https://example.com", "docs"))
        check("markdown link to a missing path stays", lk("[x](src/none.cpp)"), "[x](src/none.cpp)")
        check("brackets without a link", lk("[harness] verify PASS"), "[harness] verify PASS")
        dimmed = "\x1b[2m  src/main.cpp\x1b[0m"
        check("path right after a color code", lk(dimmed), "\x1b[2m  " + link(main_url, "src/main.cpp") + "\x1b[0m")
        check("path right after an SGR without a space",
              lk("\x1b[36msrc/main.cpp\x1b[0m"), "\x1b[36m" + link(main_url, "src/main.cpp") + "\x1b[0m")
        already = link("https://a.b", "x")
        check("existing links unchanged", lk(already), already)


if __name__ == "__main__":
    if not os.path.isfile(LLM):
        sys.exit(f"build native llm first: {LLM}")
    T.lineedit = NATIVE
    T.test_suggestions()
    T.test_editor()
    T.test_completion_cycle()
    T.test_parse_vt()
    test_mouse_vt()
    T.test_helpers()
    test_links()
    if os.name == "nt":
        test_windows_console()
        test_windows_tui()
        test_windows_tui_click()
        test_windows_tui_sessions_click()
        test_windows_tui_hints_and_esc()
        test_windows_tui_continue_with_nothing_saved()
    else:
        test_posix_pty()
        test_posix_tui()
    print(f"\n{len(T.FAILS)} failure(s)" + (": " + ", ".join(T.FAILS) if T.FAILS else ""))
    sys.exit(1 if T.FAILS else 0)
