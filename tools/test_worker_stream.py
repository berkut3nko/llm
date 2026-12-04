"""End-to-end tests of the worker stream handling with the REAL claude.exe and a scripted mock Anthropic API.

Runs BidirectionalWorker (harness/agent.py) -> effort proxy -> mock server. No model, no llama-server traffic,
nothing written to ~/.claude-local-worker (hooks go to a temp config dir). About 1-2 minutes.

  python -I tools/test_worker_stream.py [scenario ...]

Scenarios: steer, recover, stuck, parallel, lint, policy, dx, cwd, wsl
The wsl scenario needs a WSL distro (TEST_WSL_DISTRO, default archlinux; user TEST_WSL_USER, default oleks).
"""
import http.server
import itertools
import json
import os
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "harness"))
import agent  # noqa: E402
import core  # noqa: E402

FAILS = []
WSL_DISTRO = os.environ.get("TEST_WSL_DISTRO", "archlinux")
WSL_USER = os.environ.get("TEST_WSL_USER", "oleks")
NUDGE ="You have now repeated the same step"
STEER = "STEER-TOKEN please also say banana"
_ids = itertools.count(1)


def check(name, got, want):
    if got != want:
        FAILS.append(name)
        print(f"FAIL {name}: got {got!r}, want {want!r}")
    else:
        print(f"ok   {name}")


def all_text(o):
    if isinstance(o, str):
        return o
    if isinstance(o, dict):
        return "\n".join(all_text(v) for v in o.values())
    if isinstance(o, list):
        return "\n".join(all_text(v) for v in o)
    return ""


def last_results(body):
    """[(text, is_error)] of the tool results in a request's last message."""
    out = []
    last = (body.get("messages") or [{}])[-1]
    for b in last.get("content") or [] if isinstance(last.get("content"), list) else []:
        if isinstance(b, dict) and b.get("type") == "tool_result":
            c = b.get("content")
            text = " ".join(x.get("text", "") for x in c if isinstance(x, dict)) if isinstance(c, list) else str(c or "")
            out.append((text, bool(b.get("is_error"))))
    return out or [("", True)]


def n_results(msgs):
    return sum(1 for m in msgs if isinstance(m.get("content"), list)
               for b in m["content"] if isinstance(b, dict) and b.get("type") == "tool_result")


class Mock:
    """Anthropic Messages API (SSE). plan(body) -> (blocks, stop_reason); blocks: ("text", s) | ("tool", name, input)."""

    def __init__(self, plan):
        self.plan, self.requests = plan, []
        mock = self

        class H(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.0"

            def log_message(self, *a):
                pass

            def do_GET(self):
                self._send(200, b"{}", "application/json")

            do_HEAD = do_GET

            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers.get("Content-Length") or 0)) or b"{}")
                if "count_tokens" in self.path:
                    return self._send(200, b'{"input_tokens": 1000}', "application/json")
                if body.get("tools"):
                    mock.requests.append(body)
                    blocks, stop = mock.plan(body)
                else:  # side requests (titles, topic checks)
                    blocks, stop = [("text", '{"isNewTopic": false, "title": null}')], "end_turn"
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Connection", "close")
                self.end_headers()

                def ev(name, data):
                    self.wfile.write(f"event: {name}\ndata: {json.dumps(data)}\n\n".encode())

                ev("message_start", {"type": "message_start", "message": {
                    "id": f"msg_{next(_ids)}", "type": "message", "role": "assistant", "model": "m", "content": [],
                    "stop_reason": None, "stop_sequence": None, "usage": {"input_tokens": 10, "output_tokens": 1}}})
                for i, b in enumerate(blocks):
                    if b[0] == "text":
                        ev("content_block_start", {"type": "content_block_start", "index": i,
                                                   "content_block": {"type": "text", "text": ""}})
                        ev("content_block_delta", {"type": "content_block_delta", "index": i,
                                                   "delta": {"type": "text_delta", "text": b[1]}})
                    else:
                        ev("content_block_start", {"type": "content_block_start", "index": i, "content_block": {
                            "type": "tool_use", "id": f"toolu_{next(_ids)}", "name": b[1], "input": {}}})
                        ev("content_block_delta", {"type": "content_block_delta", "index": i, "delta": {
                            "type": "input_json_delta", "partial_json": json.dumps(b[2])}})
                    ev("content_block_stop", {"type": "content_block_stop", "index": i})
                ev("message_delta", {"type": "message_delta", "delta": {"stop_reason": stop, "stop_sequence": None},
                                     "usage": {"output_tokens": 5}})
                ev("message_stop", {"type": "message_stop"})
                self.wfile.flush()

            def _send(self, code, data, ctype):
                self.send_response(code)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

        self.srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
        self.srv.daemon_threads = True
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()
        self.port = self.srv.server_address[1]


BASH_FAIL = ("tool", "Bash", {"command": 'python -c "import sys; sys.exit(3)"', "description": "fail"})


