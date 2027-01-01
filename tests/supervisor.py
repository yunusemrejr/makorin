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
            step = scripted.pop(0) if scripted else None
            if callable(step):
                step = step()
            if "Makorin output review" in request["messages"][0]["content"]:
                message["content"] = json.dumps(
                    {"verdict": "pass", "findings": "The saved paragraph matches."}
                )
            elif isinstance(step, tuple):
                name, args = step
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
            # Reworded searches must give way to the requested on-disk change.
            page = root / "index.html"
            page.write_text("<p>old</p>\n")
            scripted.extend(
                [("history", {"query": f"offer {n}"}) for n in range(17)]
                + [
                    ("shell", {"command": "printf lost > index.html"}),
                    ("shell", {"command": "cat index.html"}),
                    (
                        "edit",
                        {
                            "changes": [
                                {"path": "index.html", "before": "old", "after": "new"}
                            ],
                            "rationale": "Save the requested ranking",
                        },
                    ),
                    ("shell", {"command": "grep -qx '<p>new</p>' index.html"}),
                ]
            )
            saved, _, applied = run_turns(
                "Update the list in the HTML and reorder the entries\n/requirements"
            )
            assert not scripted and page.read_text() == "<p>new</p>\n"
            assert '"status": "verified"' in saved, saved

            def names(req):
                return {t["function"]["name"] for t in req["tools"]}

            assert {"edit", "history", "parallel"} <= names(applied[0])
            assert {"edit", "shell", "read"} <= names(applied[16])
            assert not {"history", "web_search", "parallel"} & names(applied[16])
            assert "not run" in applied[17]["messages"][-1]["content"]
            assert "discarded" in applied[18]["messages"][-1]["content"]
            assert "<p>old</p>" in applied[19]["messages"][-1]["content"]
            assert "history" in names(applied[20])
            print("Research redirected to a persistent HTML edit and saved-file check")
            helper = root / "fixture.txt"
            helper.write_text("one")
            check = (
                "shell",
                {
                    "command": "sh check.sh",
                    "checks": ["result.txt"],
                    "inputs": ["fixture.txt"],
                    "rationale": "Check the saved file",
                },
            )
            (root / "check.sh").write_text(
                "grep -qx fixed result.txt && test -s fixture.txt"
            )
            scripted.extend(
                [
                    (
                        "edit",
                        {
                            "changes": [
                                {
                                    "path": "result.txt",
                                    "before": "ready",
                                    "after": "fixed",
                                }
                            ],
                            "rationale": "Correct stored value",
                        },
                    ),
                    check,
                    lambda: helper.write_text("two"),
                    check,
                ]
            )
            saved, _, turns = run_turns("Fix result.txt\n/requirements\n/knowledge")
            assert len(turns) == 5 and not scripted, (
                "A changed test input did not reopen verification",
                len(turns),
            )
            assert "missing checks" in turns[3]["messages"][-1]["content"]
            assert "file changed or unavailable: fixture.txt" in saved
            assert '"status": "verified"' in saved
            print(
                "Same-length test input change reopened verification and required a fresh pass"
            )
            # Reuse the exact passing command. Both executions may write to
            # their disposable overlays. Neither may touch the host fixture.
            for verdict, script in (
                (
                    "distinguished",
                    "grep -qx new item.txt || { echo mismatch; exit 1; }",
                ),
                ("passes_both", "test -s item.txt"),
                ("inconclusive", "echo mismatch; grep -qx new item.txt"),
                (
                    "inconclusive",
                    "grep -qx new item.txt || { echo unrelated; exit 1; }",
                ),
            ):
                (root / "item.txt").write_text("old")
                (root / "check.sh").write_text("touch scratch\n" + script)
                scripted.extend(
                    [
                        (
                            "edit",
                            {
                                "changes": [
                                    {
                                        "path": "item.txt",
                                        "before": "old",
                                        "after": "new",
                                    }
                                ],
                                "rationale": "Correct item",
                            },
                        ),
                        (
                            "shell",
                            {
                                "command": "sh check.sh",
                                "checks": ["item.txt"],
                                "rationale": "Check item",
                            },
                        ),
                        ("contrast", {"path": "item.txt", "failure": "mismatch"}),
                    ]
                )
                start = len(calls)
                result_control = subprocess.run(
                    [binary],
                    cwd=root,
                    env=env,
                    text=True,
                    timeout=12,
                    input="Fix item.txt\n/why regression control\n/evidence\n/quit\n",
                    capture_output=True,
                )
                contrast = json.loads(calls[start + 3]["messages"][-1]["content"])
                assert contrast["verdict"] == verdict, contrast
                assert contrast["control_exit"] == (
                    0 if verdict == "passes_both" else 1
                )
                assert result_control.returncode == (
                    0 if verdict == "distinguished" else 2
                )
                assert not (root / "scratch").exists()
                assert (root / "item.txt").read_text() == "new"
                if verdict == "passes_both":
                    session_id = re.search(
                        r"makorin resume (mk-[a-f0-9]+)", result_control.stdout
                    )[1]
                    (root / "check.sh").write_text(
                        "grep -qx new item.txt || { echo mismatch; exit 1; }"
                    )
                    scripted.extend(
                        [
                            (
                                "shell",
                                {
                                    "command": "sh check.sh",
                                    "checks": ["item.txt"],
                                    "rationale": "Check item",
                                },
                            ),
                            ("contrast", {"path": "item.txt", "failure": "mismatch"}),
                        ]
                    )
                    retried, _, retry_calls = run_turns(
                        "/retry\n/why regression control", "resume", session_id
                    )
                    assert (
                        len(retry_calls) == 3
                        and '"verdict": "distinguished"' in retried
                    )
                    print(
                        "Retry reused the original edit only after a fresh positive check"
                    )
                print(
                    "Control",
                    verdict,
                    "baseline 0, pre-edit",
                    contrast["control_exit"],
                    "host preserved",
                )
            scripted.extend(
                [("read", {"path": "item.txt", "count": n}) for n in (1, 2, 3)]
            )
            # Different arguments, identical observed bytes.
            out, _, stagnant = run_turns("Inspect item.txt\n/why progress")
            assert len(stagnant) == 4
            assert "no new evidence" in stagnant[-1]["messages"][-1]["content"], (
                stagnant[-1]["messages"][-1]
            )
            assert '"rounds_without_new_evidence": 2' in out
            print(
                "Stalled reads prompted a change of approach without an extra inference"
            )
            (root / "check.sh").write_text("test -s fixture.txt")
            standalone = (
                "shell",
                {"command": "sh check.sh", "inputs": ["fixture.txt"]},
            )
            scripted.extend([standalone, lambda: helper.write_text("new"), standalone])
            output, _, standalone_turns = run_turns("Run tests\n/requirements")
            assert len(standalone_turns) == 4 and not scripted, len(standalone_turns)
            reminder = standalone_turns[2]["messages"][-1]["content"]
            assert "No passing check for R1 “Run tests”" in reminder, reminder
            assert '"status": "verified"' in output
            print("A standalone test also lost its receipt when the fixture changed")
            scripted.extend(
                [("shell", {"command": "sleep 8", "background": True, "timeout": 12})]
                + [("shell_job", {})] * 5
            )

            # The poll responses are model tool messages. Cancel once we have
            # seen all five so the test need not run for the full deadline.
            def stop_poll():
                rows = json.loads(calls[-1]["messages"][-1]["content"])
                assert len(rows) == 1 and rows[0]["status"] == "running"
                return ("shell_job", {"id": rows[0]["id"], "cancel": True})

            scripted.append(stop_poll)
            output, _, polled = run_turns("Observe a job\n/why progress")
            assert len(polled) >= 7 and not scripted
            assert "rounds_without_new_evidence" not in output
            assert "no new evidence" not in json.dumps(polled)
            print(
                "Five active job polls preserved the running job without stalled-work warnings"
            )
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
