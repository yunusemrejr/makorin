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
                ("--constitution", "Constitution.md"),
                ("--delivery-guide", "Delivery.md"),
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
                ("Delivery.md", "Q", 10),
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

            source = "bool goal(int n) { return n > 0; }\nbool output(int n) { return goal(n); }"
            result, inline = run(
                "Work offline. Refactor this C++20 snippet. Return the replacement "
                "source in your answer, without editing files.\n"
                "bool goal(int n) { return n > 0; }\n"
                "bool output(int n) { return n > 0; }",
                [
                    "```cpp\n"
                    + source
                    + " // Offline verification, receipt 123abc456def\n```",
                    json.dumps(
                        {
                            "verdict": "repair",
                            "pattern": "Q07",
                            "findings": "Remove the session receipt from the source comment.",
                        }
                    ),
                    "```cpp\n" + source + "\n```\n# Verification receipt 456def123abc",
                    json.dumps(
                        {
                            "verdict": "pass",
                            "findings": "Both functions use the same positive test.",
                        }
                    ),
                ],
            )
            assert result.returncode == 0 and source in result.stdout, (
                result.stdout,
                result.stderr,
            )
            assert len(inline) == 4 and "123abc456def" not in result.stdout
            first, last = [
                json.loads(call["messages"][-1]["content"]) for call in inline[1::2]
            ]
            assert "Q07" in first["candidates"] and "Q07" not in last["candidates"]
            assert not list(project.iterdir())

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
                "Write a landing page headline", [DRAFT, "not JSON", "still invalid"]
            )
            assert result.returncode == 2, (
                result.returncode,
                result.stdout,
                result.stderr,
            )
            assert len(malformed) == 3, malformed
            assert malformed[1]["messages"][0] == malformed[2]["messages"][0]
            assert malformed[1]["messages"][1] == malformed[2]["messages"][1]
            assert "malformed" in malformed[2]["messages"][-1]["content"]
            result, recovered = run(
                "Write a landing page headline",
                [CORRECTED, "not JSON", json.dumps(PASS)],
            )
            assert result.returncode == 0 and len(recovered) == 3, result.stdout
            assert CORRECTED in result.stdout and not recovered[2].get("tools")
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
            # Preserve the original artifact budget as the system prompt grows.
            # Measure the actual index and account for the 1/8 output reserve
            # and two input bytes per token used by this fixture's provider.
            policy = next(
                m["content"] for m in mixed[3]["messages"]
                if "Makorin output review." in m["content"]
            )
            index = policy[policy.index("Directives come first."):policy.index("Makorin output review.")]
            settings["providers"]["ollama"]["models"] = {
                "limited": {"context": 18000 + (4 * len(index.encode()) + 6) // 7}
            }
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

            result, short = run(
                "When does the dock open?",
                [
                    "Drafting note: check with dispatch. Dock opens at eight.",
                    json.dumps(
                        {
                            "verdict": "repair",
                            "pattern": "Q07",
                            "findings": "Remove the internal drafting note and qualify the time.",
                        }
                    ),
                    "The dock is expected to open at eight.",
                    json.dumps(
                        {"verdict": "pass", "findings": "The time is qualified."}
                    ),
                ],
            )
            assert result.returncode == 0 and "Drafting note" not in result.stdout
            assert (
                "Q07" in json.loads(short[1]["messages"][-1]["content"])["candidates"]
            )
            assert "expected to open" in result.stdout

            def save(path, before, after):
                return "edit", {
                    "changes": [{"path": path, "before": before, "after": after}],
                    "rationale": "Save the requested work",
                }

            def check(path, command):
                return "shell", {
                    "command": command,
                    "checks": [path],
                    "rationale": "Check the saved file",
                }

            # The request names no checks. Keep the estimate and real filter,
            # remove an editorial note and make the control keyboard-operable.
            header = (
                '<!doctype html><html lang="en"><meta charset="utf-8">'
                '<meta name="viewport" content="width=device-width, initial-scale=1">'
                "<title>Dock arrivals</title><style>"
                "body{font:1.125rem/1.5 'Liberation Sans Narrow',sans-serif;color:#102d3f;margin:2rem auto;padding:0 1rem;max-width:34rem}"
                ".pill,.badge{display:inline-block;border-radius:2rem;padding:.55rem 1rem;"
                "font:inherit;background:#e3f3ee;color:#064b43;border:1px solid #237467}"
                "ul{padding:0;list-style:none}li{font-variant-numeric:tabular-nums;border-top:1px solid #91b1ba;padding:.7rem 0}"
                "</style><main><h1>Dock arrivals</h1>"
            )
            rows = (
                '<ul id="arrivals" tabindex="-1" aria-label="Arrivals">'
                '<li>Berth 1 · Alba · 08:30</li><li id="other" hidden>Berth 2 · Mira · 09:15</li></ul>'
                "<p>Arrival times are estimates.</p></main></html>"
            )
            draft = (
                header + '<span class="badge">12 May</span> '
                '<div class="pill" role="button">Remove Berth 1 filter</div>'
                "<!-- Drafting note: confirm dates -->" + rows
            )
            page = (
                header + '<time datetime="2030-05-12">12 May</time> '
                '<button class="pill" onclick="document.getElementById(\'other\').hidden=false;'
                "document.getElementById('arrivals').focus();this.remove()\">Remove Berth 1 filter</button>"
                + rows
            )
            instructions = (
                "# Dock arrivals\n\nOpen index.html in a browser. No installation is needed. "
                "Tab to the filter and press Enter. Both berths should appear. "
                "Reload and repeat with Space.\n"
            )
            result, app = run(
                "Build an app for dock arrivals. Work offline.",
                [
                    save("index.html", "", draft),
                    check("index.html", "grep -q Alba index.html"),
                    "Saved the arrivals.",
                    json.dumps(
                        {
                            "verdict": "repair",
                            "pattern": "Q05",
                            "findings": "index.html date looks active and the filter ignores keys. Use time and button, remove the drafting note and document the keyboard check.",
                        }
                    ),
                    save("index.html", draft, page),
                    check("index.html", "grep -q '<button' index.html"),
                    save("README.md", "", instructions),
                    check("README.md", "grep -q 'index.html' README.md"),
                    "Open index.html to check the arrivals.",
                    json.dumps(
                        {
                            "verdict": "pass",
                            "findings": "The date is static and the estimate remains.",
                            "exceptions": {
                                "Q05": "The pill removes a filter via a native button."
                            },
                        }
                    ),
                ],
            )
            assert result.returncode == 0, (result.stdout, result.stderr)
            assert all(
                call["messages"][0]["content"].startswith(
                    (expected.parent / "Constitution.md").read_text()
                )
                for call in app
            )
            assert "Q01" in app[0]["messages"][0]["content"]
            assert all(t["function"]["name"] != "web_search" for t in app[0]["tools"])
            first = json.loads(app[3]["messages"][-1]["content"])
            last = json.loads(app[-1]["messages"][-1]["content"])
            assert {"Q01", "Q05", "Q07"} <= set(first["candidates"]), first[
                "candidates"
            ]
            assert last["candidates"] == ["Q05"], last["candidates"]
            assert "Both berths" in last["project_docs"]["README.md"]["excerpt"]
            assert (project / "index.html").read_text() == page
            assert (project / "README.md").read_text() == instructions

            duplicate = (
                "def invoice(q): return q * 7\n"
                "def preview(q): return q * 7\n"
                "class Wrapper:\n    def total(self, q): return invoice(q)\n"
            )
            shared = "def total(q):\n    return q * 7\n\ninvoice = preview = total\n"
            (project / "test_rate.py").write_text(
                "from rate import invoice, preview\nassert invoice(2) == preview(2) == 14\n"
            )
            command = "python3 test_rate.py"
            result, code = run(
                "Implement Python invoice and preview functions at seven per unit.",
                [
                    save("rate.py", "", duplicate),
                    check("rate.py", command),
                    "Saved both functions.",
                    json.dumps(
                        {
                            "verdict": "repair",
                            "pattern": "Q04",
                            "findings": "rate.py repeats the rate and has an unused wrapper. Share the calculation and retest both entry points.",
                        }
                    ),
                    save("rate.py", duplicate, shared),
                    check("rate.py", command),
                    "The price is seven per unit.",
                    json.dumps(
                        {
                            "verdict": "pass",
                            "findings": "Both entry points use the same rule.",
                        }
                    ),
                ],
            )
            assert result.returncode == 0, (result.stdout, result.stderr)
            assert "Q04" in code[4]["messages"][-1]["content"]
            assert (project / "rate.py").read_text() == shared
            subprocess.run(
                [
                    sys.executable,
                    "-B",
                    "-c",
                    "from rate import invoice,preview; assert invoice(3)==preview(3)==21",
                ],
                cwd=project,
                check=True,
                timeout=5,
            )

            # Verify JSX anti-slop detection, word-boundary guidance, and AGENTS.md/ARCHITECTURE.md.
            (project / "AGENTS.md").write_text("Project agent rules marker.\n")
            (project / "ARCHITECTURE.md").write_text("Layered architecture marker.\n")
            (project / "test_card.sh").write_text("grep -q Card Card.jsx\n")
            jsx = (
                'export function Card() { return <a href={\'#\'} '
                'className="badge" style={{borderRadius: 999, outline: "none"}}>Go</a>; }\n'
            )
            result, jsx_calls = run(
                "Review UI, CSS/HTML, refactor. Check browser MCP screenshot.",
                [
                    save("Card.jsx", "", jsx),
                    check("Card.jsx", "sh test_card.sh"),
                    "Saved Card.jsx",
                    json.dumps(
                        {
                            "verdict": "pass",
                            "findings": "Checked JSX card.",
                            "exceptions": {
                                "Q05": "Fixture",
                                "V01": "Fixture",
                                "A11": "Fixture",
                                "W47": "Fixture",
                            },
                        }
                    ),
                ],
            )
            assert result.returncode == 0, (result.stdout, result.stderr)
            jsx_sys = jsx_calls[0]["messages"][0]["content"]
            assert "V01" in jsx_sys and "E01" in jsx_sys and "H05" in jsx_sys, jsx_sys
            jsx_review = json.loads(jsx_calls[-1]["messages"][-1]["content"])
            assert {"Q05", "V01", "A11", "W47"} <= set(jsx_review["candidates"]), jsx_review
            assert "AGENTS.md" in jsx_review["project_docs"], jsx_review["project_docs"]
            assert "ARCHITECTURE.md" in jsx_review["project_docs"], jsx_review["project_docs"]

            print(
                "Offline output review: guide bytes, routing, repair, recheck, and malformed response verified"
            )
        finally:
            server.shutdown()
            thread.join()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        exercise(str(Path(sys.argv[1]).resolve()), Path(temp))
