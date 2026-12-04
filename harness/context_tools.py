"""Token-reduction, RepoMap, symbol slicing, log compression, and hybrid compaction for C++/Vulkan/Python projects.

CLI usage:
  python harness/context_tools.py map [REPO] [--max-chars 4500]
  python harness/context_tools.py slice FILE SYMBOL_OR_RANGE [--repo REPO]
  python harness/context_tools.py compress LOG_FILE
"""
import argparse
import collections
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time

CPP_EXTS = {
    ".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp",
    ".c", ".cc", ".cpp", ".cxx", ".cppm", ".ixx",
}
SHADER_EXTS = {
    ".vert", ".frag", ".comp", ".geom", ".tesc", ".tese",
    ".rgen", ".rmiss", ".rchit", ".rahit", ".rint", ".rcall",
    ".mesh", ".task", ".glsl", ".hlsl", ".slang", ".spv",
}
# Other brace languages: the C++ scanner finds their types and functions well enough for a map and an outline
# (855-line C# file: 30 symbols with correct line ranges).
BRACE_EXTS = {".cs", ".java", ".kt", ".ts", ".tsx", ".js", ".jsx", ".go", ".rs", ".swift"}
CODE_EXTS = CPP_EXTS | SHADER_EXTS | BRACE_EXTS | {".py", ".cmake"}

SKIP_DIRS = {
    ".git", ".hg", ".svn", "build", "builds", "out", "dist", "bin", "obj",
    ".vs", ".vscode", ".idea", "cmake-build-debug", "cmake-build-release",
    "third_party", "thirdparty", "external", "extern", "vendor", "deps", "_deps",
    "node_modules", "__pycache__", ".cache", ".scratch", ".venv",
}

IGNORED_STATE_FILES = {
    ".llm-memory.md",
    ".llm-pipeline-plan.md",
    ".llm-contract.json",
    ".llm-tui-state.json",
    ".llm-repomap-cache.json",
}

BINARY_BUILD_EXTS = {".exe", ".obj", ".spv", ".o", ".a", ".so", ".dll", ".lib", ".pdb"}
# Screenshots, captures and run logs: a task that only adds these did not change what verify builds and tests.
NON_SOURCE_EXTS = {".png", ".jpg", ".jpeg", ".bmp", ".gif", ".webp", ".log"}
NON_SOURCE_DIRS = (".agent/", ".scratch/")

RE_INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*"([^"\n]+)"', re.M)
RE_EXPORT_MODULE = re.compile(r'^[ \t]*export[ \t]+module[ \t]+([\w.]+)[ \t]*;', re.M)
RE_IMPORT_MODULE = re.compile(r'^[ \t]*(?:export[ \t]+)?import[ \t]+([\w.]+)[ \t]*;', re.M)
RE_TYPE_HEAD = re.compile(
    r'^[ \t]*(?:export[ \t]+)?(?:template[ \t]*<[^>\n]*>[ \t]*)?(?:export[ \t]+)?'
    r'(class|struct|enum[ \t]+class|enum|namespace)[ \t]+'
    r'(?:[A-Z0-9_]+[ \t]+)?([A-Za-z_][\w:]*)\b'
)
RE_CALL_CANDIDATE = re.compile(r'([A-Za-z_~][\w:~]*)[ \t]*\(')
RE_PY_DEF = re.compile(r'^([ \t]*)(async\s+def|def|class)\s+([A-Za-z_]\w*)\b')
RE_CMAKE_TGT = re.compile(
    r'\b(add_executable|add_library|cuda_add_library|ament_auto_add_executable)\s*\(\s*([\w${}.-]+)',
    re.I,
)
CONTROL_KEYWORDS = {
    "if", "for", "while", "switch", "catch", "else", "do", "return",
    "co_return", "co_await", "co_yield", "sizeof", "alignof", "decltype",
    "static_assert", "requires", "throw", "delete", "new",
}
_NO_WINDOW_FLAGS = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0

_WSL_SCAN_CACHE: dict[str, tuple[float, dict]] = {}
_REPO_MAP_CACHE: dict[tuple[str, str, int], str] = {}
_WSL_DISTRO_MAP: dict[str, str] = {}
_LAST_WSL_SCAN_ERROR: str = ""
_WSL_SCAN_TTL_SEC = 1.5

_WSL_SCAN_SCRIPT = """
import hashlib, json, os

skip = {
    ".git", ".hg", ".svn", "build", "builds", "out", "dist", "bin", "obj",
    ".vs", ".vscode", ".idea", "cmake-build-debug", "cmake-build-release",
    "third_party", "thirdparty", "external", "extern", "vendor", "deps", "_deps",
    "node_modules", "__pycache__", ".cache", ".scratch", ".venv",
}
cpp = {".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp", ".c", ".cc", ".cpp", ".cxx", ".cppm", ".ixx"}
shd = {
    ".vert", ".frag", ".comp", ".geom", ".tesc", ".tese",
    ".rgen", ".rmiss", ".rchit", ".rahit", ".rint", ".rcall",
    ".mesh", ".task", ".glsl", ".hlsl", ".slang", ".spv",
}
ign = {
    ".llm-memory.md", ".llm-pipeline-plan.md", ".llm-contract.json",
    ".llm-tui-state.json", ".llm-repomap-cache.json",
}
bin_ext = {".exe", ".obj", ".spv", ".o", ".a", ".so", ".dll", ".lib", ".pdb"}
vk_toks = (b"vkCreateInstance", b"vkCreateDevice", b"VK_KHR_", b"find_package(Vulkan", b"Vulkan::Vulkan")

h = hashlib.sha256()
vk = False
files = []

for r, ds, fs in os.walk("."):
    base = os.path.basename(r).lower()
    ds[:] = sorted(
        d for d in ds
        if d not in skip
        and not d.startswith(".")
        and not d.startswith(("build-", "cmake-build-"))
        and not (base == "docs" and d in {"html", "latex"})
    )
    for f in sorted(fs):
        if f in ign:
            continue
        p = os.path.join(r, f)
        rel = p[2:].replace(os.sep, "/")
        files.append(rel)
        ext = os.path.splitext(f)[1].lower()
        if ext in shd:
            vk = True
        if ext not in bin_ext:
            try:
                st = os.stat(p)
                h.update(f"{rel}:{st.st_mtime_ns}:{st.st_size};".encode())
            except OSError:
                pass
        if not vk and (f == "CMakeLists.txt" or ext == ".cmake" or ext in cpp):
            try:
                with open(p, "rb") as fp:
                    data = fp.read(65536)
                if any(t in data for t in vk_toks):
                    vk = True
            except OSError:
                pass

print(json.dumps({"hash": h.hexdigest()[:16], "vulkan": vk, "files": files}))
""".strip()

