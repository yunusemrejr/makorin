"""Offline integration tests for `makorin serve` JSONL protocol and new CLI commands."""

import json
import os
import queue
import signal
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path


class FakeOpenAI:
    def __init__(self):
        self.lock = threading.Lock()
        self.script = []
        self.calls = []
        self.server = HTTPServer(("127.0.0.1", 0), self._make_handler())
        self.port = self.server.server_port
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def _make_handler(self):
        outer = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                req = json.loads(self.rfile.read(length))
                with outer.lock:
                    outer.calls.append(req)
                    step = outer.script.pop(0) if outer.script else {"text": "done"}
                if callable(step):
                    step = step(req)
                if "tool_calls" in step:
                    msg = {
                        "role": "assistant",
                        "content": None,
                        "tool_calls": step["tool_calls"],
                    }
                    finish = "tool_calls"
                else:
                    msg = {"role": "assistant", "content": step.get("text", "done")}
                    finish = "stop"
                body = json.dumps(
                    {
                        "choices": [{"message": msg, "finish_reason": finish}],
                        "usage": {
                            "prompt_tokens": 80,
                            "completion_tokens": 12,
                            "prompt_tokens_details": {"cached_tokens": 20},
                        },
                    }
                ).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                try:
                    self.wfile.write(body)
                except BrokenPipeError:
                    pass

        return Handler

    def close(self):
        self.server.shutdown()
        self.thread.join(timeout=5)


