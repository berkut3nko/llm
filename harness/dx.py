"""dx - one dev-tool CLI for the local worker, the TUI and you. Repo paths may be spelled any way
(C:\\x, C:/x, /mnt/c/x, /home/oleks/x, wsl:~/x); commands run on the side where the repo lives
(WSL repos build inside the distro with its toolchain, Windows repos natively).

  dx map    [REPO] [--max-chars N]          ranked symbol map with line ranges
  dx slice  FILE SYMBOL|START:END [-d REPO] print one function/struct or a line range
  dx verify [REPO] [--build-dir build]      build + tests + shaders in one pass (writes the verify stamp)
  dx shader [REPO]                          compile-check all shaders (glslc/glslangValidator/slangc)
  dx render [REPO] [--exe E] [--wait S] [--inspect "question"]  run with validation layers, screenshot, ask vision
  dx probe  EXE [--stdin "1\\nq\\n"] [-d REPO] [--timeout 15]      scripted run of a console/TUI program
  dx perf   [REPO] [--exe E] [-- ARGS...]   wall-clock timing of a run
  dx x      [-d REPO] -- COMMAND...         run any command at the repo root on the repo's side

  dx launch EXE [-d REPO] [--shot FILE.png] [--wait S] [--cwd DIR] [--monitor N] [-- ARGS...]
                                            start a program detached (it keeps running), wait for its window,
                                            put it on the second monitor (not over your work), optionally
                                            screenshot it; stop it with: dx win pid:N close
  dx shot --list                            list open windows (title, program, size)
  dx shot "TITLE" | --screen [--monitor N] [--region X,Y,W,H] [--out FILE.png] [--inspect "question"]
                                            capture a window (even partly covered), the screen or a region
  dx win "TITLE" ACTION ...                 focus|restore|minimize|maximize|close|move X Y|resize W H|wait
                                            click X Y [--right|--double] | type "text" | key ctrl+s | scroll N
                                            controls (named buttons/fields) | press "Button name"
  dx docx FILE.docx [--at "{{MARKER}}"] --heading T [--level 2] --text T --image P [--caption T]
                    [--width-cm 15] --pagebreak  (items in the given order; creates the file if missing)
                    text is literal; add --escapes to turn \\n and \\t into line breaks and tabs
  dx docx FILE.docx --markers               list {{...}} markers in the document
  dx gen recipes                            game-asset recipes (concept, icons, edit, sfx, music, prop3d, avatar)
  dx gen make RECIPE ID "SUBJECT" [--n 1-8] [--size 512|768|1024] [--seconds S] [--meters F] [--ref ASSET_ID]
             [--seed N]                     (exclusive recipes such as prop3d are only queued for dx gen batch)
  dx gen status [JOB] | wait JOB [--timeout S] | cancel JOB | pick JOB [A-H] [--replace] | redo JOB "what to fix"
  dx gen post JOB | batch [--dry-run] | credits [--repo DIR]   (dx gen -h for all options)
  Window TITLE: part of the title, or exe:notepad.exe, pid:123, #hwnd. X Y are pixels in the window's own
  screenshot (top-left = 0 0). Input is only sent after the window is confirmed in front.
"""
import argparse
import json
import os
import re
import shlex
import shutil
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import context_tools  # noqa: E402
import paths  # noqa: E402
import repos  # noqa: E402

for _s in (sys.stdout, sys.stderr):
    try:
        _s.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass

DX_PY = os.path.abspath(__file__)
SHADER_EXTS = (".vert", ".frag", ".comp", ".geom", ".tesc", ".tese", ".glsl", ".hlsl", ".slang",
               ".rgen", ".rmiss", ".rchit", ".rahit", ".rint", ".rcall", ".mesh", ".task")


def _repo(arg: str | None) -> str:
    r = repos.resolve(arg) if arg else paths.resolve(os.getcwd())  # a short repo name works too
    if not os.path.isdir(r):
        sys.exit(f"dx: not a directory: {arg} -> {r}")
    # Builds, runs and captures below all start from this environment: the PATH of the MSYS2 shell the repo was
    # built in, so CMake keeps its compiler, git and CMake, and built programs find their DLLs.
    os.environ.update(paths.with_toolchain(dict(os.environ), r, first=True))
    return r


def _out(res) -> str:
    return ((res.stdout or "") + "\n" + (res.stderr or "")).strip()


def _sh(repo: str, line: str, timeout: int = 3600):
    """Run a shell line at the repo root on the repo's side (bash in WSL, cmd on Windows)."""
    if paths.is_wsl(repo):
        distro, lp = paths.wsl_parts(repo)
        argv = ["wsl.exe", "-d", distro, "--cd", lp, "--exec", "bash", "-lc", line]
        import subprocess
        return subprocess.run(argv, capture_output=True, text=True, encoding="utf-8", errors="replace",
                              timeout=timeout, stdin=subprocess.DEVNULL,
                              creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    import subprocess
    return subprocess.run(["cmd", "/d", "/s", "/c", line], cwd=repo, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=timeout, stdin=subprocess.DEVNULL,
                          creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))


def _has(repo: str, rel: str) -> bool:
    return os.path.exists(os.path.join(repo, rel.replace("/", os.sep)))


def _stamp(repo: str, ok: bool):
    stamp = os.path.join(repo, ".scratch", ".last_verify_ok")
    try:
        if ok:
            os.makedirs(os.path.dirname(stamp), exist_ok=True)
            with open(stamp, "w", encoding="utf-8") as f:
                f.write(time.strftime("%Y-%m-%d %H:%M:%S"))
    except OSError:
        pass