_WSL_BATCH_READ_ONE_LINER = (
    "import sys,os,json;"
    "req=json.load(sys.stdin);"
    "mb=req['max_bytes'];"
    "print(json.dumps({p:open(p,'r',encoding='utf-8',errors='replace').read() "
    "for p in req['files'] if os.path.isfile(p) and os.path.getsize(p)<=mb}))"
)


def parse_wsl_unc(path: str | os.PathLike) -> tuple[str, str] | None:
    """Extracts (distro, linux_path) if `path` is a Windows WSL UNC path (`\\\\wsl.localhost\\...`)."""
    if os.name != "nt" or not path:
        return None
    raw = os.fspath(path)
    norm = os.path.abspath(raw)
    m = re.match(r"^\\\\(?:wsl\.localhost|wsl\$)\\([^\\]+)(?:\\(.*))?$", norm, re.I)
    if not m:
        return None
    distro = m.group(1)
    rest = (m.group(2) or "").replace("\\", "/")
    return distro, ("/" + rest if rest else "/")


def _resolve_wsl_distro(distro: str) -> str:
    """Resolves exact registered WSL distro casing (e.g. `archlinux` vs `Arch`) via `wsl.exe -l -q`."""
    key = distro.lower()
    if key in _WSL_DISTRO_MAP:
        return _WSL_DISTRO_MAP[key]
    try:
        res = subprocess.run(
            ["wsl.exe", "-l", "-q"],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            creationflags=_NO_WINDOW_FLAGS,
            timeout=10,
        )
        if res.returncode == 0 and res.stdout:
            raw_bytes = res.stdout
            text = raw_bytes.decode("utf-16-le", errors="ignore") if b"\x00" in raw_bytes else raw_bytes.decode("utf-8", errors="ignore")
            for line in text.splitlines():
                name = line.strip().strip("\x00")
                if name:
                    _WSL_DISTRO_MAP[name.lower()] = name
    except Exception:
        pass
    return _WSL_DISTRO_MAP.get(key, distro)


def _should_skip_dir(parent_dir: str, dirname: str) -> bool:
    """Returns True for VCS, build output, vendor trees, and Doxygen generated HTML/LaTeX folders."""
    if dirname in SKIP_DIRS or dirname.startswith("."):
        return True
    if dirname.startswith(("build-", "cmake-build-")):
        return True
    if dirname in {"html", "latex"} and os.path.basename(parent_dir).lower() == "docs":
        return True
    return False


def _is_ignored_rel_path(rel: str) -> bool:
    """Returns True if a repo-relative POSIX path belongs to build, vendor, Doxygen output, or harness state."""
    norm = rel.replace("\\", "/").lstrip("./")
    if not norm:
        return True
    parts = norm.split("/")
    base = parts[-1]
    if base in IGNORED_STATE_FILES:
        return True
    for i, part in enumerate(parts[:-1]):
        if part in SKIP_DIRS or part.startswith(".") or part.startswith(("build-", "cmake-build-")):
            return True
        if i > 0 and part in {"html", "latex"} and parts[i - 1].lower() == "docs":
            return True
    return False


def invalidate_repo_cache(repo: str | os.PathLike):
    """Clears cached WSL scan metadata for `repo` after filesystem mutations."""
    _WSL_SCAN_CACHE.pop(os.path.abspath(os.fspath(repo)), None)


def run_git(repo: str | os.PathLike, *args: str, text: bool = True) -> subprocess.CompletedProcess:
    """Runs `git` with `stdin=DEVNULL` and `CREATE_NO_WINDOW` (using native `wsl.exe` for WSL UNC paths)."""
    abs_repo = os.path.abspath(os.fspath(repo))
    wsl_info = parse_wsl_unc(abs_repo)
    if wsl_info:
        distro, linux_dir = wsl_info
        distro = _resolve_wsl_distro(distro)
        cmd = ["wsl.exe", "-d", distro, "--cd", linux_dir, "--exec", "git", *args]
    else:
        cmd = ["git", "-C", abs_repo, *args]
    return subprocess.run(
        cmd,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=text,
        creationflags=_NO_WINDOW_FLAGS,
    )


