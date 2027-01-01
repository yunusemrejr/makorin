"""Check Makorin's pinned terminal chrome and transcript in a real tmux pane."""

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


def exercise(binary, base):
    received = threading.Event()
    release = threading.Event()
    burst_received = threading.Event()
    burst_release = threading.Event()

    class Provider(http.server.BaseHTTPRequestHandler):
        def do_POST(self):
            request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            if self.path == "/v1/decisions":
                assert request["model"] == "typesafe/jev-1.16"
                assert "messages" not in request and "tools" not in request
                assert (
                    "effort" in request["questions"]
                    and "delegate" in request["questions"]
                )
                self.respond(
                    json.dumps(
                        {
                            "answers": {
                                "effort": {"type": "choice", "choice": "medium"},
                                "delegate": {"type": "choice", "choice": "no"},
                            },
                            "usage": {
                                "input_tokens": 3,
                                "output_tokens": 2,
                                "cost": 0.0001,
                            },
                        }
                    ).encode()
                )
                return
            assert self.path == "/v1/chat/completions", self.path
            is_burst = any(
                "Exercise transcript burst" in json.dumps(message)
                for message in request["messages"]
                if message["role"] == "user"
            )
            is_long = any(
                "Exercise long line" in json.dumps(message)
                for message in request["messages"]
                if message["role"] == "user"
            )
            if is_burst:
                burst_received.set()
                burst_release.wait(timeout=15)
                content = "\n".join(f"viewport-burst-{row:04}" for row in range(4300))
            elif is_long:
                content = (
                    "viewport-long-"
                    + ("a" * 4096)
                    + ("あ" * 400)
                    + " viewport-long-end"
                )
            else:
                received.set()
                release.wait(timeout=15)
                content = "Viewport reply after release"
            data = json.dumps(
                {
                    "choices": [
                        {
                            "message": {
                                "role": "assistant",
                                "content": content,
                            },
                            "finish_reason": "stop",
                        }
                    ],
                    "usage": {
                        "prompt_tokens": 16,
                        "completion_tokens": 8,
                        "cost": 0.01,
                    },
                }
            ).encode()
            self.respond(data)

        def respond(self, data):
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def log_message(self, *_):
            pass

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Provider)
    worker = threading.Thread(target=server.serve_forever, daemon=True)
    work = base / "work"
    work.mkdir()
    config = base / ".config/makorin/config.json"
    config.parent.mkdir(parents=True)
    config.write_text(
        json.dumps(
            {
                "model": "ollama/viewport-alpha",
                "live_models": False,
                "decision_model": "openrouter/typesafe/jev-1.16",
                "favorites": ["lmstudio/viewport-beta"],
                "effort": "auto",
                "live_quota": False,
                "providers": {
                    "openrouter": {
                        "base_url": f"http://127.0.0.1:{server.server_port}/v1",
                        "api_key_env": "",
                    },
                    "lmstudio": {
                        "base_url": f"http://127.0.0.1:{server.server_port}/v1"
                    },
                    "ollama": {"base_url": f"http://127.0.0.1:{server.server_port}/v1"},
                },
            }
        )
    )
    env = {
        "HOME": str(base),
        "LC_ALL": "C.UTF-8",
        "MAKORIN_REDUCED_MOTION": "1",
        "PATH": "/usr/bin:/bin",
        "YUNUSBRIDGE_DIR": str(base / "bridge"),
    }
    tmux_config = base / "tmux.conf"
    tmux_config.write_text("set -g history-limit 10000\n")
    socket = ["tmux", "-S", str(base / "sock"), "-f", str(tmux_config)]

    def tmux(*args):
        return subprocess.check_output(
            [*socket, *args],
            cwd=work,
            env=env,
            text=True,
            stderr=subprocess.PIPE,
            timeout=5,
        )

    def key(*keys):
        tmux("send-keys", *keys)

    def type_text(value):
        key("-l", "--", value)

    def submit(value):
        type_text(value)
        key("Enter")

    def screen(check, description):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            lines = tmux("capture-pane", "-p").splitlines()
            if check(lines):
                return lines
            time.sleep(0.04)
        raise AssertionError(f"{description}\n" + "\n".join(lines))

    def has(token, lines):
        return any(token in line for line in lines)

    def title(lines):
        return lines[0].startswith(r"  /\_/\  Makorin")

    def note_rows(lines):
        return re.findall(r"viewport-row-(\d\d)", "\n".join(lines))

    worker.start()
    try:
        tmux("new-session", "-d", "-x", "100", "-y", "20", shlex.quote(binary))
        screen(lambda p: title(p) and "Ctrl-D" in p[-1], "pinned idle rows")
        for row in range(1, 25):
            submit(f"/note viewport-row-{row:02}")
        live = screen(
            lambda p: "24" in note_rows(p) and "Ctrl-D" in p[-1],
            "latest note and idle footer",
        )
        key("PPage")
        older = screen(
            lambda p: (
                title(p)
                and "PgDn to live" in p[0]
                and "24" not in note_rows(p)
                and bool(note_rows(p))
            ),
            "Page Up changes only the transcript",
        )
        assert older[-1] == live[-1]
        older_top = note_rows(older)[0]
        tmux("resize-window", "-x", "43", "-y", "10")
        screen(
            lambda p: (
                len(p) == 10
                and title(p)
                and "Ctrl-D" in p[-1]
                and note_rows(p)
                and note_rows(p)[0] == older_top
            ),
            "narrow resize retains the transcript anchor",
        )
        tmux("resize-window", "-x", "100", "-y", "20")
        screen(
            lambda p: (
                len(p) == 20
                and title(p)
                and "PgDn to live" in p[0]
                and older_top in note_rows(p)
            ),
            "wide resize retains transcript position",
        )
        key("NPage", "NPage", "NPage")
        screen(
            lambda p: title(p) and "PgDn to live" not in p[0] and "24" in note_rows(p),
            "Page Down returns to the latest note",
        )

        native = tmux("capture-pane", "-p", "-S", "-200")
        assert "viewport-row-01" in native and "viewport-row-24" in native
        flags = (
            "#{alternate_on},#{mouse_any_flag},#{mouse_button_flag},#{mouse_all_flag}"
        )
        assert tmux("display-message", "-p", flags).strip() == "0,0,0,0"
        tmux("copy-mode", "-u")
        assert tmux("display-message", "-p", "#{pane_in_mode}").strip() == "1"
        key("-X", "history-top")
        key("-X", "search-forward", "viewport-row-01")
        key("-X", "start-of-line")
        key("-X", "begin-selection")
        key("-X", "end-of-line")
        key("-X", "copy-selection-and-cancel")
        assert tmux("show-buffer").strip() == "› /note viewport-row-01"

        submit("Wait for the viewport fixture")
        assert received.wait(timeout=5)
        screen(
            lambda p: title(p) and has("Turn running", p) and "Enter send" in p[-1],
            "active footer",
        )
        key("PPage")
        busy = screen(
            lambda p: (
                title(p)
                and "PgDn to live" in p[0]
                and has("Turn running", p)
                and bool(note_rows(p))
            ),
            "active transcript paging",
        )
        key("C-]")
        type_text("correction draft")
        screen(
            lambda p: (
                title(p)
                and has("Correction", p)
                and has("correction draft", p)
                and note_rows(p)[0] == note_rows(busy)[0]
            ),
            "steering editor preserves the transcript anchor",
        )
        key("Escape")
        screen(
            lambda p: not has("correction draft", p) and has("Follow-up", p),
            "steering draft discarded",
        )
        release.set()
        screen(
            lambda p: (
                title(p)
                and "PgDn to live" in p[0]
                and "Ctrl-D" in p[-1]
                and not has("Viewport reply after release", p)
            ),
            "reply arrives while the viewer stays anchored",
        )
        key("NPage", "NPage", "NPage")
        screen(
            lambda p: (
                title(p)
                and has("Viewport reply after release", p)
                and "Ctrl-D" in p[-1]
            ),
            "new answer retained and visible after returning to live",
        )
        submit("/model lmstudio/viewport-beta")
        screen(lambda p: has("Main  lmstudio/viewport-beta", p), "provider selection")
        submit("Second viewport request")
        ledger = screen(
            lambda p: (
                has("Decisions 4 / 2 calls", p)
                and has("$0.02020", p)
                and has("ollama/viewport-alpha $0.01000", p)
                and has("lmstudio/viewport-beta $0.01000", p)
                and has("openrouter/typesafe/jev-1.16 $0.00020", p)
                and "Ctrl-D" in p[-1]
            ),
            "cumulative model costs and structured decision counts",
        )
        print("\n".join(ledger))
        submit("/goal ")
        screen(
            lambda p: has("No active goal. Usage: /goal TASK", p),
            "empty /goal shows usage hint without calling provider",
        )
        submit("/why nonexistent_needle")
        screen(
            lambda p: has("No matches", p),
            "/why with unmatched query prints No matches",
        )
        key("PPage")
        screen(lambda p: "PgDn to live" in p[0], "scroll before quitting")
        tmux("set-option", "remain-on-exit", "on")
        submit("/quit")
        screen(
            lambda p: (
                has("Resume  makorin resume", p)
                and has("Viewport reply after release", p)
            ),
            "exit restores the latest transcript and resume command",
        )

        destination = subprocess.run(
            [binary],
            input="/note viewport destination session\n/quit\n",
            cwd=work,
            env=env,
            capture_output=True,
            text=True,
            check=True,
            timeout=5,
        )
        target = re.search(r"Resume  makorin resume (mk-[0-9a-f]+)", destination.stderr)
        assert target, destination.stderr
        # A dying session leader can drop unread PTY output. Hold the pane open
        # until tmux has drained the transcript archived on exit.
        tmux("respawn-pane", shlex.quote(binary) + "; sleep 1")
        screen(lambda p: title(p) and "Ctrl-D" in p[-1], "source session prompt")
        submit("/note viewport source session")
        submit("/help")
        screen(lambda p: "PgUp/PgDn transcript" in p[0], "source transcript overflows")
        key("PPage")
        screen(lambda p: "PgDn to live" in p[0], "source transcript pages up")
        submit("/resume " + target.group(1))
        screen(
            lambda p: (
                title(p)
                and "PgDn to live" not in p[0]
                and has(target.group(1), p)
                and not has("viewport source session", p)
                and "Ctrl-D" in p[-1]
            ),
            "session switch replaces the in-app transcript and its anchor",
        )
        key("Up")
        screen(
            lambda p: has("› /resume " + target.group(1), p),
            "workspace input history survives a session switch",
        )
        key("C-c")
        assert "viewport source session" in tmux("capture-pane", "-p", "-S", "-200")
        submit("Exercise long line")
        screen(
            lambda p: title(p) and has("viewport-long-end", p) and "Ctrl-D" in p[-1],
            "long single line with wide glyphs renders without hanging",
        )
        for cols, rows in ((36, 9), (120, 24), (100, 20)):
            tmux("resize-window", "-x", str(cols), "-y", str(rows))
        screen(
            lambda p: len(p) == 20 and title(p) and "Ctrl-D" in p[-1],
            "viewport intact after rapid resize transitions",
        )
        submit("/note after-long-resize")
        screen(
            lambda p: title(p) and has("after-long-resize", p) and "Ctrl-D" in p[-1],
            "responsive after long line and rapid resize transitions",
        )
        submit("/note before the transcript burst")
        submit("/help")
        screen(lambda p: "PgUp/PgDn transcript" in p[0], "baseline before the burst")
        submit("Exercise transcript burst")
        assert burst_received.wait(timeout=5)
        key("PPage")
        screen(
            lambda p: "PgDn to live" in p[0] and has("Turn running", p),
            "paged up while the burst is in flight",
        )
        burst_release.set()
        screen(
            lambda p: (
                title(p)
                and "PgDn to live" in p[0]
                and "Ctrl-D" in p[-1]
                and any(re.search(r"viewport-burst-02[01]\d", line) for line in p)
                and not has("viewport-burst-4299", p)
            ),
            "evicted anchor clamps to the oldest retained transcript rows",
        )
        archived = tmux("capture-pane", "-p", "-S", "-1000")
        for row in range(204):
            assert f"viewport-burst-{row:04}" in archived, row
        submit("/quit")
        screen(
            lambda p: (
                has("viewport-burst-4299", p) and has("Resume  makorin resume", p)
            ),
            "newest burst rows and resume command survive quitting while paged",
        )
        print(
            "Idle and active transcript, resize, native copy, session switch and burst passed"
        )
    finally:
        release.set()
        burst_release.set()
        subprocess.run(
            [*socket, "kill-server"],
            cwd=work,
            env=env,
            capture_output=True,
            check=False,
            timeout=5,
        )
        server.shutdown()
        server.server_close()
        worker.join(timeout=1)


if __name__ == "__main__":
    os.umask(0o077)
    with tempfile.TemporaryDirectory(prefix="makorin-viewport-") as temp:
        exercise(str(Path(sys.argv[1]).resolve()), Path(temp))
