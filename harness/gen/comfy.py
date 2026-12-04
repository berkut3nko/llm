"""ComfyUI process lifecycle for dx gen: start on demand, unload models when idle, stop to free all of its RAM.

Measured on this machine (2026-11-17): an idle ComfyUI that had run video and 3D jobs held 47.5 GB private memory;
POST /free brought it to 7.9 GB; only stopping the process frees the rest. Only the default local ComfyUI is
managed: with GEN_API set to another URL (tests, a remote box) nothing is started or stopped.
"""
import json
import os
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

DEFAULT_API = "http://127.0.0.1:8188"
COMFY_ROOT = Path(os.environ.get("GEN_COMFY_ROOT", "C:/AI/ComfyUI_windows_portable"))
LOG = Path(os.environ.get("GEN_COMFY_LOG", "C:/AI/comfyui.log"))
START_TIMEOUT_S = 300
# Level Zero may allocate above 4 GB, SYCL kernels are cached on disk, 32 GB of the shared GPU memory stay reserved
# for llama-server, and models are not kept by ComfyUI's "smart memory".
ENV = {"UR_L0_ENABLE_RELAXED_ALLOCATION_LIMITS": "1", "SYCL_CACHE_PERSISTENT": "1"}
ARGS = ["--windows-standalone-build", "--listen", "127.0.0.1", "--port", "8188", "--reserve-vram", "32",
        "--disable-smart-memory", "--disable-auto-launch"]
HARNESS = Path(__file__).resolve().parent.parent


def managed() -> bool:
    return os.environ.get("GEN_API", DEFAULT_API).rstrip("/") == DEFAULT_API and (COMFY_ROOT / "ComfyUI").is_dir()


def up(timeout: float = 3) -> bool:
    try:
        with urllib.request.urlopen(DEFAULT_API + "/system_stats", timeout=timeout) as r:
            return r.status == 200
    except (urllib.error.URLError, OSError, ValueError):
        return False


def _post(path: str, body: dict, timeout: float = 30) -> bool:
    req = urllib.request.Request(DEFAULT_API + path, data=json.dumps(body).encode(), method="POST",
                                 headers={"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=timeout):
            return True
    except (urllib.error.URLError, OSError):
        return False


def ensure_running(out=print) -> bool:
    """Starts the local ComfyUI when it does not answer. True when it answers afterwards."""
    if up():
        return True
    if not managed():
        return False
    sys.path.insert(0, str(HARNESS))
    import detach  # noqa: E402
    py = COMFY_ROOT / "python_embeded" / ("python.exe" if os.name == "nt" else "python")
    out(f"dx gen: starting ComfyUI (log {LOG}); the first start takes 1-2 minutes")
    detach.start(str(LOG), [str(py), "-s", str(COMFY_ROOT / "ComfyUI" / "main.py"), *ARGS], cwd=str(COMFY_ROOT),
                 env=ENV)
    t_end = time.time() + START_TIMEOUT_S
    while time.time() < t_end:
        if up():
            return True
        time.sleep(3)
    return False


def free() -> bool:
    """Unloads every model from ComfyUI (host RAM and GPU memory). Queued work is not touched."""
    return _post("/free", {"unload_models": True, "free_memory": True})


def queue_empty() -> bool:
    try:
        with urllib.request.urlopen(DEFAULT_API + "/queue", timeout=10) as r:
            q = json.load(r)
    except (urllib.error.URLError, OSError, ValueError):
        return False
    return not q.get("queue_running") and not q.get("queue_pending")


def _pids() -> list[int]:
    """Processes running this ComfyUI's main.py on port 8188, and the detach runners that started them."""
    if os.name != "nt":
        r = subprocess.run(["pgrep", "-f", "ComfyUI/main.py.*--port 8188"], capture_output=True, text=True)
        return [int(x) for x in r.stdout.split()]
    ps = ("Get-CimInstance Win32_Process | Where-Object { $_.ProcessId -ne $PID -and "
          "$_.CommandLine -like '*ComfyUI*main.py*--port 8188*' } | ForEach-Object { $_.ProcessId }")
    r = subprocess.run(["powershell", "-NoProfile", "-Command", ps], capture_output=True, text=True,
                       creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    return [int(x) for x in r.stdout.split() if x.isdigit()]


def stop(out=print) -> int:
    """Stops the local ComfyUI. Refuses while a job runs or waits. Returns an exit code."""
    if not managed():
        out("dx gen: GEN_API points elsewhere; that ComfyUI is not managed here")
        return 2
    if up() and not queue_empty():
        out("dx gen: ComfyUI still has queued or running work; cancel it (dx gen cancel JOB) or wait, then stop")
        return 2
    pids = [p for p in _pids() if p != os.getpid()]
    if not pids:
        out("dx gen: ComfyUI is not running")
        return 0
    for pid in pids:
        if os.name == "nt":
            subprocess.run(["taskkill", "/PID", str(pid), "/T", "/F"], capture_output=True,
                           creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        else:
            subprocess.run(["kill", str(pid)], capture_output=True)
    t_end = time.time() + 30
    while up(timeout=1) and time.time() < t_end:
        time.sleep(1)
    out("dx gen: ComfyUI stopped" if not up(timeout=1) else "dx gen: ComfyUI still answers; check the processes")
    return 0 if not up(timeout=1) else 1
