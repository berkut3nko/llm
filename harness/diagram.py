"""llm diagram REPO [--out FILE] [--no-llm] [--focus TEXT]

Scans a C++ / Vulkan / CMake / ROS / Gazebo repository, builds diagrams from the code itself (no model needed),
then asks the local model for a simplified big-picture diagram and a plain-language walkthrough.
Writes Markdown with Mermaid blocks (renders in VS Code preview and GitHub). Default: REPO/docs/ARCHITECTURE.md
"""
import argparse
import collections
import json
import os
import re
import sys
import time
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import core  # noqa: E402

SKIP_DIRS = {".git", ".svn", "build", "builds", "out", "bin", "obj", "install", "log", "logs", ".vs", ".vscode", ".idea",
             "cmake-build-debug", "cmake-build-release", "third_party", "thirdparty", "external", "extern", "vendor",
             "deps", "_deps", "node_modules", "__pycache__", ".cache", "devel", "Debug", "Release", "x64"}
CPP = {".h", ".hh", ".hpp", ".hxx", ".inl", ".c", ".cc", ".cpp", ".cxx", ".ipp"}
SHADERS = {".vert", ".frag", ".comp", ".geom", ".tesc", ".tese", ".glsl", ".hlsl", ".rgen", ".rmiss", ".rchit",
           ".mesh", ".task", ".slang", ".wgsl"}
ROBOT = {".urdf", ".xacro", ".sdf", ".world"}
MAX_FILE_BYTES = 400_000
MAX_NODES = 40

RE_INCLUDE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.M)
RE_CLASS = re.compile(r'^\s*(?:template\s*<[^>]*>\s*)?(class|struct)\s+(?:\w+\s+)?([A-Z]\w+)\s*(?:final\s*)?'
                      r'(?::\s*([^{;]+))?\{', re.M)
RE_VK = re.compile(r'\bvk(Create|Allocate|Cmd)(\w+)')
RE_MAIN = re.compile(r'\bint\s+main\s*\(')
RE_CM_TARGET = re.compile(r'\b(add_executable|add_library|cuda_add_library|ament_auto_add_executable)\s*\(\s*([\w${}.-]+)', re.I)
RE_CM_LINK = re.compile(r'\btarget_link_libraries\s*\(\s*([\w${}.-]+)([^)]*)\)', re.I | re.S)
RE_CM_SUBDIR = re.compile(r'\badd_subdirectory\s*\(\s*([\w./${}-]+)', re.I)
RE_PKG_NAME = re.compile(r'<name>\s*([\w-]+)\s*</name>')
RE_PKG_DEP = re.compile(r'<(?:build_|exec_|build_export_|test_)?depend>\s*([\w-]+)\s*</')
RE_LAUNCH_NODE = re.compile(r'(?:package\s*=\s*[\'"]([\w-]+)[\'"][^)]*?executable\s*=\s*[\'"]([\w-]+)[\'"])|'
                            r'(?:<node[^>]*pkg="([\w-]+)"[^>]*(?:exec|type)="([\w-]+)")', re.S)
RE_SDF = re.compile(r'<(model|link|joint|plugin|sensor)\b[^>]*?\sname="([^"]+)"(?:[^>]*?\sfilename="([^"]+)")?')


def mid(s):
    return re.sub(r"\W", "_", s) or "root"


def label(s):
    return s.replace('"', "'")


def walk(repo):
    for d, dirs, files in os.walk(repo):
        dirs[:] = [x for x in dirs if x not in SKIP_DIRS and not x.startswith(".")]
        for f in files:
            yield os.path.join(d, f)


def module_of(rel):
    """Directory of the file, at most 3 levels deep, with include/ folded onto its src/ sibling."""
    parts = rel.replace("\\", "/").split("/")[:-1]
    if not parts:
        return "(root)"
    parts = ["src" if p == "include" else p for p in parts]
    return "/".join(parts[:3])


