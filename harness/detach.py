"""detach - run a long command so it survives the terminal / Claude session that started it (Windows job objects
kill child processes when a session closes; WMI-created pythonw processes are not in that job).

  python -I harness/detach.py LOGFILE [VAR=VALUE ...] -- COMMAND [ARGS...]   start detached, print the pid

The detached runner writes COMMAND's stdout+stderr to LOGFILE and appends "exit N" when it ends.
"""
import os
import subprocess
import sys


def _runner(log: str, cmd: list[str], env: dict | None = None) -> int:
    with open(log, "ab", buffering=0) as f:
        p = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                             env={**os.environ, **(env or {})},
                             creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        rc = p.wait()
        f.write(f"\nexit {rc}\n".encode())
    return rc


def start(log: str, cmd: list[str], cwd: str | None = None, env: dict | None = None) -> int:
    """Starts the runner detached. Returns its pid (or raises)."""
    log = os.path.abspath(log)
    os.makedirs(os.path.dirname(log), exist_ok=True)
    pyw = os.path.join(os.path.dirname(sys.executable), "pythonw.exe")
    exe = pyw if os.path.exists(pyw) else sys.executable
    args = [exe, "-I", os.path.abspath(__file__), "--run", log, *[f"{k}={v}" for k, v in (env or {}).items()], "--", *cmd]
    if os.name != "nt":
        return subprocess.Popen(args, start_new_session=True, cwd=cwd, stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).pid
    cmdline = subprocess.list2cmdline(args)
    ps = ("$r=Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments "
          f"@{{CommandLine='{cmdline.replace(chr(39), chr(39) * 2)}';CurrentDirectory='{(cwd or os.getcwd()).replace(chr(39), chr(39) * 2)}'}};"
          "\"$($r.ReturnValue) $($r.ProcessId)\"")
    out = subprocess.run(["powershell", "-NoProfile", "-Command", ps], capture_output=True, text=True).stdout.split()
    if len(out) == 2 and out[0] == "0":
        return int(out[1])
    raise RuntimeError(f"WMI launch failed: {' '.join(out)}")


if __name__ == "__main__":
    argv = sys.argv[1:]
    if argv and argv[0] == "--run":
        sep = argv.index("--")
        env = dict(x.split("=", 1) for x in argv[2:sep])
        sys.exit(_runner(argv[1], argv[sep + 1:], env))
    if len(argv) < 3 or "--" not in argv:
        sys.exit(__doc__)
    sep = argv.index("--")
    env = dict(x.split("=", 1) for x in argv[1:sep] if "=" in x)
    print(start(argv[0], argv[sep + 1:], env=env))
