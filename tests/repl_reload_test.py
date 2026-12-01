"""Exercise reload while the REPL process stays alive across source edits."""

import os
from pathlib import Path
import select
import subprocess
import sys
import tempfile
import time


def response(process):
    output = bytearray()
    deadline = time.monotonic() + 30
    while not output.endswith(b">> "):
        remaining = deadline - time.monotonic()
        if remaining <= 0 or not select.select([process.stdout], [], [], remaining)[0]:
            raise AssertionError(f"REPL prompt timed out: {output.decode()}")
        data = os.read(process.stdout.fileno(), 4096)
        if not data:
            raise AssertionError(f"REPL stopped unexpectedly: {output.decode()}")
        output.extend(data)
    return output[:-3].decode().strip()


def enter(process, line):
    process.stdin.write((line + "\n").encode())
    process.stdin.flush()
    return response(process)


def expect(process, line, expected):
    actual = enter(process, line)
    assert actual == expected, (line, expected, actual)


with tempfile.TemporaryDirectory(prefix="maindo-reload-") as directory:
    folder = Path(directory)
    source = folder / "counter.maindo"
    source.write_text("export [number]\nfun number { 41 }\n")
    (folder / "consumer.maindo").write_text("import Counter\nfun old { (number) }\n")
    (folder / "operation.maindo").write_text(
        'generic choose Object -> Int\nmethod choose x Object { 0 }\n'
        'fun dispatch-choice x Int -> Int { choose x }\n'
    )
    extension = folder / "extension.maindo"
    extension.write_text("import Operation\nmethod choose x Int { 1 }\n")
    nominal = folder / "shape.maindo"
    nominal.write_text("struct ShapeValue amount Int\nfun amount x ShapeValue -> Int { x.amount }\n")
    left = folder / "left.maindo"
    right = folder / "right.maindo"
    left.write_text("use Right\nfun left-value -> Int { (Right.right-value) }\n")
    right.write_text("use Left\nfun right-value -> Int { 11 }\n")
    with subprocess.Popen(
        [str(Path(sys.argv[1]).resolve()), "--repl"],
        cwd=folder,
        env={**os.environ, "MAINDO_CLANG": str(folder / "no-clang"),
             "MAINDO_RUN_CACHE": str(folder / "cache")},
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    ) as process:
        try:
            response(process)
            expect(process, 'eval "+ 20 22"', "42")
            expect(process, "use Counter as counter", "nothing")
            expect(process, "saved := counter.number", "nothing")
            expect(process, "fun compiled-before arg { (counter.number) }", "nothing")
            expect(process, "(counter.number)", "41")
            expect(process, "use Consumer", "nothing")
            expect(process, "(Consumer.old)", "41")
            source.write_text("export [number]\nfun number {\n")
            assert "counter.maindo" in enter(process, "reload counter")
            expect(process, "(counter.number)", "41")
            source.write_text('export [number]\nfun number -> Int { "wrong type" }\n')
            assert "String" in enter(process, "reload Counter")
            expect(process, "(counter.number)", "41")
            source.write_text("export [renamed]\nvalue := 40\nvalue @= 42\nfun renamed { value }\n")
            expect(process, "reload Counter", "nothing")
            expect(process, "(counter.renamed)", "42")
            assert "does not export number" in enter(process, "(counter.number)")
            expect(process, "(saved)", "41")
            expect(process, "compiled-before 0", "41")
            expect(process, "(Consumer.old)", "41")
            source.write_text(
                'export [renamed]\nfun renamed { 99 }\nfail "initializer failed"\n'
            )
            assert "initializer failed" in enter(process, "reload Counter")
            expect(process, "(counter.renamed)", "42")
            expect(process, "use Operation", "nothing")
            expect(process, "use Extension", "nothing")
            expect(process, "Operation.dispatch-choice 4", "1")
            extension.write_text("import Operation\nmethod choose x Int { 2 }\n")
            expect(process, "reload Extension", "nothing")
            expect(process, "Operation.dispatch-choice 4", "2")
            extension.write_text('import Operation\nmethod choose x Int { 9 }\nfail "extension failed"\n')
            assert "extension failed" in enter(process, "reload Extension")
            expect(process, "Operation.dispatch-choice 4", "2")
            extension.write_text("import Operation\n")
            expect(process, "reload Extension", "nothing")
            expect(process, "Operation.dispatch-choice 4", "0")

            expect(process, "use Shape import [ShapeValue]", "nothing")
            expect(process, "old-value := ShapeValue 7", "nothing")
            expect(process, "old-amount := Shape.amount", "nothing")
            nominal.write_text(
                "struct ShapeValue label String amount Int\n"
                "fun amount x ShapeValue -> Int { + x.amount 1 }\n"
            )
            expect(process, "reload Shape", "nothing")
            expect(process, "Shape.amount (ShapeValue \"new\" 7)", "8")
            expect(process, "old-amount old-value", "7")
            expect(process, "is old-value ShapeValue", "false")

            expect(process, "use Left", "nothing")
            expect(process, "(Left.left-value)", "11")
            left.write_text("use Right\nfun left-value -> Int { + (Right.right-value) 1 }\n")
            right.write_text("use Left\nfun right-value -> Int { 20 }\n")
            expect(process, "reload Left", "nothing")
            expect(process, "(Left.left-value)", "21")
            expect(process, "include Left", "nothing")
            expect(process, "(left-value)", "21")
            expect(process, "+ 19 (* 3 4)", "31")
            expect(process, "+ 19 (* 3 4)", "31")
            expect(process,
                   'ir := ($repl-ir), and (contains-text ir "; maindo <repl>:1:") '
                   '(contains-text ir "(* 3 4)")',
                   "true")
            assert enter(process, "(")
            expect(process, '== ($repl-ir) ""', "true")
            process.stdin.write(b"q\n")
            process.stdin.flush()
            assert process.wait(timeout=10) == 0
            assert not list(folder.rglob("*.so"))
        finally:
            if process.poll() is None:
                process.kill()
