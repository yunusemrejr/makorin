"""Exercise the installed HTTP adapter after a successful tool, without an account."""

import json
import os
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path


def exercise(binary, condition):
    requests = []

    class Fixture(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            requests.append(
                json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            )
            n = len(requests)
            status = 200
            reply = {"role": "assistant", "content": "ready"}
            if n == 1:
                reply = {
                    "role": "assistant",
                    "content": None,
                    "reasoning_content": "PRIVATE_TEST_MARKER",
                    "tool_calls": [
                        {
                            "id": "r1",
                            "type": "function",
                            "function": {
                                "name": "read",
                                "arguments": '{"path":"test.txt"}',
                            },
                        }
                    ],
                }
            elif (
                n == 2
                or condition == "persistent"
                or (condition == "outage" and n <= 4)
            ):
                if condition in ("malformed", "budget"):
                    reply = {
                        "role": "assistant",
                        "content": None,
                        "tool_calls": [
                            {
                                "id": "bad",
                                "type": "function",
                                "function": {"name": "shell", "arguments": "{broken"},
                            }
                        ],
                    }
                else:
                    status = {
                        "busy": 503,
                        "persistent": 503,
                        "outage": 503,
                        "auth": 401,
                        "billed_error": 400,
                        "partial": 200,
                        "rate": 429,
                        "enveloped": 200,
                        "long_wait": 429,
                        "billed": 503,
                    }[condition]
            usage = {"prompt_tokens": 100, "completion_tokens": 1, "cost": 0.001}
            body = (
                {
                    "choices": [
                        {
                            "message": reply,
                            "finish_reason": "stop"
                            if reply["content"]
                            else "tool_calls",
                        }
                    ],
                    "usage": usage,
                }
                if status == 200
                else {"error": "fixture"}
            )
            if condition == "enveloped" and n == 2:
                body = {"error": {"code": 429, "message": "upstream busy"}}
            if condition in ("billed", "billed_error"):
                body["usage"] = usage
            data = json.dumps(body).encode()
            self.send_response(status)
            if condition == "long_wait":
                self.send_header("Retry-After", "90")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data[:12] if condition == "partial" and n == 2 else data)

    with (
        HTTPServer(("127.0.0.1", 0), Fixture) as server,
        tempfile.TemporaryDirectory() as folder,
    ):
        thread = threading.Thread(
            target=server.serve_forever, args=(0.02,), daemon=True
        )
        thread.start()
        root = Path(folder)
        project = root / "project"
        project.mkdir()
        if condition == "busy":
            # A project nested inside a checkout still has Git tools.
            subprocess.run(["git", "init", "-q", root], check=True)
        (project / "test.txt").write_text("expected observation")
        config = root / "config/makorin"
        config.mkdir(parents=True)
        settings = {
            "live_models": False,
            "live_quota": False,
            "model": "ollama/test",
            "providers": {
                "ollama": {"base_url": f"http://127.0.0.1:{server.server_port}/v1"}
            },
        }
        if condition == "budget":
            settings["budget_usd"] = 0.002
        (config / "config.json").write_text(json.dumps(settings))
        try:
            result = subprocess.run(
                [binary, "-p", "look at test.txt"],
                capture_output=True,
                text=True,
                timeout=10,
                cwd=project,
                env={
                    "PATH": os.environ["PATH"],
                    "HOME": folder,
                    "XDG_CONFIG_HOME": folder + "/config",
                    "XDG_STATE_HOME": folder + "/state",
                    "YUNUSBRIDGE_DIR": folder + "/bridge",
                },
            )
        finally:
            server.shutdown()
            thread.join()
        journal = next(root.glob("state/makorin/*/*.jsonl")).read_text()
        assert (
            "PRIVATE_TEST_MARKER" not in journal
            and "PRIVATE_TEST_MARKER" not in json.dumps(requests)
        )
        events = [json.loads(line) for line in journal.splitlines()]

        def rows(kind):
            return [e["data"] for e in events if e["type"] == kind]

        git_tools = {"git", "git_changes"}
        for request in rows("request"):
            if request["transport_attempt"] == 1:
                exposed = git_tools.intersection(request["tools"])
                assert exposed == (git_tools if condition == "busy" else set())
        recovered = condition in (
            "busy",
            "rate",
            "enveloped",
            "malformed",
            "outage",
            "partial",
        )
        assert (result.returncode == 0) == recovered, (condition, result)
        assert ("ready" in result.stdout) == recovered
        assert [entry["call"]["name"] for entry in rows("call")] == ["read"]
        assert len(requests) == len(rows("request"))
        if condition != "persistent":
            assert len(requests) == (
                5 if condition == "outage" else 3 if recovered else 2
            )
        assert len(rows("usage")) == {
            "malformed": 3,
            "busy": 2,
            "outage": 2,
            "rate": 2,
            "enveloped": 2,
            "billed": 2,
            "billed_error": 2,
            "partial": 2,
            "budget": 2,
        }.get(condition, 1)
        assert rows("turn_outcome")[-1]["status"] == (
            "complete" if recovered else "interrupted"
        )
        if not recovered:
            request_id = rows("turn_outcome")[-1]["request"]
            assert request_id and f"/retry {request_id}" in result.stderr
        if condition in ("busy", "rate", "enveloped", "persistent", "outage"):
            assert requests[1] == requests[2]
            assert (
                rows("request")[1]["inference_id"] == rows("request")[2]["inference_id"]
            )
            assert rows("request")[2]["transport_attempt"] == 2
            attempts = rows("request")[1:]
            assert all(r == requests[1] for r in requests[2:])
            assert len({r["inference_id"] for r in attempts}) == 1
            assert [r["transport_attempt"] for r in attempts] == list(
                range(1, len(attempts) + 1)
            )
            if condition == "persistent":
                assert 4 <= len(attempts) <= 6
                assert "expected observation" in json.dumps(rows("checkpoint")[-1])
                assert rows("checkpoint")[-1]["complete"] is False
                assert rows("turn_outcome")[-1]["cause"] == "provider_unavailable"
            if condition == "outage":
                assert rows("supervision")[-1]["action"] == "recovered"
        if condition == "partial":
            assert len(rows("unpriced_request")) == 1
            assert "expected observation" in json.dumps(requests[2])
            assert "incomplete" in requests[2]["messages"][-1]["content"]
        if condition == "malformed":
            assert "invalid tool calls" in requests[2]["messages"][-1]["content"]
        if condition == "budget":
            assert "budget" in result.stderr
        if condition == "long_wait":
            assert "90 seconds" in result.stderr
        print(
            condition,
            "recovered" if recovered else "suspended",
            len(requests),
            "requests, one tool",
        )


if __name__ == "__main__":
    for case in (
        "partial",
        "billed_error",
        "outage",
        "busy",
        "rate",
        "enveloped",
        "malformed",
        "auth",
        "persistent",
        "long_wait",
        "budget",
        "billed",
    ):
        exercise(Path(sys.argv[1]).resolve(), case)
