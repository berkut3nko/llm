"""llm ask - one-shot question to the local model, with web tools it can call on its own.

  llm ask [--no-web] [--effort low|medium|high] [--repo DIR] QUESTION

The model gets three tools (web_search, fetch_page, check_library) and decides itself when current information
is needed (news, versions, docs, errors). Tool calls are shown as [web] lines; the answer cites URLs.
"""
import datetime
import json
import sys
import time
import urllib.request

import core

MAX_ROUNDS = 6
TOOLS = [
    {"type": "function", "function": {
        "name": "web_search",
        "description": "Search the web (DuckDuckGo). Use for news, recent events, current versions, docs, error messages.",
        "parameters": {"type": "object", "properties": {
            "query": {"type": "string", "description": "search query"},
            "max_results": {"type": "integer", "description": "1-8, default 5"}},
            "required": ["query"]}}},
    {"type": "function", "function": {
        "name": "fetch_page",
        "description": "Fetch a web page as clean text; pass focus keywords to get the most relevant parts.",
        "parameters": {"type": "object", "properties": {
            "url": {"type": "string"}, "focus": {"type": "string", "description": "keywords to focus on"}},
            "required": ["url"]}}},
    {"type": "function", "function": {
        "name": "check_library",
        "description": "Latest release/version, date and release notes of a library or GitHub repo (owner/repo).",
        "parameters": {"type": "object", "properties": {"name": {"type": "string"}}, "required": ["name"]}}},
]


def _system(web: bool) -> str:
    today = datetime.date.today().isoformat()
    s = f"Today is {today}. Answer concisely and accurately."
    if web:
        s += (" You have web tools. Use them when the question needs current or external information (news, "
              "latest versions, recent issues, documentation you are unsure about); skip them for things you know "
              "well. Search first, fetch the 1-2 most relevant pages, then answer. Cite the URLs you used.")
    return s


def _run_tool(name: str, args: dict) -> str:
    import web_tools
    try:
        if name == "web_search":
            q = str(args.get("query", "")).strip()
            print(f"[web] search: {q}", file=sys.stderr, flush=True)
            res = web_tools.search_web(q, max_results=max(1, min(8, int(args.get("max_results") or 5))), ttl_s=1800)
            return json.dumps([{k: r.get(k) for k in ("title", "url", "snippet")} for r in res], ensure_ascii=False)
        if name == "fetch_page":
            url = str(args.get("url", "")).strip()
            print(f"[web] fetch: {url}", file=sys.stderr, flush=True)
            pg = web_tools.fetch_page(url, max_chars=4500, query=args.get("focus") or None, ttl_s=1800)
            return json.dumps(pg, ensure_ascii=False)
        if name == "check_library":
            print(f"[web] library: {args.get('name')}", file=sys.stderr, flush=True)
            return web_tools.check_lib(str(args.get("name", "")))[:5000]
    except Exception as ex:
        return f"tool error: {ex}"
    return f"unknown tool {name}"


def _stream_round(body: dict):
    """One streamed completion; prints content live. Returns (content, tool_calls, timings)."""
    req = urllib.request.Request(core.BASE_URL + "/v1/chat/completions", json.dumps(body).encode(),
                                 {"Content-Type": "application/json"})
    content, calls, timings = [], {}, {}
    with urllib.request.urlopen(req, timeout=3600) as r:
        for raw in r:
            line = raw.decode("utf-8", "replace").strip()
            if not line.startswith("data:") or line.endswith("[DONE]"):
                continue
            ev = json.loads(line[5:])
            timings = ev.get("timings") or timings
            if not ev.get("choices"):
                continue
            delta = ev["choices"][0].get("delta", {})
            if delta.get("content"):
                content.append(delta["content"])
                print(delta["content"], end="", flush=True)
            for tc in delta.get("tool_calls") or []:
                slot = calls.setdefault(tc.get("index", 0), {"id": "", "name": "", "args": ""})
                slot["id"] = tc.get("id") or slot["id"]
                fn = tc.get("function") or {}
                slot["name"] += fn.get("name") or ""
                slot["args"] += fn.get("arguments") or ""
    return "".join(content), [calls[i] for i in sorted(calls)], timings


def ask(question: str, image_b64: str | None = None, effort: str = "low", web: bool = True, max_tokens: int = 2048):
    user = question
    if image_b64:
        user = [{"type": "image_url", "image_url": {"url": f"data:image/png;base64,{image_b64}"}},
                {"type": "text", "text": question}]
    messages = [{"role": "system", "content": _system(web)}, {"role": "user", "content": user}]
    t0, used_tools = time.time(), 0
    for rnd in range(MAX_ROUNDS):
        body = {"model": core.ALIAS, "messages": messages, "max_tokens": max_tokens, "stream": True,
                "chat_template_kwargs": {"reasoning_effort": effort}}
        if web and rnd < MAX_ROUNDS - 1:
            body["tools"] = TOOLS
        content, calls, timings = _stream_round(body)
        if not calls:
            break
        messages.append({"role": "assistant", "content": content or "",
                         "tool_calls": [{"id": c["id"] or f"call_{rnd}_{i}", "type": "function",
                                         "function": {"name": c["name"], "arguments": c["args"] or "{}"}}
                                        for i, c in enumerate(calls)]})
        for i, c in enumerate(calls):
            try:
                args = json.loads(c["args"] or "{}")
            except ValueError:
                args = {}
            used_tools += 1
            messages.append({"role": "tool", "tool_call_id": c["id"] or f"call_{rnd}_{i}",
                             "content": _run_tool(c["name"], args)})
    print(f"\n[{time.time() - t0:.0f}s | effort={effort}{f' | {used_tools} web call(s)' if used_tools else ''}]")
