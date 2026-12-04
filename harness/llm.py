"""llm - local Qwen3.8-Flash-Next harness.

  llm start [profile]     start supervisor + server in background (default: balanced)
  llm stop                stop server and supervisor
  llm restart [profile]   stop then start
  llm status              state, health, context, memory, last error
  llm logs [-n N]         tail supervisor + server logs
  llm profiles            list profiles
  llm install | uninstall start at Windows logon (Startup folder shortcut) + put `llm` on user PATH
  llm tui [REPO] ...      interactive Claude Code-style TUI for long autonomous dev pipelines
                          REPO is any path, or a short name in any case: llm tui shredborne
  llm repos [--refresh]   list the repos llm knows by name
  llm draft REPO "items"  add items to the repo's roadmap (the local worker edits only the roadmap file)
  llm agent ...           run a Claude Code worker with live progress & --ask flag (see harness/agent.py)
  llm gamedev ...         compile shaders, run Vulkan validation, inspect rendered frames
  llm web ...             search the web, fetch docs, or check latest library versions/releases
  llm diagram REPO ...    write Mermaid architecture docs for a repo (see harness/diagram.py)
  llm ask-clip [QUESTION] ask about the image in the clipboard (Win+Shift+S first)
  llm ask [--no-web] [--effort E] [--repo DIR] Q   question; the model searches the web itself when needed
  llm bench [configs]     run tools/bench.py (stops the service first)
  llm validate            run tools/soak.py against the running server
"""
import json
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import core  # noqa: E402

for _s in (sys.stdout, sys.stderr):  # console is cp1251 here; model output contains arbitrary Unicode
    try:
        _s.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass

PYW = os.path.join(os.path.dirname(sys.executable), "pythonw.exe")
STARTUP = os.path.join(os.environ.get("APPDATA", ""), r"Microsoft\Windows\Start Menu\Programs\Startup", "llm-server.lnk")


def start(profile="balanced"):
    if profile not in core.list_profiles():
        sys.exit(f"unknown profile {profile!r}; have {core.list_profiles()}")
    s = core.read_state()
    if core.pid_alive(s.get("supervisor_pid")):
        print(f"already running (profile={s.get('profile')}, status={s.get('status')}); use `llm restart {profile}`")
        return True
    why = core.start_blocker(core.load_profile(profile), out=lambda m: print(m, file=sys.stderr, flush=True))
    if why:
        print(f"not started: {why}", file=sys.stderr)
        return False
    core.write_state(status="starting", profile=profile, server_pid=None, fallback_active=False)
    exe = PYW if os.path.exists(PYW) else sys.executable
    cmdline = f'"{exe}" -I "{os.path.join(core.ROOT, "harness", "supervisor.py")}" {profile}'
    ps = ("$r=Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments "
          f"@{{CommandLine='{cmdline.replace(chr(39), chr(39) * 2)}';CurrentDirectory='{core.ROOT}'}};"
          "\"$($r.ReturnValue) $($r.ProcessId)\"")
    out = subprocess.run(["powershell", "-NoProfile", "-Command", ps], capture_output=True, text=True).stdout.split()
    if len(out) == 2 and out[0] == "0":
        pid = int(out[1])
    else:
        flags = subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.CREATE_NO_WINDOW
        pid = subprocess.Popen([exe, "-I", os.path.join(core.ROOT, "harness", "supervisor.py"), profile],
                               creationflags=flags, close_fds=True, cwd=core.ROOT).pid
        print("warning: WMI launch failed; server will stop when this terminal/app closes", file=sys.stderr)
    core.write_state(supervisor_pid=pid)
    print(f"started supervisor pid {pid}, profile {profile}; model load takes ~30 s (`llm status`)")
    return True


def ensure_up(wait_s=300):
    """Start the server if it is down and wait until it answers."""
    if core.healthy(timeout=3):
        return
    print("[server not running - starting it, ~30 s]", file=sys.stderr, flush=True)
    s = core.read_state()
    if not core.pid_alive(s.get("supervisor_pid")) and not start(s.get("requested_profile") or "balanced"):
        sys.exit(1)
    t0 = time.time()
    while time.time() - t0 < wait_s:
        if core.healthy(timeout=3):
            return
        time.sleep(3)
    sys.exit("server did not come up; see `llm logs`")


