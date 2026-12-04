"""Path + command routing between Windows and WSL, so callers never care about slash direction.

Accepted spellings (all resolve to one canonical Windows-visible path):
  C:\\dev\\x   C:/dev/x   /c/dev/x (Git Bash)   /mnt/c/dev/x (WSL)   "quoted paths"
  ~/x  (Windows home)   %USERPROFILE%\\x   $HOME/x
  /home/oleks/x  /opt/x  (Linux paths -> \\\\wsl.localhost\\<distro>\\...)
  wsl:~/x  wsl:/x   \\\\wsl$\\archlinux\\x   \\\\wsl.localhost\\archlinux\\x

`side(path)` says where a repo lives ("wsl" or "win"); `command_for(repo, cmd)` builds the argv that runs a
shell command at the repo root on that side, translating path arguments to the target side's spelling.
"""
import os
import re
import subprocess

_NO_WINDOW = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0
_DISTRO = None
_WSL_HOME = None
UNC_RE = re.compile(r"^[\\/]{2}(?:wsl\.localhost|wsl\$)[\\/]([^\\/]+)(?:[\\/](.*))?$", re.I)


def default_distro() -> str:
    """Default WSL distro name (cached); 'archlinux' if wsl.exe cannot be queried."""
    global _DISTRO
    if _DISTRO is None:
        _DISTRO = os.environ.get("LLM_WSL_DISTRO", "")
        if not _DISTRO:
            try:
                raw = subprocess.run(["wsl.exe", "-l", "-v"], capture_output=True, timeout=10,
                                     creationflags=_NO_WINDOW, stdin=subprocess.DEVNULL).stdout
                text = raw.decode("utf-16-le", "ignore") if b"\x00" in raw else raw.decode("utf-8", "ignore")
                for line in text.splitlines():
                    if line.strip().startswith("*"):
                        _DISTRO = line.strip()[1:].split()[0]
                        break
            except Exception:
                pass
        _DISTRO = _DISTRO or "archlinux"
    return _DISTRO


def wsl_home() -> str:
    global _WSL_HOME
    if _WSL_HOME is None:
        try:
            out = subprocess.run(["wsl.exe", "-d", default_distro(), "--exec", "sh", "-c", "printf %s \"$HOME\""],
                                 capture_output=True, text=True, timeout=15, creationflags=_NO_WINDOW,
                                 stdin=subprocess.DEVNULL).stdout.strip()
            _WSL_HOME = out if out.startswith("/") else ""
        except Exception:
            _WSL_HOME = ""
        _WSL_HOME = _WSL_HOME or f"/home/{os.environ.get('USERNAME', 'user').lower()}"
    return _WSL_HOME


def _msys_roots() -> list[str]:
    """Install roots of Git Bash / MSYS2: they rewrite `/home/x` args into `<root>/home/x` before we see them."""
    roots = {r"C:\Program Files\Git", r"C:\Program Files (x86)\Git", r"C:\msys64", r"C:\msys2"}
    import shutil
    for exe in ("git", "bash"):
        found = shutil.which(exe)
        if found:
            d = os.path.dirname(found)
            for _ in range(3):
                if os.path.isdir(os.path.join(d, "usr", "bin")):
                    roots.add(d)
                    break
                d = os.path.dirname(d)
    return sorted((r.rstrip("\\") for r in roots), key=len, reverse=True)


_CACHE_TOOL_RE = re.compile(r"^CMAKE_(?:C_COMPILER|CXX_COMPILER|MAKE_PROGRAM):[A-Z]+=(.+)$", re.M)