class ServeClient:
    def __init__(self, binary, cwd, env, extra_args=()):
        self.proc = subprocess.Popen(
            [binary, "serve", *extra_args],
            cwd=cwd,
            env=env,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
        self.q = queue.Queue()
        self.reader = threading.Thread(target=self._pump, daemon=True)
        self.reader.start()

    def _pump(self):
        assert self.proc.stdout is not None
        for line in self.proc.stdout:
            line = line.strip()
            if line:
                self.q.put(json.loads(line))

    def send(self, obj):
        assert self.proc.stdin is not None
        self.proc.stdin.write(json.dumps(obj) + "\n")
        self.proc.stdin.flush()

    def recv(self, timeout=10.0):
        return self.q.get(timeout=timeout)

    def recv_until(self, predicate, timeout=10.0):
        seen = []
        deadline = time.monotonic() + timeout
        while True:
            rem = deadline - time.monotonic()
            if rem <= 0:
                raise AssertionError(f"Timed out waiting for event; seen={seen}")
            msg = self.q.get(timeout=rem)
            seen.append(msg)
            if predicate(msg):
                return msg, seen

    def close(self, timeout=10.0):
        if self.proc.poll() is None:
            try:
                self.send({"op": "shutdown"})
            except BrokenPipeError:
                pass
        rc = self.proc.wait(timeout=timeout)
        self.reader.join(timeout=2)
        return rc


def tool_call(call_id, name, args):
    return [
        {
            "id": call_id,
            "type": "function",
            "function": {"name": name, "arguments": json.dumps(args)},
        }
    ]


def assert_monotonic_seq(events):
    seqs = [e["seq"] for e in events if "seq" in e]
    assert seqs and seqs == sorted(seqs) and len(seqs) == len(set(seqs)), seqs


def exercise(binary, directory):
    root = directory / "project"
    root.mkdir()
    subprocess.run(["git", "init", "-q", str(root)], check=True)
    (root / "hello.txt").write_text("hello world\n")

    commands_dir = root / ".makorin" / "commands"
    commands_dir.mkdir(parents=True)
    (commands_dir / "greet.md").write_text(
        "---\nname: greet\ndescription: Say hello\n---\nGreet $ARGUMENTS inside ${path}\n"
    )

    api = FakeOpenAI()
    try:
        cfg_path = directory / "cfg" / "makorin" / "config.json"
        cfg_path.parent.mkdir(parents=True)
        cfg_path.write_text(
            json.dumps(
                {
                    "model": "ollama/local-test",
                    "live_models": False,
                    "live_quota": False,
                    "hooks": {
                        "agent.start": [{"command": "echo ok"}],
                    },
                    "providers": {
                        "ollama": {"base_url": f"http://127.0.0.1:{api.port}/v1"}
                    },
                }
            )
        )
        env = {
            "HOME": str(directory),
            "PATH": "/usr/bin:/bin",
            "NO_COLOR": "1",
            "XDG_CONFIG_HOME": str(directory / "cfg"),
            "XDG_STATE_HOME": str(directory / "state"),
            "YUNUSBRIDGE_DIR": str(directory / "bridge"),
        }

        # --- Primary `makorin serve` session ---
        srv = ServeClient(
            binary,
            root,
            env,
            ("--max-rounds", "4", "--timeout", "30", "--answer-timeout", "1"),
        )
        try:
            ready = srv.recv(timeout=10)
            assert ready["type"] == "ready" and ready["protocol"] == 1, ready
            caps = set(ready["capabilities"])
            for required in (
                "submit",
                "answer",
                "cancel",
                "hello",
                "op_id",
                "ask_id",
                "plan_mode",
                "per_run_budget",
                "signal_drain",
            ):
                assert required in caps, (required, caps)

            # hello negotiation
            srv.send({"op": "hello", "op_id": "h1", "protocol_versions": [1]})
            h_ok = srv.recv()
            assert h_ok["type"] == "hello" and h_ok["op_id"] == "h1", h_ok

            srv.send({"op": "hello", "op_id": "h2", "protocol_versions": [99]})
            h_bad = srv.recv()
            assert h_bad["type"] == "error" and h_bad["op_id"] == "h2", h_bad

            # ping -> pong
            srv.send({"op": "ping", "op_id": "p1"})
            pong = srv.recv()
            assert pong["type"] == "pong" and pong["op_id"] == "p1", pong

            # Invalid run_id values are rejected cleanly.
            for idx, bad_id in enumerate(
                ("", "a" * 129, "bad id", "bad\nid", "bad\x7fid", "r\u00e9sum\u00e9")
            ):
                op_id = f"bad-run-id-{idx}"
                srv.send({"op": "submit", "op_id": op_id, "run_id": bad_id, "prompt": "hi"})
                err_ev, _ = srv.recv_until(lambda e: e.get("type") == "error")
                assert err_ev["op_id"] == op_id, (bad_id, err_ev)

            # Multi-turn submit -> start, notify(usage), result with monotonic seq
            api.script.extend(
                [
                    {"tool_calls": tool_call("c1", "read", {"path": "hello.txt"})},
                    {"text": "read complete"},
                ]
            )
            srv.send({"op": "submit", "run_id": "run-multi", "prompt": "read hello.txt"})
            res, seen = srv.recv_until(lambda e: e.get("type") == "result")
            assert any(e["type"] == "start" for e in seen), seen
            usage_events = [
                e
                for e in seen
                if e["type"] == "notify" and e.get("kind") == "usage"
            ]
            assert usage_events, seen
            for ue in usage_events:
                data = ue["data"]
                assert isinstance(data, dict), ue
                for key in (
                    "input",
                    "output",
                    "cached",
                    "cache_hit_pct",
                    "rounds",
                    "cost_usd",
                    "estimated_usd",
                    "unpriced_calls",
                ):
                    assert key in data, (key, ue)
                assert data["input"] > 0, ue
            assert res["run_id"] == "run-multi" and res["answer"] == "read complete", res
            assert isinstance(res["usage"], dict) and res["usage"]["input"] > 0, res
            assert_monotonic_seq(seen)

            # Mid-run ask_user: wrong ask_id rejected, matching ask_id resumes
            api.script.extend(
                [
                    {
                        "tool_calls": tool_call(
                            "a1",
                            "ask_user",
                            {"question": "Proceed?", "default": "no"},
                        )
                    },
                    lambda req: {"text": "got:" + req["messages"][-1]["content"]},
                ]
            )
            srv.send({"op": "submit", "run_id": "run-ask", "prompt": "ask me"})
            ask_ev, ask_seen = srv.recv_until(
                lambda e: e.get("type") == "notify" and e.get("kind") == "ask"
            )
            ask_id = ask_ev["data"]["ask_id"]
            assert ask_id, ask_ev

            srv.send(
                {
                    "op": "answer",
                    "op_id": "ans-bad",
                    "run_id": "run-ask",
                    "ask_id": "wrong-id",
                    "answer": "nope",
                }
            )
            bad_ev, bad_seen = srv.recv_until(lambda e: e.get("type") == "error")
            assert bad_ev["op_id"] == "ans-bad", bad_ev

            srv.send(
                {
                    "op": "answer",
                    "run_id": "run-ask",
                    "ask_id": ask_id,
                    "answer": "yes-42",
                }
            )
            res2, seen2 = srv.recv_until(lambda e: e.get("type") == "result")
            assert "yes-42" in res2["answer"], res2
            assert_monotonic_seq(ask_seen + bad_seen + seen2)

            # Mid-run ask_user timeout latches abandoned; uncorrelated answer rejected
            gate = threading.Event()
            reached = threading.Event()

            def block_after_timeout(_req):
                reached.set()
                gate.wait(timeout=5.0)
                return {"text": "after-timeout"}

            api.script.extend(
                [
                    {
                        "tool_calls": tool_call(
                            "t1",
                            "ask_user",
                            {"question": "Will timeout", "default": "skip"},
                        )
                    },
                    block_after_timeout,
                ]
            )
            srv.send({"op": "submit", "run_id": "run-to", "prompt": "timeout ask"})
            srv.recv_until(
                lambda e: e.get("type") == "notify" and e.get("kind") == "ask"
            )
            assert reached.wait(timeout=5.0), "run did not advance after ask timeout"
            srv.send(
                {
                    "op": "answer",
                    "op_id": "ans-late",
                    "run_id": "run-to",
                    "answer": "too late",
                }
            )
            late_err, _ = srv.recv_until(lambda e: e.get("type") == "error")
            assert late_err["op_id"] == "ans-late" and (
                "abandoned" in late_err["message"]
                or "Uncorrelated" in late_err["message"]
            ), late_err
            gate.set()
            res3, _ = srv.recv_until(lambda e: e.get("type") == "result")
            assert res3["run_id"] == "run-to", res3

            # cancel cancels active run and emits terminal result with cancelled: true
            api.script.extend(
                [
                    {
                        "tool_calls": tool_call(
                            "x1",
                            "ask_user",
                            {"question": "Block until cancel", "default": "no"},
                        )
                    },
                    {"text": "should not reach"},
                ]
            )
            srv.send({"op": "submit", "run_id": "run-cancel", "prompt": "cancel me"})
            srv.recv_until(
                lambda e: e.get("type") == "notify" and e.get("kind") == "ask"
            )
            srv.send(
                {
                    "op": "submit",
                    "op_id": "dup-active",
                    "run_id": "run-cancel",
                    "prompt": "duplicate",
                }
            )
            dup_err, _ = srv.recv_until(lambda e: e.get("type") == "error")
            assert (
                dup_err["op_id"] == "dup-active"
                and "Duplicate active" in dup_err["message"]
            ), dup_err
            srv.send({"op": "cancel", "run_id": "run-cancel"})
            res4, _ = srv.recv_until(lambda e: e.get("type") == "result")
            assert res4["run_id"] == "run-cancel" and res4["cancelled"] is True, res4
            assert any(e.get("code") == "cancelled" for e in res4["errors"]), res4
            assert res4["error_messages"], res4

            rc = srv.close()
            assert rc == 0, f"expected clean exit 0 after shutdown, got {rc}"
        finally:
            if srv.proc.poll() is None:
                srv.proc.kill()
                srv.proc.wait()

        # --- Separate instance: SIGTERM mid-run gracefully drains and emits result ---
        api.script.clear()
        srv2 = ServeClient(
            binary,
            root,
            env,
            ("--max-rounds", "4", "--timeout", "30", "--answer-timeout", "10"),
        )
        try:
            ready2 = srv2.recv(timeout=10)
            assert ready2["type"] == "ready", ready2
            api.script.extend(
                [
                    {
                        "tool_calls": tool_call(
                            "s1",
                            "ask_user",
                            {"question": "Block until SIGTERM", "default": "no"},
                        )
                    },
                    {"text": "unreachable"},
                ]
            )
            srv2.send({"op": "submit", "run_id": "run-term", "prompt": "term me"})
            srv2.recv_until(
                lambda e: e.get("type") == "notify" and e.get("kind") == "ask"
            )
            os.kill(srv2.proc.pid, signal.SIGTERM)
            term_res, _ = srv2.recv_until(lambda e: e.get("type") == "result")
            assert term_res["run_id"] == "run-term" and term_res["cancelled"] is True, term_res
            assert any(e.get("code") == "cancelled" for e in term_res["errors"]), term_res
            rc2 = srv2.proc.wait(timeout=10)
            assert rc2 == 0, f"expected graceful exit 0 on SIGTERM, got {rc2}"
        finally:
            if srv2.proc.poll() is None:
                srv2.proc.kill()
                srv2.proc.wait()

        # --- Separate instance: stdin EOF mid-run cancels promptly and exits 0 ---
        api.script.clear()
        srv3 = ServeClient(
            binary,
            root,
            env,
            ("--max-rounds", "4", "--timeout", "30", "--answer-timeout", "30"),
        )
        try:
            ready3 = srv3.recv(timeout=10)
            assert ready3["type"] == "ready", ready3
            api.script.extend(
                [
                    {
                        "tool_calls": tool_call(
                            "e1",
                            "ask_user",
                            {"question": "Block until EOF", "default": "no"},
                        )
                    },
                    {"text": "unreachable"},
                ]
            )
            srv3.send({"op": "submit", "run_id": "run-eof", "prompt": "eof me"})
            srv3.recv_until(
                lambda e: e.get("type") == "notify" and e.get("kind") == "ask"
            )
            t0 = time.monotonic()
            assert srv3.proc.stdin is not None
            srv3.proc.stdin.close()
            eof_res, _ = srv3.recv_until(
                lambda e: e.get("type") == "result", timeout=5.0
            )
            elapsed = time.monotonic() - t0
            assert elapsed < 5.0, f"EOF cancel took too long: {elapsed:.2f}s"
            assert eof_res["run_id"] == "run-eof" and eof_res["cancelled"] is True, eof_res
            assert any(e.get("code") == "cancelled" for e in eof_res["errors"]), eof_res
            rc3 = srv3.proc.wait(timeout=5)
            assert rc3 == 0, f"expected clean exit 0 on stdin EOF, got {rc3}"
        finally:
            if srv3.proc.poll() is None:
                srv3.proc.kill()
                srv3.proc.wait()

        # Presence follows the run state, and a nested op_id cannot recurse.
        srv4 = ServeClient(binary, root, env)
        try:
            ready4 = srv4.recv()
            record = Path(env["YUNUSBRIDGE_DIR"]) / "sessions" / (
                ready4["session_id"] + ".json"
            )
            srv4.send({"op": "ping", "op_id": "idle"})
            srv4.recv_until(lambda e: e.get("op_id") == "idle")
            assert json.loads(record.read_text())["status"] == "idle"
            srv4.proc.stdin.write(
                '{"op":"ping","op_id":' + "[" * 400000 + "]" * 400000 + "}\n"
            )
            srv4.proc.stdin.flush()
            nested, _ = srv4.recv_until(lambda e: e.get("type") == "error")
            assert "op_id" in nested["message"], nested
            api.script.clear()
            srv4.send({"op": "submit", "run_id": "run-done", "prompt": "quagga note"})
            srv4.recv_until(lambda e: e.get("type") == "result")
            api.script.append(
                {"tool_calls": tool_call("b1", "ask_user", {"question": "Busy?", "default": "no"})}
            )
            srv4.send({"op": "submit", "run_id": "run-busy", "prompt": "stay busy"})
            srv4.recv_until(
                lambda e: e.get("type") == "notify" and e.get("kind") == "ask"
            )
            assert json.loads(record.read_text())["status"] == "busy"
            assert srv4.close() == 0
            api.script.clear()
            srv4 = ServeClient(
                binary, root, env, ("--resume", ready4["session_id"])
            )
            assert srv4.recv()["session_id"] == ready4["session_id"]
            first = len(api.calls)
            srv4.send({"op": "submit", "run_id": "run-more", "prompt": "go further"})
            srv4.recv_until(lambda e: e.get("type") == "result")
            assert "quagga note" in json.dumps(api.calls[first]["messages"])
            assert srv4.close() == 0
        finally:
            if srv4.proc.poll() is None:
                srv4.proc.kill()
                srv4.proc.wait()

        # A host that stops reading gets end of file, not a silent server.
        stalled = subprocess.Popen(
            [binary, "serve"],
            cwd=root,
            env=env,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
        )
        try:
            line = json.dumps({"op": "ping", "op_id": "x" * 200000}) + "\n"
            stalled.stdin.write(line.encode())
            stalled.stdin.flush()
            assert stalled.wait(timeout=12) == 1, stalled.returncode
        finally:
            if stalled.poll() is None:
                stalled.kill()
                stalled.wait()

        # --- CLI checks: /plan, /hooks, /todos, custom markdown slash command ---
        def run_cli(prompt):
            return subprocess.run(
                [binary, "-p", prompt],
                cwd=root,
                env=env,
                text=True,
                capture_output=True,
                timeout=15,
            )

        plan_out = run_cli("/plan")
        assert plan_out.returncode == 0 and "Mode: plan" in plan_out.stdout, (
            plan_out.returncode,
            plan_out.stdout,
            plan_out.stderr,
        )
        hooks_out = run_cli("/hooks")
        assert hooks_out.returncode == 0 and "Hooks: 1 configured" in hooks_out.stdout, (
            hooks_out.returncode,
            hooks_out.stdout,
            hooks_out.stderr,
        )
        todos_out = run_cli("/todos")
        assert todos_out.returncode == 0 and "No tasks recorded." in todos_out.stdout, (
            todos_out.returncode,
            todos_out.stdout,
            todos_out.stderr,
        )
        start_calls = len(api.calls)
        api.script.clear()
        api.script.append({"text": "greeted"})
        greet_out = run_cli("/greet alice")
        assert greet_out.returncode == 0 and "greeted" in greet_out.stdout, (
            greet_out.returncode,
            greet_out.stdout,
            greet_out.stderr,
        )
        last_prompt = json.dumps(api.calls[start_calls]["messages"])
        assert "Greet alice inside" in last_prompt and str(root.resolve()) in last_prompt, last_prompt
        print("serve_protocol checks passed")
    finally:
        api.close()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        exercise(str(Path(sys.argv[1]).resolve()), Path(tmp))
