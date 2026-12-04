"""Compare load modes for memory footprint + speed: start server, wait ready, sample memory, run one decode, stop.

Usage: python -I tools/memtest.py mmap dio
"""
import json
import os
import subprocess
import sys
import time
import urllib.request

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "harness"))
import core  # noqa: E402


def mem():
    ps = ("$o=Get-CimInstance Win32_OperatingSystem;$p=(Get-Process llama-server -EA SilentlyContinue|Measure PrivateMemorySize64 -Sum).Sum;"
          "$w=(Get-Process llama-server -EA SilentlyContinue|Measure WorkingSet64 -Sum).Sum;"
          "$a=(Get-Counter '\\Memory\\Available MBytes').CounterSamples[0].CookedValue;"
          "[string]::Format([Globalization.CultureInfo]::InvariantCulture,'{0:F1} {1:F1} {2:F1}',$a/1024,$p/1GB,$w/1GB)")
    out = subprocess.run(["powershell", "-NoProfile", "-Command", ps], capture_output=True, text=True).stdout.split()
    a, p, w = (float(x) for x in out[:3]) if len(out) >= 3 else (0.0, 0.0, 0.0)
    return {"avail_gb": a, "private_gb": p, "working_set_gb": w}


def run(mode):
    prof = core.load_profile("balanced")
    cmd = core.server_cmd(prof)
    i = cmd.index("-lm")
    cmd[i + 1] = mode
    log = open(os.path.join(core.LOGS, f"memtest-{mode}.log"), "w", encoding="utf-8")
    t0 = time.time()
    p = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT)
    try:
        while time.time() - t0 < 900:
            if p.poll() is not None:
                return {"mode": mode, "error": f"exited {p.returncode}, see logs/memtest-{mode}.log"}
            if core.healthy(3):
                break
            time.sleep(3)
        load_s = round(time.time() - t0)
        time.sleep(10)
        m_idle = mem()
        body = {"messages": [{"role": "user", "content": "Write a 200-word story about a lighthouse."}],
                "max_tokens": 300, "temperature": 0, "chat_template_kwargs": {"enable_thinking": False}}
        r = core.http_json("/v1/chat/completions", body, timeout=1200)
        m_busy = mem()
        return {"mode": mode, "load_s": load_s, "idle": m_idle, "after_gen": m_busy,
                "tg_tps": round(r["timings"]["predicted_per_second"], 2)}
    finally:
        core.kill_tree(p.pid)
        time.sleep(8)


if __name__ == "__main__":
    for m in sys.argv[1:] or ["mmap", "dio"]:
        res = run(m)
        print(json.dumps(res), flush=True)
        with open(os.path.join(core.LOGS, "memtest.jsonl"), "a", encoding="utf-8") as f:
            f.write(json.dumps(res) + "\n")