def toolchain_dirs(repo: str) -> list[str]:
    """MSYS2 bin folders a Windows repo's CMake build uses. CMake needs them to find a bare `clang`, and the programs
    it builds need the toolchain's DLLs (libc++.dll) from there, else they exit with 0xC0000135."""
    if os.name != "nt" or not repo or is_wsl(repo) or not os.path.isdir(repo):
        return []
    roots = [r.lower() for r in _msys_roots()]
    found = []
    try:
        build_dirs = [n for n in os.listdir(repo) if n.lower().startswith(("build", "out"))]
    except OSError:
        build_dirs = []
    for b in build_dirs:
        try:
            with open(os.path.join(repo, b, "CMakeCache.txt"), encoding="utf-8", errors="replace") as f:
                cache = f.read()
        except OSError:
            continue
        for tool in _CACHE_TOOL_RE.findall(cache):
            d = os.path.normpath(os.path.dirname(tool.strip()))
            if os.path.isabs(d) and d.lower().startswith(tuple(roots)) and os.path.isdir(d) and d not in found:
                found.append(d)
    if not found:
        try:
            with open(os.path.join(repo, "CMakePresets.json"), encoding="utf-8", errors="replace") as f:
                wants_clang = '"clang' in f.read()
        except OSError:
            wants_clang = False
        import shutil
        if wants_clang and not shutil.which("clang"):
            for root in _msys_roots():
                for env in ("clang64", "ucrt64", "mingw64"):
                    d = os.path.join(root, env, "bin")
                    if os.path.isfile(os.path.join(d, "clang.exe")):
                        found = [d]
                        break
                if found:
                    break
    # MSYS2's own tools (git with https, sh) are in <root>/usr/bin; a CLANG64 shell has them after the toolchain.
    for d in list(found):
        for root in _msys_roots():
            usr = os.path.join(root, "usr", "bin")
            if d.lower().startswith(root.lower() + os.sep) and os.path.isdir(usr) and usr not in found:
                found.append(usr)
    return found


def with_toolchain(env: dict, repo: str, first: bool = False) -> dict:
    """`env` with the repo's toolchain folders on PATH. first=True puts them in front, as in the MSYS2 shell the
    build was made in (for builds); else at the end, so they never hide the Git, Python or CMake found before."""
    dirs = toolchain_dirs(repo)
    if not dirs:
        return env
    rest = [p for p in env.get("PATH", "").split(os.pathsep) if p]
    if first:
        low = {d.rstrip("\\").lower() for d in dirs}
        parts = [*dirs, *(p for p in rest if p.rstrip("\\").lower() not in low)]
    else:
        have = {p.rstrip("\\").lower() for p in rest}
        parts = [*rest, *(d for d in dirs if d.rstrip("\\").lower() not in have)]
    env = dict(env)
    env["PATH"] = os.pathsep.join(parts)
    return env


def _unmangle_msys(win_path: str) -> str | None:
    """`C:\\Program Files\\Git\\home\\oleks\\x` (non-existent) -> `/home/oleks/x`; None if not a mangled path."""
    if os.path.exists(win_path):
        return None
    low = win_path.lower()
    for root in _msys_roots():
        if low.startswith(root.lower() + "\\"):
            return "/" + win_path[len(root) + 1:].replace("\\", "/")
    return None


def _unc(distro: str, linux_path: str) -> str:
    return f"\\\\wsl.localhost\\{distro}" + linux_path.replace("/", "\\").rstrip("\\")


def resolve(p: str, base: str | None = None) -> str:
    """Normalizes any path spelling to a canonical absolute path usable from Windows Python."""
    if p is None:
        return ""
    s = str(p).strip().strip('"').strip("'")
    if not s:
        return os.path.abspath(base or os.getcwd())
    s = os.path.expandvars(s)  # %VAR% and $VAR
    if os.name != "nt":  # native Linux/macOS: no drive letters or WSL bridge, only "wsl:" and "~" shorthands
        if s.lower().startswith("wsl:"):
            s = s[4:] or "~"
        s = os.path.expanduser(s)
        return os.path.normpath(s if os.path.isabs(s) else os.path.join(resolve(base) if base else os.getcwd(), s))
    if s.lower().startswith("wsl:"):
        rest = s[4:] or "~"
        if rest == "~" or rest.startswith("~/"):
            rest = wsl_home() + rest[1:]
        return _unc(default_distro(), rest if rest.startswith("/") else wsl_home() + "/" + rest)
    m = UNC_RE.match(s)
    if m:
        return _unc(m.group(1), "/" + (m.group(2) or "").replace("\\", "/").strip("/"))
    if s == "~" or s.startswith(("~/", "~\\")):
        s = os.path.expanduser("~") + s[1:]
    m = re.match(r"^/mnt/([a-zA-Z])(?:/(.*))?$", s) or re.match(r"^/([a-zA-Z])(?:/(.*))?$", s)
    if m:  # /mnt/c/... (WSL) or /c/... (Git Bash) -> C:\...
        return os.path.normpath(f"{m.group(1).upper()}:\\" + (m.group(2) or "").replace("/", "\\"))
    if s.startswith("/"):  # any other absolute POSIX path lives inside the WSL distro
        return _unc(default_distro(), s.rstrip("/") or "/")
    if re.match(r"^[a-zA-Z]:", s):
        win = os.path.normpath(s.replace("/", "\\"))
        posix = _unmangle_msys(win)
        return _unc(default_distro(), posix) if posix else win
    base_dir = resolve(base) if base else os.getcwd()
    if is_wsl(base_dir):
        import posixpath
        distro, lp = wsl_parts(base_dir)
        return _unc(distro, posixpath.normpath(posixpath.join(lp, s.replace("\\", "/"))))
    return os.path.normpath(os.path.join(base_dir, s.replace("/", "\\")))


