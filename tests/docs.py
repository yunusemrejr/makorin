"""Check the repository's Markdown examples against a built Makorin, offline."""

import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
README = ROOT / "README.md"
DIRECTIVES_DIR = ROOT / "directives"
EXPECTED_DIRECTIVES = (
    "antislop.md",
    "browseruse.md",
    "cleancodebase.md",
    "codebaseisimportant.md",
    "computer.md",
    "computeruse.md",
    "engineering.md",
    "git.md",
    "harness.md",
    "linesofcode.md",
    "refactoring.md",
    "safeguards.md",
    "sessions.md",
    "skills.md",
    "subagents.md",
    "system-awareness.md",
    "websearch.md",
    "yuntools.md",
)
PRIVATE_MARKERS = (
    "172.31.",
    "yun-mini-swe-harness",
    "/home/yemre",
    "Ryzen 5 7530U",
    "winvm",
)


def check_privacy(pages):
    for page in pages:
        text = page.read_text(encoding="utf-8")
        for marker in PRIVATE_MARKERS:
            if marker in text:
                raise ValueError(f"{page}: contains private marker {marker!r}")


def check_directives():
    if not DIRECTIVES_DIR.is_dir():
        raise ValueError(f"Missing directives directory: {DIRECTIVES_DIR}")
    for name in EXPECTED_DIRECTIVES:
        path = DIRECTIVES_DIR / name
        if not path.is_file():
            raise ValueError(f"Missing expected directive: {path}")
        try:
            text = path.read_text(encoding="utf-8")
        except UnicodeDecodeError as error:
            raise ValueError(f"{path}: invalid UTF-8: {error}") from error
        if not text.strip():
            raise ValueError(f"{path}: directive file is empty")
        if len(re.findall(r"^Priority: [^\s].*$", text, re.M)) != 1:
            raise ValueError(f"{path}: expected one mandatory priority")
    return sorted(DIRECTIVES_DIR.glob("*.md"))


def check_pages():
    directive_pages = check_directives()
    doc_pages = [README, *sorted((ROOT / "docs").glob("*.md"))]
    check_privacy([*doc_pages, *directive_pages])
    for page in doc_pages:
        text = page.read_text(encoding="utf-8")
        for block in re.finditer(r"^```json\n(.*?)^```$", text, re.M | re.S):
            try:
                json.loads(block[1])
            except ValueError as error:
                raise ValueError(f"{page}: invalid JSON example: {error}") from error

        for link in re.findall(r"\]\(([^)]+)\)", text):
            if link.startswith(("https://", "http://")):
                continue
            path, _, anchor = link.partition("#")
            target = page.parent / path if path else page
            if not target.is_file():
                raise ValueError(f"{page}: broken link to {link}")
            if anchor and target.suffix == ".md":
                titles = re.findall(r"^#+ (.+)$", target.read_text(), re.M)
                if anchor not in {
                    re.sub(r"[^\w -]", "", t.lower()).replace(" ", "-") for t in titles
                }:
                    raise ValueError(f"{page}: missing heading for {link}")


def check_cli(binary):
    help_text = subprocess.check_output([binary, "--help"], text=True, timeout=5)
    commands = set(re.findall(r"^  (/[\w-]+)\s", help_text, re.M))
    readme = README.read_text()
    rows = [
        line.split("|")[1] for line in readme.splitlines() if line.startswith("| `/")
    ]
    documented = set(re.findall(r"`(/[\w-]+)\b", "\n".join(rows)))
    if not commands or commands != documented:
        raise ValueError(
            f"README command table: missing {sorted(commands - documented)}, "
            f"unknown {sorted(documented - commands)}"
        )

    # Use the actual example as input, with no access to the user's configuration.
    sample = re.search(r"^```text\n(/session\n.*?)^```$", readme, re.M | re.S)
    if not sample or sample[1].splitlines() != ["/session", "/retry list", "/quit"]:
        raise ValueError("README is missing the offline /session example")
    with tempfile.TemporaryDirectory() as home:
        work = Path(home) / "project"
        work.mkdir()
        env = {
            "HOME": home,
            "PATH": "/usr/bin:/bin",
            "NO_COLOR": "1",
            "YUNUSBRIDGE_DIR": home + "/bridge",
        }
        run = subprocess.run(
            [binary],
            input=sample[1],
            text=True,
            cwd=work,
            env=env,
            capture_output=True,
            timeout=10,
            check=True,
        )
        resume = re.search(r"^makorin resume (mk-[a-f0-9]+)$", run.stdout, re.M)
        if not resume or "No unfinished request" not in run.stdout:
            raise ValueError("Expected a resume command and an empty retry list")
        reopened = subprocess.check_output(
            [binary, "resume", resume[1]],
            cwd=work,
            env=env,
            stderr=subprocess.PIPE,
            input="/session\n/quit\n",
            text=True,
            timeout=10,
        )
        if resume[0] not in reopened.splitlines():
            raise ValueError("The documented command reopened a different session")


if __name__ == "__main__":
    check_pages()
    check_cli(Path(sys.argv[1]).resolve())