def read(path):
    try:
        if os.path.getsize(path) > MAX_FILE_BYTES:
            return ""
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def scan(repo):
    facts = {"files": collections.Counter(), "modules": collections.Counter(), "mod_edges": collections.Counter(),
             "classes": {}, "vk": collections.Counter(), "vk_files": collections.Counter(), "shaders": [],
             "mains": [], "cmake_targets": [], "cmake_links": [], "cmake_subdirs": [], "ros_pkgs": {},
             "launch": [], "robot": collections.defaultdict(list)}
    headers = {}
    paths = list(walk(repo))
    for p in paths:
        rel = os.path.relpath(p, repo).replace("\\", "/")
        headers.setdefault(os.path.basename(rel), rel)
    for p in paths:
        rel = os.path.relpath(p, repo).replace("\\", "/")
        ext = os.path.splitext(p)[1].lower()
        name = os.path.basename(p)
        facts["files"][ext or name] += 1
        if ext in CPP:
            src, mod = read(p), module_of(rel)
            facts["modules"][mod] += 1
            for inc in RE_INCLUDE.findall(src):
                target = headers.get(os.path.basename(inc))
                if target:
                    tm = module_of(target)
                    if tm != mod:
                        facts["mod_edges"][(mod, tm)] += 1
            for kind, cls, bases in RE_CLASS.findall(src):
                b = [re.sub(r"\b(public|private|protected|virtual)\b", "", x).strip().split("<")[0].split("::")[-1]
                     for x in (bases or "").split(",") if x.strip()]
                facts["classes"].setdefault(cls, {"file": rel, "bases": b, "kind": kind})
            vks = RE_VK.findall(src)
            for verb, obj in vks:
                if verb != "Cmd":
                    facts["vk"][obj] += 1
            if vks:
                facts["vk_files"][rel] += len(vks)
            if RE_MAIN.search(src):
                facts["mains"].append(rel)
        elif ext in SHADERS or name.endswith(".spv"):
            facts["shaders"].append(rel)
        elif name == "CMakeLists.txt":
            src = read(p)
            base = os.path.dirname(rel) or "."
            facts["cmake_targets"] += [(base, t) for _, t in RE_CM_TARGET.findall(src)]
            for tgt, libs in RE_CM_LINK.findall(src):
                for lib in re.findall(r"[\w:.-]+", libs):
                    if lib.upper() not in ("PUBLIC", "PRIVATE", "INTERFACE"):
                        facts["cmake_links"].append((tgt, lib))
            facts["cmake_subdirs"] += [(base, s) for s in RE_CM_SUBDIR.findall(src)]
        elif name == "package.xml":
            src = read(p)
            m = RE_PKG_NAME.search(src)
            if m:
                facts["ros_pkgs"][m.group(1)] = {"dir": os.path.dirname(rel), "deps": sorted(set(RE_PKG_DEP.findall(src)))}
        elif ".launch" in name or (ext == ".py" and "launch" in rel.lower()):
            for m in RE_LAUNCH_NODE.findall(read(p)):
                pkg, exe = (m[0] or m[2]), (m[1] or m[3])
                if pkg:
                    facts["launch"].append((rel, pkg, exe))
        elif ext in ROBOT:
            for kind, nm, fn in RE_SDF.findall(read(p)):
                facts["robot"][rel].append((kind, nm, fn))
    return facts


def top_edges(counter, n):
    return counter.most_common(n)