# ----------------------------------------------------------------------------------------------- commands
def cmd_map(a):
    print(context_tools.build_repo_map(_repo(a.repo), a.max_chars))


def cmd_slice(a):
    repo = _repo(a.dir)
    f = a.file
    if any(f.startswith(p) for p in ("/", "~", "wsl:")) or ":" in f[:3] or f.startswith("\\\\"):
        f = paths.resolve(f)
    print(context_tools.slice_symbol(repo, f, a.target))


def shader_check(repo: str) -> tuple[bool, str]:
    shaders = [p for p in context_tools.list_repo_files(repo) if p.lower().endswith(SHADER_EXTS)]
    if not shaders:
        return True, "no shader sources"
    # stage shaders only: .glsl/.hlsl here are include snippets, compiled as part of the stages that include them
    stages = [s for s in shaders[:300] if not s.lower().endswith((".glsl", ".hlsl"))]
    if not stages:
        return True, "only shader include files (no stages to compile)"
    quoted = " ".join(shlex.quote(s) for s in stages)
    if paths.is_wsl(repo):
        # glslc preferred: Vulkan semantics + GL_GOOGLE_include_directive; include paths = the shader's dir,
        # its parent and every */include dir, mirroring how engines usually set -I for shaders.
        line = (
            "incs=$(find . -type d -name include -path '*shader*' -not -path './build*' | sed 's/^/-I /' | tr '\\n' ' '); "
            "if command -v glslc >/dev/null; then T=glslc; elif command -v glslangValidator >/dev/null; then T=glslang; "
            "else echo 'no shader compiler in WSL (install shaderc or glslang)'; exit 0; fi; "
            "fail=0; n=0; for s in " + quoted + "; do d=$(dirname \"$s\"); n=$((n+1)); "
            "case \"$s\" in *.slang) out=$(slangc \"$s\" -o /dev/null 2>&1);; "
            "*) if [ $T = glslc ]; then out=$(glslc --target-env=vulkan1.3 -I \"$d\" -I \"$(dirname \"$d\")\" $incs "
            "-o /dev/null \"$s\" 2>&1); else out=$(glslangValidator -V --target-env vulkan1.3 -I\"$d\" "
            "-I\"$(dirname \"$d\")\" -o /dev/null \"$s\" 2>&1); fi;; esac "
            "|| { fail=$((fail+1)); echo \"== $s\"; echo \"$out\" | tail -12; }; done; "
            "echo \"compiled $n shader stage(s) with $T, $fail failed\"; [ $fail -eq 0 ]")
        r = _sh(repo, line)
        return r.returncode == 0, _out(r)
    return _shader_check_here(repo, shaders, stages)


