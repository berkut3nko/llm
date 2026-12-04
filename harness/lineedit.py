"""lineedit - cross-platform single-line editor for the TUI (stdlib only).

Three independent parts, so each can be tested without a real terminal:
  KeyReader   raw keystrokes -> key names. Windows console (msvcrt) and POSIX tty (termios) backends.
  Editor      pure editing state: buffer, cursor, history with draft, Tab completion cycling.
  fuzzy/paths completion helpers used by the TUI.

Keys are plain strings: a single printable character, or a name such as "up", "ctrl-left", "enter",
"newline", "tab". A bracketed paste arrives as ("paste", text).
"""
import codecs
import os
import re
import sys
import time

# VT sequences (after ESC) -> key name. Shared by the POSIX reader and the Windows VT-input fallback.
VT_KEYS = {
    "[A": "up", "[B": "down", "[C": "right", "[D": "left", "OA": "up", "OB": "down", "OC": "right", "OD": "left",
    "[H": "home", "[F": "end", "OH": "home", "OF": "end", "[1~": "home", "[4~": "end", "[7~": "home", "[8~": "end",
    "[2~": "insert", "[3~": "delete", "[5~": "pgup", "[6~": "pgdn", "[Z": "shift-tab",
    "[1;5C": "ctrl-right", "[1;5D": "ctrl-left", "[1;3C": "ctrl-right", "[1;3D": "ctrl-left",
    "[5C": "ctrl-right", "[5D": "ctrl-left", "[1;5A": "up", "[1;5B": "down", "[3;5~": "delete-word",
    "[1;2A": "up", "[1;2B": "down", "[1;2C": "right", "[1;2D": "left",
}
# Windows console scan codes that follow a \x00 or \xe0 prefix.
WIN_SCAN = {
    "H": "up", "P": "down", "K": "left", "M": "right", "G": "home", "O": "end", "S": "delete", "R": "insert",
    "I": "pgup", "Q": "pgdn", "s": "ctrl-left", "t": "ctrl-right", "\x93": "delete-word",
    "\x8d": "up", "\x91": "down", "w": "home", "u": "end",
}
CTRL = {
    "\r": "enter", "\n": "newline", "\t": "tab", "\x08": "backspace", "\x7f": "backspace", "\x03": "ctrl-c",
    "\x11": "ctrl-q", "\x0c": "ctrl-l", "\x15": "ctrl-u", "\x0b": "ctrl-k", "\x17": "ctrl-w", "\x01": "home",
    "\x05": "end", "\x04": "ctrl-d", "\x02": "left", "\x06": "right", "\x10": "up", "\x0e": "down",
}
PASTE_BURST = 8  # keys read back-to-back with no idle gap: a human cannot do that, a paste does


def _name(ch: str):
    if ch in CTRL:
        return CTRL[ch]
    return ch if ch >= " " else None


class WindowsKeyReader:
    """Reads the Windows console through msvcrt (works in conhost, Windows Terminal and ConPTY hosts)."""

    def __init__(self, keep_mode=None):
        import msvcrt
        self.m = msvcrt
        self.keep_mode = keep_mode  # callable that re-asserts the console input mode (child processes change it)
        self._burst = 0
        self._last_mode = 0.0

    def close(self):
        pass

    def read(self, timeout: float = 0.02):
        m = self.m
        if not m.kbhit():
            self._burst = 0
            now = time.time()
            if self.keep_mode and now - self._last_mode >= 1.0:
                self.keep_mode()
                self._last_mode = now
            time.sleep(timeout)
            return None
        ch = m.getwch()
        self._burst += 1
        if ch in ("\x00", "\xe0"):
            # The scan code is already buffered inside the C runtime, so kbhit() is False for it: read it directly.
            return WIN_SCAN.get(m.getwch())
        if ch == "\x1b":
            seq, t_end = "", time.time() + 0.03
            while time.time() < t_end and len(seq) < 8:
                if m.kbhit():
                    seq += m.getwch()
                    if seq == "\r":
                        return "newline"  # Alt+Enter
                    if len(seq) >= 2 and (seq[-1].isalpha() or seq[-1] == "~"):
                        break
                else:
                    time.sleep(0.002)
            if not seq:
                return "esc"
            return VT_KEYS.get(seq)
        if ch == "\r":
            # Pasted text arrives as a burst of keys; Enter inside or at the end of a burst is a line break.
            if m.kbhit() or self._burst >= PASTE_BURST:
                return "newline"
            return "enter"
        return _name(ch)