def fast_wsl_repo_scan(repo: str | os.PathLike, force: bool = False) -> dict | None:
    """Scans a WSL UNC repository natively on Linux ext4 via `wsl.exe ... python3 -` (stdin)."""
    global _LAST_WSL_SCAN_ERROR
    abs_repo = os.path.abspath(os.fspath(repo))
    wsl_info = parse_wsl_unc(abs_repo)
    if not wsl_info:
        return None

    now = time.monotonic()
    if not force and abs_repo in _WSL_SCAN_CACHE:
        ts, cached = _WSL_SCAN_CACHE[abs_repo]
        if now - ts <= _WSL_SCAN_TTL_SEC:
            return cached

    distro, linux_dir = wsl_info
    candidates = [distro]
    resolved = _resolve_wsl_distro(distro)
    if resolved != distro:
        candidates.insert(0, resolved)

    for cand in candidates:
        try:
            res = subprocess.run(
                ["wsl.exe", "-d", cand, "--cd", linux_dir, "--exec", "python3", "-"],
                input=_WSL_SCAN_SCRIPT,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                creationflags=_NO_WINDOW_FLAGS,
                timeout=30,
            )
            if res.returncode == 0 and res.stdout.strip():
                data = json.loads(res.stdout)
                if isinstance(data, dict) and "files" in data:
                    _WSL_DISTRO_MAP[distro.lower()] = cand
                    _WSL_SCAN_CACHE[abs_repo] = (now, data)
                    _LAST_WSL_SCAN_ERROR = ""
                    return data
            _LAST_WSL_SCAN_ERROR = (res.stderr or res.stdout or f"exit={res.returncode}").strip()
        except Exception as ex:
            _LAST_WSL_SCAN_ERROR = repr(ex)
    return None


def list_repo_files(repo: str | os.PathLike) -> list[str]:
    """Returns sorted repo-relative POSIX paths while excluding build, vendor, and generated doc trees."""
    repo = os.path.abspath(os.fspath(repo))
    wsl_scan = fast_wsl_repo_scan(repo)
    if wsl_scan is not None:
        return sorted(p for p in wsl_scan.get("files", []) if not _is_ignored_rel_path(p))

    r = run_git(repo, "ls-files", "-z", "--cached", "--others", "--exclude-standard", text=False)
    if r.returncode == 0:
        rels = [p for p in r.stdout.decode("utf-8", errors="replace").split("\0") if p]
        # A submodule is one entry (a folder): list its own files under its path, one level deep.
        for sub in [p for p in rels if os.path.isdir(os.path.join(repo, p))]:
            rs = run_git(os.path.join(repo, sub), "ls-files", "-z", "--cached", "--others", "--exclude-standard",
                         text=False)
            if rs.returncode == 0:
                rels += [sub.rstrip("/") + "/" + p for p in rs.stdout.decode("utf-8", errors="replace").split("\0") if p]
        return sorted(
            p for p in rels
            if not _is_ignored_rel_path(p) and os.path.isfile(os.path.join(repo, p))
        )

    out = []
    for root, dirs, files in os.walk(repo):
        dirs[:] = [d for d in dirs if not _should_skip_dir(root, d)]
        for f in files:
            rel = os.path.relpath(os.path.join(root, f), repo).replace("\\", "/")
            if not _is_ignored_rel_path(rel):
                out.append(rel)
    return sorted(out)


def resolve_repo_path(repo: str | os.PathLike) -> str:
    """Any path spelling (C:/x, /mnt/c/x, /home/u/x, wsl:~/x, ...) -> canonical Windows-visible path."""
    import paths
    return paths.resolve(os.fspath(repo))


def iter_repo_files(repo: str | os.PathLike, max_files: int | None = None) -> list[str]:
    """Repo-relative POSIX paths (same filtering as list_repo_files), optionally capped."""
    files = list_repo_files(resolve_repo_path(repo))
    return files[:max_files] if max_files else files


def repo_has_vulkan_or_shaders(repo: str | os.PathLike) -> bool:
    """Detects whether the repository uses Vulkan APIs or contains GPU shader files."""
    repo = os.path.abspath(os.fspath(repo))
    wsl_scan = fast_wsl_repo_scan(repo)
    if wsl_scan is not None:
        return bool(wsl_scan.get("vulkan"))

    vk_tokens = ("vkCreateInstance", "vkCreateDevice", "VK_KHR_", "find_package(Vulkan", "Vulkan::Vulkan")
    for rel in list_repo_files(repo):
        ext = os.path.splitext(rel)[1].lower()
        base = os.path.basename(rel)
        if ext in SHADER_EXTS:
            return True
        if ext in CPP_EXTS or ext == ".cmake" or base == "CMakeLists.txt":
            full = os.path.join(repo, rel)
            try:
                if os.path.getsize(full) > 500_000:
                    continue
                with open(full, encoding="utf-8", errors="replace") as f:
                    txt = f.read(65536)
                if any(tok in txt for tok in vk_tokens):
                    return True
            except OSError:
                continue
    return False


def _read_files_batch(repo: str | os.PathLike, rel_paths: list[str], max_bytes: int = 400_000) -> dict[str, str]:
    """Reads multiple source files efficiently (batching over `wsl.exe` when `repo` is a WSL UNC path)."""
    if not rel_paths:
        return {}
    repo = os.path.abspath(os.fspath(repo))
    wsl_info = parse_wsl_unc(repo)
    if wsl_info:
        distro, linux_dir = wsl_info
        distro = _resolve_wsl_distro(distro)
        try:
            payload = json.dumps({"files": rel_paths, "max_bytes": max_bytes})
            res = subprocess.run(
                ["wsl.exe", "-d", distro, "--cd", linux_dir, "--exec", "python3", "-c", _WSL_BATCH_READ_ONE_LINER],
                input=payload,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                creationflags=_NO_WINDOW_FLAGS,
                timeout=30,
            )
            if res.returncode == 0 and res.stdout.strip():
                data = json.loads(res.stdout)
                if isinstance(data, dict):
                    return data
        except Exception:
            pass

    out: dict[str, str] = {}
    for rel in rel_paths:
        full = os.path.join(repo, rel)
        try:
            if os.path.getsize(full) > max_bytes:
                continue
            with open(full, encoding="utf-8", errors="replace") as f:
                out[rel] = f.read()
        except OSError:
            continue
    return out