def diagrams(f):
    out = []
    if f["mod_edges"]:
        lines = ["flowchart LR"]
        for (a, b), w in top_edges(f["mod_edges"], MAX_NODES * 2):
            lines.append(f'  {mid(a)}["{label(a)}"] -->|{w}| {mid(b)}["{label(b)}"]')
        out.append(("Module dependencies (from #include, edge = number of includes)", "\n".join(lines)))
    if f["cmake_targets"]:
        known = {t for _, t in f["cmake_targets"]}
        lines = ["flowchart TB"]
        for base, t in f["cmake_targets"][:MAX_NODES]:
            lines.append(f'  {mid(t)}["{label(t)}<br/><small>{label(base)}</small>"]')
        for t, lib in f["cmake_links"]:
            if t in known:
                style = "-->" if lib in known else "-.->"
                lines.append(f'  {mid(t)} {style} {mid(lib)}["{label(lib)}"]')
        out.append(("Build targets (CMake; dashed = external library)", "\n".join(lines[: MAX_NODES * 3])))
    inh = [(c, b, v) for c, v in f["classes"].items() for b in v["bases"] if b]
    if inh:
        degree = collections.Counter([b for _, b, _ in inh])
        keep = {b for b, _ in degree.most_common(12)}
        lines = ["classDiagram"]
        for c, b, _ in inh:
            if b in keep:
                lines.append(f"  {mid(b)} <|-- {mid(c)}")
        out.append(("Class hierarchies (most-derived-from bases)", "\n".join(lines[: MAX_NODES * 2])))
    if f["ros_pkgs"]:
        names = set(f["ros_pkgs"])
        lines = ["flowchart LR"]
        for p, v in f["ros_pkgs"].items():
            lines.append(f'  {mid(p)}["{label(p)}"]')
            for d in v["deps"]:
                if d in names:
                    lines.append(f"  {mid(p)} --> {mid(d)}")
        for rel, pkg, exe in f["launch"][:MAX_NODES]:
            lines.append(f'  {mid(rel)}(["{label(os.path.basename(rel))}"]) -.launches.-> {mid(pkg)}')
        out.append(("ROS packages and launch files", "\n".join(lines)))
    if f["robot"]:
        lines = ["flowchart TB"]
        for rel, items in list(f["robot"].items())[:8]:
            lines.append(f'  subgraph {mid(rel)}["{label(rel)}"]')
            for kind, nm, fn in items[:15]:
                lines.append(f'    {mid(rel + nm + kind)}["{kind}: {label(nm)}{(" (" + label(fn) + ")") if fn else ""}"]')
            lines.append("  end")
        out.append(("Robot / world description (URDF, xacro, SDF)", "\n".join(lines)))
    return out


def summary_for_model(f, repo):
    def cut(items, n):
        return list(items)[:n]
    return {
        "repo": os.path.basename(os.path.abspath(repo)),
        "file_types": dict(f["files"].most_common(15)),
        "modules_by_cpp_files": dict(f["modules"].most_common(25)),
        "module_edges": [f"{a} -> {b} ({w})" for (a, b), w in top_edges(f["mod_edges"], 40)],
        "entry_points_main": cut(f["mains"], 10),
        "cmake_targets": [f"{t} ({b})" for b, t in cut(f["cmake_targets"], 30)],
        "cmake_links": [f"{a} -> {b}" for a, b in cut(f["cmake_links"], 40)],
        "classes": [f"{c}{(' : ' + ', '.join(v['bases'])) if v['bases'] else ''} [{v['file']}]"
                    for c, v in cut(f["classes"].items(), 80)],
        "vulkan_objects_created": dict(f["vk"].most_common(25)),
        "vulkan_heavy_files": dict(f["vk_files"].most_common(10)),
        "shaders": cut(f["shaders"], 30),
        "ros_packages": {k: v["deps"][:12] for k, v in cut(f["ros_pkgs"].items(), 20)},
        "launch": [f"{r}: {p}/{e}" for r, p, e in cut(f["launch"], 20)],
        "robot_models": {r: [f"{k}:{n}" for k, n, _ in v[:12]] for r, v in cut(f["robot"].items(), 8)},
    }


