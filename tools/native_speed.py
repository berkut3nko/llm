"""Speed of the native `llm` engine against llama-server, with identical requests.

  python -I tools/native_speed.py native PATH-TO-llm.exe     run the prompts through the running llm owner
  python -I tools/native_speed.py server                     run them through llama-server on 127.0.0.1:8080
  python -I tools/native_speed.py preempt PATH-TO-llm.exe    a user request while a background request runs
  python -I tools/native_speed.py context PATH-TO-llm.exe    writing speed after 1K..32K tokens (SPEED_CONTEXT=1000,...)
  python -I tools/native_speed.py compare A.json B.json

Prompts and sampling are those of tools/bench.py (temperature 0, top_k 1, thinking off), so the numbers compare with
the README speed table. SPEED_ONLY=prose,code limits the prompts. SPEED_MODEL=NAME runs them on another installed
model (part of its folder name, as `llm --model`). SPEED_ARGS="--no-draft --no-ngram" passes more `llm request` options. Each prompt runs twice; the second run shows prompt-cache reuse. Results go to logs/.
"""
import json
import os
import subprocess
import sys
import time
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CODE = open(os.path.join(ROOT, "tools", "gguf_header.py"), encoding="utf-8").read()
PROMPTS = {
    "prose": "Write a 300-word explanation of how mixture-of-experts language models route tokens to experts.",
    "code": "Write a Python function that parses an INI file into nested dicts, handling comments, quotes and "
            "line continuations. Include docstrings and type hints.",
    "edit": "Rewrite the following file in full, unchanged except: rename the class R to Reader and add a "
            "one-line comment above main(). Output only the code.\n\n" + CODE,
}


def body(name: str) -> dict:
    return {"messages": [{"role": "user", "content": PROMPTS[name]}],
            "max_tokens": 1200 if name == "edit" else 400, "temperature": 0, "top_k": 1, "stream": False,
            "chat_template_kwargs": {"enable_thinking": False}}


def via_native(exe: str, b: dict) -> dict:
    model = os.environ.get("SPEED_MODEL", "")  # part of a model's folder name; empty: the main model
    extra = os.environ.get("SPEED_ARGS", "").split()  # more `llm request` options, for example --no-draft
    r = subprocess.run([exe, "request", *(["--model", model] if model else []), *extra, "-"], input=json.dumps(b),
                       capture_output=True, text=True, encoding="utf-8", timeout=1800)
    if r.returncode != 0:
        sys.exit(f"llm request failed: {r.stderr.strip()}")
    return json.loads(r.stdout)


