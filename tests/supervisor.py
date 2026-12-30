"""Offline checks against the installed binary and a deliberately unreliable model."""

import json
import re
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer


def exercise(binary, directory):
    root = directory / "project"
    root.mkdir()
    subprocess.run(["git", "init", "-q", str(root)], check=True)
    source = root / "sample.txt"
    source.write_text("first version\n")
    calls = []
    scripted = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            calls.append(request)
            turn = len(calls)
            message = {"role": "assistant", "content": "Done"}
            if scripted:
                name, args = scripted.pop(0)
                message.update(
                    content=None,
                    tool_calls=[
                        {
                            "id": f"call-{turn}",
                            "type": "function",
                            "function": {"name": name, "arguments": json.dumps(args)},
                        }
                    ],
                )
            elif turn in (1, 3):
                message.update(
                    content=None,
                    tool_calls=[
                        {
                            "id": f"read-{turn}",
                            "type": "function",
                            "function": {
                                "name": "read",
                                "arguments": '{"path":"sample.txt"}',
                            },
                        }
                    ],
                )
            elif turn == 2:
                source.write_text("other version\n")
                message["content"] = "I saw the first version."
            elif turn == 4:
                message["content"] = "The file contains the other version."
            choice = {
                "message": message,
                "finish_reason": "tool_calls" if "tool_calls" in message else "stop",
            }
            body = json.dumps(
                {
                    "choices": [choice],
                    "usage": {
                        "prompt_tokens": 100,
                        "completion_tokens": 7,
                        "prompt_tokens_details": {"cached_tokens": 40},
                    },
                }
            ).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    with HTTPServer(("127.0.0.1", 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        config = directory / "cfg/makorin/config.json"
        config.parent.mkdir(parents=True)
        config.write_text(
            json.dumps(
                {
                    "model": "ollama/local-test",
                    "live_models": False,
                    "live_quota": False,
                    "providers": {
                        "ollama": {
                            "base_url": f"http://127.0.0.1:{server.server_port}/v1"
                        }
                    },
                }
            )
        )
        env = dict(
            HOME=str(directory),
            PATH="/usr/bin:/bin",
            NO_COLOR="1",
            XDG_CONFIG_HOME=str(directory / "cfg"),
            XDG_STATE_HOME=str(directory / "state"),
            YUNUSBRIDGE_DIR=str(directory / "bridge"),
        )
        commands = [
            "Inspect sample.txt and review git changes",
            "/requirements",
            "/why",
            "/retrieval",
            "/cache",
            "/knowledge",
            "/graph",
            "/learning",
            "Fix missing.cpp without changing sample.txt",
            "/requirements",
            "/health",
            "/quit",
        ]
        try:
            result = subprocess.run(
                [binary],
                cwd=root,
                env=env,
                text=True,
                input="\n".join(commands) + "\n",
                capture_output=True,
                timeout=30,
            )
            original_calls = calls.copy()

            def run_turns(text, *args):
                start = len(calls)
                result = subprocess.run(
                    [binary, *args],
                    cwd=root,
                    env=env,
                    text=True,
                    input=text + "\n/quit\n",
                    capture_output=True,
                    timeout=15,
                    check=True,
                )
                return result.stdout, result.stderr, calls[start:]

            out, _, goal = run_turns(
                "/goal Summarize the greeting\nAnother greeting\n/requirements"
            )
            session = re.search(r"makorin resume (mk-[a-f0-9]+)", out).group(1)
            _, _, resumed = run_turns("A final greeting", "resume", session)
            _, _, ordinary = run_turns("An ordinary greeting")
            assert (len(goal), len(resumed), len(ordinary)) == (4, 2, 1), (
                "goal review was lost or crossed session boundaries",
                len(goal),
                len(resumed),
                len(ordinary),
            )
            assert '"priority": "important"' in out
            for review in (goal[1], goal[3], resumed[1]):
                assert "Goal review" in review["messages"][-1]["content"]
            scripted.extend(
                [
                    (
                        "edit",
                        {
                            "changes": [
                                {"path": "result.txt", "before": "", "after": "ready"}
                            ],
                            "rationale": "Save the requested result",
                        },
                    ),
                    ("shell", {"command": "grep -qx ready result.txt"}),
                ]
            )
            saved, progress, edit = run_turns(
                "Create result.txt\n/why plan\n/why readback\n/requirements"
            )
            assert len(edit) == 3, "ordinary batch spent extra model requests"
            assert (root / "result.txt").read_text() == "ready"
            assert progress.index("plan  create result.txt") < progress.index(
                "1 file matched"
            )
            assert '"priority": "standard"' in saved and '"status": "verified"' in saved
            assert '"phase": "plan"' in saved and '"phase": "readback"' in saved
            receipt = json.loads(edit[1]["messages"][-1]["content"])
            assert receipt["readback"] == "matched"
            assert receipt["verification_required"] == {"result.txt": "existence"}
            calls[:] = original_calls
        finally:
            server.shutdown()
            thread.join()
    output = result.stdout
    if result.returncode != 2 or len(calls) != 6:
        raise AssertionError(
            (result.returncode, len(calls), output[-1800:], result.stderr[-400:])
        )
    assert "native/git" in calls[0]["messages"][-1]["content"]
    assert "first version" in calls[1]["messages"][-1]["content"]
    assert "Re-read sample.txt" in calls[2]["messages"][-1]["content"]
    assert "other version" in calls[3]["messages"][-1]["content"]
    assert "missing.cpp" in calls[5]["messages"][-1]["content"]
    for key in (
        '"status": "verified"',
        '"status": "blocked"',
        "file changed or unavailable",
        '"hit_percent": 40',
        '"estimated_shared_tokens"',
        "Unverified",
    ):
        assert key in output, (key, output[-1300:])
    assert (
        source.read_text() == "other version\n" and not (root / "missing.cpp").exists()
    )
    print(
        "Installed supervisor verified routing, stale reads, cache accounting, native batch review, no-work refusal and goal follow-ups across resume"
    )


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        exercise(str(Path(sys.argv[1]).resolve()), Path(temp))
