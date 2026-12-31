"""Read the rendered terminal cells, including after resizing a live picker."""

import json
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import time


def exercise(binary, base):
    work = base / "work"
    work.mkdir()
    cfg = base / ".config/makorin/config.json"
    cfg.parent.mkdir(parents=True)
    original = "openrouter/deepseek/deepseek-v4.1-flash-1214"
    config = {
        "model": original,
        "sub_model": "ollama/worker-original",
        "decision_model": "",
        "review_model": "ollama/sk-ABCD1234DEFG5678",
        "embedding_model": "ollama/embed",
        "live_models": False,
        "live_quota": False,
        "favorites": [
            "ollama/alpha",
            "ollama/alpine",
            "ollama/alpha-fast",
            "openrouter/qwen/qwen3-32b",
            "openrouter/ollama/alpha",
        ],
    }
    cfg.write_text(json.dumps(config))
    env = {
        "HOME": str(base),
        "PATH": "/usr/bin:/bin",
        "LC_ALL": "C.UTF-8",
        "YUNUSBRIDGE_DIR": str(base / "bridge"),
        "MAKORIN_REDUCED_MOTION": "1",
    }

    def tmux(*args):
        return subprocess.check_output(
            ["tmux", "-S", str(base / "sock"), "-f", "/dev/null", *args],
            timeout=5,
            text=True,
            env=env,
            cwd=work,
            stderr=subprocess.PIPE,
        )

    def keys(*args):
        tmux("send-keys", *args)

    def screen(*tokens):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            pane = tmux("capture-pane", "-p")
            if all(token in pane for token in tokens):
                return pane
            time.sleep(0.04)
        raise AssertionError((tokens, pane))

    try:
        tmux("new-session", "-d", "-x", "100", "-y", "24", shlex.quote(binary))
        screen("Ctrl-D", original)
        keys("first-line", "C-o", "second-line", "C-o", "last-line", "Up")
        screen("│ first-line", "› second-line", "│ last-line", "↑↓ lines")
        keys("Down", "C-c")
        assert "first-line" not in screen("Ctrl-D")
        keys("/models")
        roles = screen(
            "Model settings",
            "Main",
            "Workers",
            "ollama/worker-original",
            "Decisions",
            "off",
            "Embeddings",
            "ollama/embed",
            "Review",
            "ollama/[redacted]",
        )
        assert "ABCD1234" not in roles
        keys("Down", "Enter")
        screen("› /sub-model", "Workers", "ollama/worker-original")
        keys("alpine", "Enter")
        screen("Workers  ollama/alpine")
        keys("/model")
        screen("↑↓ then Enter to choose", "Space to filter")
        keys("Enter")
        screen("› /model", "Type to filter")
        keys("Left", "x")
        screen("› /modelx")
        keys("C-u", "C-k", "/model", "Enter", "C-d", "Left", "z")
        screen("› /modelz")
        keys("C-u", "C-k", "/model", "Enter", "/models")
        assert "/model /models" not in screen("› /models", "Model settings")
        keys("C-u", "/model qwen/qwen3")
        screen("› openrouter/qwen/qwen3-32b")
        keys("Tab")
        screen("› /model openrouter/qwen/qwen3-32b")
        keys("C-u", "/model ollama/alpha")
        assert "openrouter/ollama" not in screen(
            "› /model ollama/alpha", "› ollama/alpha"
        )
        keys("C-u", "/model", "Enter")
        tmux("resize-window", "-x", "43", "-y", "9")
        screen("Main model", "› openrouter/deepseek/", "deepseek-v4.1-flash-1214")
        keys("C-u", "/model", "Space", "ollama/", "Down", "Up")
        assert "ollama/embed" not in screen("› ollama/alpha")
        keys("Enter")
        screen("Main  ollama/alpha")
        keys("/model", "Space", "alpinezzz", "Enter", "BSpace", "BSpace", "BSpace")
        screen("› /model alpine", "› ollama/alpine")
        keys("Enter")
        screen("Main  ollama/alpine")
        tmux("resize-window", "-x", "100", "-y", "24")
        keys("/models", "Space", "worker", "Enter", "off", "Enter")
        screen("Workers  inherit main")
        keys("/models", "Enter")
        screen("Main        ollama/alpine", "Workers     inherit main")
        keys("C-u", "/compare ollama/does-not-exist")
        miss = screen("No matching model")
        assert "No matching subscription model" not in miss
        keys("C-u", "/quit", "Enter")
        deadline = time.monotonic() + 5
        while not list(base.glob(".local/state/makorin/*/mk-*.jsonl")):
            assert time.monotonic() < deadline
            time.sleep(0.04)
        (path,) = base.glob(".local/state/makorin/*/mk-*.jsonl")
        while time.monotonic() < deadline:
            if '"type":"stop"' in path.read_text():
                break
            time.sleep(0.04)
        events = [json.loads(line) for line in path.read_text().splitlines()]
        assert events[-1]["type"] == "stop"
        assert not any(e["type"] in {"failure", "prompt", "request"} for e in events)
        snapshots = [e["data"] for e in events if e["type"] == "models"]
        assert [s["model"] for s in snapshots] == [
            original,
            original,
            "ollama/alpha",
            "ollama/alpine",
            "ollama/alpine",
        ], snapshots
        assert snapshots[-1]["sub_model"] == ""
        assert json.loads(cfg.read_text()) == config
        print("Rendered role menu, narrow picker, scoped search and recovery passed")
    finally:
        try:
            tmux("kill-server")
        except subprocess.CalledProcessError as exc:
            err = (exc.stderr or "").strip()
            if "no server running" not in err and "No such file or directory" not in err:
                print(f"tmux kill-server failed: {err or exc}", file=sys.stderr)
        except subprocess.TimeoutExpired as exc:
            print(f"tmux kill-server timed out: {exc}", file=sys.stderr)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        exercise(str(Path(sys.argv[1]).resolve()), Path(tmp))
