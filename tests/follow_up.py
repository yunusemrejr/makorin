#!/usr/bin/env python3
"""Drive a goal in a real terminal: router prices, a message sent mid-turn,
Ctrl-C, a follow-up that asks for subagents, and a message sent too late."""
import json
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

MAIN = "kimi/kimi-k3.2-flash"
WORKER = "deepseek/deepseek-v4.1-flash-1214"


def reply(text=None, calls=()):
    message = {"role": "assistant", "content": text}
    if calls:
        message["tool_calls"] = [
            {
                "id": f"c{time.monotonic_ns()}{i}",
                "type": "function",
                "function": {"name": name, "arguments": json.dumps(args)},
            }
            for i, (name, args) in enumerate(calls)
        ]
    return {
        "choices": [
            {"message": message, "finish_reason": "tool_calls" if calls else "stop"}
        ],
        "usage": {"prompt_tokens": 10000, "completion_tokens": 1000},
    }


class Router(BaseHTTPRequestHandler):
    requests = []
    english = []
    spend_updates = []
    release = threading.Event()

    def log_message(self, *_):
        pass

    def send(self, value):
        body = json.dumps(value).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass  # A cancelled turn closes its request.

    def do_GET(self):
        self.send(
            {
                "data": [
                    {
                        "id": MAIN,
                        "context_length": 262144,
                        "pricing": {"prompt": "0.0001", "completion": "0.001"},
                    },
                    {
                        "id": WORKER,
                        "context_length": 262144,
                        "pricing": {
                            "prompt_per_million": 10,
                            "completion_per_million": 100,
                        },
                    },
                ]
            }
        )

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        users = [str(m["content"]) for m in body["messages"] if m["role"] == "user"]
        self.requests.append((body["model"], users))
        self.english.append("Think in English" in body["messages"][0]["content"])
        for message in body["messages"]:
            if message["role"] == "tool" and "Session spend" in message["content"]:
                self.spend_updates.append(message["content"])
        if body["model"] == WORKER:
            return self.send(reply("Nothing in the workspace changed."))
        text = "\n".join(users)
        if "late message" in text:
            return self.send(reply("Answered the late message."))
        if "closing question" in text:
            self.release.wait(10)
            return self.send(reply("Closing answer."))
        if any(model == WORKER for model, _ in self.requests):
            # Serves the main reply and the goal review.
            return self.send(reply("Blocked: a person has to decide."))
        if "asked for subagents" in text:
            tasks = [
                {"task": f"Inspect part {part}", "context": "Workspace"} for part in "AB"
            ]
            return self.send(reply(calls=[("parallel", {"tasks": tasks})]))
        if "first correction" in text:
            self.release.wait(10)  # Held until Ctrl-C drops the connection.
        else:
            time.sleep(1.5)
        self.send(reply(calls=[("shell", {"command": "ls -a"})]))


def main(executable):
    server = ThreadingHTTPServer(("127.0.0.1", 0), Router)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    with tempfile.TemporaryDirectory() as folder:
        base = Path(folder).resolve()
        (base / "work").mkdir()
        (base / "cfg/makorin").mkdir(parents=True)
        (base / "cfg/makorin/config.json").write_text(
            json.dumps(
                {
                    "model": f"orcarouter/{MAIN}",
                    "sub_model": f"orcarouter/{WORKER}",
                    "decision_model": "",
                    "review_model": "",
                    "embedding_model": "",
                    "live_quota": False,
                    "providers": {
                        "orcarouter": {
                            "base_url": f"http://127.0.0.1:{server.server_port}/v1"
                        }
                    },
                }
            )
        )
        env = {
            "HOME": str(base),
            "XDG_CONFIG_HOME": str(base / "cfg"),
            "XDG_STATE_HOME": str(base / "state"),
            "YUNUSBRIDGE_DIR": str(base / "bridge"),
            "ORCAROUTER_API_KEY": "fixture-key",
            "PATH": "/usr/bin:/bin",
            "LC_ALL": "C.UTF-8",
            "TERM": "xterm-256color",
            "MAKORIN_REDUCED_MOTION": "1",
        }

        def tmux(*args):
            return subprocess.check_output(
                ["tmux", "-S", str(base / "sock"), "-f", "/dev/null", *args],
                text=True,
                cwd=base / "work",
                env=env,
                timeout=6,
            )

        def send(text):
            tmux("send-keys", "-l", "--", text)
            tmux("send-keys", "Enter")

        def until(check, what, timeout=15):
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                if value := check():
                    return value
                time.sleep(0.05)
            raise AssertionError(f"Missing {what}\n" + tmux("capture-pane", "-p"))

        def seen(text, timeout=15):
            return until(lambda: text in tmux("capture-pane", "-p"), text, timeout)

        def events(kind):
            path = next(base.glob("state/makorin/*/mk-*.jsonl"))
            rows = [json.loads(x) for x in path.read_text().splitlines() if x]
            return [r["data"] for r in rows if r["type"] == kind]

        tmux("new-session", "-d", "-x", "120", "-y", "40", executable)
        try:
            seen("Ctrl-D")
            send("/goal Explain the workspace")
            until(lambda: Router.requests, "the first request")
            # Plain Enter reaches the running turn.
            send("first correction")
            seen("Sent to this turn")
            until(
                lambda: any("first correction" in "\n".join(u) for _, u in Router.requests),
                "the message in a model request",
            )
            # A log export does not wait for the turn.
            send("/export mid-turn.jsonl")
            seen("Saved  mid-turn.jsonl")
            assert (base / "work/mid-turn.jsonl").stat().st_size
            assert [u["usage"]["estimated_usd"] for u in events("usage")] == [2.0], (
                "a router call was not priced"
            )
            tmux("send-keys", "C-c")
            seen("Cancelled.")
            # The follow-up continues the goal, and asking for workers starts them.
            send("use your subagents properly")
            until(
                lambda: sum(m == WORKER for m, _ in Router.requests) >= 2, "two workers"
            )
            request = next(
                "\n".join(u)
                for model, u in Router.requests
                if model == MAIN and "use your subagents" in "\n".join(u)
            )
            assert "Goal: Explain the workspace" in request, (
                "the follow-up lost the goal"
            )
            prompts = events("prompt")
            assert len({p["id"] for p in prompts}) == 1, prompts
            seen("Goal unverified")
            seen("Ctrl-D exit")
            spend = [u["usage"] for u in events("usage")]
            assert all(u.get("estimated_usd") for u in spend), spend
            assert Router.english and all(Router.english), Router.english
            assert any(
                "workers ~$0.4" in update and "unpriced" in update
                for update in Router.spend_updates
            ), Router.spend_updates
            # A message typed while the last answer arrives is not lost.
            send("closing question")
            until(
                lambda: any("closing question" in "\n".join(u) for _, u in Router.requests),
                "the closing request",
            )
            Router.release.set()
            send("late message")
            seen("Answered the late message.")
            tmux("send-keys", "C-d")
        finally:
            Router.release.set()
            subprocess.run(
                ["tmux", "-S", str(base / "sock"), "kill-server"],
                env=env,
                capture_output=True,
                check=False,
            )
            server.shutdown()
    print("follow-up, pricing, cancellation and workers  passed")


if __name__ == "__main__":
    main(str(Path(sys.argv[1]).resolve()))
