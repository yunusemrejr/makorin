#!/usr/bin/env python3
"""Exercise Makorin with a real terminal and an isolated loopback provider."""

import collections
import http.server
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import threading
import time


def wait_until(get, description, timeout=5):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        found = get()
        if found:
            return found
        time.sleep(0.04)
    raise AssertionError(f"Missing {description}")


def run(executable, base):
    loopback_requests = []
    received_second = threading.Event()
    release_second = threading.Event()
    jobs = [
        {
            "command": "printf 'long-%s' ready; sleep 25",
            "background": True,
            "timeout": 30,
        },
        {"command": "printf 'fast-%s' done", "background": True, "timeout": 5},
        {"command": "sleep 7", "background": True, "timeout": 1},
        {"command": "printf 'fg-%s' done"},
    ]

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_POST(self):
            assert self.path == "/v1/chat/completions", self.path
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            loopback_requests.append(body)
            turn = len(loopback_requests)
            msg = {"role": "assistant", "content": "Offline fixture answer"}
            if turn == 1:
                msg["content"] = None
                msg["tool_calls"] = [
                    {
                        "type": "function",
                        "id": f"fixture-shell-{i}",
                        "function": {"name": "shell", "arguments": json.dumps(args)},
                    }
                    for i, args in enumerate(jobs)
                ]
                msg["tool_calls"].append({
                    "type": "function", "id": "fixture-task",
                    "function": {"name": "todo_write", "arguments": json.dumps({
                        "todos": [{"content": "Inspect the process tree",
                                   "active_form": "Checking shell isolation",
                                   "status": "in_progress"}]
                    })},
                })
            if turn == 2:
                received_second.set()
                release_second.wait(timeout=16)
            choices = [
                {"message": msg, "finish_reason": "tool_calls" if turn == 1 else "stop"}
            ]
            receipt = {"prompt_tokens": 812, "completion_tokens": 33, "cost": 0.00021}
            payload = json.dumps({"choices": choices, "usage": receipt}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            try:
                self.wfile.write(payload)
            except (BrokenPipeError, ConnectionResetError):
                pass

        def log_message(self, *_):
            pass

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    work = base / "work"
    work.mkdir()
    cfg = base / "cfg" / "makorin"
    cfg.mkdir(parents=True)
    config = {
        "model": "ollama/live-alpha",
        "live_quota": False,
        "live_models": False,
        "favorites": ["ollama/live-alpha", "ollama/live-beta"],
        "providers": {
            "ollama": {"base_url": f"http://127.0.0.1:{server.server_port}/v1"}
        },
    }
    (cfg / "config.json").write_text(json.dumps(config))
    env = {
        "HOME": str(base),
        "XDG_CONFIG_HOME": str(base / "cfg"),
        "XDG_STATE_HOME": str(base / "state"),
        "YUNUSBRIDGE_DIR": str(base / "bridge"),
        "PATH": "/usr/bin:/bin",
        "LC_ALL": "C.UTF-8",
        "TERM": "xterm-256color",
        "MAKORIN_REDUCED_MOTION": "1",
    }
    tmux_prefix = ["tmux", "-S", str(base / "sock"), "-f", "/dev/null"]

    def tmux(*args):
        return subprocess.check_output(
            [*tmux_prefix, *args], text=True, cwd=work, env=env, timeout=6
        )

    def typed(value):
        tmux("send-keys", "-l", "--", value)

    def key(*values):
        tmux("send-keys", *values)

    def submit(value):
        typed(value)
        key("Enter")

    def capture():
        return tmux("capture-pane", "-p", "-S", "-60").rstrip()

    def visible(*snippets):
        def locate():
            pane = capture()
            return pane if all(snippet in pane for snippet in snippets) else None

        try:
            return wait_until(locate, " and ".join(snippets))
        except AssertionError as error:
            raise AssertionError(f"{error}\n{capture()[-2400:]}") from error

    def show(pane, pattern):
        for line in pane.splitlines():
            if re.search(pattern, line):
                print(line.strip(), flush=True)

    def journal():
        path = next(base.glob("state/makorin/*/mk-*.jsonl"))
        # Ignore an incomplete final record while the journal writer is active.
        return [json.loads(line) for line in path.read_bytes().split(b"\n")[:-1]]

    thread.start()
    try:
        tmux("new-session", "-d", "-x", "156", "-y", "42", shlex.quote(str(executable)))
        visible("Ctrl-D")
        submit("/goal Check this offline fixture")
        assert received_second.wait(timeout=5), capture()
        assert len(loopback_requests) == 2
        show(visible("0/1 tasks", "Checking shell isolation"), r"0/1 tasks")
        tmux("resize-window", "-x", "62", "-y", "28")
        visible("0/1 tasks", "Checking shell isolation", "live-alpha", "Workers 0/0")
        tmux("resize-window", "-x", "156", "-y", "42")
        visible("Checking shell isolation", "Goal running", "0 active / 0 used")
        submit("/todos")
        show(visible("[~] t1 Inspect the process tree", "Checking shell isolation"),
             r"Inspect the process tree")
        assert len(loopback_requests) == 2 and not release_second.is_set()
        typed("/mo")
        show(visible("› /model", "Goal running"), r"› /model|Goal running")
        key("Tab")
        visible("Main model", "ollama/live-beta")
        typed("live-beta")
        key("Enter")
        show(visible("Next     ollama/live-beta"), r"Next +ollama/live-beta")
        assert len(loopback_requests) == 2 and not release_second.is_set()
        print(
            "Provider request two stayed in flight on live-alpha during selection",
            flush=True,
        )

        events = journal()
        running = [
            e["data"]
            for e in events
            if e["type"] == "shell_job" and e["data"]["status"] == "running"
        ]
        assert {d["command"] for d in running} == {d["command"] for d in jobs[:3]}
        long_id, fast_id, timeout_id = [
            next(r["id"] for r in running if r["command"] == args["command"])
            for args in jobs[:3]
        ]
        foreground = next(
            e["data"]
            for e in events
            if e["type"] == "tool" and e["data"].get("call_id") == "fixture-shell-3"
        )
        assert foreground["result"]["stdout"] == "fg-done"
        assert not any(
            e["type"] == "shell_job"
            and e["data"]["id"] == long_id
            and e["data"]["status"] != "running"
            for e in events
        )
        print(
            "Foreground stdout fg-done reached the journal while the long shell was running",
            flush=True,
        )

        def finished(job_id):
            return next(
                (
                    e["data"]
                    for e in journal()
                    if e["type"] == "shell_job"
                    and e["data"]["id"] == job_id
                    and e["data"]["status"] != "running"
                ),
                None,
            )

        assert wait_until(lambda: finished(fast_id), "short shell exit")["code"] == 0
        assert wait_until(lambda: finished(timeout_id), "job deadline")["code"] == 124
        submit("/jobs")
        show(
            visible(
                f"{long_id}   running",
                f"{fast_id}   exited",
                f"{timeout_id}   timed out",
            ),
            r"(running|exited|timed out).*main",
        )
        submit(f"/jobs {long_id}")
        show(visible("long-ready"), r"^.*long-ready$")
        typed("/jobs cancel ")
        visible("Cancel a running shell", f"› {long_id}")
        key("Tab")
        visible(f"/jobs cancel {long_id}")
        assert finished(long_id) is None
        key("Enter")
        show(visible(f"{long_id}   cancelling"), r"cancelling.*main")
        assert wait_until(lambda: finished(long_id), "job cancellation")["code"] == 130
        submit("/jobs")
        show(visible(f"{long_id}   cancelled"), r"cancelled.*main")
        release_second.set()
        wait_until(
            lambda: (
                len(loopback_requests) >= 3
                and loopback_requests[2]["model"] == "live-beta"
            ),
            "new model on request three",
        )

        def all_shell_receipts():
            events = journal()
            calls = [
                e["data"]
                for e in events
                if e["type"] == "call" and e["data"]["call"]["name"] == "shell"
            ]
            receipts = [
                e["data"]
                for e in events
                if e["type"] == "tool" and e["data"].get("tool") == "shell"
            ]
            if len(receipts) != 4:
                return None
            assert len(calls) == 4
            assert {e["id"] for e in calls} == {e["id"] for e in receipts}
            return receipts

        receipts = wait_until(all_shell_receipts, "all four shell receipts")
        assert collections.Counter(r["result"]["code"] for r in receipts) == {
            0: 2,
            124: 1,
            130: 1,
        }
        statuses = {
            job_id: finished(job_id)["status"]
            for job_id in (long_id, fast_id, timeout_id)
        }
        assert statuses == {
            long_id: "cancelled",
            fast_id: "exited",
            timeout_id: "timed out",
        }
        print(
            "Provider models " + " → ".join(r["model"] for r in loopback_requests),
            flush=True,
        )
        print(
            "Journal matched 4 shell calls to 4 receipts with exit codes 0, 0, 124, 130",
            flush=True,
        )
    finally:
        release_second.set()
        subprocess.run(
            [*tmux_prefix, "kill-server"],
            cwd=work,
            env=env,
            capture_output=True,
            timeout=6,
            check=False,
        )
        server.shutdown()
        server.server_close()
        thread.join(timeout=1)


if __name__ == "__main__":
    os.umask(0o077)
    exe = (
        Path(sys.argv[1] if len(sys.argv) > 1 else "~/.local/bin/makorin")
        .expanduser()
        .resolve()
    )
    with tempfile.TemporaryDirectory(prefix="makorin-pty-") as temp:
        run(exe, Path(temp))