def _strip_comments_and_strings(src: str) -> str:
    """Replaces comments and string literals with spaces while preserving line count."""
    out = []
    i, n = 0, len(src)
    while i < n:
        c = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "/":
            while i < n and src[i] != "\n":
                out.append(" ")
                i += 1
        elif c == "/" and nxt == "*":
            out.append("  ")
            i += 2
            while i < n and not (src[i] == "*" and (i + 1 < n and src[i + 1] == "/")):
                out.append("\n" if src[i] == "\n" else " ")
                i += 1
            if i < n:
                out.append("  ")
                i += 2
        elif c in ('"', "'"):
            quote = c
            out.append(" ")
            i += 1
            while i < n and src[i] != quote:
                if src[i] == "\\" and i + 1 < n:
                    out.append("  ")
                    i += 2
                    continue
                out.append("\n" if src[i] == "\n" else " ")
                i += 1
            if i < n:
                out.append(" ")
                i += 1
        else:
            out.append(c)
            i += 1
    return "".join(out)


def _find_matching_brace(clean_lines: list[str], start_idx: int) -> int:
    depth = 0
    started = False
    for idx in range(start_idx, len(clean_lines)):
        for ch in clean_lines[idx]:
            if ch == "{":
                depth += 1
                started = True
            elif ch == "}":
                depth -= 1
                if started and depth <= 0:
                    return idx + 1
    return min(len(clean_lines), start_idx + 1)


def _extract_python_symbols(src: str) -> list[dict]:
    """Extracts Python classes, functions, and methods with 1-based [start, end] line ranges."""
    lines = src.splitlines()
    n = len(lines)
    if n == 0:
        return []

    in_triple = [False] * n
    quote_tok = None
    for idx, raw in enumerate(lines):
        in_triple[idx] = quote_tok is not None
        pos = 0
        while pos < len(raw):
            if quote_tok is None:
                if raw[pos] == "#":
                    break
                if raw[pos:pos + 3] in ('"""', "'''"):
                    quote_tok = raw[pos:pos + 3]
                    pos += 3
                    continue
            else:
                if raw[pos:pos + 3] == quote_tok:
                    quote_tok = None
                    pos += 3
                    continue
            pos += 1

    defs = []
    class_stack: list[tuple[int, str]] = []
    for idx, raw in enumerate(lines):
        if in_triple[idx]:
            continue
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            continue
        m = RE_PY_DEF.match(raw)
        if not m:
            continue
        indent = len(m.group(1).expandtabs(4))
        raw_kind = m.group(2)
        sym = m.group(3)
        while class_stack and class_stack[-1][0] >= indent:
            class_stack.pop()
        if raw_kind == "class":
            defs.append({"idx": idx, "indent": indent, "kind": "class", "name": sym})
            class_stack.append((indent, sym))
        else:
            full_name = f"{class_stack[-1][1]}.{sym}" if class_stack else sym
            defs.append({"idx": idx, "indent": indent, "kind": "fn", "name": full_name})

    symbols = []
    for d in defs:
        start_idx = d["idx"]
        base_indent = d["indent"]
        end_idx = start_idx
        for j in range(start_idx + 1, n):
            if in_triple[j]:
                end_idx = j
                continue
            s = lines[j].strip()
            if not s or s.startswith("#"):
                continue
            cur_indent = len(lines[j][:len(lines[j]) - len(lines[j].lstrip(" \t"))].expandtabs(4))
            if cur_indent <= base_indent:
                break
            end_idx = j
        symbols.append({
            "kind": d["kind"],
            "name": d["name"],
            "start": start_idx + 1,
            "end": end_idx + 1,
        })
    return symbols


def _extract_cpp_symbols_linear(clean: str, clean_lines: list[str]) -> list[dict]:
    """Single-pass O(N) C/C++/C++20 module/shader symbol extractor immune to regex backtracking."""
    symbols: list[dict] = []
    seen_starts: set[int] = set()
    n_lines = len(clean_lines)

    for m in RE_EXPORT_MODULE.finditer(clean):
        start_line = clean.count("\n", 0, m.start()) + 1
        if start_line not in seen_starts:
            seen_starts.add(start_line)
            symbols.append({"kind": "module", "name": m.group(1), "start": start_line, "end": start_line})

    for idx, line in enumerate(clean_lines):
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        start_line = idx + 1
        if start_line in seen_starts:
            continue

        # 1. Type / namespace declarations (`class`, `struct`, `enum [class]`, `namespace`)
        m_type = RE_TYPE_HEAD.match(line)
        if m_type:
            kind, sym = m_type.group(1), m_type.group(2)
            brace_idx = None
            for j in range(idx, min(n_lines, idx + 6)):
                chunk = clean_lines[j][m_type.end():] if j == idx else clean_lines[j]
                semi_pos = chunk.find(";")
                brace_pos = chunk.find("{")
                if brace_pos != -1 and (semi_pos == -1 or brace_pos < semi_pos):
                    brace_idx = j
                    break
                if semi_pos != -1:
                    break
            if brace_idx is not None:
                seen_starts.add(start_line)
                end_line = _find_matching_brace(clean_lines, brace_idx)
                symbols.append({"kind": kind, "name": sym, "start": start_line, "end": end_line})
                continue

        # 2. Function / method definitions (`identifier(...) [qualifiers / -> Ret] {`)
        if "(" not in line:
            continue
        for m_call in RE_CALL_CANDIDATE.finditer(line):
            sym = m_call.group(1)
            short = sym.split("::")[-1]
            if short in CONTROL_KEYWORDS:
                continue

            prefix = line[:m_call.start()].rstrip()
            if not prefix or prefix.endswith((".", "->", "=", "+", "-", "*", "/", "%", "&", "|", "^", "!", "<", ">", "?", ":", ",")):
                continue
            lead_tok = prefix.lstrip().split()[0] if prefix.lstrip() else ""
            if lead_tok in ("return", "co_return", "co_await", "co_yield", "throw", "delete", "case"):
                continue

            # Walk forward from '(' up to 10 lines to find matching ')' and body '{'
            depth = 0
            close_line = None
            close_col = None
            aborted_scan = False
            for j in range(idx, min(n_lines, idx + 10)):
                ln_txt = clean_lines[j]
                col_start = m_call.end() - 1 if j == idx else 0
                for c_idx in range(col_start, len(ln_txt)):
                    ch = ln_txt[c_idx]
                    if ch == "(":
                        depth += 1
                    elif ch == ")":
                        depth -= 1
                        if depth == 0:
                            close_line = j
                            close_col = c_idx + 1
                            break
                    elif ch in (";", "{", "}") and depth > 0:
                        aborted_scan = True
                        break
                if aborted_scan or close_line is not None:
                    break

            if aborted_scan or close_line is None or close_col is None:
                continue

            # Check tokens after ')' up to 5 lines for '{' before ';' or '='
            found_body_line = None
            for j in range(close_line, min(n_lines, close_line + 5)):
                tail = clean_lines[j][close_col:] if j == close_line else clean_lines[j]
                semi_pos = tail.find(";")
                brace_pos = tail.find("{")
                if brace_pos != -1 and (semi_pos == -1 or brace_pos < semi_pos):
                    found_body_line = j
                    break
                if semi_pos != -1:
                    break

            if found_body_line is not None:
                seen_starts.add(start_line)
                end_line = _find_matching_brace(clean_lines, found_body_line)
                symbols.append({"kind": "fn", "name": sym, "start": start_line, "end": end_line})
                break

    symbols.sort(key=lambda item: item["start"])
    return symbols


