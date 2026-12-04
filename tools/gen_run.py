"""Run a saved ComfyUI API job (JSON from harness/comfy_template.py) and report time and output files.

  python -I tools/gen_run.py JOB.json [--timeout 7200]
"""
import argparse
import json
import sys
import time
import urllib.error
import urllib.request

API = "http://127.0.0.1:8188"


def run(graph: dict, timeout: float) -> int:
    req = urllib.request.Request(f"{API}/prompt", json.dumps({"prompt": graph}).encode(), {"Content-Type": "application/json"})
    try:
        pid = json.load(urllib.request.urlopen(req, timeout=60))["prompt_id"]
    except urllib.error.HTTPError as ex:
        print("REJECTED:", ex.read().decode()[:3000])
        return 2
    t0 = time.time()
    while True:
        h = json.load(urllib.request.urlopen(f"{API}/history/{pid}", timeout=30))
        if pid in h and (h[pid]["status"].get("completed") or h[pid]["status"].get("status_str") == "error"):
            break
        if time.time() - t0 > timeout:
            print(f"TIMEOUT after {timeout:.0f}s (job may still run in ComfyUI)")
            return 3
        time.sleep(5)
    dt = time.time() - t0
    st = h[pid]["status"]
    if st.get("status_str") == "error":
        m = [x for x in st["messages"] if x[0] == "execution_error"]
        print(f"FAILED after {dt:.0f}s:", json.dumps(m[0][1] if m else st)[:2500])
        return 1
    files = [f"{o.get('subfolder', '')}/{o['filename']}" for node in h[pid].get("outputs", {}).values()
             for key in ("images", "gifs", "videos", "audio", "3d") for o in node.get(key, []) if isinstance(o, dict)]
    print(f"done in {dt:.0f}s -> {', '.join(files) or json.dumps(h[pid].get('outputs'))[:400]}")
    return 0


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("job")
    ap.add_argument("--timeout", type=float, default=7200)
    a = ap.parse_args()
    sys.exit(run(json.load(open(a.job, encoding="utf-8")), a.timeout))