def via_server(b: dict) -> dict:
    req = urllib.request.Request("http://127.0.0.1:8080/v1/chat/completions", json.dumps(b).encode(),
                                 {"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=1800) as r:
        return json.load(r)


def run(engine: str, exe: str | None) -> str:
    send = (lambda b: via_native(exe, b)) if engine == "native" else via_server
    rows = []
    send({"messages": [{"role": "user", "content": "Hi"}], "max_tokens": 8, "stream": False,
          "chat_template_kwargs": {"enable_thinking": False}})  # warm-up, as tools/bench.py does
    only = [x for x in os.environ.get("SPEED_ONLY", "").split(",") if x]
    for name in PROMPTS:
        if only and name not in only:
            continue
        for rep in (1, 2):
            t0 = time.time()
            res = send(body(name))
            t = res.get("timings", {})
            rows.append({"prompt": name, "rep": rep, "wall_s": round(time.time() - t0, 1),
                         "prompt_n": t.get("prompt_n"), "cache_n": t.get("cache_n"),
                         "pp_tps": round(t.get("prompt_per_second", 0), 1), "predicted_n": t.get("predicted_n"),
                         "tg_tps": round(t.get("predicted_per_second", 0), 1),
                         "draft": f"{t.get('draft_n_accepted', 0)}/{t.get('draft_n', 0)}"})
            print(json.dumps(rows[-1]), flush=True)
    os.makedirs(os.path.join(ROOT, "logs"), exist_ok=True)
    path = os.path.join(ROOT, "logs", f"speed-{engine}-{time.strftime('%Y%m%d-%H%M%S')}.json")
    with open(path, "w", encoding="utf-8") as f:
        json.dump(rows, f, indent=1)
    print(path)
    return path


def long_text(chars: int) -> str:
    """About chars characters of the repository's own prose (about 4 characters a token)."""
    out, n = [], 0
    for name in sorted(os.listdir(os.path.join(ROOT, "docs"))):
        if not name.endswith(".md"):
            continue
        text = open(os.path.join(ROOT, "docs", name), encoding="utf-8", errors="replace").read()
        out.append(text)
        n += len(text)
        if n >= chars:
            break
    return "\n\n".join(out)[:chars]


def request(exe: str, messages: list, max_tokens: int, background: bool) -> subprocess.Popen:
    model = os.environ.get("SPEED_MODEL", "")
    env = dict(os.environ)
    if background:
        env["LLM_PRIORITY"] = "background"
    b = {"messages": messages, "max_tokens": max_tokens, "temperature": 0, "top_k": 1, "stream": False,
         "chat_template_kwargs": {"enable_thinking": False}}
    p = subprocess.Popen([exe, "request", *(["--model", model] if model else []), "-"], stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8", env=env)
    p.stdin.write(json.dumps(b))
    p.stdin.close()
    p.t0 = time.time()
    return p


def finish(p: subprocess.Popen) -> dict:
    out, err = p.communicate(timeout=1800)
    if p.returncode != 0:
        sys.exit(f"llm request failed: {err.strip()}")
    res = json.loads(out)
    t = res.get("timings", {})
    return {"wall_s": round(time.time() - p.t0, 1), "prompt_n": t.get("prompt_n", 0), "cache_n": t.get("cache_n", 0),
            "pp_tps": round(t.get("prompt_per_second", 0), 1), "predicted_n": t.get("predicted_n", 0)}


def preempt(exe: str) -> str:
    """Section 7.5 of docs/auto-mode.md. A background request A runs; a user request B arrives while it generates.
    Accepted when B answers soon after its own prefill time, and when A and B read less than 10% of their prompt
    again afterwards (the prompt cache restores the state that B pushed out of the slot)."""
    chars_a = int(os.environ.get("SPEED_PREEMPT_CHARS", "80000"))
    a_text = long_text(chars_a)
    b_text = long_text(16000)[::-1][:16000]  # other text with a start of its own
    a_msgs = [{"role": "user", "content": a_text + "\n\nSummarize the text above in 5 bullet points."}]
    b_msgs = [{"role": "user", "content": b_text + "\n\nWhat is the first word of this text? Answer with one word."}]
    rows = {}
    rows["warmup"] = finish(request(exe, [{"role": "user", "content": "Hi"}], 8, False))
    rows["b_alone"] = finish(request(exe, b_msgs, 20, False))
    print("b_alone", rows["b_alone"], flush=True)
    rows["a_first"] = finish(request(exe, a_msgs, 20, True))
    print("a_first", rows["a_first"], flush=True)
    a2_msgs = a_msgs + [{"role": "assistant", "content": "ok"}, {"role": "user", "content": "Now write 400 words about the first topic."}]
    a2 = request(exe, a2_msgs, 600, True)
    time.sleep(float(os.environ.get("SPEED_PREEMPT_AFTER", "8")))
    b = request(exe, b_msgs + [{"role": "assistant", "content": "x"}, {"role": "user", "content": "Again, one word."}], 20, False)
    rows["b_during"] = finish(b)
    print("b_during", rows["b_during"], flush=True)
    rows["a_retry"] = finish(a2)
    print("a_retry", rows["a_retry"], flush=True)
    rows["b_again"] = finish(request(exe, b_msgs + [{"role": "assistant", "content": "x"}, {"role": "user", "content": "Once more, one word."}], 20, False))
    print("b_again", rows["b_again"], flush=True)

    def reread(r):
        total = r["prompt_n"] + r["cache_n"]
        return round(r["prompt_n"] / total, 3) if total else None

    def ok_share(x):
        return x is not None and x < 0.1

    verdict = {
        "b_first_answer_s": rows["b_during"]["wall_s"], "b_alone_s": rows["b_alone"]["wall_s"],
        "b_ok": rows["b_during"]["wall_s"] <= rows["b_alone"]["wall_s"] + 3 + 5,
        "a_retry_reread": reread(rows["a_retry"]), "a_ok": ok_share(reread(rows["a_retry"])),
        "b_again_reread": reread(rows["b_again"]), "b_again_ok": ok_share(reread(rows["b_again"])),
    }
    print(json.dumps(verdict), flush=True)
    os.makedirs(os.path.join(ROOT, "logs"), exist_ok=True)
    path = os.path.join(ROOT, "logs", f"speed-preempt-{time.strftime('%Y%m%d-%H%M%S')}.json")
    with open(path, "w", encoding="utf-8") as f:
        json.dump({"rows": rows, "verdict": verdict}, f, indent=1)
    print(path)
    return path


def context_sweep(exe: str) -> str:
    """Writing speed against the length of the context: the same question after 1K to 32K tokens of text.

    Each length starts with the text of the one before (the prompt cache saves the reading); the writing speed is
    the engine's own number for the 256 tokens it writes. Background priority: a user's requests go first."""
    sizes = [int(x) for x in os.environ.get("SPEED_CONTEXT", "1000,4000,8000,16000,32000").split(",")]
    rows = []
    for tokens in sizes:
        text = long_text(tokens * 4)
        p = request(exe, [{"role": "user", "content": text + "\n\nSummarize the text above in about 200 words."}],
                    256, background=True)
        out, err = p.communicate(timeout=3600)
        if p.returncode != 0:
            sys.exit(f"llm request failed: {err.strip()}")
        t = json.loads(out).get("timings", {})
        rows.append({"context_tokens": t.get("prompt_n", 0) + t.get("cache_n", 0), "prompt_n": t.get("prompt_n"),
                     "cache_n": t.get("cache_n"), "pp_tps": round(t.get("prompt_per_second", 0), 1),
                     "predicted_n": t.get("predicted_n"), "tg_tps": round(t.get("predicted_per_second", 0), 2),
                     "ms_per_token": round(1000 / t["predicted_per_second"], 1) if t.get("predicted_per_second") else None,
                     "draft": f"{t.get('draft_n_accepted', 0)}/{t.get('draft_n', 0)}",
                     "wall_s": round(time.time() - p.t0, 1)})
        print(json.dumps(rows[-1]), flush=True)
    path = os.path.join(ROOT, "logs", f"speed-context-{time.strftime('%Y%m%d-%H%M%S')}.json")
    with open(path, "w", encoding="utf-8") as f:
        json.dump(rows, f, indent=1)
    print(path)
    return path


def compare(a: str, b: str):
    ra, rb = json.load(open(a, encoding="utf-8")), json.load(open(b, encoding="utf-8"))
    print(f"{'prompt':8} {'rep':3} | {'A tg t/s':>8} {'B tg t/s':>8} | {'A pp t/s':>8} {'B pp t/s':>8} | "
          f"{'A cache':>7} {'B cache':>7} | {'A wall':>6} {'B wall':>6}")
    for x, y in zip(ra, rb):
        print(f"{x['prompt']:8} {x['rep']:3} | {x['tg_tps']:8} {y['tg_tps']:8} | {x['pp_tps']:8} {y['pp_tps']:8} | "
              f"{x['cache_n']!s:>7} {y['cache_n']!s:>7} | {x['wall_s']:6} {y['wall_s']:6}")


if __name__ == "__main__":
    a = sys.argv[1:]
    if a[:1] == ["native"] and len(a) == 2:
        run("native", os.path.abspath(a[1]))
    elif a[:1] == ["server"]:
        run("server", None)
    elif a[:1] == ["preempt"] and len(a) == 2:
        preempt(os.path.abspath(a[1]))
    elif a[:1] == ["context"] and len(a) == 2:
        context_sweep(os.path.abspath(a[1]))
    elif a[:1] == ["compare"] and len(a) == 3:
        compare(a[1], a[2])
    else:
        sys.exit(__doc__)
