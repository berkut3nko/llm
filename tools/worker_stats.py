"""Statistics over local worker transcripts (Claude Code JSONL files in ~/.claude-local-worker/projects).

  python -I tools/worker_stats.py [--since 2026-11-16] [--project bars4] [--json]
  python -I tools/worker_stats.py --session SESSION_ID [--json]

Per session and in total: model turns, wall minutes, output tokens, thinking share, tool calls, failed calls by
origin (harness, model, feedback), read-to-edit ratio and tool result size. Prompt cache reuse comes from the
server log (`f_keep` values), not from the transcripts.
"""
import argparse
import collections
import datetime
import glob
import json
import os
import re
import sys

ROOT = os.path.join(os.path.expanduser("~"), ".claude-local-worker", "projects")
SERVER_LOG = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "logs", "server.log")
READ_TOOLS = {"Read", "Grep", "Glob"}
EDIT_TOOLS = {"Edit", "Write", "MultiEdit", "NotebookEdit"}

# (substring in the lower-cased error text, kind, origin). The first match wins.
ERROR_RULES = [
    ("sensitive file", "sensitive file", "harness"),
    ("requires approval", "approval needed", "harness"),
    ("require approval", "approval needed", "harness"),
    ("permission", "permission denied", "harness"),
    ("blocked", "hook block", "harness"),
    ("hook", "hook block", "harness"),
    ("string to replace not found", "edit text not found", "model"),
    ("has not been read", "edit before read", "model"),
    ("file has been modified since read", "stale read", "model"),
    ("inputvalidationerror", "bad tool arguments", "model"),
    ("does not exist", "wrong path", "model"),
    ("no such file or directory", "wrong path", "model"),
    ("timed out", "timeout", "feedback"),
    ("exit code", "non-zero exit", "feedback"),
]
HARNESS_TRACEBACK = re.compile(r"Traceback \(most recent call last\):.*?harness[\\/]", re.S)


def classify(text: str) -> tuple[str, str]:
    if HARNESS_TRACEBACK.search(text):
        return "harness tool crash", "harness"
    low = text.lower()
    for needle, kind, origin in ERROR_RULES:
        if needle in low:
            return kind, origin
    return "other", "other"


def _ts(s):
    try:
        return datetime.datetime.fromisoformat(s.replace("Z", "+00:00")).timestamp()
    except (AttributeError, ValueError):
        return None


def _result_text(content) -> str:
    if isinstance(content, list):
        return " ".join(x.get("text", "") for x in content if isinstance(x, dict))
    return content or ""


def session_stats(path: str) -> dict:
    """Numbers for one transcript file."""
    s = collections.Counter()
    tools, errors = collections.Counter(), collections.Counter()
    samples = []
    calls, t_first, t_last, ctx_max = {}, None, None, 0
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            try:
                d = json.loads(line)
            except ValueError:
                continue
            t = _ts(d.get("timestamp"))
            if t:
                t_first = t_first or t
                t_last = t
            m = d.get("message") or {}
            content = m.get("content")
            if not isinstance(content, list):
                continue
            if d.get("type") == "assistant":
                s["turns"] += 1
                u = m.get("usage") or {}
                s["out_tokens"] += u.get("output_tokens", 0) or 0
                ctx_max = max(ctx_max, sum(u.get(k, 0) or 0 for k in
                                           ("input_tokens", "cache_read_input_tokens", "cache_creation_input_tokens")))
                if m.get("stop_reason") == "max_tokens":
                    s["cut_off"] += 1
                for b in content:
                    kind = b.get("type")
                    if kind == "thinking":
                        s["think_chars"] += len(b.get("thinking", ""))
                    elif kind == "text":
                        s["text_chars"] += len(b.get("text", ""))
                    elif kind == "tool_use":
                        tools[b.get("name", "?")] += 1
                        calls[b.get("id")] = b
                        s["arg_chars"] += len(json.dumps(b.get("input", {})))
            elif d.get("type") == "user":
                for b in content:
                    if b.get("type") != "tool_result":
                        continue
                    text = _result_text(b.get("content"))
                    s["results"] += 1
                    s["result_chars"] += len(text)
                    if b.get("is_error"):
                        kind, origin = classify(text)
                        name = calls.get(b.get("tool_use_id"), {}).get("name", "?")
                        errors[(origin, kind)] += 1
                        if len(samples) < 12:
                            samples.append(f"{origin}/{kind} {name}: {text[:160]!r}")
    gen = s["think_chars"] + s["text_chars"] + s["arg_chars"]
    reads = sum(tools[t] for t in READ_TOOLS)
    edits = sum(tools[t] for t in EDIT_TOOLS)
    return {
        "file": path,
        "session_id": os.path.splitext(os.path.basename(path))[0],
        "project": os.path.basename(os.path.dirname(path)),
        "start": datetime.datetime.fromtimestamp(t_first).isoformat(timespec="minutes") if t_first else "",
        "minutes": round(((t_last or 0) - (t_first or 0)) / 60, 1),
        "turns": s["turns"],
        "out_tokens": s["out_tokens"],
        "cut_off": s["cut_off"],
        "think_share": round(s["think_chars"] / gen, 3) if gen else 0.0,
        "tool_calls": sum(tools.values()),
        "tools": dict(tools),
        "failed": sum(errors.values()),
        "failed_by_origin": dict(collections.Counter(o for (o, _), n in errors.items() for _ in range(n))),
        "failed_by_kind": {f"{o}/{k}": n for (o, k), n in errors.most_common()},
        "read_to_edit": round(reads / edits, 1) if edits else None,
        "result_kchars": round(s["result_chars"] / 1000, 1),
        "max_context_tokens": ctx_max,
        "error_samples": samples,
    }


