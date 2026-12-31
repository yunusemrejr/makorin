"""Exercise output review through a local, scripted OpenAI-compatible provider."""

import json
import re
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
import subprocess
import sys
import tempfile
import threading


DRAFT = "Unlock potential"
CORRECTED = "Plan your next project in one place"
REPAIR = {
    "verdict": "repair",
    "pattern": "C03",
    "findings": "Headline promises no result. Name the action. Check the headline.",
}
PASS = {
    "verdict": "pass",
    "findings": "The headline names the concrete action and reader.",
}


def exercise(binary, directory):
    project = directory / "project"
    project.mkdir()
    calls = []
    responses = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            calls.append(request)
            # Unexpected calls get an explicit invalid response rather than hanging.
            content = responses.pop(0) if responses else "unexpected provider call"
            message = {"role": "assistant", "content": content}
            reason = "stop"
            if isinstance(content, tuple):
                tool, args = content
                message.update(
                    content=None,
                    tool_calls=[
                        {
                            "id": f"call-{len(calls)}",
                            "type": "function",
                            "function": {"name": tool, "arguments": json.dumps(args)},
                        }
                    ],
                )
                reason = "tool_calls"
            body = json.dumps(
                {
                    "choices": [{"message": message, "finish_reason": reason}],
                    "usage": {"prompt_tokens": 10, "completion_tokens": 10},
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
        try:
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
            env = {
                "HOME": str(directory),
                "PATH": "/usr/bin:/bin",
                "NO_COLOR": "1",
                "XDG_CONFIG_HOME": str(directory / "cfg"),
                "XDG_STATE_HOME": str(directory / "state"),
                "YUNUSBRIDGE_DIR": str(directory / "bridge"),
            }

            def run(prompt, scripted):
                calls.clear()
                responses[:] = scripted
                result = subprocess.run(
                    [binary, "-p", prompt],
                    cwd=project,
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=20,
                )
                assert not responses, (
                    "unconsumed responses",
                    responses,
                    result.stdout,
                    result.stderr,
                )
                return result, calls.copy()

            guide = subprocess.run(
                [binary, "--slop-guide"],
                cwd=project,
                env=env,
                capture_output=True,
                timeout=10,
                check=True,
            )
            expected = (
                Path(__file__).resolve().parents[1]
                / "resources/UI_UX_and_Copywriting_Slop.md"
            )
            assert guide.stdout == expected.read_bytes(), (
                "installed guide differs from source bytes"
            )

            for option, filename in [
                ("--engineering-guide", "Software_Engineering.md"),
                ("--harness-guide", "Harness_Awareness.md"),
            ]:
                assert (
                    subprocess.check_output(
                        [binary, option], cwd=project, env=env, timeout=5
                    )
                    == (expected.parent / filename).read_bytes()
                )
            for name, families, count in [
                (expected.name, "VWPDACTR", 50),
                ("Harness_Awareness.md", "H", 30),
                ("Software_Engineering.md", "E", 62),
            ]:
                rows = re.findall(
                    r"^\| \*\*([A-Z]\d{2})\*\* ",
                    (expected.parent / name).read_text(),
                    re.M,
                )
                assert rows == [
                    f"{area}{n:02}" for area in families for n in range(1, count + 1)
                ], name

            result, ordinary = run(
                "Explain what a backend queue does",
                ["A queue holds work for a worker."],
            )
            assert result.returncode == 0, (result.stdout, result.stderr)
            assert len(ordinary) == 1, ordinary
            assert "A queue holds work for a worker." in result.stdout

            result, reviewed = run(
                "Write a landing page headline",
                [DRAFT, json.dumps(REPAIR), CORRECTED, json.dumps(PASS)],
            )
            assert result.returncode == 0, (result.stdout, result.stderr)
            assert len(reviewed) == 4, reviewed
            for review, draft in ((reviewed[1], DRAFT), (reviewed[3], CORRECTED)):
                messages = review["messages"]
                assert any(
                    m.get("role") == "system"
                    and "Makorin output review" in m.get("content", "")
                    for m in messages
                ), messages
                assert any(
                    m.get("role") == "user" and draft in m.get("content", "")
                    for m in messages
                ), messages
                assert not review.get("tools"), review
            assert any(
                m.get("role") == "user" and "C03" in m.get("content", "")
                for m in reviewed[1]["messages"]
            ), reviewed[1]
            assert CORRECTED in result.stdout, result.stdout

            # A reviewer may put the pattern in prose instead of its own field.
            for findings in ("Pattern: C03 — name the action.", "Name the action."):
                result, repaired = run(
                    "Write a landing page headline",
                    [
                        DRAFT,
                        json.dumps({"verdict": "repair", "findings": findings}),
                        CORRECTED,
                        json.dumps(PASS),
                    ],
                )
                assert result.returncode == 0 and len(repaired) == 4, result.stdout
                assert findings in repaired[2]["messages"][-1]["content"]
                assert (
                    CORRECTED in result.stdout and "json.exception" not in result.stdout
                )

            result, repeated = run(
                "Write a headline", [DRAFT, json.dumps(REPAIR), DRAFT]
            )
            assert (
                result.returncode == 2 and len(repeated) == 3 and "C03" in result.stdout
            ), result.stdout
            result, exception = run(
                "Write a copywriting lesson",
                [
                    "Avoid the empty claim ‘Unlock potential’.",
                    json.dumps(
                        {
                            **PASS,
                            "exceptions": {
                                "C03": "The lesson quotes the wording as a bad example."
                            },
                        }
                    ),
                ],
            )
            assert result.returncode == 0 and len(exception) == 2, result.stdout

            result, malformed = run(
                "Write a landing page headline", [DRAFT, "not JSON"]
            )
            assert result.returncode == 2, (
                result.returncode,
                result.stdout,
                result.stderr,
            )
            assert len(malformed) == 2, malformed
            result, silent = run("Write a headline", [DRAFT, json.dumps(PASS)])
            assert (
                result.returncode == 2
                and "C03" in result.stdout
                and DRAFT not in result.stdout.split("Model draft:")[-1]
            ), result.stdout

            result, harness = run(
                "Explain how to use Yun tools",
                [
                    "Check whether the project history resolves the question.",
                    json.dumps(
                        {
                            "verdict": "pass",
                            "findings": "The history lookup has a purpose.",
                        }
                    ),
                ],
            )
            assert result.returncode == 0 and len(harness) == 2, (
                result.stdout,
                result.stderr,
            )
            packet = json.loads(harness[-1]["messages"][-1]["content"])
            assert (
                "H06" in packet["patterns"]
                and "H25" in packet["patterns"]
                and "receipts" in packet
            )

            result, eng = run(
                "Show a Python example that doubles a number in chat",
                [
                    "```python\ndef double(x): return 2*x\n```",
                    json.dumps(
                        {
                            "verdict": "repair",
                            "pattern": "E32",
                            "findings": "Specify the numeric input type.",
                        }
                    ),
                    "```python\ndef double(x: int) -> int: return 2*x\n```",
                    json.dumps(
                        {
                            "verdict": "pass",
                            "findings": "Input and result types documented.",
                        }
                    ),
                ],
            )
            assert result.returncode == 0 and len(eng) == 4, (
                result.stdout,
                result.stderr,
            )
            assert (
                "E26" in eng[1]["messages"][-1]["content"]
                and "E32" in eng[2]["messages"][-1]["content"]
            )

            assert all(
                f"E{n}" in eng[1]["messages"][-1]["content"] for n in range(41, 63)
            )

            result, lookup = run(
                "Read the engineering rule",
                [("quality_guide", {"id": "E61"}), "Avoid hasty abstractions."],
            )
            assert (
                result.returncode == 0
                and "Avoid Hasty Abstractions" in lookup[1]["messages"][-1]["content"]
            ), result.stdout

            (project / "notice.html").write_text(
                "<p>Unrelated previous line</p>\n<h1>Old</h1>\n"
            )

            def edit(before, after):
                return (
                    "edit",
                    {
                        "changes": [
                            {"path": "notice.html", "before": before, "after": after}
                        ],
                        "rationale": "Change the notice",
                    },
                )

            def verify(word):
                return (
                    "shell",
                    {
                        "command": f"grep -q {word} notice.html",
                        "checks": ["notice.html"],
                        "rationale": "Check the saved notice",
                    },
                )

            result, mixed = run(
                "Update the service result",
                [
                    edit("Old", DRAFT),
                    verify("Unlock"),
                    "Saved.",
                    json.dumps(REPAIR),
                    edit(DRAFT, "Orders shipped"),
                    verify("Orders"),
                    "Corrected.",
                    json.dumps(PASS),
                ],
            )
            assert result.returncode == 0 and len(mixed) == 8, (
                result.stdout,
                result.stderr,
            )
            first = json.loads(mixed[3]["messages"][-1]["content"])
            last = json.loads(mixed[7]["messages"][-1]["content"])
            assert "C03" in first["candidates"] and "C03" not in last["candidates"]
            assert "Unrelated previous line" not in first["outputs"]["notice.html"]
            assert (
                "Orders shipped" in last["outputs"]["notice.html"]
                and "Orders shipped" in (project / "notice.html").read_text()
            )

            # Both artifacts fit individually in the reviewer's smaller
            # window. Reject a pass if the second file wasn't reviewed.
            previous = config.read_text()
            settings = json.loads(previous)
            settings["review_model"] = "ollama/limited"
            settings["providers"]["ollama"]["models"] = {"limited": {"context": 18000}}
            config.write_text(json.dumps(settings))
            for blocked in (False, True):
                paths = [f"notice-{int(blocked)}-{i}.html" for i in range(2)]
                contents = [f"<p>notice{i} " + "a" * 14500 + "</p>" for i in range(2)]
                edits = [
                    {"path": path, "before": "", "after": body}
                    for path, body in zip(paths, contents)
                ]
                second = (
                    {"verdict": "blocked", "findings": "Unconfirmed notice"}
                    if blocked
                    else PASS
                )
                result, parts = run(
                    "Update the service notices",
                    [
                        (
                            "edit",
                            {
                                "changes": edits,
                                "rationale": "Save both service notices",
                            },
                        ),
                        *[
                            (
                                "shell",
                                {
                                    "command": f"grep -q notice{i} {path}",
                                    "checks": [path],
                                    "rationale": "Check each saved notice",
                                },
                            )
                            for i, path in enumerate(paths)
                        ],
                        "Saved.",
                        json.dumps(PASS),
                        json.dumps(second),
                        *(["Saved."] if blocked else []),
                    ],
                )
                assert result.returncode == (2 if blocked else 0), (
                    result.stdout,
                    result.stderr,
                )
                assert len(parts) == (7 if blocked else 6)
                if blocked:
                    assert "Unconfirmed notice" in parts[6]["messages"][-1]["content"]
                    assert "Previously rejected output was unchanged" in result.stdout
                for path, body, packet in zip(paths, contents, parts[4:6]):
                    assert packet["model"] == "limited" and not packet.get("tools")
                    outputs = json.loads(packet["messages"][-1]["content"])["outputs"]
                    assert list(outputs) == [path] and body in outputs[path]
                if blocked:
                    assert "Unconfirmed notice" in result.stdout
            config.write_text(previous)

            result, css = run(
                "Write CSS for the button",
                [
                    "button:focus { outline: none; background: linear-gradient(red,blue); }",
                    json.dumps(
                        {
                            "verdict": "blocked",
                            "findings": "Focus indication is missing.",
                        }
                    ),
                    "button:focus { outline: 2px solid currentColor; }",
                    json.dumps(
                        {"verdict": "pass", "findings": "Focus has a visible outline."}
                    ),
                ],
            )
            assert result.returncode == 0 and len(css) == 4, (
                result.stdout,
                result.stderr,
                len(css),
            )
            assert {"A11", "V21"} <= set(
                json.loads(css[1]["messages"][-1]["content"])["candidates"]
            )
            assert "Focus indication is missing" in css[2]["messages"][-1]["content"]
            assert "outline: 2px solid" in result.stdout
            assert "outline: none" not in result.stdout
            print(
                "Offline output review: guide bytes, routing, repair, recheck, and malformed response verified"
            )
        finally:
            server.shutdown()
            thread.join()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        exercise(str(Path(sys.argv[1]).resolve()), Path(temp))