def stop():
    s = core.read_state()
    for key in ("supervisor_pid", "server_pid"):
        core.kill_tree(s.get(key))
    subprocess.run(["taskkill", "/IM", "llama-server.exe", "/F"], capture_output=True)
    core.write_state(status="stopped", supervisor_pid=None, server_pid=None)
    print("stopped")


def status():
    s = core.read_state()
    sup = core.pid_alive(s.get("supervisor_pid"))
    print(f"supervisor : {'running' if sup else 'not running'}  profile={s.get('profile')}  status={s.get('status')}"
          f"{'  (FALLBACK active)' if s.get('fallback_active') else ''}")
    if s.get("last_error"):
        print(f"last error : {s['last_error']}  (recent crashes: {s.get('crashes_recent', 0)})")
    if not core.healthy(timeout=3):
        print(f"server     : not answering on {core.BASE_URL}")
        return
    try:
        slot = core.http_json("/slots")[0]
        print(f"server     : ready at {core.BASE_URL} (model alias {core.ALIAS}), ctx {slot.get('n_ctx')}, "
              f"{'busy' if slot.get('is_processing') else 'idle'}")
    except Exception:
        print(f"server     : ready at {core.BASE_URL}")
    out = subprocess.run(["powershell", "-NoProfile", "-Command",
                          "(Get-Process llama-server -EA SilentlyContinue | Measure PrivateMemorySize64 -Sum).Sum"],
                         capture_output=True, text=True).stdout.strip()
    if out.isdigit():
        print(f"memory     : {int(out) / 2**30:.1f} GB private (weights live in iGPU shared memory)")
    print(f"web UI     : {core.BASE_URL}  (paste images there too)")


def logs(n=25):
    for name in ("supervisor.log", "server.log"):
        p = os.path.join(core.LOGS, name)
        if os.path.exists(p):
            with open(p, encoding="utf-8", errors="replace") as f:
                lines = [ln for ln in f.readlines() if "print_timing" not in ln or "draft acceptance" in ln]
            print(f"===== {name}")
            print("".join(lines[-n:]), end="")


def install():
    target = PYW if os.path.exists(PYW) else sys.executable
    args = f'-I "{os.path.join(core.ROOT, "harness", "llm.py")}" start balanced'
    ps = ("$s=(New-Object -ComObject WScript.Shell).CreateShortcut('{lnk}');$s.TargetPath='{t}';"
          "$s.Arguments='{a}';$s.WorkingDirectory='{w}';$s.WindowStyle=7;$s.Save()").format(
        lnk=STARTUP, t=target, a=args.replace("'", "''"), w=core.ROOT)
    subprocess.run(["powershell", "-NoProfile", "-Command", ps], check=True)
    print(f"autostart  : {STARTUP}")
    ps_path = ("$p=[Environment]::GetEnvironmentVariable('Path','User');"
               f"if(($p -split ';') -notcontains '{core.ROOT}'){{[Environment]::SetEnvironmentVariable('Path',($p.TrimEnd(';')+';{core.ROOT}'),'User');'added'}}else{{'present'}}")
    r = subprocess.run(["powershell", "-NoProfile", "-Command", ps_path], capture_output=True, text=True).stdout.strip()
    print(f"user PATH  : {core.ROOT} {r} (open a new terminal to use `llm`)")


def uninstall():
    if os.path.exists(STARTUP):
        os.remove(STARTUP)
    print("autostart removed (server keeps running until `llm stop`; PATH entry left in place)")


def ask(question, image_b64=None, repo_path=None, max_tokens=2048, effort=None, web=True):
    ensure_up()
    if repo_path:
        import paths
        import repo_pack
        import repos
        repo_path = repos.resolve(repo_path)
        packed, count, skipped = repo_pack.pack_repo(repo_path)
        print(f"[packed {count} files ({skipped} skipped) from {paths.pretty(repo_path)}]", file=sys.stderr)
        question = f"{packed}\n\n{question}"
    import ask as ask_mod
    ask_mod.ask(question, image_b64=image_b64, effort=effort or ("medium" if repo_path else "low"),
                web=web, max_tokens=max_tokens)


