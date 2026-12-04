"""The chat template must render the same system prefix for every request of one effort, thinking on or off.

  C:/AI/ComfyUI_windows_portable/python_embeded/python.exe tools/test_template_prefix.py

Needs jinja2 (the harness Python has only the standard library; ComfyUI's embedded Python has it). Kwargs come
from harness/agent.py's think_kwargs, merged over the server default the way llama-server merges them.
"""
import json
import os
import sys

import jinja2

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "harness"))
import agent  # noqa: E402

SERVER_DEFAULT = {"reasoning_effort": "medium"}  # profiles/*.json "reasoning_effort", passed as --chat-template-kwargs


def render(template: str, kwargs: dict) -> str:
    def raise_exception(msg):
        raise RuntimeError(msg)

    env = jinja2.Environment(extensions=["jinja2.ext.loopcontrols"])
    env.filters["tojson"] = lambda v, **_: json.dumps(v, ensure_ascii=False)
    env.globals["raise_exception"] = raise_exception
    msgs = [
        {"role": "system", "content": "You are a worker."},
        {"role": "user", "content": "Fix the bug."},
        {"role": "assistant", "content": "", "reasoning_content": "look first",
         "tool_calls": [{"type": "function", "function": {"name": "Read", "arguments": {"file_path": "a.py"}}}]},
        {"role": "tool", "content": "def f(): pass"},
    ]
    tools = [{"type": "function", "function": {"name": "Read", "description": "read a file",
                                               "parameters": {"type": "object", "properties": {}}}}]
    return env.from_string(template).render(messages=msgs, tools=tools, add_generation_prompt=True,
                                            bos_token="", **{**SERVER_DEFAULT, **kwargs})


def main():
    with open(os.path.join(ROOT, "harness", "chat_template.jinja"), encoding="utf-8") as f:
        tpl = f.read()
    ok_req = {"tools": [{}], "messages": [{"role": "user", "content": "go"}, {"role": "assistant", "content": [
        {"type": "tool_use", "id": "1", "name": "Read", "input": {}}]},
        {"role": "user", "content": [{"type": "tool_result", "tool_use_id": "1", "content": "fine"}]}]}
    new_req = {"tools": [{}], "messages": [{"role": "user", "content": "go"}]}
    fails = 0
    for eff in ("low", "medium", "high"):
        k_on, why_on = agent.think_kwargs(eff, new_req)
        k_off, why_off = agent.think_kwargs(eff, ok_req)
        a, b = render(tpl, k_on), render(tpl, k_off)
        prefix_a, prefix_b = a.rsplit("<|im_start|>assistant\n", 1)[0], b.rsplit("<|im_start|>assistant\n", 1)[0]
        same = prefix_a == prefix_b
        thinks_on = a.endswith("<think>\n") if eff != "low" else True
        thinks_off = b.endswith("<think>\n\n</think>\n\n")
        has_xhigh = "Reasoning effort is set to xhigh" in prefix_a
        ok = same and thinks_on and thinks_off and (has_xhigh == (eff == "high"))
        fails += not ok
        print(f"{'ok ' if ok else 'BAD'} {eff:6} same prefix={same} on={why_on}/{thinks_on} off={why_off}/{thinks_off} "
              f"xhigh text={has_xhigh}")
    print("FAILURES:", fails)
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