def extract_symbols(src: str, rel_path: str) -> list[dict]:
    """Extracts classes, structs, modules, functions, Python defs, and CMake targets with 1-based [start, end] ranges."""
    name = os.path.basename(rel_path)
    ext = os.path.splitext(name)[1].lower()
    symbols = []

    if name == "CMakeLists.txt" or ext == ".cmake":
        lines = src.splitlines()
        for i, ln in enumerate(lines, 1):
            m = RE_CMAKE_TGT.search(ln)
            if m:
                symbols.append({"kind": m.group(1), "name": m.group(2), "start": i, "end": i})
        return symbols

    if ext == ".py":
        return _extract_python_symbols(src)

    if ext not in CODE_EXTS:
        return symbols

    clean = _strip_comments_and_strings(src)
    clean_lines = clean.splitlines()
    return _extract_cpp_symbols_linear(clean, clean_lines)


def _compute_repo_source_hash(repo: str | os.PathLike) -> str:
    """Computes a deterministic source-tree timestamp/size hash ignoring build, docs, and `.scratch/`."""
    repo = os.path.abspath(os.fspath(repo))
    wsl_scan = fast_wsl_repo_scan(repo)
    if wsl_scan is not None and wsl_scan.get("hash"):
        return str(wsl_scan["hash"])

    h = hashlib.sha256()
    for rel in list_repo_files(repo):
        base = os.path.basename(rel)
        ext = os.path.splitext(base)[1].lower()
        if base in IGNORED_STATE_FILES or ext in BINARY_BUILD_EXTS or ext in NON_SOURCE_EXTS:
            continue
        if rel.replace("\\", "/").startswith(NON_SOURCE_DIRS):
            continue
        full = os.path.join(repo, rel)
        try:
            st = os.stat(full)
            h.update(f"{rel}:{st.st_mtime_ns}:{st.st_size};".encode())
        except OSError:
            pass
    return h.hexdigest()[:16]


_FOCUS_WORD_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]{3,}")
_FOCUS_PATH_RE = re.compile(r"[\w./\\-]+\.[A-Za-z0-9]{1,6}\b|[\w-]+(?:/[\w.-]+)+")
_FOCUS_STOP = {"this", "that", "with", "from", "into", "file", "files", "code", "make", "sure", "then", "when",
               "each", "they", "them", "test", "tests", "should", "would", "could", "have", "will", "only", "also",
               "after", "before", "about", "there", "their", "which", "where", "what", "does", "done", "keep",
               "true", "false", "none", "null", "void", "const", "auto", "return", "static", "class", "struct",
               "include", "import", "export", "module", "main"}


def focus_terms(text: str) -> tuple[set[str], set[str]]:
    """(paths, identifiers) mentioned in a task, used to personalize the repo map towards it."""
    text = text or ""
    paths_ = {p.replace("\\", "/").lstrip("@").lstrip("./").lower() for p in _FOCUS_PATH_RE.findall(text)}
    words = {w for w in _FOCUS_WORD_RE.findall(text) if w.lower() not in _FOCUS_STOP}
    return {p for p in paths_ if len(p) > 3}, words