class PosixKeyReader:
    """Raw-mode tty reader with escape-sequence decoding and bracketed paste (Linux, macOS, WSL)."""

    def __init__(self, fd: int | None = None, out=None):
        import termios
        self.termios = termios
        self.fd = sys.stdin.fileno() if fd is None else fd
        self.out = out if out is not None else sys.stdout
        self.saved = None
        self.dec = codecs.getincrementaldecoder("utf-8")("replace")
        self.pending = ""
        self._esc_since = 0.0
        try:
            self.saved = termios.tcgetattr(self.fd)
            new = termios.tcgetattr(self.fd)
            new[0] &= ~(termios.ICRNL | termios.INLCR | termios.IXON)          # Enter stays \r, Ctrl+Q/S reach us
            new[3] &= ~(termios.ICANON | termios.ECHO | termios.ISIG | termios.IEXTEN)
            new[6][termios.VMIN], new[6][termios.VTIME] = 1, 0
            termios.tcsetattr(self.fd, termios.TCSADRAIN, new)
            self.out.write("\x1b[?2004h")  # bracketed paste on
            self.out.flush()
        except Exception:
            self.saved = None
        import atexit
        atexit.register(self.close)

    def close(self):
        if self.saved is not None:
            try:
                self.out.write("\x1b[?2004l")
                self.out.flush()
                self.termios.tcsetattr(self.fd, self.termios.TCSADRAIN, self.saved)
            except Exception:
                pass
            self.saved = None

    def _fill(self, timeout: float) -> bool:
        import select
        r, _, _ = select.select([self.fd], [], [], timeout)
        if not r:
            return False
        data = os.read(self.fd, 4096)
        if not data:
            raise EOFError
        self.pending += self.dec.decode(data)
        return True

    def read(self, timeout: float = 0.05):
        if not self.pending:
            try:
                if not self._fill(timeout):
                    return None
            except EOFError:
                return "eof"
        key, used = parse_vt(self.pending)
        if used:
            self._esc_since = 0.0
            self.pending = self.pending[used:]
            return key
        # Incomplete sequence: wait for the rest. A lone ESC that stays alone for 50 ms is the Esc key; a started
        # sequence gets 0.5 s (slow SSH links) and is then dropped whole; an unfinished paste keeps collecting.
        if not self._esc_since:
            self._esc_since = time.time()
        try:
            if self._fill(0.03):
                return None
        except EOFError:
            return "eof"
        lone = self.pending == "\x1b"
        if self.pending.startswith("\x1b[200~") or time.time() - self._esc_since < (0.05 if lone else 0.5):
            return None
        self._esc_since = 0.0
        self.pending = ""
        return "esc" if lone else None


def parse_vt(s: str):
    """Decodes one key from the front of `s`. Returns (key_or_None, chars_used); used == 0 means 'need more'."""
    ch = s[0]
    if ch != "\x1b":
        return _name(ch), 1
    if len(s) == 1:
        return None, 0
    if s.startswith("\x1b[200~"):
        end = s.find("\x1b[201~")
        if end < 0:
            return None, 0
        return ("paste", s[6:end]), end + 6
    nxt = s[1]
    if nxt == "[":
        i = 2
        while i < len(s) and not ("@" <= s[i] <= "~"):
            i += 1
        if i >= len(s):
            return None, 0
        return VT_KEYS.get(s[1:i + 1]), i + 1
    if nxt == "O":
        if len(s) < 3:
            return None, 0
        return VT_KEYS.get(s[1:3]), 3
    if nxt in ("\r", "\n"):
        return "newline", 2          # Alt+Enter
    if nxt == "\x7f":
        return "ctrl-w", 2           # Alt+Backspace
    if nxt in ("b", "B"):
        return "ctrl-left", 2
    if nxt in ("f", "F"):
        return "ctrl-right", 2
    if nxt == "\x1b":
        return "esc", 1
    return None, 2                   # unknown Alt+key: swallow instead of inserting garbage