def plan_for(name, repo):
    def plan(body):
        msgs = body.get("messages") or []
        k, txt = n_results(msgs), all_text(msgs)
        if k >= 9:
            return [("text", "cap reached")], "end_turn"
        if name == "steer":   # two tool calls, then answer; a steer arrives mid-turn
            if k >= 2:
                return [("text", "All done" + (" banana" if STEER in txt else ""))], "end_turn"
            return [("tool", "Bash", {"command": f"echo step{k}", "description": "step"})], "tool_use"
        if name == "recover":  # repeats a failing step until the nudge arrives, then finishes
            if NUDGE in txt:
                return [("text", "Changed approach, done.")], "end_turn"
            return [BASH_FAIL], "tool_use"
        if name == "stuck":    # ignores the nudge
            return [BASH_FAIL], "tool_use"
        if name == "parallel":  # one message with 5 parallel failing reads, then finish
            if k >= 5:
                return [("text", "Those files do not exist; done.")], "end_turn"
            return [("tool", "Read", {"file_path": os.path.join(repo, f"missing{i}.cpp")}) for i in range(5)], "tool_use"
        if name == "lint":     # keeps writing a file with the same syntax error
            return [("tool", "Write", {"file_path": os.path.join(repo, "f.py"),
                                       "content": f"x = (1\n# attempt {k}\n"})], "tool_use"
        if name == "dx":       # the short dx command must resolve in the worker's shell and be allowed
            if k == 0:
                return [("tool", "Bash", {"command": "dx x -- echo dxok", "description": "dx"})], "tool_use"
            if k == 1:
                return [("tool", "Bash", {"command": "dx -h", "description": "dx help"})], "tool_use"
            return [("text", "done")], "end_turn"
        if name == "cwd":      # a cd must not carry over to the next Bash call
            if k == 0:
                return [("tool", "Bash", {"command": "cd sub && pwd", "description": "cd"})], "tool_use"
            if k == 1:
                return [("tool", "Bash", {"command": "pwd", "description": "where"})], "tool_use"
            return [("text", "done")], "end_turn"
        if name == "wsl":      # a repo on \\wsl.localhost: edit, write, git, a /home path, then a denied push
            linux = "/" + repo.split("\\", 4)[4].replace("\\", "/")
            steps = [("Read", {"file_path": repo + "\\a.txt"}),
                     ("Edit", {"file_path": repo + "\\a.txt", "old_string": "alpha", "new_string": "beta"}),
                     ("Write", {"file_path": repo + "\\.scratch\\t.py", "content": "print(1)\n"}),
                     ("Bash", {"command": "git status --short", "description": "git"}),
                     ("Bash", {"command": f"wsl -e ls {linux}", "description": "home path"}),
                     ("Bash", {"command": "git push origin main", "description": "push"})]
            if k < len(steps):
                return [("tool", *steps[k])], "tool_use"
            return [("text", "done")], "end_turn"
        if name == "policy":   # read OK, then a failing command, then finish
            if k == 0:
                return [("tool", "Bash", {"command": "echo fine", "description": "ok"})], "tool_use"
            if k == 1:
                return [BASH_FAIL], "tool_use"
            return [("text", "done")], "end_turn"
        raise ValueError(name)
    return plan


def run_scenario(name, mock_port_holder):
    # Not under %TEMP%: Git Bash calls that folder /tmp, Claude Code cannot map it back and adds a
    # "Shell cwd was reset" note to every Bash result, which real repos never get.
    base = os.path.join(os.environ.get("LOCALAPPDATA") or tempfile.gettempdir(), "llm-tests")
    os.makedirs(base, exist_ok=True)
    tmp = tempfile.mkdtemp(prefix=f"wstream_{name}_", dir=base)
    repo, cfg = os.path.join(tmp, "repo"), os.path.join(tmp, "cfg")
    os.makedirs(cfg)
    if name == "wsl":
        linux = f"/home/{WSL_USER}/llm-tests/{os.path.basename(tmp)}"
        subprocess.run(["wsl", "-d", WSL_DISTRO, "-e", "bash", "-c",
                        f"mkdir -p {linux} && cd {linux} && git init -q && printf 'alpha\\n' > a.txt"], check=True)
        repo = f"\\\\wsl.localhost\\{WSL_DISTRO}" + linux.replace("/", "\\")
    else:
        os.makedirs(repo)
        os.makedirs(os.path.join(repo, "sub"))
    mock = Mock(plan_for(name, repo))
    mock_port_holder["port"] = mock.port   # the proxy forwards to whatever port is current

    agent.WORKER_CONFIG = cfg
    agent.WORKER_HOOKS_PY = os.path.join(cfg, "worker_hooks.py")
    orig_env = agent.worker_env

    def env(eff="medium", repo=None):
        e = orig_env(eff, repo)
        e["CLAUDE_CONFIG_DIR"] = cfg
        return e

    agent.worker_env = env
    lines = []
    w = agent.BidirectionalWorker(repo=repo, timeout_s=90, auto_ask=True, emit_fn=lines.append, max_turns=20)
    if name == "steer":
        orig_obs = w._observe_step

        def obs(items):
            orig_obs(items)
            if not getattr(w, "_steered", False):
                w._steered = True
                w.send_user_message(STEER, is_midrun_steer=True)
        w._observe_step = obs
    t0 = time.time()
    try:
        res = w.run("Do the task.")
    finally:
        agent.worker_env = orig_env
        mock.srv.shutdown()
        import shutil
        shutil.rmtree(tmp, ignore_errors=True)
        if name == "wsl":
            subprocess.run(["wsl", "-d", WSL_DISTRO, "-e", "rm", "-rf", "/" + repo.split("\\", 4)[4].replace("\\", "/")])
    return res, time.time() - t0, mock, lines


