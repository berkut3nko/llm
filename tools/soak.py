"""Stability soak test against a running llama-server (start it with start-server.ps1 first).

Phases:
  1. needle-in-haystack retrieval at increasing context sizes (checks long-context correctness + KV fit)
  2. N mixed chat requests (prose / code / file-rewrite / tool-call) back to back
  3. determinism: same greedy prompt twice -> identical text
Between requests: /health check, server private memory, decode t/s drift.
Usage: python -I tools/soak.py [--port 8080] [--ctx 32768,65536,131072] [--rounds 20]
Writes logs/soak.jsonl; prints PASS/FAIL summary.
"""
import argparse
import json
import os
import random
import subprocess
import time
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG = os.path.join(ROOT, "logs", "soak.jsonl")


def post(port, path, body, timeout=7200):
    req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", json.dumps(body).encode(),
                                 {"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.load(r)


def healthy(port):
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{port}/health", timeout=10) as r:
            return r.status == 200
    except Exception:
        return False


def server_mem_gb():
    out = subprocess.run(["powershell", "-NoProfile", "-Command",
                          "(Get-Process llama-server -ErrorAction SilentlyContinue | Measure-Object PrivateMemorySize64 -Sum).Sum"],
                         capture_output=True, text=True).stdout.strip()
    return round(int(out) / 2**30, 2) if out.isdigit() else None


def chat(port, content, max_tokens, **kw):
    body = {"messages": [{"role": "user", "content": content}], "max_tokens": max_tokens,
            "temperature": 0, "top_k": 1, "chat_template_kwargs": {"enable_thinking": False}}
    body.update(kw)
    t0 = time.time()
    r = post(port, "/v1/chat/completions", body)
    t = r.get("timings", {})
    return r["choices"][0]["message"], t, time.time() - t0


def haystack(n_tokens, needle, seed):
    rnd = random.Random(seed)
    words = ("river stone lamp orbit copper meadow signal harbor ledger velvet canyon prism ember quartz "
             "lantern thicket mosaic beacon cobalt fjord").split()
    paras, approx = [], 0
    while approx < n_tokens:
        s = " ".join(rnd.choice(words) for _ in range(60))
        paras.append(f"Section {len(paras)}: {s}.")
        approx += 75
    paras.insert(int(len(paras) * 0.6), needle)
    return "\n".join(paras)


def log(rec):
    rec["ts"] = time.strftime("%H:%M:%S")
    rec["server_mem_gb"] = server_mem_gb()
    rec["healthy"] = healthy(ARGS.port)
    print(json.dumps(rec), flush=True)
    with open(LOG, "a", encoding="utf-8") as f:
        f.write(json.dumps(rec) + "\n")
    return rec


def main():
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    fails = []

    # 1. needle retrieval
    for ctx in [int(c) for c in ARGS.ctx.split(",")]:
        code = f"{random.randint(100000, 999999)}"
        text = haystack(int(ctx * 0.85), f"IMPORTANT: the vault access code is {code}.", ctx)
        msg, t, wall = chat(ARGS.port, text + "\n\nWhat is the vault access code? Answer with the number only.", 16)
        ok = code in (msg.get("content") or "")
        rec = log({"phase": "needle", "ctx": ctx, "prompt_n": t.get("prompt_n"), "pp_tps": round(t.get("prompt_per_second", 0), 1),
                   "tg_tps": round(t.get("predicted_per_second", 0), 2), "wall_s": round(wall), "ok": ok,
                   "answer": (msg.get("content") or "")[:40]})
        if not ok:
            fails.append(rec)

    # 2. mixed requests
    code_file = open(os.path.join(ROOT, "tools", "bench.py"), encoding="utf-8").read()
    tool = [{"type": "function", "function": {"name": "get_weather", "description": "Get weather for a city",
             "parameters": {"type": "object", "properties": {"city": {"type": "string"}}, "required": ["city"]}}}]
    jobs = [
        ("prose", "Explain how a refrigerator works in about 250 words.", 350, {}),
        ("code", "Write a Rust function that merges overlapping intervals, with unit tests.", 500, {}),
        ("rewrite", "Rewrite this file in full, unchanged except rename the function `post` to `http_post`. "
                    "Output only code.\n\n" + code_file, 2500, {}),
        ("tool", "What's the weather in Kyiv right now?", 200, {"tools": tool}),
    ]
    tg = []
    for i in range(ARGS.rounds):
        name, prompt, mt, kw = jobs[i % len(jobs)]
        try:
            msg, t, wall = chat(ARGS.port, prompt, mt, **kw)
            ok = bool(msg.get("content") or msg.get("tool_calls"))
            if name == "tool":
                ok = bool(msg.get("tool_calls")) and "Kyiv" in json.dumps(msg["tool_calls"])
            if name == "rewrite":
                ok = "http_post" in (msg.get("content") or "")
            tps = round(t.get("predicted_per_second", 0), 2)
            tg.append(tps)
            rec = log({"phase": "mixed", "i": i, "job": name, "gen_n": t.get("predicted_n"), "tg_tps": tps,
                       "draft_acc": t.get("draft_n_accepted"), "draft_n": t.get("draft_n"), "wall_s": round(wall), "ok": ok})
        except Exception as e:
            rec = log({"phase": "mixed", "i": i, "job": name, "ok": False, "error": repr(e)[:200]})
        if not rec["ok"] or not rec["healthy"]:
            fails.append(rec)

    # 3. determinism
    a, _, _ = chat(ARGS.port, "List the first 15 prime numbers, comma separated.", 80)
    b, _, _ = chat(ARGS.port, "List the first 15 prime numbers, comma separated.", 80)
    rec = log({"phase": "determinism", "ok": a.get("content") == b.get("content"), "text": (a.get("content") or "")[:80]})
    if not rec["ok"]:
        fails.append(rec)

    if tg:
        q = max(1, len(tg) // 4)
        print(f"decode t/s first quarter avg {sum(tg[:q]) / q:.2f}, last quarter avg {sum(tg[-q:]) / q:.2f}")
    print("RESULT:", "PASS" if not fails else f"FAIL ({len(fails)} problems)")
    for f in fails:
        print("  ", json.dumps(f))


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--ctx", default="32768,65536,131072")
    ap.add_argument("--rounds", type=int, default=20)
    ARGS = ap.parse_args()
    main()