def find_session(session_id: str) -> str | None:
    hits = glob.glob(os.path.join(ROOT, "*", f"{session_id}.jsonl"))
    return hits[0] if hits else None


def cache_reuse(log_path: str = SERVER_LOG) -> dict:
    """Distribution of llama-server prompt-cache reuse (`f_keep`) in the current server log."""
    try:
        with open(log_path, encoding="utf-8", errors="replace") as f:
            vals = [float(v) for v in re.findall(r"f_keep = ([0-9.]+)", f.read())]
    except OSError:
        return {}
    if not vals:
        return {}
    return {"requests": len(vals), "f_keep>=0.95": sum(v >= 0.95 for v in vals),
            "f_keep<0.5": sum(v < 0.5 for v in vals)}


def total(rows: list[dict]) -> dict:
    t = collections.Counter()
    origin, kind = collections.Counter(), collections.Counter()
    for r in rows:
        for k in ("minutes", "turns", "out_tokens", "cut_off", "tool_calls", "failed", "result_kchars"):
            t[k] += r[k]
        origin.update(r["failed_by_origin"])
        kind.update(r["failed_by_kind"])
        tools = r["tools"]
        t["reads"] += sum(tools.get(x, 0) for x in READ_TOOLS)
        t["edits"] += sum(tools.get(x, 0) for x in EDIT_TOOLS)
    weight = sum(r["out_tokens"] for r in rows) or 1
    return {
        "sessions": len(rows), "minutes": round(t["minutes"], 1), "turns": t["turns"],
        "out_tokens": t["out_tokens"], "cut_off": t["cut_off"],
        "think_share": round(sum(r["think_share"] * r["out_tokens"] for r in rows) / weight, 3),
        "tool_calls": t["tool_calls"], "failed": t["failed"],
        "failed_pct": round(100 * t["failed"] / t["tool_calls"], 1) if t["tool_calls"] else 0.0,
        "failed_by_origin": dict(origin), "failed_by_kind": dict(kind.most_common()),
        "read_to_edit": round(t["reads"] / t["edits"], 1) if t["edits"] else None,
        "result_kchars": round(t["result_kchars"], 1),
    }


def main(argv):
    ap = argparse.ArgumentParser(prog="worker_stats")
    ap.add_argument("--since", help="only transcripts changed on or after this date (YYYY-MM-DD)")
    ap.add_argument("--project", help="only project folders whose name contains this text")
    ap.add_argument("--session", help="one session id")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args(argv)
    if a.session:
        p = find_session(a.session)
        if not p:
            sys.exit(f"no transcript for session {a.session}")
        files = [p]
    else:
        files = glob.glob(os.path.join(ROOT, "*", "*.jsonl"))
        if a.since:
            cut = datetime.datetime.fromisoformat(a.since).timestamp()
            files = [f for f in files if os.path.getmtime(f) >= cut]
        if a.project:
            files = [f for f in files if a.project.lower() in os.path.basename(os.path.dirname(f)).lower()]
    rows = [r for r in (session_stats(f) for f in sorted(files, key=os.path.getmtime)) if r["turns"]]
    out = {"total": total(rows), "cache": cache_reuse(), "sessions": rows}
    if a.json:
        print(json.dumps(out, indent=1))
        return
    print(f"{'start':16} {'project':28} {'min':>6} {'turns':>5} {'calls':>5} {'fail':>4} {'think':>5} {'r/e':>5}")
    for r in rows:
        print(f"{r['start']:16} {r['project'][-28:]:28} {r['minutes']:6.1f} {r['turns']:5} {r['tool_calls']:5} "
              f"{r['failed']:4} {r['think_share']:5.2f} {str(r['read_to_edit'] or '-'):>5}")
    t = out["total"]
    print(f"\n{t['sessions']} sessions, {t['minutes']} min, {t['turns']} turns, {t['out_tokens']} output tokens, "
          f"{t['cut_off']} cut off at the output limit")
    print(f"thinking share {t['think_share']:.0%}, tool calls {t['tool_calls']}, failed {t['failed']} "
          f"({t['failed_pct']}%), read-to-edit {t['read_to_edit']}, tool results {t['result_kchars']}K chars")
    for k, n in t["failed_by_kind"].items():
        print(f"  {n:4}  {k}")
    if out["cache"]:
        c = out["cache"]
        print(f"prompt cache: {c['f_keep>=0.95']} of {c['requests']} requests reused >= 95 % of the prefix "
              f"({c['f_keep<0.5']} below 50 %)")


if __name__ == "__main__":
    main(sys.argv[1:])