def build_repo_map(repo: str | os.PathLike, max_chars: int = 4500, focus: str = "") -> str:
    """Builds a centrality-ranked RepoMap with exact symbol line ranges (cached by source hash).

    `focus` (usually the task text) personalizes the ranking, like Aider's personalized PageRank: files named
    in it, files defining identifiers it mentions, and their direct dependencies/dependents move up."""
    repo = os.path.abspath(os.fspath(repo))
    src_hash = _compute_repo_source_hash(repo)
    focus_paths, focus_words = focus_terms(focus)
    focus_key = hashlib.sha1(("\n".join(sorted(focus_paths)) + "|" + "\n".join(sorted(focus_words))).encode()).hexdigest()[:12] \
        if (focus_paths or focus_words) else ""
    cache_key = (repo, src_hash + focus_key, max_chars)
    if cache_key in _REPO_MAP_CACHE:
        return _REPO_MAP_CACHE[cache_key]

    disk_cache_path = os.path.join(repo, ".llm-repomap-cache.json")
    if os.path.isfile(disk_cache_path):
        try:
            with open(disk_cache_path, encoding="utf-8") as f:
                cached = json.load(f)
            if (
                not focus_key
                and isinstance(cached, dict)
                and cached.get("hash") == src_hash
                and cached.get("max_chars") == max_chars
                and isinstance(cached.get("map"), str)
            ):
                _REPO_MAP_CACHE[cache_key] = cached["map"]
                return cached["map"]
        except Exception:
            pass

    rels = list_repo_files(repo)
    if not rels:
        return "(empty repository)"

    by_basename = collections.defaultdict(list)
    code_rels = []
    for rel in rels:
        by_basename[os.path.basename(rel)].append(rel)
        ext = os.path.splitext(rel)[1].lower()
        name = os.path.basename(rel)
        if ext in CODE_EXTS or name == "CMakeLists.txt":
            code_rels.append(rel)

    file_contents = _read_files_batch(repo, code_rels, max_bytes=400_000)

    in_degree = collections.Counter()
    edges: dict[str, set[str]] = collections.defaultdict(set)
    file_symbols = {}
    file_lines = {}
    entry_boost = collections.Counter()
    module_providers: dict[str, str] = {}
    module_imports: dict[str, list[str]] = {}

    for rel, src in file_contents.items():
        name = os.path.basename(rel)
        file_lines[rel] = src.count("\n") + 1
        syms = extract_symbols(src, rel)
        file_symbols[rel] = syms

        if name == "CMakeLists.txt":
            entry_boost[rel] += 5.0
        if any(s["name"] in ("main", "__main__") for s in syms):
            entry_boost[rel] += 4.0
        if "vkCreateInstance" in src or "vkCreateDevice" in src:
            entry_boost[rel] += 3.0

        for m_exp in RE_EXPORT_MODULE.finditer(src):
            module_providers[m_exp.group(1)] = rel
        imports = RE_IMPORT_MODULE.findall(src)
        if imports:
            module_imports[rel] = imports

        for inc in RE_INCLUDE.findall(src):
            for target in by_basename.get(os.path.basename(inc), []):
                if target != rel:
                    in_degree[target] += 1
                    edges[rel].add(target)

    for rel, imports in module_imports.items():
        for mod in imports:
            provider = module_providers.get(mod)
            if provider and provider != rel:
                in_degree[provider] += 1
                edges[rel].add(provider)

    focus_boost = collections.Counter()
    seeds: list[str] = []
    if focus_paths or focus_words:
        for rel, syms in file_symbols.items():
            low = rel.lower()
            if any(low == p or low.endswith("/" + p) for p in focus_paths):
                focus_boost[rel] += 25.0
            defined = {s["name"] for s in syms}
            hits = len(defined & focus_words)
            if hits:
                focus_boost[rel] += min(18.0, 6.0 * hits)
        seeds = [r for r, b in focus_boost.items() if b > 0]
        for rel in seeds:   # one hop: what a focused file uses, and what uses it
            for dep in edges.get(rel, ()):
                focus_boost[dep] += 3.0
            for other, outs in edges.items():
                if rel in outs:
                    focus_boost[other] += 2.0

    # Focused files form their own tiers ahead of everything else: a header included 50 times must not push the
    # file the task is about out of a budget-limited map. Tier 2 = named in the task, 1 = one hop away.
    tier = {r: 1 for r, b in focus_boost.items() if b > 0}
    tier.update({r: 2 for r in seeds})
    scored = []
    for rel, syms in file_symbols.items():
        score = 1.0 + (2.0 * in_degree[rel]) + (0.25 * len(syms)) + entry_boost[rel] + focus_boost[rel]
        scored.append((score, rel, syms))
    scored.sort(key=lambda x: (-tier.get(x[1], 0), -x[0], x[1]))

    out_lines = [f"# RepoMap ({len(file_symbols)} indexed files; use `slice <file> <symbol>` to inspect ranges)"]
    used = len(out_lines[0])
    for score, rel, syms in scored:
        lc = file_lines.get(rel, 0)
        if syms:
            sym_strs = [f"{s['name']}[L{s['start']}-{s['end']}]" for s in syms[:14]]
            if len(syms) > 14:
                sym_strs.append(f"...+{len(syms) - 14}")
            line = f"- {rel} (L1-{lc}, rank={score:.1f}): " + ", ".join(sym_strs)
        else:
            line = f"- {rel} (L1-{lc}, rank={score:.1f})"
        if used + len(line) + 1 > max_chars:
            out_lines.append(f"... ({len(scored) - len(out_lines) + 1} more files omitted)")
            break
        out_lines.append(line)
        used += len(line) + 1

    result = "\n".join(out_lines)
    _REPO_MAP_CACHE[cache_key] = result
    if not focus_key:
        try:
            with open(disk_cache_path, "w", encoding="utf-8") as f:
                json.dump({"hash": src_hash, "max_chars": max_chars, "map": result}, f)
        except OSError:
            pass
    return result


