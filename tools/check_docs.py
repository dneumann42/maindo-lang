"""Run each Maindo example in a fresh directory with optional fixture files."""

import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

EXAMPLE = re.compile(
    r"^(?:<!-- example: (?P<options>[^\n]+) -->\n)?"
    r"```maindo\n(?P<source>.*?)^```$",
    re.MULTILINE | re.DOTALL,
)


def check_article(compiler, article):
    content = article.read_text()
    fixtures = {}
    count = 0
    for match in EXAMPLE.finditer(content):
        options = json.loads(match["options"] or "{}")
        source = match["source"]
        if "fixture" in options:
            fixtures[options["fixture"]] = source
            continue

        line = content.count("\n", 0, match.start()) + 1
        with tempfile.TemporaryDirectory(prefix="maindo-docs-") as directory:
            directory = Path(directory)
            entry = directory / "main.maindo"
            entry.write_text(source)
            for name in options.get("files", []):
                (directory / name).write_text(fixtures[name])

            command = [compiler, "--run"]
            if options.get("no_eval"):
                command.append("--no-eval")
            command.extend([str(entry), "--", *options.get("args", [])])
            result = subprocess.run(
                command, cwd=directory, text=True, input=options.get("stdin", ""),
                capture_output=True, timeout=60, check=False,
            )

        error = options.get("error")
        passed = result.returncode == 0 if error is None else (
            result.returncode != 0 and error in result.stderr
        )
        expected_output = options.get("stdout")
        if expected_output is not None:
            passed &= result.stdout.removesuffix("\n") == expected_output
        if not passed:
            raise SystemExit(
                f"{article}:{line}: example failed (exit {result.returncode})\n"
                f"stdout: {result.stdout}\nstderr: {result.stderr}"
            )
        count += 1

    if not count:
        raise SystemExit(f"{article}: no runnable Maindo examples found")
    print(f"{article}: {count} examples passed")


if __name__ == "__main__":
    for path in sys.argv[2:]:
        check_article(sys.argv[1], Path(path))
