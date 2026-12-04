"""Repositories by short name: `llm tui shredborne` instead of a full path.

A name is looked up among the repos the TUI and the worker used before, the git repos directly under the Windows
projects folders, and those in the WSL home (two levels deep, so `.worktrees/<name>` counts). Matching ignores letter
case and allows small typos: exact name, then a unique prefix, then a unique part, then the closest name within 2 edits.
"""
import os
import tempfile
import time

import core
import paths

PROJECT_DIRS = ["~/Projects", "~/source/repos", "~/src", "~/dev"]
INDEX_TTL_S = 600


def _is_repo(d: str) -> bool:
    return os.path.exists(os.path.join(d, ".git"))


def _children(d: str) -> list[str]:
    try:
        return [os.path.join(d, n) for n in os.listdir(d) if not n.startswith(".") or n == ".worktrees"]
    except OSError:
        return []


def _scan() -> list[str]:
    found = []
    roots = [paths.resolve(p) for p in PROJECT_DIRS]
    if os.name == "nt":
        try:
            roots.append(paths.resolve("wsl:~"))
        except Exception:
            pass
    for root in roots:
        if not os.path.isdir(root):
            continue
        for d in _children(root):
            if not os.path.isdir(d):
                continue
            if _is_repo(d):
                found.append(d)
            for sub in _children(d):  # one more level: groups of repos, and .worktrees/<name>
                if os.path.isdir(sub) and _is_repo(sub):
                    found.append(sub)
                if os.path.basename(sub) == ".worktrees":
                    found += [w for w in _children(sub) if os.path.isdir(w) and _is_repo(w)]
    return found


def known(refresh: bool = False) -> list[str]:
    """All repos llm knows of: recently used first, then the scanned ones. Cached for INDEX_TTL_S."""
    st = core.read_state()
    cache = st.get("repo_index") or {}
    if refresh or not cache.get("repos") or time.time() - cache.get("ts", 0) > INDEX_TTL_S:
        cache = {"ts": time.time(), "repos": _scan()}
        core.write_state(repo_index=cache)
    recent = list(st.get("tui_recent_repos") or [])
    temp = os.path.normcase(tempfile.gettempdir())  # test copies there are not projects
    seen, out = set(), []
    for r in recent + cache["repos"]:
        if os.path.normcase(r).startswith(temp):
            continue
        if r and r.lower() not in seen and os.path.isdir(r) and not paths.is_unsafe_repo(r):
            seen.add(r.lower())
            out.append(r)
    return out


def _distance(a: str, b: str) -> int:
    """Edit distance with adjacent swaps (Damerau-Levenshtein, optimal string alignment)."""
    d = [[0] * (len(b) + 1) for _ in range(len(a) + 1)]
    for i in range(len(a) + 1):
        d[i][0] = i
    for j in range(len(b) + 1):
        d[0][j] = j
    for i in range(1, len(a) + 1):
        for j in range(1, len(b) + 1):
            cost = 0 if a[i - 1] == b[j - 1] else 1
            d[i][j] = min(d[i - 1][j] + 1, d[i][j - 1] + 1, d[i - 1][j - 1] + cost)
            if i > 1 and j > 1 and a[i - 1] == b[j - 2] and a[i - 2] == b[j - 1]:
                d[i][j] = min(d[i][j], d[i - 2][j - 2] + 1)
    return d[len(a)][len(b)]


def matches(name: str, repos: list[str] | None = None) -> list[str]:
    """Repos whose folder name fits `name`, best first. More than one means the name is ambiguous."""
    repos = known() if repos is None else repos
    n = name.lower().strip()
    if not n:
        return []
    base = [(r, os.path.basename(r.rstrip("\\/")).lower()) for r in repos]
    for test in (lambda b: b == n, lambda b: b.startswith(n), lambda b: n in b):
        hit = [r for r, b in base if test(b)]
        if hit:
            return hit
    limit = 1 if len(n) <= 4 else 2
    scored = sorted((_distance(n, b), r) for r, b in base)
    best = [r for dist, r in scored if dist <= limit and dist == scored[0][0]] if scored else []
    return best


def looks_like_path(arg: str) -> bool:
    return any(c in arg for c in "/\\:") or arg.startswith(("~", ".", "%", "$"))


def resolve(arg: str) -> str:
    """A repo argument as a path: a path spelling is resolved as before; a short name is looked up. Exits with a
    clear message when a name matches nothing or several repos."""
    if looks_like_path(arg):
        return paths.resolve(arg)
    here = paths.resolve(arg)
    if os.path.isdir(here):  # a folder right here wins over the index (relative paths such as "src" stay paths)
        return here
    hit = matches(arg)
    if not hit:
        hit = matches(arg, known(refresh=True))  # a repo cloned since the last scan
    if len(hit) == 1:
        return hit[0]
    if not hit:
        names = sorted({os.path.basename(r.rstrip("\\/")) for r in known()}, key=str.lower)
        raise SystemExit(f"No repo is called {arg!r}. Known repos: {', '.join(names) or '(none)'}\n"
                         f"Pass a path for a repo llm has not seen yet.")
    listing = "\n".join(f"  {os.path.basename(r.rstrip(chr(92) + '/'))}  {paths.pretty(r)}" for r in hit[:8])
    raise SystemExit(f"{arg!r} fits more than one repo:\n{listing}\nType more of the name, or pass a path.")


def main(argv):
    """llm repos [--refresh]: list the repos llm knows by name."""
    for r in known(refresh="--refresh" in argv):
        print(f"{os.path.basename(r.rstrip(chr(92) + '/')):28} {paths.pretty(r)}")
