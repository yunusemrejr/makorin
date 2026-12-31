#!/usr/bin/env python3
"""Exercise model selection persistence through isolated CLI processes and HTTP."""

import json
import re
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path


def exercise(binary, base):
    constitution = (
        (Path(__file__).resolve().parents[1] / "resources/Constitution.md")
        .read_text()
        .rstrip()
    )
    work = base / "work"
    work.mkdir()
    (work / "sample.txt").write_text("A small searchable fixture.\n")
    cfg = base / "config" / "makorin" / "config.json"
    cfg.parent.mkdir(parents=True)
    calls = []
    chat_receipts = []
    reasoning_receipts = []
    prior_assignments = []
    invalid_decision = False
    delegate_next = False

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            payload = {
                "data": [
                    {"id": "typesafe/jev-1.16", "endpoints": ["/api/v1/decisions"]}
                ]
            }
            encoded = json.dumps(payload).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(encoded)))
            self.end_headers()
            self.wfile.write(encoded)

        def do_POST(self):
            nonlocal delegate_next, invalid_decision
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            calls.append((self.path, body["model"]))
            model = body["model"]
            if self.path.endswith("/chat/completions"):
                reasoning_receipts.append((model, body.get("reasoning")))
                messages = body["messages"]
                prior_assignments.append(
                    any(
                        message.get("role") == "user"
                        and message.get("content") == "Preserve this prior assignment."
                        for message in messages
                    )
                )
                tools = {tool["function"]["name"] for tool in body.get("tools", [])}
                occurrences = sum(
                    str(message.get("content") or "").count(constitution)
                    for message in messages
                )
                chat_receipts.append(
                    (
                        model,
                        messages[0]["role"],
                        messages[0]["content"],
                        tools,
                        occurrences,
                    )
                )
            if self.path.endswith("/decisions"):
                payload = {
                    "answers": {
                        key: {
                            "type": "choice",
                            "choice": "low" if key == "effort" else "unknown",
                        }
                        for key in body["questions"]
                    }
                }
                if invalid_decision:
                    payload["answers"]["effort"]["choice"] = "invalid"
                    invalid_decision = False
                payload["usage"] = {
                    "input_tokens": 7,
                    "output_tokens": 1,
                    "cost": 0.001,
                }
            elif self.path.endswith("/embeddings"):
                payload = {
                    "data": [
                        {"index": i, "embedding": [1.0, 0.5, 0.25]}
                        for i, _ in enumerate(body["input"])
                    ]
                }
            else:
                message = {"role": "assistant", "content": "Fixture completed."}
                if model.endswith("review"):
                    message["content"] = json.dumps(
                        {"verdict": "pass", "findings": "No issue found."}
                    )
                elif model.endswith("main") and delegate_next:
                    delegate_next = False
                    message = {
                        "role": "assistant",
                        "content": None,
                        "tool_calls": [
                            {
                                "id": "fixture-read",
                                "type": "function",
                                "function": {
                                    "name": "read",
                                    "arguments": json.dumps({"path": "sample.txt"}),
                                },
                            },
                            {
                                "id": "fixture-delegation",
                                "type": "function",
                                "function": {
                                    "name": "parallel",
                                    "arguments": json.dumps(
                                        {"tasks": ["Inspect the fixture"]}
                                    ),
                                },
                            },
                        ],
                    }
                payload = {
                    "choices": [
                        {
                            "message": message,
                            "finish_reason": "tool_calls"
                            if "tool_calls" in message
                            else "stop",
                        }
                    ],
                    "usage": {"prompt_tokens": 10, "completion_tokens": 4},
                }
            encoded = json.dumps(payload).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(encoded)))
            self.end_headers()
            self.wfile.write(encoded)

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        config = {
            "model": "ollama/default-main",
            "effort": "auto",
            "live_models": False,
            "live_quota": False,
            "independent_review": True,
            "providers": {
                "ollama": {"base_url": f"http://127.0.0.1:{server.server_port}/v1"},
                "openrouter": {
                    "base_url": f"http://127.0.0.1:{server.server_port}/v1",
                    "api_key_env": "",
                },
            },
        }
        cfg.write_text(json.dumps(config))
        env = {
            "HOME": str(base),
            "PATH": "/usr/bin:/bin",
            "NO_COLOR": "1",
            "XDG_CONFIG_HOME": str(base / "config"),
            "XDG_STATE_HOME": str(base / "state"),
            "YUNUSBRIDGE_DIR": str(base / "bridge"),
        }

        def run(commands, *args, expected_returncode=0):
            start = len(calls)
            chat_start = len(chat_receipts)
            result = subprocess.run(
                [binary, *args],
                cwd=work,
                env=env,
                text=True,
                input=commands + "\n/session\n/quit\n",
                capture_output=True,
                timeout=25,
            )
            assert result.returncode == expected_returncode, (
                result.returncode,
                result.stdout,
                result.stderr,
            )
            match = re.search(r"makorin resume (mk-[a-f0-9]+)", result.stdout)
            assert match, result.stdout
            for model, role, system, tools, occurrences in chat_receipts[chat_start:]:
                assert role == "system" and system.startswith(constitution), model
                assert occurrences == 1, model
                if model.endswith("review"):
                    assert not tools, (model, tools)
                else:
                    assert "read" in tools, (model, tools)
                    if model.endswith("main"):
                        assert "parallel" in tools, (model, tools)
            return match.group(1), calls[start:], result.stdout + result.stderr

        choices = {
            "model": "main",
            "sub-model": "worker",
            "review-model": "review",
            "embedding-model": "embedding",
        }
        selections = "\n".join(
            f"/{role} ollama/saved-{model}" for role, model in choices.items()
        )
        selections += "\n/decision-model openrouter/typesafe/jev-1.16"
        original, _, _ = run(selections)
        # Older checkpoints may contain obsolete, duplicate or truncated rules.
        # Seed a completed checkpoint in a disposable session for each case.
        for old_rules in (
            ["obsolete system rules"],
            [constitution, constitution],
            [constitution[:100]],
        ):
            seed, _, _ = run("Original assignment for the restoration fixture")
            journal = next((base / "state").rglob(seed + ".jsonl"))
            rows = [json.loads(line) for line in journal.read_text().splitlines()]
            checkpoint = next(
                row for row in reversed(rows) if row["type"] == "checkpoint"
            )
            checkpoint["data"] = {
                "complete": True,
                "messages": (
                    [{"role": "system", "content": text} for text in old_rules]
                    + [
                        {"role": "user", "content": "Preserve this prior assignment."},
                        {"role": "assistant", "content": "Prior assignment noted."},
                    ]
                ),
            }
            with journal.open("a") as handle:
                handle.write(json.dumps(checkpoint) + "\n")
            start = len(prior_assignments)
            run("Continue the prior assignment", "resume", seed)
            assert any(prior_assignments[start:]), old_rules
            rows = [json.loads(line) for line in journal.read_text().splitlines()]
            restored = [row for row in rows if row["type"] == "rules_restored"]
            assert restored and restored[-1]["data"]["previous_system_messages"] == len(
                old_rules
            ), restored
        delegate_next = True
        fresh, requests, output = run("/goal Inspect the fixture\n/semantic fixture")
        seen = {(path.rsplit("/", 1)[-1], model) for path, model in requests}
        for model in ("main", "worker", "review"):
            assert ("completions", "saved-" + model) in seen, (model, requests, output)
        assert ("decisions", "typesafe/jev-1.16") in seen, (requests, output)
        assert ("embeddings", "saved-embedding") in seen, (requests, output)

        # Change all defaults in another fresh session; the old session must
        # retain the saved snapshot, while another fresh session sees the new choices.
        replacements = "\n".join(
            f"/{role} ollama/new-{model}" for role, model in choices.items()
        )
        replacements += "\n/decision-model openrouter/typesafe/jev-1.15"
        run(replacements)
        delegate_next = True
        _, requests, output = run(
            "/goal Inspect the fixture again\n/semantic second query",
            "resume",
            original,
        )
        models = {model for _, model in requests}
        for model in choices.values():
            assert "saved-" + model in models, (model, requests, output)
        assert ("/v1/decisions", "typesafe/jev-1.16") in requests, (requests, output)
        delegate_next = True
        _, requests, output = run("/goal Inspect a fresh fixture\n/semantic fixture")
        models = {model for _, model in requests}
        for model in choices.values():
            assert "new-" + model in models, (model, requests, output)

        assert ("/v1/decisions", "typesafe/jev-1.15") in requests, (requests, output)

        # A direct configuration edit overrides only that role. Other saved
        # selections remain in force in a new workspace as well.
        config["review_model"] = "ollama/config-review"
        cfg.write_text(json.dumps(config))
        other = base / "other-work"
        other.mkdir()
        (other / "sample.txt").write_text("Another searchable fixture.\n")
        previous_work, work = work, other
        delegate_next = True
        _, requests, output = run("/goal Inspect the other fixture\n/semantic fixture")
        models = {model for _, model in requests}
        assert "config-review" in models, (requests, output)
        for model in ("main", "worker", "embedding"):
            assert "new-" + model in models, (model, requests, output)
        assert ("/v1/decisions", "typesafe/jev-1.15") in requests, (requests, output)
        work = previous_work

        # An explicit off must persist too, rather than resurrecting a configured default.
        run(
            "/sub-model off\n/review-model off\n/decision-model off\n/embedding-model off"
        )
        _, requests, output = run(
            "A plain fixture question\n/sub-model\n/review-model\n/decision-model\n/embedding-model"
        )
        assert requests and all(model == "new-main" for _, model in requests), (
            requests,
            output,
        )
        for selection in (
            "Workers  inherit main",
            "Review  inherit main",
            "Decisions  off",
            "Embeddings  off",
        ):
            assert selection in output, output
        # Invalid data in one role cannot hide or clear other selections.
        defaults = base / "state/makorin/model-defaults.json"
        saved = json.loads(defaults.read_text())
        saved["sub_model"] = {"configured": ""}
        defaults.write_text(json.dumps(saved))
        _, requests, output = run("/models")
        assert not requests and "Workers     inherit main" in output, output
        assert "Main        ollama/new-main" in output, output
        run("/profile save baseline\n/model ollama/temporary\n/profile load baseline")
        _, requests, output = run("Use the loaded profile")
        assert requests and all(m == "new-main" for _, m in requests), (
            requests,
            output,
        )
        # Save an offline selection, then make the live catalog contradict it.
        run(
            "/decision-model openrouter/typesafe/jev-1.15\n/profile save absent\n"
            "/decision-model openrouter/typesafe/jev-1.16"
        )
        config["live_models"] = True
        cfg.write_text(json.dumps(config))
        _, _, output = run(
            "/models-refresh openrouter\n"
            "/decision-model openrouter/typesafe/jev-1.15\n"
            "/profile load absent\n/decision-model",
            expected_returncode=1,
        )
        assert (
            output.count(
                "Decision model is unavailable in the current OpenRouter inventory"
            )
            >= 2
        ), output
        assert "typesafe/jev-1.16" in output, output
        config["live_models"] = False
        cfg.write_text(json.dumps(config))
        # A malformed paid decision must fall back, while a later valid one
        # affects the next request. A manual effort must remain authoritative.
        run(
            "/model openrouter/deepseek/test-main\n/decision-model openrouter/typesafe/jev-1.16\n"
            "/sub-model off\n/review-model off"
        )
        invalid_decision = True
        start_reasoning = len(reasoning_receipts)
        session, requests, output = run(
            "First decision fixture\nSecond decision fixture"
        )
        relevant = [
            value
            for model, value in reasoning_receipts[start_reasoning:]
            if model == "deepseek/test-main"
        ]
        assert len(relevant) >= 2 and relevant[1] == {"effort": "low"}, (
            relevant,
            output,
        )
        assert sum(path.endswith("/decisions") for path, _ in requests) >= 2, requests
        journal = next((base / "state").rglob(session + ".jsonl"))
        events = [json.loads(line) for line in journal.read_text().splitlines()]
        assert (
            sum(
                1
                for event in events
                if event.get("type") == "usage"
                and event.get("data", {}).get("role") == "decision"
                and event["data"].get("usage", {}).get("cost") == 0.001
            )
            >= 2
        ), events
        start_reasoning = len(reasoning_receipts)
        config["effort"] = "high"
        cfg.write_text(json.dumps(config))
        _, requests, output = run("Manual effort fixture")
        assert not any(path.endswith("/decisions") for path, _ in requests), requests
        assert any(
            model == "deepseek/test-main" and value == {"effort": "high"}
            for model, value in reasoning_receipts[start_reasoning:]
        ), output
        config["effort"] = "auto"
        cfg.write_text(json.dumps(config))
        run("/model ollama/new-main\n/decision-model off")
        # Legacy persisted chat selections remain on disk but cannot route.
        saved = json.loads(defaults.read_text())
        saved["decision_model"] = {"configured": "", "selected": "ollama/legacy-chat"}
        defaults.write_text(json.dumps(saved))
        config_before = cfg.read_text()
        defaults_before = defaults.read_text()
        _, requests, output = run("A plain fixture question\n/models decision")
        assert "Saved decision model is incompatible" in output, output
        assert "Decisions   off" in output, output
        assert requests and all(model != "legacy-chat" for _, model in requests), (
            requests
        )
        assert (
            cfg.read_text() == config_before and defaults.read_text() == defaults_before
        )
        print(
            "Five model roles routed across fresh sessions, resume, off and profile load"
        )
    finally:
        server.shutdown()
        thread.join()
        server.server_close()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        exercise(str(Path(sys.argv[1]).resolve()), Path(temp))
