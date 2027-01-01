"""Trace parallel directive reads, a paused goal and restart through the CLI."""

import json
import shutil
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path


def exercise(binary, home):
    captured = []

    class Provider(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            req = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            captured.append(req)
            message = {"role": "assistant", "content": "Finished"}
            if len(captured) == 1:
                message["content"] = None
                message["tool_calls"] = [
                    {
                        "id": key,
                        "type": "function",
                        "function": {"name": "directive", "arguments": json.dumps(args)},
                    }
                    for key, args in [
                        ("list", {}), ("body", {"name": "build"}),
                        ("large", {"name": "reference"}),
                    ]
                ]
            elif len(captured) == 2:
                message["content"] = "BLOCKED: awaiting a decision"
            choice = {
                "message": message,
                "finish_reason": "tool_calls" if "tool_calls" in message else "stop",
            }
            body = json.dumps({
                "choices": [choice],
                "usage": {"prompt_tokens": 85, "completion_tokens": 12},
            }).encode()
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    project = home / "project"
    project.mkdir()
    (project / "AGENTS.md").write_text("Choose a skill before consulting directives.")
    cfg = home / "cfg/makorin"
    rules = cfg / "directives"
    rules.mkdir(parents=True)
    priorities = {}
    for source in (Path(__file__).resolve().parents[1] / "directives").glob("*.md"):
        body = source.read_text(encoding="utf-8")
        (rules / source.name).write_text(body, encoding="utf-8")
        priorities[source.name] = next(line.removeprefix("Priority: ") for line in body.splitlines()
                                       if line.startswith("Priority: "))
    assert len(priorities) == 18
    (rules / "reference.md").write_text("Scope: Long file.\n" + "A long line.\n" * 3000)
    rule = rules / "build.md"
    rule.write_text("Scope: Build instructions.\nRead the makefile before choosing a skill.")
    env = {
        "PATH": "/usr/bin:/bin",
        "HOME": str(home),
        "XDG_CONFIG_HOME": str(home / "cfg"),
        "XDG_STATE_HOME": str(home / "state"),
        "YUNUSBRIDGE_DIR": str(home / "bridge"),
    }

    def run(commands, *args):
        return subprocess.run(
            [binary, *args], input=commands + "\n/quit\n", text=True,
            capture_output=True, cwd=project, env=env, timeout=20,
        )

    with HTTPServer(("127.0.0.1", 0), Provider) as server:
        (cfg / "config.json").write_text(json.dumps({
            "model": "ollama/fixture", "live_models": False, "live_quota": False,
            "providers": {"ollama": {"base_url": f"http://127.0.0.1:{server.server_port}/v1"}},
        }))
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            goal = "Study " + "build context " * 62 + "and retain this last condition."
            paused = run("/goal " + goal)
            assert paused.returncode == 2 and "BLOCKED:" in paused.stdout, paused
            results = {
                m["tool_call_id"]: m["content"] for m in captured[1]["messages"]
                if m["role"] == "tool"
            }
            assert "build.md" in results["list"], results
            assert "Read the makefile" in results["body"], results
            assert "read_spill" in results["large"], results["large"][:300]
            journal, = (home / "state").rglob("mk-*.jsonl")
            rule.write_text("Scope: Revised build policy.\nRead the build log first.")
            resumed = run("/goal resume\n/retry list\n/goal clear\n/intelligence",
                          "resume", journal.stem)
            assert resumed.returncode == 0, resumed
            assert "No unfinished request" in resumed.stdout, resumed
            assert '"session": "standard"' in resumed.stdout, resumed
            assert "Revised build policy" in captured[2]["messages"][0]["content"]
            for request in captured:
                system = request["messages"][0]["content"]
                assert "most important first step" in system
                for name, priority in priorities.items():
                    assert name in system and priority in system, name
                assert system.index("Directives come first.") < system.index("Choose a skill")
            events = [json.loads(line) for line in journal.read_text().splitlines()]
            prompts = [e for e in events if e["type"] == "prompt"]
            assert len(prompts) == 2 and len({e["request_id"] for e in prompts}) == 1
            assert all(e["data"]["text"] == goal for e in prompts)
            reads = [e["data"]["name"] for e in events if e["type"] == "directive_read"]
            assert reads == ["build.md"], reads
            partial = [e["data"]["name"] for e in events if e["type"] == "directive_partial"]
            assert partial == ["reference.md"], partial
            assert captured[2]["messages"][-1]["content"].endswith(goal)
            assert len(list((home / "state").rglob("mk-*.jsonl"))) == 1
        finally:
            server.shutdown()
            thread.join(timeout=2)


def relocated(binary, home):
    """A copied executable has no share directory. It must still seed rules."""
    copy = home / "bin/makorin"
    copy.parent.mkdir()
    shutil.copy2(binary, copy)
    (home / "project").mkdir()
    env = {"PATH": "/usr/bin:/bin", "HOME": str(home),
           "YUNUSBRIDGE_DIR": str(home / "bridge")}
    source = Path(__file__).resolve().parents[1] / "directives"
    seeded = home / ".config/makorin/directives"

    def show():
        return subprocess.run([copy, "-p", "/directives"], text=True, cwd=home / "project",
                              capture_output=True, env=env, timeout=20)

    first = show()
    assert first.returncode == 0 and "Cannot restore" not in first.stdout, first
    for path in source.glob("*.md"):
        text = (seeded / path.name).read_text(encoding="utf-8")
        assert path.read_text(encoding="utf-8") in text, path.name
    (seeded / "harness.md").unlink()
    (seeded / "git.md").unlink()
    assert show().returncode == 0
    assert (seeded / "harness.md").read_text() == (source / "harness.md").read_text()
    assert not (seeded / "git.md").exists(), "a deleted personal directive came back"


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        exercise(Path(sys.argv[1]).resolve(), Path(directory))
    with tempfile.TemporaryDirectory() as directory:
        relocated(Path(sys.argv[1]).resolve(), Path(directory))