def make_reader(keep_mode=None):
    return WindowsKeyReader(keep_mode) if os.name == "nt" else PosixKeyReader()


# --------------------------------------------------------------------------- word suggestions
_WORD_RE = re.compile(r"[A-Za-z][A-Za-z0-9_'\-]{2,}")


def _distance(a: str, b: str, limit: int) -> int:
    """Edit distance with adjacent swaps (optimal string alignment); stops early above `limit`."""
    if abs(len(a) - len(b)) > limit:
        return limit + 1
    prev2, prev = None, list(range(len(b) + 1))
    for i in range(1, len(a) + 1):
        cur = [i] + [0] * len(b)
        for j in range(1, len(b) + 1):
            cost = 0 if a[i - 1] == b[j - 1] else 1
            cur[j] = min(prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost)
            if prev2 is not None and i > 1 and j > 1 and a[i - 1] == b[j - 2] and a[i - 2] == b[j - 1]:
                cur[j] = min(cur[j], prev2[j - 2] + 1)
        if min(cur) > limit:
            return limit + 1
        prev2, prev = prev, cur
    return prev[len(b)]


class Vocabulary:
    """Words the user is likely to type, with counts: completes a word being typed and proposes a fix for a word that
    looks mistyped. Built from the user's own prompts and the project's text, so project terms are known."""

    def __init__(self):
        self.counts: dict[str, int] = {}
        self.spelling: dict[str, str] = {}   # lower-case key -> the most common written form

    def add_text(self, text: str, weight: int = 1):
        for w in _WORD_RE.findall(text):
            k = w.lower()
            self.counts[k] = self.counts.get(k, 0) + weight
            if k not in self.spelling or w == k:
                self.spelling[k] = w

    def known(self, word: str) -> bool:
        return word.lower() in self.counts

    def complete(self, prefix: str) -> str:
        """The rest of the most frequent known word that starts with `prefix` (3+ letters), or ""."""
        p = prefix.lower()
        if len(p) < 3:
            return ""
        best, n = "", 0
        for k, c in self.counts.items():
            if c > n and len(k) > len(p) and k.startswith(p):
                best, n = k, c
        if not best:
            return ""
        word = self.spelling.get(best, best)
        return word[len(prefix):] if word.lower().startswith(p) else ""

    def correct(self, word: str) -> str:
        """A known word that `word` is probably a typo of, or "". Only for unknown words of 4+ letters, and only when
        one candidate is clearly the most frequent."""
        w = word.lower()
        if len(w) < 4 or w in self.counts or not w.isalpha():
            return ""
        limit = 1 if len(w) < 7 else 2
        scored = []
        for k, c in self.counts.items():
            if abs(len(k) - len(w)) > limit or (k[0] != w[0] and k[:2] != w[1::-1]):
                continue  # typos rarely change the first letter, except by swapping the first two
            d = _distance(w, k, limit)
            if d <= limit:
                scored.append((d, -c, k))
        if not scored:
            return ""
        scored.sort()
        best = scored[0]
        if len(scored) > 1 and scored[1][0] == best[0] and scored[1][1] == best[1]:
            return ""  # a tie: no clear guess
        fixed = self.spelling.get(best[2], best[2])
        return fixed[0].upper() + fixed[1:] if word[0].isupper() else fixed