def is_wsl(p: str) -> bool:
    return bool(UNC_RE.match(str(p or "")))


def wsl_parts(p: str) -> tuple[str, str]:
    """(distro, /linux/path) for a WSL UNC path."""
    m = UNC_RE.match(str(p))
    if not m:
        raise ValueError(f"not a WSL path: {p}")
    return m.group(1), "/" + (m.group(2) or "").replace("\\", "/").strip("/")


def side(p: str) -> str:
    return "wsl" if is_wsl(resolve(p)) else "win"


def to_linux(p: str) -> str:
    """Path as seen from inside WSL: /home/... or /mnt/c/..."""
    r = resolve(p)
    if is_wsl(r):
        return wsl_parts(r)[1]
    drive, rest = os.path.splitdrive(r)
    return f"/mnt/{drive[0].lower()}" + rest.replace("\\", "/")


def to_windows(p: str) -> str:
    return resolve(p)


def pretty(p: str) -> str:
    """Short human label: wsl:~/repo or C:\\dev\\repo."""
    r = resolve(p)
    if is_wsl(r):
        lp = wsl_parts(r)[1]
        home = wsl_home()
        return "wsl:" + ("~" + lp[len(home):] if lp.startswith(home) else lp)
    return r


def repo_alias(repo: str) -> str:
    """The repo's folder name, used on screen in place of its absolute path."""
    return os.path.basename(resolve(repo).rstrip("\\/")) or resolve(repo)


_ALIAS_RES: dict[str, re.Pattern] = {}


_LINK_TAIL = r"(?P<tail>(?:[\\/][^\s\\/\"'`<>|*?()\[\]{},;:]+)*)"


def file_url(path: str) -> str:
    """file:// URL of a Windows-visible path (C:\\x\\y -> file:///C:/x/y, \\\\wsl.localhost\\d\\x -> file://wsl.localhost/d/x)."""
    from urllib.parse import quote
    p = path.replace("\\", "/")
    return "file:" + quote(p, safe="/:") if p.startswith("//") else "file:///" + quote(p, safe="/:")


def hyperlink(url: str, text: str) -> str:
    """OSC 8 terminal hyperlink: `text` is shown, Ctrl+click opens `url` (Windows Terminal, most Linux terminals)."""
    return f"\033]8;;{url}\033\\{text}\033]8;;\033\\"


def alias_paths(text: str, repo: str, link: bool = False) -> str:
    """Display only: replaces the repo root in every spelling the worker and its tools print
    (\\\\wsl.localhost\\d\\x, //wsl.localhost/d/x, \\\\wsl$\\..., /home/u/x, C:\\x, C:/x, /c/x, /mnt/c/x)
    with the repo's folder name. Text that does not contain the root is returned unchanged.
    link=True also makes each such path a terminal hyperlink to the full file (Ctrl+click opens it)."""
    r = resolve(repo).rstrip("\\/")
    if link:
        return _link_paths(text, r)
    rx = _ALIAS_RES.get(r)
    if rx is None:
        if is_wsl(r):
            distro, lp = wsl_parts(r)
            tail = lp.strip("/").split("/")
            forms = [rf"[\\/]{{2}}wsl(?:\.localhost|\$)[\\/]{re.escape(distro)}" + "".join(
                rf"[\\/]{re.escape(s)}" for s in tail), "".join(rf"/{re.escape(s)}" for s in tail)]
        else:
            drive, rest = os.path.splitdrive(r)
            parts = [s for s in re.split(r"[\\/]", rest) if s]
            body = "".join(rf"[\\/]{re.escape(s)}" for s in parts)
            forms = [re.escape(drive) + body, rf"(?:/mnt)?/{re.escape(drive[0])}" + body]
        # Not inside a longer path (C:/Program Files/Git/home/...), not a prefix of a longer name (bars4x).
        rx = re.compile(r"(?<![\w.\\/-])(?:" + "|".join(forms) + r")(?![\w-]|\.[\w-])", re.I)
        _ALIAS_RES[r] = rx
    return rx.sub(repo_alias(r).replace("\\", "\\\\"), text)