def slice_symbol(repo: str | os.PathLike, file_path: str, target: str, context_lines: int = 3) -> str:
    """Extracts a specific symbol or `start:end` line range from a file with line numbers."""
    repo = os.path.abspath(os.fspath(repo))
    full = file_path if os.path.isabs(file_path) else os.path.join(repo, file_path)
    if not os.path.isfile(full):
        return f"ERROR: File not found: {file_path}"

    with open(full, encoding="utf-8", errors="replace") as f:
        lines = f.read().splitlines()

    rel = os.path.relpath(full, repo).replace("\\", "/")
    start_ln, end_ln, header = None, None, ""

    m_range = re.match(r"^(\d+)\s*[-:]\s*(\d+)$", target.strip())
    if m_range:
        start_ln = max(1, int(m_range.group(1)))
        end_ln = min(len(lines), int(m_range.group(2)))
        header = f"{rel} [L{start_ln}-{end_ln}]"
    else:
        syms = extract_symbols("\n".join(lines), rel)
        if not target.strip():  # no target: the outline, so that the next call can name a symbol or a range
            avail = ", ".join(f"{s['name']}[L{s['start']}-{s['end']}]" for s in syms[:60]) or "(no symbols indexed)"
            if len(syms) > 60:
                avail += f", ...+{len(syms) - 60}"
            return (f"{rel} ({len(lines)} lines). Symbols: {avail}\n"
                    f"Give a symbol or a line range: llm slice {rel} NAME, or llm slice {rel} 1:120")
        exact = [
            s for s in syms
            if s["name"] == target
            or s["name"].endswith("::" + target)
            or s["name"].endswith("." + target)
        ]
        partial = [s for s in syms if target.lower() in s["name"].lower()]
        matches = exact or partial
        if not matches:
            avail = ", ".join(f"{s['name']}[L{s['start']}-{s['end']}]" for s in syms[:25]) or "(no symbols indexed)"
            return f"Symbol {target!r} not found in {rel}.\nAvailable symbols: {avail}"
        s = matches[0]
        start_ln = max(1, s["start"] - context_lines)
        end_ln = min(len(lines), s["end"] + 1)
        header = f"{rel} :: {s['kind']} {s['name']} [L{s['start']}-{s['end']}]"

    out = [f"=== {header} ==="]
    for idx in range(start_ln, end_ln + 1):
        out.append(f"{idx:4d} | {lines[idx - 1]}")
    return "\n".join(out)


def compress_build_output(raw_text: str, max_lines: int = 75) -> str:
    """Deduplicates Vulkan VUIDs, strips noisy CMake progress, and condenses compiler errors."""
    if not raw_text.strip():
        return "(no output)"

    lines = raw_text.splitlines()
    vuid_counts = collections.Counter()
    vuid_sample = {}
    kept = []
    skipped_progress = 0

    for ln in lines:
        s = ln.strip()
        if not s:
            continue
        if re.match(r"^(\[\d+/\d+\]\s+Building\s+|Consolidate compiler generated|-- Up-to-date:|-- Installing:)", s):
            skipped_progress += 1
            continue
        m_vuid = re.search(r"(VUID-[^\s\]:]+)", s)
        if m_vuid:
            vid = m_vuid.group(1)
            vuid_counts[vid] += 1
            vuid_sample.setdefault(vid, s[:180])
            continue
        if re.match(r"^(in instantiation of|required from|\[with\s)", s):
            continue
        kept.append(ln)

    summary = []
    if skipped_progress:
        summary.append(f"[compressed: hid {skipped_progress} routine build progress lines]")
    if vuid_counts:
        summary.append(f"[Vulkan Validation Summary: {sum(vuid_counts.values())} total hits across {len(vuid_counts)} unique VUID(s)]")
        for vid, cnt in vuid_counts.most_common(12):
            summary.append(f"  [x{cnt}] {vuid_sample[vid]}")

    body = kept[-max_lines:]
    if len(kept) > max_lines:
        summary.append(f"[... truncated {len(kept) - max_lines} earlier log lines ...]")
    return "\n".join(summary + body)