PROMPT = """You are documenting a software repository for a developer who wants it simplified.
Facts below were extracted automatically from the code (C++/Vulkan engine and/or ROS/Gazebo robotics).
{focus}
Write Markdown with exactly these sections:
## Big picture
3-6 sentences in plain language: what the system does and its main parts.
## Main flow
ONE Mermaid `flowchart TD` (max 15 nodes) of the most important runtime flow (e.g. engine init -> frame loop -> record command buffers -> submit/present, or robot sensors -> nodes -> controllers -> simulation). Use only names that appear in the facts. Node ids must be simple identifiers; put labels in quotes.
## Parts and responsibilities
Bullet list: each main module/target/package -> one line on its job.
## Where to start reading
5 bullets: file paths from the facts and why.
## Simplification opportunities
3-5 concrete suggestions grounded in the facts (cyclic dependencies, god classes, duplicated Vulkan setup, etc).

FACTS:
{facts}
"""


def ask_model(facts, focus):
    body = {"model": core.ALIAS, "max_tokens": 2500, "temperature": 0.2,
            "chat_template_kwargs": {"reasoning_effort": "low"},
            "messages": [{"role": "user", "content": PROMPT.format(
                facts=json.dumps(facts, indent=0)[:60000],
                focus=f"Focus especially on: {focus}" if focus else "")}]}
    req = urllib.request.Request(core.BASE_URL + "/v1/chat/completions", json.dumps(body).encode(),
                                 {"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=7200) as r:
        resp = json.load(r)
    t = resp.get("timings", {})
    print(f"[model: {t.get('prompt_n')} prompt tok @ {t.get('prompt_per_second', 0):.0f} t/s, "
          f"{t.get('predicted_n')} out @ {t.get('predicted_per_second', 0):.1f} t/s]", file=sys.stderr)
    text = resp["choices"][0]["message"]["content"] or ""
    # strip a leading <think> block if the template leaked one
    return re.sub(r"^\s*<think>.*?</think>\s*", "", text, flags=re.S)


def main(argv):
    ap = argparse.ArgumentParser(prog="llm diagram")
    ap.add_argument("repo")
    ap.add_argument("--out")
    ap.add_argument("--no-llm", action="store_true", help="only the diagrams computed from code")
    ap.add_argument("--focus", default="", help="e.g. 'render loop' or 'navigation stack'")
    a = ap.parse_args(argv)
    repo = os.path.abspath(a.repo)
    out = a.out or os.path.join(repo, "docs", "ARCHITECTURE.md")
    t0 = time.time()
    f = scan(repo)
    print(f"[scanned {sum(f['files'].values())} files, {len(f['classes'])} classes, "
          f"{len(f['cmake_targets'])} CMake targets, {len(f['ros_pkgs'])} ROS packages in {time.time() - t0:.1f}s]",
          file=sys.stderr)
    parts = [f"# Architecture: {os.path.basename(repo)}",
             f"_Generated {time.strftime('%Y-%m-%d %H:%M')} by `llm diagram` (local Qwen3.8-Flash-Next). "
             "Diagrams under 'From the code' are exact; the overview is model-written - verify before relying on it._"]
    if not a.no_llm:
        if not core.healthy(timeout=3):
            print("[server not running - writing code-derived diagrams only; `llm start` for the overview]", file=sys.stderr)
        else:
            parts.append(ask_model(summary_for_model(f, repo), a.focus))
    parts.append("## From the code")
    for title, mer in diagrams(f):
        parts.append(f"### {title}\n```mermaid\n{mer}\n```")
    if f["shaders"]:
        parts.append("### Shaders\n" + "\n".join(f"- `{s}`" for s in f["shaders"][:40]))
    if f["vk"]:
        parts.append("### Vulkan objects created (call counts)\n" +
                     ", ".join(f"{k} x{v}" for k, v in f["vk"].most_common(20)))
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w", encoding="utf-8") as fh:
        fh.write("\n\n".join(parts) + "\n")
    print(f"wrote {out} ({time.time() - t0:.0f}s)")