def _shader_check_here(repo: str, shaders: list[str], stages: list[str]) -> tuple[bool, str]:
    """The WSL rule on this side: glslc (else glslangValidator) with the shader's folder, its parent and the
    shader `include` folders as include paths, so `#include "include/common.glsl"` resolves."""
    import subprocess
    glslc, glslang, slangc = shutil.which("glslc"), shutil.which("glslangValidator"), shutil.which("slangc")
    if not (glslc or glslang):
        return True, "no shader compiler found (install shaderc or glslang)"
    incs = sorted({os.path.dirname(s) for s in shaders
                   if os.path.basename(os.path.dirname(s)) == "include" and "shader" in os.path.dirname(s).lower()
                   and not os.path.dirname(s).startswith("build")})
    tool = "glslc" if glslc else "glslangValidator"
    report, n, failed = [], 0, 0
    for s in stages:
        d = os.path.dirname(s) or "."
        parent = os.path.dirname(os.path.dirname(s)) or "."
        if s.lower().endswith(".slang"):
            if not slangc:
                continue
            argv = [slangc, s, "-o", os.devnull]
        elif glslc:
            argv = [glslc, "--target-env=vulkan1.3", "-I", d, "-I", parent]
            for i in incs:
                argv += ["-I", i]
            argv += ["-o", os.devnull, s]
        else:
            argv = [glslang, "-V", "--target-env", "vulkan1.3", "-I" + d, "-I" + parent, "-o", os.devnull, s]
        n += 1
        r = subprocess.run(argv, cwd=repo, capture_output=True, text=True, encoding="utf-8", errors="replace",
                           stdin=subprocess.DEVNULL, timeout=120,
                           creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        if r.returncode != 0:
            failed += 1
            report.append(f"== {s}\n" + "\n".join(_out(r).splitlines()[-12:]))
    report.append(f"compiled {n} shader stage(s) with {tool}, {failed} failed")
    return failed == 0, "\n".join(report)


def pick_preset(repo: str, wanted: str | None = None) -> tuple[str | None, bool]:
    """(configure preset name, has matching test preset) from CMakePresets.json / CMakeUserPresets.json."""
    data = {"configurePresets": [], "testPresets": []}
    for fn in ("CMakePresets.json", "CMakeUserPresets.json"):
        p = os.path.join(repo, fn)
        if os.path.isfile(p):
            try:
                with open(p, encoding="utf-8") as f:
                    d = json.load(f)
                for k in data:
                    data[k] += d.get(k) or []
            except (OSError, ValueError):
                pass
    visible = [c for c in data["configurePresets"] if not c.get("hidden")]
    if not visible:
        return None, False
    names = [c["name"] for c in visible]
    if wanted:
        if wanted not in names:
            sys.exit(f"dx: preset {wanted!r} not found; have {names}")
        name = wanted
    else:
        by_dir = [c["name"] for c in visible if str(c.get("binaryDir", "")).rstrip("/").endswith("/build")]
        name = next((n for n in ("dev", "default", "debug") if n in names), None) or (by_dir or names)[0]
    return name, any(t.get("configurePreset") == name or t.get("name") == name for t in data["testPresets"])


BUILD_FILES = ("CMakeLists.txt", "meson.build", "Makefile", "makefile", "GNUmakefile", "BUILD", "BUILD.bazel",
               "package.xml", "premake5.lua", "xmake.lua", "SConstruct", "build.bat", "build.sh", "build.ps1",
               "Cargo.toml", "conanfile.txt", "conanfile.py", "vcpkg.json")


def has_build_system(repo: str) -> bool:
    """A build file at the root or one directory down (engine/CMakeLists.txt), or a Visual Studio solution."""
    try:
        names = os.listdir(repo)
    except OSError:
        return True
    if any(n in BUILD_FILES or n.endswith((".sln", ".vcxproj")) for n in names):
        return True
    return any(not n.startswith(".") and os.path.isdir(os.path.join(repo, n))
               and any(os.path.isfile(os.path.join(repo, n, b)) for b in ("CMakeLists.txt", "meson.build"))
               for n in names)


def loose_sources(repo: str, limit: int = 40) -> list[str]:
    """Repo-relative C/C++ translation units of a project with no build system, if it is small enough to compile
    directly. Empty when there is a build system, C++20 modules, or too many files. Sources that another file
    #includes (unity-build fragments) are left out: they are not compiled on their own."""
    if has_build_system(repo):
        return []
    rels = [r for r in context_tools.iter_repo_files(repo, 20000)
            if os.path.splitext(r)[1].lower() in (".c", ".cc", ".cpp", ".cxx")
            and not r.startswith((".scratch/", "build/", "third_party/", "external/", "vendor/"))]
    if not rels or len(rels) > limit:
        return []
    texts = {}
    for r in rels:
        try:
            with open(os.path.join(repo, r.replace("/", os.sep)), encoding="utf-8", errors="replace") as f:
                texts[r] = f.read(400_000)
        except OSError:
            return []
        if re.search(r"^\s*(?:export\s+)?(?:module|import)\s+[\w.:<\"]", texts[r], re.M):
            return []
    included = set()
    for r, txt in texts.items():
        for inc in re.findall(r'#\s*include\s*"([^"]+)"', txt):
            included.add(os.path.basename(inc))
    return [r for r in rels if os.path.basename(r) not in included]


_MISSING_INC_RE = re.compile(r"fatal error: (?:'([^']+)' file not found|([^:\s]+): No such file or directory)")


def _only_missing_system_includes(out: str) -> bool:
    """Every error is a missing <system> header (e.g. vulkan/vulkan.h without include paths): not checkable here."""
    errs = [ln for ln in out.splitlines() if "error" in ln and ": " in ln]
    if not errs:
        return False
    for ln in errs:
        m = _MISSING_INC_RE.search(ln)
        if not m:
            return False
    return "#include \"" not in out  # a missing "local.h" is a real error


def verify(repo: str, build_dir: str = "build", preset: str | None = None) -> int:
    """Build + tests + shaders. CMake (presets aware), colcon (ROS) or Python; WSL repos run inside the distro."""
    steps, ok = [], True
    side = "WSL" if paths.is_wsl(repo) else "Windows"
    colcon = (_has(repo, "src") and not _has(repo, "CMakeLists.txt")
              and any(os.path.isfile(os.path.join(repo, "src", d, "package.xml"))
                      for d in (os.listdir(os.path.join(repo, "src")) if _has(repo, "src") else [])))
    if colcon:
        if not paths.is_wsl(repo):
            steps.append(("colcon", False, "ROS/colcon workspace on Windows - move it into WSL or build there"))
            ok = False
        else:
            r = _sh(repo, "source /opt/ros/*/setup.bash 2>/dev/null; colcon build --event-handlers console_cohesion+ "
                          "&& colcon test && colcon test-result --verbose")
            steps.append(("colcon build+test", r.returncode == 0, _out(r)))
            ok &= r.returncode == 0
    elif _has(repo, "CMakeLists.txt") and pick_preset(repo, preset)[0]:
        name, has_tests = pick_preset(repo, preset)
        r = _sh(repo, f"cmake --preset {name}")
        if r.returncode != 0:
            steps.append((f"cmake --preset {name}", False, _out(r)))
            ok = False
        else:
            r = _sh(repo, f"cmake --build --preset {name} --parallel")
            steps.append((f"build (preset {name})", r.returncode == 0, _out(r)))
            ok &= r.returncode == 0
            if r.returncode == 0 and has_tests:
                r = _sh(repo, f"ctest --preset {name}")
                steps.append((f"ctest (preset {name})", r.returncode == 0, _out(r)))
                ok &= r.returncode == 0
    elif _has(repo, "CMakeLists.txt"):
        bd = shlex.quote(build_dir) if paths.is_wsl(repo) else f'"{build_dir}"'
        gen = "-G Ninja " if paths.is_wsl(repo) else ""
        cfg = f"cmake -S . -B {bd} {gen}-DCMAKE_EXPORT_COMPILE_COMMANDS=ON"
        r = _sh(repo, (f"[ -f {bd}/CMakeCache.txt ] || {cfg}" if paths.is_wsl(repo)
                       else f"if not exist {bd}\\CMakeCache.txt {cfg}"))
        if r.returncode != 0:
            steps.append(("cmake configure", False, _out(r)))
            ok = False
        else:
            r = _sh(repo, f"cmake --build {bd} --parallel")
            steps.append(("build", r.returncode == 0, _out(r)))
            ok &= r.returncode == 0
            if r.returncode == 0 and _has(repo, os.path.join(build_dir, "CTestTestfile.cmake")):
                r = _sh(repo, f"ctest --test-dir {bd} --output-on-failure")
                steps.append(("ctest", r.returncode == 0, _out(r)))
                ok &= r.returncode == 0
    elif _has(repo, "pyproject.toml") or _has(repo, "pytest.ini") or _has(repo, "tests"):
        py = "python3" if paths.is_wsl(repo) else "python"
        r = _sh(repo, f"{py} -m pytest -q")
        name = "pytest"
        if r.returncode != 0 and "No module named pytest" in _out(r):
            # No pytest on this side (WSL Arch ships without it): unittest still runs unittest-style tests.
            start = "tests" if _has(repo, "tests") else "."
            r = _sh(repo, f"{py} -m unittest discover -s {start} -t .")
            name = "unittest"
            if "Ran 0 tests" in _out(r):
                r.returncode = 5
        if r.returncode != 5:  # 5 = no tests collected
            steps.append((name, r.returncode == 0, _out(r)))
            ok &= r.returncode == 0
    else:
        loose = loose_sources(repo)
        if loose:
            # No build system: compile-check the sources directly so verify is not a free pass
            # (single-file games/tools like tui-game used to report "nothing to build" and PASS).
            cxx = "g++" if paths.is_wsl(repo) else (shutil.which("g++") and "g++") or (shutil.which("clang++") and "clang++")
            if not cxx:
                steps.append(("compile check", True, "no build system and no g++/clang++ found - nothing checked"))
            else:
                # C files go to the C driver (g++ would compile them as C++ and reject valid C).
                groups = [(f, s, [x for x in loose if x.endswith(".c") == is_c])
                          for is_c, f, s in ((False, cxx, "-std=c++20"),
                                             (True, "gcc" if cxx == "g++" else "clang", "-std=c17"))]
                for comp, std, files in groups:
                    if not files:
                        continue
                    if paths.is_wsl(repo):
                        r = _sh(repo, f"{comp} {std} -Wall -Wextra -fsyntax-only -I . "
                                      + " ".join(shlex.quote(f) for f in files))
                    else:  # call the compiler directly: cmd /s would hand it the quotes as part of the file names
                        import subprocess
                        r = subprocess.run([comp, std, "-Wall", "-Wextra", "-fsyntax-only", "-I", ".", *files],
                                           cwd=repo, capture_output=True, text=True, encoding="utf-8",
                                           errors="replace", timeout=900, stdin=subprocess.DEVNULL,
                                           creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
                    text = _out(r)
                    label = f"compile check ({len(files)} file{'s' if len(files) != 1 else ''}, {comp} -fsyntax-only)"
                    if r.returncode != 0 and _only_missing_system_includes(text):
                        steps.append((label, True, "not checked: system headers need include paths a build "
                                                   "system would provide\n" + text))
                        continue
                    steps.append((label, r.returncode == 0, text))
                    ok &= r.returncode == 0
        else:
            steps.append(("build", True, "no CMakeLists.txt / colcon workspace / python tests found - nothing to build"))
    sh_ok, sh_msg = shader_check(repo)
    steps.append(("shaders", sh_ok, sh_msg))
    ok &= sh_ok

    for i, (name, s_ok, text) in enumerate(steps, 1):
        print(f"[{i}/{len(steps)} {name} ({side})] {'OK' if s_ok else 'FAILED'}")
        if text and (not s_ok or len(text) < 600):
            print(context_tools.compress_build_output(text, max_lines=50 if not s_ok else 12))
    print(f"\nVERIFY SUMMARY: {'PASS' if ok else 'FAIL'}")
    _stamp(repo, ok)
    return 0 if ok else 1


def _shot_dir() -> str:
    d = os.path.join(os.getcwd(), ".agent", "screenshots")
    os.makedirs(d, exist_ok=True)
    return d


def _slug(text: str) -> str:
    return (re.sub(r"[^A-Za-z0-9]+", "-", text).strip("-")[:40] or "shot").lower()


def _region(text: str | None):
    if not text:
        return None
    try:
        x, y, w, h = (int(v) for v in text.replace(" ", "").split(","))
        return x, y, w, h
    except ValueError:
        sys.exit("--region must be X,Y,W,H in pixels, e.g. --region 0,0,800,600")


def _print_windows():
    import screen
    rows = screen.list_windows()
    if not rows:
        print("no windows found")
        return
    for w in rows:
        flags = "".join(f for f, on in ((" [front]", w.get("foreground")), (" [minimized]", w.get("minimized"))) if on)
        print(f"#{w['hwnd']:<9} {w['process'][:22]:22} {w['w']:>5}x{w['h']:<5} {w['title'][:80]}{flags}")


def _print_saved(r: dict, what: str):
    print(f"saved {os.path.abspath(r['path'])} ({r['w']}x{r['h']}) - {what}")
    if r.get("flat"):
        print("warning: the capture is one flat color - the window has not drawn yet or shows nothing; "
              "wait a few seconds and capture again")


def cmd_launch(a):
    """Start a program detached from this shell and from the worker: it keeps running after the worker's reply."""
    import detach
    import screen
    repo = _repo(a.dir)
    if paths.is_wsl(repo) or os.name != "nt":
        sys.exit("dx launch: starts Windows programs; for a Linux program run it with: dx x -- <command>")
    exe = paths.resolve(a.exe, repo)
    if not os.path.isfile(exe) and os.path.isfile(exe + ".exe"):
        exe += ".exe"
    if not os.path.isfile(exe):
        sys.exit(f"dx launch: no program {exe}; build it first (dx verify)")
    cwd = paths.resolve(a.cwd, repo) if a.cwd else repo
    log = os.path.join(repo, ".agent", "run", f"{os.path.splitext(os.path.basename(exe))[0]}-{time.strftime('%H%M%S')}.log")
    # A WMI-started process gets the user's default environment, so the toolchain PATH goes along explicitly.
    runner = detach.start(log, [exe, *a.args], cwd=cwd, env={"PATH": os.environ.get("PATH", "")})
    name = os.path.basename(exe).lower()
    pid, win, end = None, None, time.monotonic() + a.wait

    def log_tail() -> str:
        try:
            with open(log, encoding="utf-8", errors="replace") as f:
                return "".join(f.readlines()[-15:]).strip()
        except OSError:
            return ""

    while time.monotonic() < end:
        table = screen._win_process_table()
        if pid is None:
            pid = next((p for p, (pp, n) in table.items() if pp == runner and n.lower() == name), None)
        elif pid not in table:
            sys.exit(f"dx launch: {os.path.basename(exe)} (pid {pid}) exited at once. Its output:\n{log_tail()}")
        if pid is None and runner not in table:
            sys.exit(f"dx launch: {os.path.basename(exe)} did not start. Output:\n{log_tail()}")
        if pid is not None:
            win = next((w for w in screen.list_windows(False) if w["pid"] == pid and w["w"] > 1 and w["h"] > 1), None)
            if win:
                break
        time.sleep(0.25)
    print(f"started {exe} as pid {pid or '?'} - detached, it keeps running after this command (output: {log})")
    if not win:
        print(f"no window within {a.wait:g}s (a console program, or still loading): dx win pid:{pid} wait")
        return
    where = ""
    mons = screen.list_monitors()
    want = a.monitor if a.monitor else (2 if len(mons) > 1 else 1)  # off the user's main screen when possible
    if 1 <= want <= len(mons) and want != 1:
        m = mons[want - 1]
        x = m["x"] + max(0, (m["w"] - win["w"]) // 2)
        y = m["y"] + max(0, (m["h"] - win["h"]) // 2)
        try:
            screen.move(win, x, y)
            where = f" on monitor {want}"
        except screen.WindowError:
            pass
    print(f"window #{win['hwnd']} '{win['title'][:60]}' {win['w']}x{win['h']}{where}; "
          f"stop it with: dx win pid:{pid} close")
    if a.shot:
        time.sleep(a.settle)  # first frames: a fresh swapchain is often still black
        try:
            r = screen.capture_window(screen.find_window(f"pid:{pid}"), paths.resolve(a.shot, repo))
        except screen.WindowError as ex:
            sys.exit(f"dx launch: screenshot failed: {ex}")
        _print_saved(r, f"window '{win['title'][:60]}' ({os.path.basename(exe)})")


def cmd_shot(a):
    import screen
    if a.list:
        _print_windows()
        return
    try:
        if a.screen or a.monitor:
            out = a.out or os.path.join(_shot_dir(), f"screen-{time.strftime('%H%M%S')}.png")
            r = screen.capture_screen(out, monitor=a.monitor, region=_region(a.region))
            what = f"screen{f' (monitor {a.monitor})' if a.monitor else ''}"
        elif a.query:
            win = screen.find_window(a.query)
            out = a.out or os.path.join(_shot_dir(), f"{_slug(win['title'])}-{time.strftime('%H%M%S')}.png")
            r = screen.capture_window(win, out, region=_region(a.region))
            what = f"window '{win['title'][:60]}' ({win['process']})"
        else:
            sys.exit('usage: dx shot "TITLE" | --screen | --list   (see dx -h)')
    except screen.WindowError as ex:
        sys.exit(f"dx shot: {ex}")
    _print_saved(r, what)
    if a.query and not (a.screen or a.monitor) and win.get("others"):
        print("also matched: " + "; ".join(f"#{o['hwnd']} {o['title'][:40]}" for o in win["others"][:5]))
    if a.inspect:
        vpath, scale = screen.downscale_png_for_vision(r["path"])
        if scale < 1.0:
            print(f"(the vision model sees it at {scale:.2f}x: divide its x,y by {scale:.2f} for `dx win ... click X Y`)")
        print(f"\n{inspect_image(vpath, a.inspect)}")


def cmd_win(a):
    import screen
    act, args = a.action, a.args

    def listing(ws):
        return "; ".join(f"#{w['hwnd']} {w['title'][:50]}" for w in ws)

    try:
        if act == "wait":
            win = screen.wait_window(a.query, timeout=a.timeout)
        else:
            win = screen.find_window(a.query)
        changes = act in ("type", "key", "click", "scroll", "press", "close", "minimize", "maximize", "move",
                          "resize", "focus", "restore")
        if changes and win.get("ambiguous"):
            print(f"dx win: several windows match '{a.query}': {listing([win] + win.get('others', []))}  "
                  "- repeat with the #hwnd you mean", file=sys.stderr)
            sys.exit(2)
        if act == "wait":
            print(f"found #{win['hwnd']} '{win['title']}' ({win['process']})")
        if win.get("others"):
            print(f"also matched: {listing(win['others'][:5])}")
        if act == "wait":
            return
        name = f"'{win['title'][:60]}'"

        def need(n, usage):
            if len(args) < n:
                sys.exit(f"usage: dx win \"TITLE\" {usage}")

        if act in ("focus", "restore", "minimize", "maximize", "close"):
            res = getattr(screen, act)(win)
            if act == "focus" and not res:
                sys.exit(f"could not bring {name} to the front")
            print(f"{act}: {name}")
        elif act == "move":
            need(2, "move X Y")
            screen.move(win, int(args[0]), int(args[1]))
            print(f"moved {name} to {args[0]},{args[1]}")
        elif act == "resize":
            need(2, "resize W H")
            screen.resize(win, int(args[0]), int(args[1]))
            print(f"resized {name} to {args[0]}x{args[1]}")
        elif act == "click":
            need(2, "click X Y [--right] [--double]")
            screen.click(win, int(args[0]), int(args[1]), button="right" if a.right else "left", double=a.double)
            print(f"clicked {args[0]},{args[1]} in {name}")
        elif act == "type":
            need(1, 'type "text"')
            text = " ".join(args).encode().decode("unicode_escape") if a.escapes else " ".join(args)
            screen.type_text(win, text)
            print(f"typed {len(text)} characters into {name}")
        elif act == "key":
            need(1, "key ctrl+s")
            for combo in args:
                screen.key(win, combo)
            print(f"pressed {' '.join(args)} in {name}")
        elif act == "scroll":
            need(1, "scroll N [X Y]")
            x, y = (int(args[1]), int(args[2])) if len(args) >= 3 else (None, None)
            screen.scroll(win, int(args[0]), x, y)
            print(f"scrolled {args[0]} in {name}")
        elif act == "controls":
            items = screen.controls(win)
            if not items:
                print(f"no named controls found in {name} (UI Automation sees nothing; use dx shot + click X Y)")
            for c in items:
                print(f"{c['type'][:14]:14} {c['x']:>5},{c['y']:<5} {c['w']:>4}x{c['h']:<4} "
                      f"{'' if c.get('enabled', True) else '(disabled) '}{c['name'][:70]}")
        elif act == "press":
            need(1, 'press "Button name" [--index N]')
            r = screen.press(win, " ".join(args), index=a.index)
            print(f"pressed '{' '.join(args)}' in {name}" + (f" ({r})" if isinstance(r, str) else ""))
        else:
            sys.exit(f"unknown action {act!r}; see dx -h")
    except screen.WindowError as ex:
        sys.exit(f"dx win: {ex}")


def cmd_docx(argv: list[str]):
    """Ordered items: dx docx FILE [--at MARKER] [--escapes] (--heading T [--level N] | --text T | --image P
    [--caption T] [--width-cm W] | --pagebreak)... | --markers
    --text is literal (C:\\new\\notes stays as typed); real newlines become line breaks. --escapes (anywhere,
    whole run) turns \\n / \\t in --text into newline / tab (\\\\ for a literal backslash)."""
    import docx_tool
    if not argv or argv[0].startswith("-"):
        sys.exit('usage: dx docx FILE.docx [--at "{{MARKER}}"] [--escapes] --heading T --text T --image P '
                 '[--caption T] ...')
    path, rest = argv[0], argv[1:]
    if rest == ["--markers"]:
        try:
            found = docx_tool.markers(path)
        except (OSError, ValueError, RuntimeError) as ex:
            sys.exit(f"dx docx: {ex}")
        print("\n".join(found) if found else "no {{...}} markers in the document")
        return
    escapes = "--escapes" in rest
    rest = [x for x in rest if x != "--escapes"]
    items, marker, i = [], None, 0

    def val():
        nonlocal i
        if i + 1 >= len(rest):
            sys.exit(f"dx docx: {rest[i]} needs a value")
        i += 1
        return rest[i]

    def unescape(t: str) -> str:
        return re.sub(r"\\([nt\\])", lambda m: {"n": "\n", "t": "\t"}.get(m.group(1), "\\"), t)

    while i < len(rest):
        opt = rest[i]
        if opt == "--at":
            marker = val()
        elif opt == "--heading":
            items.append({"kind": "heading", "text": val(), "level": 1})
        elif opt == "--level":
            v = val()
            if not items or items[-1]["kind"] != "heading":
                sys.exit("dx docx: --level must follow --heading")
            if v.strip() not in ("1", "2", "3"):
                sys.exit(f"dx docx: --level needs 1, 2 or 3, got {v!r}")
            items[-1]["level"] = int(v)
        elif opt == "--text":
            t = val()
            items.append({"kind": "text", "text": unescape(t) if escapes else t})
        elif opt == "--image":
            items.append({"kind": "image", "path": val(), "width_cm": 15.0, "caption": None})
        elif opt in ("--caption", "--width-cm"):
            if not items or items[-1]["kind"] != "image":
                sys.exit(f"dx docx: {opt} must follow --image")
            v = val()
            if opt == "--caption":
                items[-1]["caption"] = v
            else:
                try:
                    w = float(v)
                except ValueError:
                    w = -1.0
                if not 0 < w <= 60:  # also rejects nan/inf
                    sys.exit(f"dx docx: --width-cm needs a number of cm between 0 and 60, e.g. 15; got {v!r}")
                items[-1]["width_cm"] = w
        elif opt == "--pagebreak":
            items.append({"kind": "pagebreak"})
        else:
            sys.exit(f"dx docx: unknown option {opt!r}")
        i += 1
    if not items:
        sys.exit("dx docx: nothing to add (use --heading/--text/--image/--pagebreak)")
    for it in items:
        if it["kind"] == "image" and not os.path.isfile(it["path"]):
            sys.exit(f"dx docx: image not found: {it['path']}")
    try:
        r = docx_tool.replace_marker(path, marker, items) if marker else docx_tool.append(path, items)
    except (OSError, ValueError, RuntimeError) as ex:
        sys.exit(f"dx docx: {ex}")
    where = f"in place of {marker}" if marker else "at the end"
    print(f"{path}: added {r.get('paragraphs_added', len(items))} paragraph(s), {r.get('images_added', 0)} image(s) {where}")


def cmd_verify(a):
    sys.exit(verify(_repo(a.repo), a.build_dir, a.preset))


def cmd_shader(a):
    ok, msg = shader_check(_repo(a.repo))
    print(msg)
    sys.exit(0 if ok else 1)


def inspect_image(png_path: str, question: str) -> str:
    """Ask the local vision model about a screenshot."""
    import base64
    import core
    with open(png_path, "rb") as f:
        b64 = base64.b64encode(f.read()).decode()
    body = {"model": core.ALIAS, "max_tokens": 900, "chat_template_kwargs": {"reasoning_effort": "low"},
            "messages": [{"role": "user", "content": [
                {"type": "image_url", "image_url": {"url": f"data:image/png;base64,{b64}"}},
                {"type": "text", "text": question}]}]}
    r = core.http_json("/v1/chat/completions", body, timeout=1800)
    return (r["choices"][0]["message"].get("content") or "").strip()


def render(repo: str, exe: str = "", wait: float = 3.0, question: str = "") -> int:
    import gamedev_tools
    if paths.is_wsl(repo):
        target = exe or "$(find build -maxdepth 3 -type f -executable ! -name '*.so' | head -1)"
        r = _sh(repo, f"exe={target}; [ -z \"$exe\" ] && {{ echo 'no built executable'; exit 1; }}; "
                      f"VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation timeout {int(wait) + 2} \"$exe\" 2>&1 | tail -60")
        text = _out(r)
        errs = [ln for ln in text.splitlines() if gamedev_tools._GFX_ERROR_RE.search(ln)]
        print(f"WSL run (no screenshot: WSLg windows cannot be captured from Windows)\n{text[-3000:]}")
        print(f"\nvalidation issues: {len(errs)}")
        return 1 if errs else 0
    rc = gamedev_tools.render_and_capture(repo, exe, wait)
    shots = os.path.join(repo, ".agent", "screenshots")
    if question and os.path.isdir(shots):
        latest = max((os.path.join(shots, f) for f in os.listdir(shots)), key=os.path.getmtime, default=None)
        if latest:
            print(f"\nVision check of {latest}:\n{inspect_image(latest, question)}")
    return rc


def cmd_render(a):
    sys.exit(render(_repo(a.repo), a.exe, a.wait, a.inspect or ""))


def probe(exe: str, stdin_script: str = "q\n", repo: str | None = None, timeout: int = 15) -> int:
    """Run a console/TUI program with scripted stdin and show its output (for layout and crash checks)."""
    repo = _repo(repo)
    script = stdin_script.encode().decode("unicode_escape")
    if paths.is_wsl(repo) or exe.startswith(("/", "wsl:")) and not exe.startswith("/mnt/"):
        target = paths.to_linux(paths.resolve(exe, repo))
        distro, lp = paths.wsl_parts(repo if paths.is_wsl(repo) else paths.resolve("wsl:~"))
        import subprocess
        r = subprocess.run(["wsl.exe", "-d", distro, "--cd", lp, "--exec", "timeout", str(timeout), target],
                           input=script, capture_output=True, text=True, encoding="utf-8", errors="replace",
                           timeout=timeout + 10)
    else:
        import subprocess
        target = paths.resolve(exe, repo)
        try:
            r = subprocess.run([target], cwd=os.path.dirname(target), input=script, capture_output=True,
                               text=True, encoding="utf-8", errors="replace", timeout=timeout)
        except subprocess.TimeoutExpired as e:
            print(f"TIMEOUT after {timeout}s (program did not exit on the scripted input)\n{(e.stdout or '')[-3000:]}")
            return 1
    out = _out(r)
    print(f"exit={r.returncode} ({'124 = timeout' if r.returncode == 124 else 'ok' if r.returncode == 0 else 'error'})")
    print(out[-6000:])
    widths = sorted({len(ln) for ln in out.splitlines() if ln.strip().startswith(("║", "│", "|", "+", "╔", "┌"))})
    if len(widths) > 1:
        print(f"\n[layout] box lines have {len(widths)} different widths: {widths[:12]}")
    return 0 if r.returncode == 0 else 1


def cmd_probe(a):
    sys.exit(probe(a.exe, a.stdin, a.dir, a.timeout))


def cmd_perf(a):
    import gamedev_tools
    repo = _repo(a.repo)
    if paths.is_wsl(repo):
        target = a.exe or "$(find build -maxdepth 3 -type f -executable ! -name '*.so' | head -1)"
        r = _sh(repo, f"exe={target}; /usr/bin/time -f 'wall %e s, maxrss %M KB' \"$exe\" "
                      + " ".join(shlex.quote(x) for x in a.extra) + " 2>&1 | tail -40")
        print(_out(r))
        sys.exit(r.returncode)
    sys.exit(gamedev_tools.perf_run(repo, a.exe, a.extra))


def cmd_x(a):
    repo = _repo(a.dir)
    cmd = a.command[1:] if a.command[:1] == ["--"] else a.command
    if not cmd:
        sys.exit("usage: dx x [-d REPO] -- COMMAND ...")
    import subprocess
    argv = paths.command_for(repo, cmd)
    if not paths.is_wsl(repo) and argv and not argv[0].lower().endswith(".exe"):
        argv = ["cmd", "/d", "/s", "/c", subprocess.list2cmdline(argv)]
    print(f"[{paths.pretty(repo)}] {' '.join(cmd)}", file=sys.stderr, flush=True)
    sys.exit(subprocess.call(argv, cwd=None if paths.is_wsl(repo) else repo, stdin=subprocess.DEVNULL))


def main(argv=None):
    ap = argparse.ArgumentParser(prog="dx", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    def add_repo(p):
        p.add_argument("repo", nargs="?", help="repo path (any spelling); default: current dir")
        p.add_argument("-d", "--dir", dest="repo_opt", help="same as REPO")

    p = sub.add_parser("map"); add_repo(p); p.add_argument("--max-chars", type=int, default=4500); p.set_defaults(fn=cmd_map)
    p = sub.add_parser("slice"); p.add_argument("file"); p.add_argument("target")
    p.add_argument("-d", "--dir", "--repo", dest="dir"); p.set_defaults(fn=cmd_slice)
    p = sub.add_parser("verify"); add_repo(p); p.add_argument("--build-dir", default="build")
    p.add_argument("--preset", help="CMake preset (default: dev/default/the one building into build/)"); p.set_defaults(fn=cmd_verify)
    p = sub.add_parser("shader"); add_repo(p); p.set_defaults(fn=cmd_shader)
    p = sub.add_parser("render"); add_repo(p); p.add_argument("--exe", default=""); p.add_argument("--wait", type=float, default=3.0)
    p.add_argument("--inspect", help="question for the vision model about the screenshot"); p.set_defaults(fn=cmd_render)
    for name in ("probe", "tui-probe"):
        p = sub.add_parser(name); p.add_argument("exe"); p.add_argument("--stdin", default="q\\n")
        p.add_argument("-d", "--dir"); p.add_argument("--timeout", type=int, default=15); p.set_defaults(fn=cmd_probe)
    p = sub.add_parser("perf"); add_repo(p); p.add_argument("--exe", default=""); p.add_argument("extra", nargs="*")
    p.set_defaults(fn=cmd_perf)
    p = sub.add_parser("x"); p.add_argument("-d", "--dir"); p.add_argument("command", nargs=argparse.REMAINDER)
    p.set_defaults(fn=cmd_x)
    p = sub.add_parser("shot"); p.add_argument("query", nargs="?", help="window: title part, exe:NAME, pid:N or #hwnd")
    p.add_argument("--list", action="store_true"); p.add_argument("--screen", action="store_true")
    p.add_argument("--monitor", type=int); p.add_argument("--region"); p.add_argument("--out")
    p.add_argument("--inspect", help="question for the local vision model about the capture"); p.set_defaults(fn=cmd_shot)
    p = sub.add_parser("launch"); p.add_argument("exe"); p.add_argument("args", nargs="*", help="after --")
    p.add_argument("-d", "--dir"); p.add_argument("--cwd"); p.add_argument("--wait", type=float, default=30.0)
    p.add_argument("--shot", help="also save a screenshot of its window to this PNG")
    p.add_argument("--settle", type=float, default=3.0, help="seconds to wait before the screenshot")
    p.add_argument("--monitor", type=int, help="put the window on this monitor (1 = main); default: the second one")
    p.set_defaults(fn=cmd_launch)
    p = sub.add_parser("win"); p.add_argument("query"); p.add_argument("action"); p.add_argument("args", nargs="*")
    p.add_argument("--right", action="store_true"); p.add_argument("--double", action="store_true")
    p.add_argument("--index", type=int, default=0); p.add_argument("--timeout", type=float, default=15.0)
    p.add_argument("--escapes", action="store_true", help="interpret \\n and \\t in typed text")
    p.set_defaults(fn=cmd_win)

    if argv is None:
        argv = sys.argv[1:]
    if argv and argv[0] == "gen":  # own sub-CLI (harness/gen)
        import gen
        sys.exit(gen.main(argv[1:]))
    if argv and argv[0] == "docx":  # ordered item list: parsed by hand, argparse would lose the order
        return cmd_docx(argv[1:])
    if argv and argv[0] == "win" and len(argv) == 2 and argv[1] in ("--list", "list"):
        return _print_windows()
    a = ap.parse_args(argv)
    if getattr(a, "repo_opt", None):
        a.repo = a.repo_opt
    a.fn(a)


if __name__ == "__main__":
    main()
