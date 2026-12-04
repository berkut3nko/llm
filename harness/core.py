"""Shared paths, config, profile -> llama-server command, small HTTP helpers."""
import json
import os
import subprocess
import time
import urllib.error
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOGS = os.path.join(ROOT, "logs")
STATE = os.path.join(LOGS, "state.json")
PROFILES = os.path.join(ROOT, "profiles")

MODEL_DIR = os.path.join(ROOT, "models", "qwen3.8-flash-next")
PATHS = {
    "MODEL": os.path.join(MODEL_DIR, "IQ3_XXS", "Qwen3.8-Flash-Next-GSQ-RCO-IQ3_XXS-00001-of-00002.gguf"),
    "MMPROJ": os.path.join(MODEL_DIR, "mmproj-Qwen3.8-Flash-Next-BF16.gguf"),
    "MTP": os.path.join(ROOT, "models", "drafters", "mtp-Qwen3.8-Flash-Next-Q8_0.gguf"),
    "DFLASH": os.path.join(ROOT, "models", "drafters", "dflash-Qwen3.8-Flash-Next-Q8_0.gguf"),
}

HOST, PORT, ALIAS = "127.0.0.1", 8080, "qwen-local"
BASE_URL = f"http://{HOST}:{PORT}"

# Settings proven safe on this machine. Larger -ub froze Windows on driver 8736 (2026-11-13); keep 512.
BASE_ARGS = [
    # dio = direct I/O load: weights go straight into iGPU buffers without also pinning ~24 GB of mapped file pages
    # (measured: 38 GB RAM available vs 0.7 GB with mmap, load 22 s vs 79 s, same decode speed).
    "-lm", "dio", "--lazy-mode", "on",    # n-gram (PLE) table stays on SSD, rows read on demand
    "-ngl", "99", "-fa", "on",
    "-b", "2048", "-ub", "512",
    "-t", "4",                            # iGPU does the work; more CPU threads measured no faster
    "--parallel", "1",                    # one slot: drafters + unified KV with >1 slot hit open bugs
    "--cache-ram", "8192",                # host-side prompt cache: agent turns reuse their prefix
    # Patched template: the stock one raises on system messages after the first turn, which Claude Code sends.
    "--jinja", "--chat-template-file", os.path.join(ROOT, "harness", "chat_template.jinja"),
    "--metrics",
    "--host", HOST, "--port", str(PORT), "-a", ALIAS,
]


def load_profile(name):
    with open(os.path.join(PROFILES, f"{name}.json"), encoding="utf-8") as f:
        p = json.load(f)
    p["name"] = name
    return p


def list_profiles():
    return sorted(f[:-5] for f in os.listdir(PROFILES) if f.endswith(".json"))


def server_exe(profile):
    return os.path.join(ROOT, "bin", profile.get("backend", "vulkan"), "llama-server.exe")


def server_cmd(profile):
    args = ["-m", PATHS["MODEL"], *BASE_ARGS,
            "-c", str(profile["ctx"]), "-ctk", profile["kv_type"], "-ctv", profile["kv_type"]]
    if profile.get("vision"):
        args += ["--mmproj", PATHS["MMPROJ"]]
    if profile.get("reasoning_effort"):
        args += ["--chat-template-kwargs", json.dumps({"reasoning_effort": profile["reasoning_effort"]})]
    args += [a.format(**PATHS) for a in profile.get("args", [])]
    return [server_exe(profile), *args]


def http_json(path, body=None, timeout=10, method=None):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(BASE_URL + path, data, {"Content-Type": "application/json"}, method=method)
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.load(r)


def healthy(timeout=10):
    try:
        with urllib.request.urlopen(BASE_URL + "/health", timeout=timeout) as r:
            return r.status == 200
    except Exception:
        return False


def read_state():
    try:
        with open(STATE, encoding="utf-8") as f:
            return json.load(f)
    except Exception:
        return {}


def write_state(**kw):
    s = read_state()
    s.update(kw, updated=time.strftime("%Y-%m-%d %H:%M:%S"))
    os.makedirs(LOGS, exist_ok=True)
    tmp = STATE + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(s, f, indent=1)
    os.replace(tmp, STATE)


def pid_alive(pid):
    if not pid:
        return False
    out = subprocess.run(["tasklist", "/FI", f"PID eq {pid}", "/NH"], capture_output=True, text=True).stdout
    return str(pid) in out