class MemoryManager:
    """Manages structured `.llm-memory.md` checkpoints, TUI state, and state hashes for endless pipelines."""

    def __init__(self, repo: str | os.PathLike):
        self.repo = os.path.abspath(os.fspath(repo))
        self.mem_path = os.path.join(self.repo, ".llm-memory.md")
        self.plan_path = os.path.join(self.repo, ".llm-pipeline-plan.md")
        self.contract_path = os.path.join(self.repo, ".llm-contract.json")
        self.tui_state_path = os.path.join(self.repo, ".llm-tui-state.json")
        self.recent_hashes: list[str] = []
        self._ensure_git_exclude()

    def _ensure_git_exclude(self):
        exc = os.path.join(self.repo, ".git", "info", "exclude")
        if not os.path.isfile(exc):
            return
        try:
            with open(exc, encoding="utf-8") as f:
                content = f.read()
            ignored = (
                ".llm-memory.md",
                ".llm-pipeline-plan.md",
                ".llm-contract.json",
                ".llm-tui-state.json",
                ".llm-repomap-cache.json",
                ".scratch/",
            )
            additions = [p for p in ignored if p not in content]
            if additions:
                with open(exc, "a", encoding="utf-8") as f:
                    f.write("\n" + "\n".join(additions) + "\n")
        except OSError:
            pass

    def cleanup_scratch(self):
        """Removes temporary `.scratch/` helper scripts after a clean pipeline or endless sweep."""
        scratch = os.path.join(self.repo, ".scratch")
        if os.path.isdir(scratch):
            shutil.rmtree(scratch, ignore_errors=True)
        invalidate_repo_cache(self.repo)

    def read_contract(self) -> dict | None:
        if os.path.isfile(self.contract_path):
            try:
                with open(self.contract_path, encoding="utf-8") as f:
                    return json.load(f)
            except Exception:
                pass
        return None

    def save_tui_state(self, state: dict):
        try:
            with open(self.tui_state_path, "w", encoding="utf-8") as f:
                json.dump(state, f, indent=2)
        except OSError:
            pass

    def load_tui_state(self) -> dict:
        if os.path.isfile(self.tui_state_path):
            try:
                with open(self.tui_state_path, encoding="utf-8") as f:
                    data = json.load(f)
                if isinstance(data, dict):
                    return data
            except Exception:
                pass
        return {}

    def read_memory(self) -> str:
        if os.path.isfile(self.mem_path):
            try:
                with open(self.mem_path, encoding="utf-8") as f:
                    return f.read().strip()
            except OSError:
                pass
        return ""

    def compute_source_hash(self) -> str:
        """Hashes project source/config file timestamps & sizes (ignoring .scratch/, docs/html, and .llm-* files)."""
        return _compute_repo_source_hash(self.repo)

    def compute_state_hash(self, extra_sig: str = "") -> str:
        """Computes a short hash of working-tree state + summary signature to detect cycles."""
        h = hashlib.sha256()
        if os.path.isdir(os.path.join(self.repo, ".git")):
            r = run_git(self.repo, "status", "--porcelain")
            h.update((r.stdout or "").encode("utf-8", errors="replace"))
            rd = run_git(self.repo, "diff", "--stat")
            h.update((rd.stdout or "").encode("utf-8", errors="replace"))
        else:
            h.update(self.compute_source_hash().encode())
        h.update(extra_sig.encode("utf-8", errors="replace"))
        return h.hexdigest()[:16]

    def record_and_check_cycle(self, state_hash: str) -> bool:
        """Returns True if the exact same state hash has already occurred in the last 4 steps."""
        is_cycle = state_hash in self.recent_hashes[-4:]
        self.recent_hashes.append(state_hash)
        if len(self.recent_hashes) > 12:
            self.recent_hashes = self.recent_hashes[-12:]
        return is_cycle

    def changes_since(self, base_commit: str, max_lines: int = 30) -> str:
        """`git diff --stat` from the goal's starting commit to the working tree, plus new untracked files."""
        r = run_git(self.repo, "diff", "--stat=100", base_commit)
        if r.returncode != 0:
            return ""
        lines = [ln for ln in (r.stdout or "").splitlines() if ln.strip()]
        u = run_git(self.repo, "ls-files", "--others", "--exclude-standard")
        new = [f for f in (u.stdout or "").splitlines() if f.strip() and not f.startswith((".scratch/", ".llm-"))]
        if len(lines) > max_lines:
            lines = lines[:max_lines - 1] + [f" ... {len(lines) - max_lines + 1} more", lines[-1]]
        if new:
            lines.append(f" new untracked: {', '.join(new[:12])}{' ...' if len(new) > 12 else ''}")
        return "\n".join(lines)

    def write_checkpoint(
        self,
        goal: str,
        completed_steps: list[str],
        blocked_items: list[str],
        last_summary: str,
        next_step: str,
        base_commit: str = "",
    ):
        invalidate_repo_cache(self.repo)
        rmap = build_repo_map(self.repo, max_chars=2600)
        # Repeated endless passes appended the same phase again and again; for titles that repeat by design keep
        # only the latest entry. User tasks keep every entry (their titles can repeat for different work).
        keep: list[str] = []
        latest_idx: dict[str, int] = {}
        for s in completed_steps:
            m = re.match(r"(Endless \[\d+/\d+\]|Stage \d+/\d+|Fix verify after [^:]+)", s)
            if m and m.group(1) in latest_idx:
                keep[latest_idx[m.group(1)]] = None
            if m:
                latest_idx[m.group(1)] = len(keep)
            keep.append(s)
        completed_steps = [s for s in keep if s is not None]
        lines = [
            "# Autonomous Pipeline Memory Checkpoint",
            f"## Active Goal\n{goal or 'Continuous codebase improvement & verification'}",
            "## Completed Milestones",
        ]
        if completed_steps:
            lines.extend(f"- {s}" for s in completed_steps[-15:])
        else:
            lines.append("- (none yet)")

        lines.append("\n## Blocked / Oscillating Issues (Skip for now)")
        if blocked_items:
            lines.extend(f"- {b}" for b in blocked_items[-10:])
        else:
            lines.append("- (none)")

        changes = self.changes_since(base_commit) if base_commit else ""
        if changes:
            lines.append(f"\n## Changes Since The Goal Started (git, exact)\n```\n{changes}\n```")
        lines.append(f"\n## Latest Worker Summary\n{(last_summary or '(none)')[:2000]}")
        lines.append(f"\n## Next Immediate Action\n{next_step}")
        lines.append(f"\n## Current Repository Map\n{rmap}")

        with open(self.mem_path, "w", encoding="utf-8") as f:
            f.write("\n".join(lines) + "\n")


def main(argv):
    ap = argparse.ArgumentParser(prog="context_tools")
    sub = ap.add_subparsers(dest="sub", required=True)

    pm = sub.add_parser("map", help="print PageRank-ranked C++/Vulkan/Python RepoMap")
    pm.add_argument("repo", nargs="?", default=os.getcwd())
    pm.add_argument("--max-chars", type=int, default=4500)

    ps = sub.add_parser("slice", help="extract a specific function/struct or line range")
    ps.add_argument("file", help="target file path")
    ps.add_argument("target", help="symbol name or start:end line range")
    ps.add_argument("--repo", default=os.getcwd())

    pc = sub.add_parser("compress", help="compress a build or Vulkan validation log file")
    pc.add_argument("log_file")

    a = ap.parse_args(argv)
    if a.sub == "map":
        print(build_repo_map(a.repo, a.max_chars))
    elif a.sub == "slice":
        print(slice_symbol(a.repo, a.file, a.target))
    elif a.sub == "compress":
        with open(a.log_file, encoding="utf-8", errors="replace") as f:
            print(compress_build_output(f.read()))


if __name__ == "__main__":
    main(sys.argv[1:])