# --------------------------------------------------------------------------- editing state
class Editor:
    """Pure line-editing state. feed(key) returns None or an action tuple:
    ("submit", line) | ("interrupt",) | ("clear_screen",) | ("show", [candidates])"""

    def __init__(self, history: list[str] | None = None, completer=None):
        self.buf: list[str] = []
        self.cursor = 0
        self.history = list(history or [])
        self.hist_idx = len(self.history)
        self.draft: list[str] = []
        self.completer = completer   # callable(text_before_cursor) -> (start_index, [candidates])
        self._cycle = None           # (start, candidates, index) while Tab is being pressed repeatedly
        self.vocab: Vocabulary | None = None   # word suggestions; None turns them off

    @property
    def text(self) -> str:
        return "".join(self.buf)

    def suggestion(self):
        """What a ghost hint offers at the cursor, or None: ("complete", rest) adds letters to the word being typed;
        ("fix", start, end, word) replaces the mistyped word just finished with a space. Only at the end of the line,
        and not in @file, /command, !shell or path words."""
        if not self.vocab or self.cursor != len(self.buf) or not self.buf:
            return None
        text = self.text
        if text.startswith(("/", "!")):
            return None
        if text[-1] == " ":
            end = len(text.rstrip(" "))
            start = end
            while start > 0 and not text[start - 1].isspace():
                start -= 1
            word = text[start:end]
            if word and word.isalpha():
                fix = self.vocab.correct(word)
                if fix and fix != word:
                    return ("fix", start, end, fix)
            return None
        start = len(text)
        while start > 0 and not text[start - 1].isspace():
            start -= 1
        word = text[start:]
        if word[:1] in ("@", "/", "~", ".", "-") or any(c in word for c in "/\\:"):
            return None
        rest = self.vocab.complete(word)
        return ("complete", rest) if rest else None

    def ghost(self) -> str:
        """The dimmed text the prompt shows after the cursor for the current suggestion."""
        s = self.suggestion()
        if not s:
            return ""
        return s[1] if s[0] == "complete" else f"→ {s[3]}"

    def accept_suggestion(self) -> bool:
        s = self.suggestion()
        if not s:
            return False
        if s[0] == "complete":
            self.insert(s[1])
        else:
            _, start, end, word = s
            self.buf[start:end] = list(word)
            self.cursor = len(self.buf)
        return True

    def set_text(self, text: str):
        self.buf = list(text)
        self.cursor = len(self.buf)

    def insert(self, text: str):
        self.buf[self.cursor:self.cursor] = list(text)
        self.cursor += len(text)

    def _word_left(self) -> int:
        i = self.cursor
        while i > 0 and self.buf[i - 1].isspace():
            i -= 1
        while i > 0 and not self.buf[i - 1].isspace():
            i -= 1
        return i

    def _word_right(self) -> int:
        i, n = self.cursor, len(self.buf)
        while i < n and self.buf[i].isspace():
            i += 1
        while i < n and not self.buf[i].isspace():
            i += 1
        return i

    def _hist_go(self, idx: int):
        if not self.history:
            return
        if self.hist_idx == len(self.history):
            self.draft = list(self.buf)          # keep what was being typed
        self.hist_idx = max(0, min(len(self.history), idx))
        self.buf = list(self.history[self.hist_idx]) if self.hist_idx < len(self.history) else list(self.draft)
        self.cursor = len(self.buf)

    def _replace(self, start: int, text: str):
        self.buf[start:self.cursor] = list(text)
        self.cursor = start + len(text)

    def _tab(self, step: int):
        if self._cycle:
            start, cands, idx = self._cycle
            idx = (idx + step) % len(cands)
            self._cycle = (start, cands, idx)
            self._replace(start, cands[idx])
            return None
        if not self.completer:
            return None
        start, cands = self.completer("".join(self.buf[:self.cursor]))
        if not cands:
            return None
        if len(cands) == 1:
            one = cands[0]
            self._replace(start, one if one.endswith(("/", "\\")) else one + " ")
            return None
        typed = "".join(self.buf[start:self.cursor])
        common = os.path.commonprefix(cands)
        if len(common) > len(typed) and common.lower().startswith(typed.lower()):
            self._replace(start, common)
            return ("show", cands)
        self._cycle = (start, cands, 0 if step > 0 else len(cands) - 1)
        self._replace(start, cands[self._cycle[2]])
        return ("show", cands)

    def feed(self, key):
        if key is None:
            return None
        if isinstance(key, tuple):               # ("paste", text)
            self._cycle = None
            self.insert(key[1].replace("\r\n", "\n").replace("\r", "\n").rstrip("\n"))
            return None
        if key == "tab":
            if not self._cycle and self.accept_suggestion():  # the hint first; file completion where there is none
                return None
            return self._tab(1)
        if key == "shift-tab":
            return self._tab(-1)
        self._cycle = None
        b = self.buf
        if key == "enter":
            if b and b[-1] == "\\" and self.cursor == len(b):   # trailing backslash continues the line
                b[-1] = "\n"
                return None
            line = self.text
            if line.strip() and (not self.history or self.history[-1] != line):
                self.history.append(line)
            self.buf, self.cursor, self.draft = [], 0, []
            self.hist_idx = len(self.history)
            return ("submit", line)
        if key == "newline":
            self.insert("\n")
        elif key == "ctrl-c":
            if b:
                self.buf, self.cursor = [], 0
            else:
                return ("interrupt",)
        elif key in ("ctrl-q", "eof"):
            return ("interrupt",)
        elif key == "ctrl-d":
            if not b:
                return ("interrupt",)
            del b[self.cursor:self.cursor + 1]
        elif key == "ctrl-l":
            return ("clear_screen",)
        elif key in ("ctrl-u", "esc"):
            self.buf, self.cursor = [], 0
        elif key == "ctrl-k":
            del b[self.cursor:]
        elif key == "ctrl-w":
            i = self._word_left()
            del b[i:self.cursor]
            self.cursor = i
        elif key == "delete-word":
            del b[self.cursor:self._word_right()]
        elif key == "backspace":
            if self.cursor > 0:
                del b[self.cursor - 1]
                self.cursor -= 1
        elif key == "delete":
            del b[self.cursor:self.cursor + 1]
        elif key == "left":
            self.cursor = max(0, self.cursor - 1)
        elif key == "right":
            if self.cursor < len(b) or not self.accept_suggestion():  # at the end, Right takes the hint (as fish)
                self.cursor = min(len(b), self.cursor + 1)
        elif key == "ctrl-left":
            self.cursor = self._word_left()
        elif key == "ctrl-right":
            self.cursor = self._word_right()
        elif key == "home":
            self.cursor = 0
        elif key == "end":
            if self.cursor == len(b):
                self.accept_suggestion()
            self.cursor = len(self.buf)
        elif key == "up":
            self._hist_go(self.hist_idx - 1)
        elif key == "down":
            self._hist_go(self.hist_idx + 1)
        elif key == "pgup":
            self._hist_go(0)
        elif key == "pgdn":
            self._hist_go(len(self.history))
        elif len(key) == 1 and key >= " ":
            self.insert(key)
        return None