def kill_tree(pid):
    if pid:
        subprocess.run(["taskkill", "/PID", str(pid), "/T", "/F"], capture_output=True)


RESERVE_GB = float(os.environ.get("LLM_RESERVE_GB", "3"))  # RAM kept free for Windows; below it Windows crashed
RUNTIME_GB = 2.5     # compute buffers, KV cache for the context, process overhead
OWNER_MIN_GB = 4.0   # a model process this large holds a model; smaller ones are clients
FIT_WAIT_S = 90      # a stopped model releases its memory over several seconds


def available_gb():
    import ctypes

    class MemoryStatus(ctypes.Structure):
        _fields_ = [("dwLength", ctypes.c_ulong), ("dwMemoryLoad", ctypes.c_ulong),
                    ("ullTotalPhys", ctypes.c_ulonglong), ("ullAvailPhys", ctypes.c_ulonglong),
                    ("ullTotalPageFile", ctypes.c_ulonglong), ("ullAvailPageFile", ctypes.c_ulonglong),
                    ("ullTotalVirtual", ctypes.c_ulonglong), ("ullAvailVirtual", ctypes.c_ulonglong),
                    ("ullAvailExtendedVirtual", ctypes.c_ulonglong)]

    m = MemoryStatus()
    m.dwLength = ctypes.sizeof(m)
    ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m))
    return m.ullAvailPhys / 2**30


def model_processes():
    """Running processes that hold a model: llama-server, or a native `llm host` owner. [(name, pid, GB)]"""
    found = []
    for image in ("llama-server.exe", "llm.exe"):
        out = subprocess.run(["tasklist", "/FI", f"IMAGENAME eq {image}", "/FO", "CSV", "/NH"],
                             capture_output=True, text=True).stdout
        for row in out.splitlines():
            cols = [c.strip('"') for c in row.split('","')]
            if len(cols) < 5 or not cols[1].isdigit():
                continue
            gb = int("".join(ch for ch in cols[4] if ch.isdigit()) or 0) / 2**20
            if gb >= OWNER_MIN_GB:
                found.append((cols[0], int(cols[1]), gb))
    return found


def model_need_gb(profile):
    """RAM the server needs for this profile: the weight files it loads, host cache, runtime. Only the first shard of a
    split model counts: the later shard holds the n-gram table, which --lazy-mode reads from disk."""
    args = server_cmd(profile)[1:]
    files = {a for a in args if a.endswith(".gguf") and os.path.exists(a)}
    need = sum(os.path.getsize(f) for f in files) / 2**30 + RUNTIME_GB
    if "--cache-ram" in args:
        need += int(args[args.index("--cache-ram") + 1]) / 1024
    return need


def start_blocker(profile, wait_s=FIT_WAIT_S, out=None):
    """Why the server must not start now, or None. A second model, or one that leaves less than RESERVE_GB free,
    can take all RAM and crash Windows."""
    busy = model_processes()
    for _ in range(5):  # a model stopped a moment ago can take a few seconds to exit
        if not busy:
            break
        time.sleep(2)
        busy = model_processes()
    if busy:
        name, pid, gb = busy[0]
        return (f"a model is already loaded: {name} pid {pid} ({gb:.0f} GB). Stop it first "
                f"(`llm stop` for llama-server, `native\\build\\dev\\llm.exe stop` for the native one).")
    need = model_need_gb(profile)
    t0 = time.time()
    told = False
    while True:
        free = available_gb()
        if free - need >= RESERVE_GB:
            return None
        if time.time() - t0 >= wait_s:
            return (f"not enough RAM: the model needs {need:.0f} GB, {free:.0f} GB is free, and "
                    f"{RESERVE_GB:.0f} GB must stay free for Windows. Close large programs and retry.")
        if not told and out:
            out(f"[waiting up to {wait_s} s for RAM: need {need:.0f} GB + {RESERVE_GB:.0f} GB reserve, "
                f"{free:.0f} GB free]")
            told = True
        time.sleep(3)


def log(msg, name="supervisor.log"):
    os.makedirs(LOGS, exist_ok=True)
    line = f"{time.strftime('%Y-%m-%d %H:%M:%S')} {msg}"
    with open(os.path.join(LOGS, name), "a", encoding="utf-8") as f:
        f.write(line + "\n")
    return line
