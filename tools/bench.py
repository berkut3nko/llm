"""Benchmark llama-server configs: start server, run fixed prompts, record decode t/s and draft acceptance.

Usage: python -I tools/bench.py CONFIG_NAME [CONFIG_NAME ...]   (names from CONFIGS below; 'all' runs every one)
Results are appended to logs/bench.jsonl and printed as a table.
"""
import json
import os
import subprocess
import sys
import time
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MODEL = os.path.join(ROOT, r"models\qwen3.8-flash-next\IQ3_XXS\Qwen3.8-Flash-Next-GSQ-RCO-IQ3_XXS-00001-of-00002.gguf")
MTP = os.path.join(ROOT, r"models\drafters\mtp-Qwen3.8-Flash-Next-Q8_0.gguf")
DFLASH = os.path.join(ROOT, r"models\drafters\dflash-Qwen3.8-Flash-Next-Q8_0.gguf")
PORT = 8089

BASE = ["-m", MODEL, "-lm", "dio", "--lazy-mode", "on", "-ngl", "99", "-c", "32768",
        "-fa", "on", "-ctk", "q8_0", "-ctv", "q8_0", "--jinja", "--parallel", "1",
        "--host", "127.0.0.1", "--port", str(PORT), "--metrics"]

CONFIGS = {
    "base":        ["-t", "16"],
    "ngram":       ["-t", "16", "--spec-type", "ngram-mod"],
    "ngram-small": ["-t", "16", "--spec-type", "ngram-mod",
                    "--spec-ngram-mod-n-match", "8", "--spec-ngram-mod-n-min", "4", "--spec-ngram-mod-n-max", "16"],
    "mtp":         ["-t", "16", "--spec-type", "draft-mtp", "-md", MTP, "-ngld", "99", "--spec-draft-n-max", "3"],
    "mtp-ngram":   ["-t", "16", "--spec-type", "draft-mtp,ngram-mod", "-md", MTP, "-ngld", "99", "--spec-draft-n-max", "3"],
    "dflash":      ["-t", "16", "--spec-type", "draft-dflash", "-md", DFLASH, "-ngld", "99"],
    "dflash-ngram": ["-t", "4", "--spec-type", "draft-dflash,ngram-mod", "-md", DFLASH, "-ngld", "99"],
    "t4":          ["-t", "4"],
    "t8":          ["-t", "8"],
    "t12":         ["-t", "12"],
    # other backends: {"exe": build dir, "args": [...], "env": {...}}; later -ngl overrides BASE's
    "cpu":         {"exe": "cpu", "args": ["-t", "16", "-ngl", "0"]},
    "cpu-t8":      {"exe": "cpu", "args": ["-t", "8", "-ngl", "0"]},
    "cpu-mtp":     {"exe": "cpu", "args": ["-t", "16", "-ngl", "0", "--spec-type", "draft-mtp,ngram-mod",
                                           "-md", MTP, "-ngld", "0", "--spec-draft-n-max", "3"]},
    "sycl":        {"exe": "sycl", "args": ["-t", "4", "-fit", "off"]},
    "sycl-mtp":    {"exe": "sycl", "args": ["-t", "4", "-fit", "off", "--spec-type", "draft-mtp,ngram-mod", "-md", MTP,
                                            "-ngld", "99", "--spec-draft-n-max", "3"]},
    "openvino":    {"exe": "openvino", "args": ["-t", "4", "-fit", "off"], "env": {"GGML_OPENVINO_DEVICE": "GPU"}},
}

CODE = open(os.path.join(ROOT, "tools", "gguf_header.py"), encoding="utf-8").read()
PROMPTS = {
    "prose": "Write a 300-word explanation of how mixture-of-experts language models route tokens to experts.",
    "code": "Write a Python function that parses an INI file into nested dicts, handling comments, quotes and "
            "line continuations. Include docstrings and type hints.",
    "edit": "Rewrite the following file in full, unchanged except: rename the class R to Reader and add a "
            "one-line comment above main(). Output only the code.\n\n" + CODE,
}


def post(path, body, timeout=1800):
    req = urllib.request.Request(f"http://127.0.0.1:{PORT}{path}", json.dumps(body).encode(),
                                 {"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.load(r)


def wait_ready(proc, log, limit=1200):
    t0 = time.time()
    while time.time() - t0 < limit:
        if proc.poll() is not None:
            raise RuntimeError(f"server exited ({proc.returncode}); see {log}")
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{PORT}/health", timeout=5) as r:
                if r.status == 200:
                    return time.time() - t0
        except Exception:
            pass
        time.sleep(3)
    raise TimeoutError("server not ready")


def run(name, exe):
    os.makedirs(os.path.join(ROOT, "logs"), exist_ok=True)
    log = os.path.join(ROOT, "logs", f"server-{name}.log")
    cfg, env = CONFIGS[name], dict(os.environ)
    if isinstance(cfg, dict):
        exe = os.path.join(ROOT, "bin", cfg["exe"], "llama-server.exe")
        env.update(cfg.get("env", {}))
        cfg = cfg["args"]
    with open(log, "w", encoding="utf-8") as lf:
        proc = subprocess.Popen([exe] + BASE + cfg, stdout=lf, stderr=subprocess.STDOUT, env=env)
    rows = []
    try:
        load_s = wait_ready(proc, log)
        post("/v1/chat/completions", {"messages": [{"role": "user", "content": "Hi"}], "max_tokens": 8,
                                      "chat_template_kwargs": {"enable_thinking": False}})  # warm-up
        for pname, prompt in PROMPTS.items():
            r = post("/v1/chat/completions", {
                "messages": [{"role": "user", "content": prompt}],
                "max_tokens": 1200 if pname == "edit" else 400, "temperature": 0, "top_k": 1,
                "chat_template_kwargs": {"enable_thinking": False}, "timings_per_token": False})
            t = r.get("timings", {})
            row = {"config": name, "prompt": pname, "load_s": round(load_s),
                   "prompt_n": t.get("prompt_n"), "pp_tps": round(t.get("prompt_per_second", 0), 1),
                   "gen_n": t.get("predicted_n"), "tg_tps": round(t.get("predicted_per_second", 0), 2),
                   "draft_n": t.get("draft_n"), "draft_acc": t.get("draft_n_accepted"),
                   "text_head": r["choices"][0]["message"]["content"][:80]}
            rows.append(row)
            print(json.dumps(row), flush=True)
    finally:
        proc.terminate()
        try:
            proc.wait(60)
        except subprocess.TimeoutExpired:
            proc.kill()
        time.sleep(5)
    with open(os.path.join(ROOT, "logs", "bench.jsonl"), "a", encoding="utf-8") as f:
        for row in rows:
            f.write(json.dumps(row) + "\n")
    return rows


def main():
    exe = os.path.join(ROOT, "bin", "vulkan", "llama-server.exe")
    names = list(CONFIGS) if sys.argv[1:] == ["all"] else sys.argv[1:]
    allrows = []
    for n in names:
        print(f"=== {n}", flush=True)
        try:
            allrows += run(n, exe)
        except Exception as e:
            print(f"!!! {n} failed: {e}", flush=True)
    print(f"\n{'config':12} {'prompt':6} {'pp t/s':>7} {'tg t/s':>7} {'gen':>5} {'draft':>6} {'acc':>5}")
    for r in allrows:
        print(f"{r['config']:12} {r['prompt']:6} {r['pp_tps']:7} {r['tg_tps']:7} {r['gen_n']!s:>5} "
              f"{r['draft_n']!s:>6} {r['draft_acc']!s:>5}")


if __name__ == "__main__":
    main()