# --------------------------------------------------------------------------- completion helpers
def fuzzy_files(query: str, files: list[str], limit: int = 30) -> list[str]:
    """Ranks repo-relative paths for a typed fragment: path prefix, name prefix, name substring, path
    substring, then subsequence."""
    q = query.lower().replace("\\", "/")
    if not q:
        return sorted(files, key=lambda f: (f.count("/"), f.lower()))[:limit]
    scored = []
    for f in files:
        fl = f.lower()
        base = fl.rsplit("/", 1)[-1]
        if fl.startswith(q):
            rank = 0
        elif base.startswith(q):
            rank = 1
        elif q in base:
            rank = 2
        elif q in fl:
            rank = 3
        else:
            it = iter(fl)
            if not all(c in it for c in q):
                continue
            rank = 4
        scored.append((rank, len(f), fl, f))
    scored.sort()
    if scored and scored[0][0] < 4:
        scored = [x for x in scored if x[0] < 4]   # loose subsequence hits only when nothing better exists
    return [s[3] for s in scored[:limit]]


def complete_path(fragment: str, base_dir: str, resolve=None, limit: int = 60) -> list[str]:
    """Filesystem completion for a typed path fragment. Keeps the user's own prefix and slash style;
    directories get a trailing separator. `resolve(path, base)` maps any spelling to a real directory."""
    sep = "\\" if ("\\" in fragment and "/" not in fragment) else "/"
    cut = max(fragment.rfind("/"), fragment.rfind("\\")) + 1
    head, tail = fragment[:cut], fragment[cut:]
    try:
        d = resolve(head, base_dir) if (resolve and head) else (os.path.join(base_dir, head) if head else base_dir)
        names = sorted(os.listdir(d), key=str.lower)
    except OSError:
        return []
    out = []
    for n in names:
        if not n.lower().startswith(tail.lower()) or (n.startswith(".") and not tail.startswith(".")):
            continue
        out.append(head + n + (sep if os.path.isdir(os.path.join(d, n)) else ""))
        if len(out) >= limit:
            break
    return out
