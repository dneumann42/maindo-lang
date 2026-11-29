"""Run each Maindo example in a fresh directory with optional fixture files."""

import json
import subprocess
import sys
import tempfile
from html.parser import HTMLParser
from pathlib import Path


class HandbookExamples(HTMLParser):
    """Collect the exact source and test metadata emitted for each example."""

    def __init__(self):
        super().__init__()
        self.chapters = {}
        self.chapter = None
        self.example = None

    def handle_starttag(self, tag, attrs):
        attributes = dict(attrs)
        if tag == "article":
            self.chapter = attributes["id"]
            self.chapters[self.chapter] = []
        if tag == "code" and "data-example" in attributes:
            self.example = (json.loads(attributes["data-example"]), [])

    def handle_data(self, data):
        if self.example is not None:
            self.example[1].append(data)

    def handle_endtag(self, tag):
        if tag == "code" and self.example is not None:
            options, source = self.example
            self.chapters[self.chapter].append((options, "".join(source)))
            self.example = None
        if tag == "article":
            self.chapter = None


def check_chapter(compiler, chapter, examples):
    fixtures = {}
    count = 0
    for number, (options, source) in enumerate(examples, start=1):
        if "fixture" in options:
            fixtures[options["fixture"]] = source
            continue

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
                f"{chapter}: example {number} failed (exit {result.returncode})\n"
                f"stdout: {result.stdout}\nstderr: {result.stderr}"
            )
        count += 1

    if count:
        print(f"{chapter}: {count} examples passed")
    return count


if __name__ == "__main__":
    parser = HandbookExamples()
    parser.feed(Path(sys.argv[2]).read_text(encoding="utf-8"))
    parser.close()
    count = sum(
        check_chapter(sys.argv[1], chapter, examples)
        for chapter, examples in parser.chapters.items()
    )
    if not count:
        raise SystemExit("No runnable Maindo examples found")