def main(names):
    holder = {"port": 0}
    # Route the effort proxy to the current mock instead of llama-server, keep its log out of logs/.
    core.HOST = "127.0.0.1"

    class PortProxy(int):
        pass

    agent.THINK_LOG = os.path.join(tempfile.gettempdir(), "think-policy-test.log")
    agent.abort_active_slot = lambda: False   # never touch the real server's slot
    _orig_conn = None
    import http.client
    _orig_conn = http.client.HTTPConnection

    class Conn(_orig_conn):
        def __init__(self, host, port=None, *a, **kw):
            if (host, port) == (core.HOST, core.PORT):
                port = holder["port"]
            super().__init__(host, port, *a, **kw)

    http.client.HTTPConnection = Conn

    for name in names:
        res, took, mock, lines = run_scenario(name, holder)
        print(f"--- {name}: exit={res['exit_code']} stuck={res['stuck']!r} aborted={res['aborted']} "
              f"{took:.1f}s requests={len(mock.requests)}")
        quick = took < 60
        if name == "steer":
            check("steer: run finishes without waiting for the watchdog", (res["exit_code"], quick), (0, True))
            check("steer: the model received the steer", any(STEER in all_text(b.get("messages")) for b in mock.requests),
                  True)
        elif name == "recover":
            check("recover: nudge then clean finish", (res["exit_code"], res["stuck"], quick), (0, "", True))
            check("recover: nudge reached the model", any(NUDGE in all_text(b.get("messages")) for b in mock.requests),
                  True)
        elif name == "stuck":
            check("stuck: stopped with exit 3 and a reason", (res["exit_code"], bool(res["stuck"]), quick),
                  (3, True, True))
        elif name == "parallel":
            check("parallel: 5 failing calls in one step are not 'stuck'", (res["exit_code"], res["stuck"]), (0, ""))
            check("parallel: no nudge", any(NUDGE in all_text(b.get("messages")) for b in mock.requests), False)
        elif name == "lint":
            check("lint: hook failure shown", any("[lint]" in ln for ln in lines), True)
            check("lint: edit/lint loop stopped as stuck", (res["exit_code"], bool(res["stuck"])), (3, True))
        elif name == "dx":
            r1, r2 = last_results(mock.requests[1]), last_results(mock.requests[2])
            check("dx: `dx x -- echo` runs from the worker shell (allowed, found on PATH)",
                  (r1[0][1], "dxok" in r1[0][0]), (False, True))
            check("dx: `dx -h` prints dx help", (r2[0][1], "verify" in r2[0][0]), (False, True))
        elif name == "cwd":
            first, second = last_results(mock.requests[1])[0][0], last_results(mock.requests[2])[0][0]
            check("cwd: the cd happened inside its own call", first.strip().splitlines()[0].endswith("/sub"), True)
            check("cwd: the next call starts at the repo root again",
                  second.strip().splitlines()[0].endswith("/sub"), False)
            check("cwd: no 'Shell cwd was reset' notes", "Shell cwd was reset" in first + second, False)
        elif name == "wsl":
            got = [last_results(b)[0] for b in mock.requests[1:7]]
            check("wsl: Edit on the WSL share works", got[1][1], False)
            check("wsl: Write into .scratch on the share works", got[2][1], False)
            check("wsl: git status works (no dubious ownership)", (got[3][1], "a.txt" in got[3][0]), (False, True))
            check("wsl: a /home/... argument reaches wsl unchanged", (got[4][1], "a.txt" in got[4][0]), (False, True))
            check("wsl: git push stays denied", (got[5][1], "denied" in got[5][0]), (True, True))
        elif name == "policy":
            kws = [(b.get("chat_template_kwargs") or {}) for b in mock.requests]
            check("policy: first request thinks", kws[0].get("enable_thinking"), None)
            check("policy: after a successful tool result thinking is off", kws[1].get("enable_thinking"), False)
            check("policy: after a failed command thinking is back on", kws[2].get("enable_thinking"), None)
    http.client.HTTPConnection = _orig_conn


if __name__ == "__main__":
    main(sys.argv[1:] or ["steer", "recover", "stuck", "parallel", "lint", "policy", "dx", "cwd", "wsl"])
    print(f"\n{len(FAILS)} failure(s)" + (": " + ", ".join(FAILS) if FAILS else ""))
    sys.exit(1 if FAILS else 0)