def _parse_ask(rest):
    opts, words, i = {"effort": None, "repo_path": None, "web": True}, [], 0
    while i < len(rest):
        if rest[i] == "--effort" and i + 1 < len(rest):
            opts["effort"], i = rest[i + 1], i + 2
        elif rest[i] == "--repo" and i + 1 < len(rest):
            opts["repo_path"], i = rest[i + 1], i + 2
        elif rest[i] == "--no-web":
            opts["web"], i = False, i + 1
        else:
            words.append(rest[i])
            i += 1
    return " ".join(words), opts


DRAFT_BRIEF = (
    "Add the items below to the roadmap of this project.\n"
    "1. Find the roadmap first: ROADMAP.md, docs/ROADMAP.md, docs/roadmap*.md, TODO.md, or a Roadmap section in "
    "README.md. If there is none, create docs/ROADMAP.md with the title \"Roadmap\".\n"
    "2. Keep the file's format, headings and order. Put each item where it fits, as one short entry in the file's "
    "style. Read the code only as far as you need to place an item well.\n"
    "3. Do not add an item that is already there; name the ones you skipped.\n"
    "4. Change only the roadmap file. Do not commit.\n\n"
    "Items:\n{items}"
)


def draft(rest):
    """llm draft REPO "items": the local worker adds the items to the repo's roadmap."""
    if len(rest) < 2:
        sys.exit('usage: llm draft REPO "items to add to the roadmap"   (REPO: a path or a short name)')
    import agent
    import repos
    repo = repos.resolve(rest[0])
    items = " ".join(rest[1:]).strip()
    agent.main(["--dir", repo, "--max-turns", "16", "--effort", "medium", DRAFT_BRIEF.format(items=items)])


def main(argv):
    if not argv or argv[0] in ("-h", "--help", "help"):
        print(__doc__)
        return
    cmd, rest = argv[0], argv[1:]
    if cmd == "start":
        sys.exit(0 if start(rest[0] if rest else "balanced") else 1)
    elif cmd == "stop":
        stop()
    elif cmd == "restart":
        stop()
        time.sleep(3)
        sys.exit(0 if start(rest[0] if rest else core.read_state().get("requested_profile") or "balanced") else 1)
    elif cmd == "status":
        status()
    elif cmd == "logs":
        logs(int(rest[1]) if len(rest) > 1 and rest[0] == "-n" else 25)
    elif cmd == "profiles":
        for p in core.list_profiles():
            print(f"{p:10} {core.load_profile(p)['description']}")
    elif cmd == "install":
        install()
    elif cmd == "uninstall":
        uninstall()
    elif cmd == "ask":
        q, opts = _parse_ask(rest)
        ask(q or ("Analyze this project." if opts["repo_path"] else sys.exit("usage: llm ask [--no-web] "
            "[--effort low|medium|high] [--repo DIR] QUESTION")), **opts)
    elif cmd == "ask-clip":
        import clip
        q, opts = _parse_ask(rest)
        opts.pop("repo_path")
        ask(q or "Describe what is on this screenshot and give useful hints.", clip.clipboard_png_b64(), **opts)
    elif cmd == "repos":
        import repos
        repos.main(rest)
    elif cmd == "draft":
        draft(rest)
    elif cmd == "tui":
        import tui
        tui.main(rest)
    elif cmd == "agent":
        import agent
        agent.main(rest)
    elif cmd in ("gamedev", "dx"):
        import dx
        dx.main(rest)
    elif cmd == "web":
        import web_tools
        web_tools.main(rest)
    elif cmd == "diagram":
        import diagram
        diagram.main(rest)
    elif cmd == "bench":
        stop()
        subprocess.run([sys.executable, "-I", os.path.join(core.ROOT, "tools", "bench.py"), *(rest or ["base"])])
    elif cmd == "validate":
        subprocess.run([sys.executable, "-I", os.path.join(core.ROOT, "tools", "soak.py"), "--port", str(core.PORT), *rest])
    else:
        sys.exit(f"unknown command {cmd!r}\n{__doc__}")


if __name__ == "__main__":
    main(sys.argv[1:])