def _link_paths(text: str, r: str) -> str:
    alias_paths("", r)  # builds the root pattern
    rx = _ALIAS_RES.get(r + "\0link")
    if rx is None:
        rx = re.compile(_ALIAS_RES[r].pattern + _LINK_TAIL, re.I)
        _ALIAS_RES[r + "\0link"] = rx
    name = repo_alias(r)

    def one(m):
        tail = m.group("tail") or ""
        root = m.group(0)[:len(m.group(0)) - len(tail)]
        trail = ""
        while tail.endswith("."):  # the full stop that ends a sentence
            tail, trail = tail[:-1], "." + trail
        return hyperlink(file_url(resolve(root + tail)), name + tail) + trail

    return rx.sub(one, text)


_PATHISH = re.compile(r"^(?:[a-zA-Z]:[\\/]|/mnt/[a-zA-Z]/|[\\/]{2}wsl(?:\.localhost|\$)[\\/])")


def translate_args(args: list[str], target: str) -> list[str]:
    """Rewrites path-looking arguments for the target side ('wsl' or 'win'); leaves everything else alone."""
    out = []
    for a in args:
        if _PATHISH.match(a):
            try:
                a = to_linux(a) if target == "wsl" else to_windows(a)
            except Exception:
                pass
        out.append(a)
    return out


def command_for(repo: str, command: str | list[str]) -> list[str]:
    """argv that runs `command` at the repo root on the repo's own side (WSL repos run inside the distro)."""
    r = resolve(repo)
    if isinstance(command, str):
        import shlex
        try:
            parts = shlex.split(command, posix=True)
        except ValueError:
            parts = command.split()
    else:
        parts = list(command)
    if is_wsl(r):
        distro, lp = wsl_parts(r)
        import shlex
        line = " ".join(shlex.quote(x) for x in translate_args(parts, "wsl"))
        return ["wsl.exe", "-d", distro, "--cd", lp, "--exec", "bash", "-lc", line]
    return translate_args(parts, "win")


def run(repo: str, command, timeout: int | None = None, input_text: str | None = None) -> subprocess.CompletedProcess:
    """Runs a command at the repo root on the right side; stdin closed unless input is given."""
    r = resolve(repo)
    argv = command_for(r, command)
    cwd = None if is_wsl(r) else r
    if os.name == "nt" and not is_wsl(r) and argv and not argv[0].lower().endswith(".exe"):
        argv = ["cmd", "/d", "/s", "/c", subprocess.list2cmdline(argv)]  # builtins, .bat/.cmd tools
    return subprocess.run(argv, cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace",
                          timeout=timeout, input=input_text,
                          stdin=None if input_text is not None else subprocess.DEVNULL,
                          creationflags=_NO_WINDOW)


def find_repo_root(p: str) -> str | None:
    """Nearest enclosing git repo (works for WSL paths too), else None."""
    r = resolve(p)
    if is_wsl(r):
        distro, lp = wsl_parts(r)
        out = subprocess.run(["wsl.exe", "-d", distro, "--cd", lp, "--exec", "git", "rev-parse", "--show-toplevel"],
                             capture_output=True, text=True, timeout=20, creationflags=_NO_WINDOW,
                             stdin=subprocess.DEVNULL)
        top = out.stdout.strip()
        return _unc(distro, top) if out.returncode == 0 and top.startswith("/") else None
    cur = r
    while True:
        if os.path.exists(os.path.join(cur, ".git")):
            return cur
        parent = os.path.dirname(cur)
        if parent == cur:
            return None
        cur = parent


def is_unsafe_repo(p: str) -> str | None:
    """Reason string if `p` is a home folder / drive root / system dir that must never be treated as a repo."""
    r = resolve(p).rstrip("\\/")
    home = os.path.expanduser("~").rstrip("\\/")
    bad = {home.lower(), os.path.dirname(home).lower(), os.environ.get("SystemRoot", r"C:\Windows").lower()}
    if r.lower() in bad:
        return f"{r} is a home/system folder, not a project"
    if re.match(r"^[a-zA-Z]:$", r):
        return f"{r}\\ is a drive root, not a project"
    if is_wsl(r):
        lp = wsl_parts(r)[1].rstrip("/")
        if lp in ("", "/home", wsl_home().rstrip("/"), "/root", "/mnt", "/usr", "/etc"):
            return f"{pretty(r)} is a home/system folder in WSL, not a project"
    return None
