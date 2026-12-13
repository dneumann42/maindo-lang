"""Exercise module reload and HTTP attachment to live owl processes."""

import http.client
import os
import re
from pathlib import Path
import select
import stat
import subprocess
import sys
import tempfile
import time


# The REPL prompts with >> , or with the selected module's name.
PROMPT = re.compile(rb"(?:>>|[A-Z][\w.]*>) $")


def response(process):
    output = bytearray()
    deadline = time.monotonic() + 30
    while not (match := PROMPT.search(output)):
        remaining = deadline - time.monotonic()
        if remaining <= 0 or not select.select([process.stdout], [], [], remaining)[0]:
            raise AssertionError(f"REPL prompt timed out: {output.decode()}")
        data = os.read(process.stdout.fileno(), 4096)
        if not data:
            raise AssertionError(f"REPL stopped unexpectedly: {output.decode()}")
        output.extend(data)
    return output[:match.start()].decode().strip()


def enter(process, line):
    process.stdin.write((line + "\n").encode())
    process.stdin.flush()
    return response(process)


def expect(process, line, expected):
    actual = enter(process, line)
    assert actual == expected, (line, expected, actual)


with tempfile.TemporaryDirectory(prefix="owl-reload-") as directory:
    folder = Path(directory)
    source = folder / "counter.owl"
    source.write_text("export [number]\nfun number { 41 }\n")
    (folder / "consumer.owl").write_text("import Counter\nfun old { (number) }\n")
    (folder / "operation.owl").write_text(
        'generic choose Object -> Int\nmethod choose x Object { 0 }\n'
        'fun dispatch-choice x Int -> Int { choose x }\n'
    )
    extension = folder / "extension.owl"
    extension.write_text("import Operation\nmethod choose x Int { 1 }\n")
    shape = folder / "shape.owl"
    shape.write_text("struct ShapeValue amount Int\nfun amount x ShapeValue -> Int { x.amount }\n")
    left = folder / "left.owl"
    right = folder / "right.owl"
    left.write_text("use Right\nfun left-value -> Int { (Right.right-value) }\n")
    right.write_text("use Left\nfun right-value -> Int { 11 }\n")
    with subprocess.Popen(
        [str(Path(sys.argv[1]).resolve()), "--repl"],
        cwd=folder,
        env={**os.environ, "OWL_CLANG": str(folder / "no-clang"),
             "OWL_RUN_CACHE": str(folder / "cache")},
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
            assert "counter.owl" in enter(process, "reload counter")
            expect(process, "(counter.number)", "41")
            source.write_text('export [number]\nfun number -> Int { "wrong type" }\n')
            assert "String" in enter(process, "reload Counter")
            expect(process, "(counter.number)", "41")
            source.write_text("export [renamed]\nvalue := 40\nvalue = 42\nfun renamed { value }\n")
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
            expect(process, "is (record [amount : 7]) ShapeValue", "true")
            expect(process, "== old-value (record [amount : 7])", "true")
            shape.write_text(
                "struct ShapeValue label String amount Int\n"
                "fun amount x ShapeValue -> Int { + x.amount 1 }\n"
            )
            expect(process, "reload Shape", "nothing")
            expect(process, "Shape.amount (ShapeValue \"new\" 7)", "8")
            # Saved function signatures keep the earlier class requirements.
            # Function values still call the current definition.
            expect(process, 'old-amount (ShapeValue "new" 7)', "8")
            expect(process, "old-amount old-value", "8")
            expect(process, "is old-value ShapeValue", "false")
            expect(process, 'is (record [amount : 7, label : "new"]) ShapeValue', "true")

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
                   'ir := ($repl-ir), and (contains-text ir "; owl <repl>:1:") '
                   '(contains-text ir "(* 3 4)")',
                   "true")
            assert enter(process, "(")
            expect(process, '== ($repl-ir) ""', "true")
            session_file = folder / "session setup.owl"
            session_file.write_text(
                'use owl.Text as tx\nloaded := tx.uppercase "ready"\n'
                "fun session-helper -> Int { 17 }\n"
            )
            expect(process, 'load-session "session setup.owl"', "nothing")
            expect(process, "loaded", "READY")
            expect(process, '(session-helper)', "17")
            expect(process, 'tx.uppercase "retained"', "RETAINED")
            assert "cannot open session source" in enter(process, 'load-session "missing.owl"')
            expect(process, "loaded", "READY")
            expect(process, "reset-session", "nothing")
            assert "unknown name: loaded" in enter(process, "loaded")
            assert "unknown name: tx" in enter(process, 'tx.uppercase "cleared"')
            assert "Enter owl code" in enter(process, "(help)")
            process.stdin.write(b"q\n")
            process.stdin.flush()
            assert process.wait(timeout=10) == 0
            assert not list(folder.rglob("*.so"))
        finally:
            if process.poll() is None:
                process.kill()


def http_eval(port, source, token=None):
    headers = {} if token is None else {"Authorization": f"Bearer {token}"}
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
    try:
        connection.request("POST", "/eval", body=source.encode(), headers=headers)
        reply = connection.getresponse()
        return reply.status, reply.read().decode().strip()
    finally:
        connection.close()


def exercise_http(program, folder, args, check):
    with subprocess.Popen(
        [program, *args],
        cwd=folder,
        env={**os.environ, "OWL_RUN_CACHE": str(folder / "cache")},
        umask=0,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    ) as process:
        try:
            banner = response(process)
            prefix = "HTTP REPL listening on 127.0.0.1:"
            port = int(next(line[len(prefix):] for line in banner.splitlines()
                            if line.startswith(prefix)))
            credentials = Path(f"/tmp/owl-repl-{os.geteuid()}") / f"{port}.authorization"
            assert str(credentials) not in banner
            assert stat.S_IMODE(credentials.parent.stat().st_mode) == 0o700
            assert stat.S_IMODE(credentials.stat().st_mode) == 0o600
            assert credentials.stat().st_uid == os.getuid()
            header = credentials.read_text()
            assert header.startswith("Authorization: Bearer ") and header.endswith("\n")
            token = header.removeprefix("Authorization: Bearer ").strip()
            assert len(token) == 64 and all(c in "0123456789abcdef" for c in token)
            assert token not in banner
            check(process, port, token)
            process.stdin.close()
            assert process.wait(timeout=10) == 0
            assert not credentials.exists()
            try:
                http_eval(port, "nothing")
            except ConnectionRefusedError:
                pass
            else:
                raise AssertionError("HTTP REPL accepted a request after program exit")
            return token
        finally:
            if process.poll() is None:
                process.kill()


def check_interactive_http(process, port, token):
    assert http_eval(port, "unauthorized := 1", token=None)[0] == 401
    assert http_eval(port, "unauthorized := 1", token="incorrect")[0] == 401
    assert http_eval(port, "unauthorized", token)[0] == 422
    assert http_eval(port, "fun twice x Int -> Int { * x 2 }", token) == (200, "nothing")
    expect(process, "twice 21", "42")
    expect(process, "local := 22", "nothing")
    assert http_eval(port, 'echo "hello"\ntwice local', token) == (200, "hello\n44")
    status, diagnostic = http_eval(port, "(read-line)", token)
    assert status == 422 and "terminal input is unavailable" in diagnostic
    assert http_eval(port, "(", token)[0] == 422
    assert http_eval(port, "twice 5", token) == (200, "10")


def check_program_http(process, port, token):
    expect(process, "", "0")
    assert http_eval(port, "counter = 42", token)[0] == 200
    expect(process, "", "42")
    assert http_eval(port, 'behavior = (lambda x String -> String { x })', token)[0] == 422
    status, body = http_eval(port, "behavior = (lambda x Number -> Number { * x 2 })", token)
    assert status == 200, body
    expect(process, "", "84")
    expect(process, "wait", "")
    assert http_eval(port, "counter = 3", token)[0] == 200
    assert response(process) == "6"
    assert http_eval(port, "reset-session", token) == (200, "nothing")
    assert http_eval(port, "@ counter", token) == (200, "3")


def check_connected_http(executable, folder, program, program_port):
    """A REPL started with --connect evaluates in the program and serves editors."""
    with subprocess.Popen(
        [executable, "--connect", str(program_port), "--repl-port", "0"],
        cwd=folder,
        env={**os.environ, "OWL_RUN_CACHE": str(folder / "cache")},
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    ) as repl:
        try:
            banner = response(repl)
            assert f"Evaluating in the program at 127.0.0.1:{program_port}" in banner, banner
            prefix = "HTTP REPL listening on 127.0.0.1:"
            port = int(next(line[len(prefix):] for line in banner.splitlines()
                            if line.startswith(prefix)))
            header = (Path(f"/tmp/owl-repl-{os.geteuid()}") / f"{port}.authorization").read_text()
            token = header.removeprefix("Authorization: Bearer ").strip()

            # Typed input runs in the program, which reads the reference.
            expect(repl, "counter = 7", "nothing")
            expect(program, "", "7")
            # References that hold strings and integers accept new literals.
            expect(repl, 'label = "total"', "nothing")
            expect(repl, "@ label", "total")
            # Editor input reaches the program through the REPL.
            assert http_eval(port, "counter = 5\n@ counter", token) == (200, "5")
            expect(program, "", "5")
            # Several directives in one input stay in effect.
            assert http_eval(port, "use owl.Text as tx\nuse owl.Core as cr", token) == (200, "nothing")
            assert http_eval(port, 'tx.uppercase "ok"', token) == (200, "OK")
            # Errors are reported without the program's own frames.
            status, diagnostic = http_eval(port, "missing-name", token)
            assert status == 422 and "unknown name: missing-name" in diagnostic, diagnostic
            assert "live.owl" not in diagnostic, diagnostic
            # A line holding only in-module selects the module for later input.
            expect(repl, "in-module Live", "Evaluating in Live; in-module alone returns to the REPL")
            expect(repl, "fun identity x Number -> Number { + x 100 }", "nothing")
            expect(program, "", "105")
            expect(repl, "in-module Missing", "no project module Missing; modules: Live")
            expect(repl, "fun identity x Number -> Number { x }", "nothing")
            expect(repl, "in-module", "Evaluating in the REPL")
            expect(program, "", "5")
            repl.stdin.close()
            assert repl.wait(timeout=10) == 0
        finally:
            if repl.poll() is None:
                repl.kill()

    # A REPL with no program behind its port reports the failure.
    with subprocess.Popen([executable, "--connect", "1"], cwd=folder, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as missing:
        try:
            response(missing)
            assert "cannot connect to the HTTP REPL on 127.0.0.1:1" in enter(missing, "1")
            missing.stdin.close()
            assert missing.wait(timeout=10) == 0
        finally:
            if missing.poll() is None:
                missing.kill()


def check_live_definitions(folder):
    """Definitions from a client replace a running program's own."""
    def check(process, port, token):
        expect(process, "", "n=1 d2 6")
        # Direct calls and saved function values both use the replacement definition.
        assert http_eval(port, 'in-module Main\nfun label n Number -> String { interpolate "N" n }',
                         token) == (200, "nothing")
        expect(process, "", "N1 d2 6")
        assert http_eval(port, "in-module Helper\nmethod area s Shape -> Int { + s.width s.height }",
                         token) == (200, "nothing")
        expect(process, "", "N1 d2 5")
        # Reloading runs the module again from its file, replacing its methods.
        (folder / "helper.owl").write_text(HELPER.replace('"d"', '"D"'))
        assert http_eval(port, "reload Helper", token) == (200, "nothing")
        expect(process, "", "N1 D2 6")
        # The running entry module accepts definitions but not a reload.
        status, message = http_eval(port, "reload Main", token)
        assert status == 422 and "still running" in message, message
        # Reloading an unchanged declaration preserves its field requirements.
        assert http_eval(port, "in-module Main\nshape := Shape 4 5", token) == (200, "nothing")
        expect(process, "", "N1 D2 20")
        status, message = http_eval(port, "in-module Main\nfun label n Number -> String { missing }", token)
        assert status == 422 and "unknown name: missing" in message, message
        expect(process, "", "N1 D2 20")
    exercise_http(executable, folder, ["--run", str(folder / "main.owl")], check)


HELPER = (
    "export [describe Shape area]\n"
    "struct Shape width Int height Int\n"
    "generic area Object -> Int\n"
    "method area s Shape -> Int { * s.width s.height }\n"
    'fun describe n Number -> String { interpolate "d" n }\n'
)


with tempfile.TemporaryDirectory(prefix="owl-live-") as directory:
    folder = Path(directory)
    executable = str(Path(sys.argv[1]).resolve())
    (folder / "helper.owl").write_text(HELPER)
    (folder / "main.owl").write_text(
        "use owl.ReplEval import [start-http-repl]\n"
        "use Helper import [describe Shape area]\n"
        'fun label n Number -> String { interpolate "n=" n }\n'
        "saved := label\n"
        "port := start-http-repl 0 (make-environment)\n"
        'echo "HTTP REPL listening on 127.0.0.1:" port\n'
        "shape := Shape 2 3\n"
        "while true {\n"
        '    line := read-line ">> "\n'
        "    when (== line nothing) { ^ nothing }\n"
        '    echo (saved 1) " " (describe 2) " " (area shape)\n'
        "}\n"
    )
    check_live_definitions(folder)


# Definitions evaluated in a module are staged until they are saved. Saving
# replaces each one in its file, keeps comments, and adds new ones at the end.
with tempfile.TemporaryDirectory(prefix="owl-staged-") as directory:
    folder = Path(directory)
    executable = str(Path(sys.argv[1]).resolve())
    (folder / "shapes.owl").write_text(
        "; Shapes\n"
        "fun area w Number h Number -> Number { * w h }\n"
        "\n"
        "; The default size.\n"
        "size := 3\n"
    )
    (folder / "main.owl").write_text(
        "use owl.ReplEdits import [StagedChange stage-input definition-text save-changes]\n"
        "staged (List StagedChange) := []\n"
        'staged = stage-input staged "Shapes" "fun area w Number h Number -> Number { + w h }\\nsize := 3"\n'
        'staged = stage-input staged "Shapes" "fun perimeter w Number h Number -> Number { * 2 (+ w h) }"\n'
        "echo (length staged)\n"
        'echo (definition-text "Shapes" "area" staged)\n'
        "echo (length (save-changes staged).remaining)\n"
    )
    result = subprocess.run([executable, "--run", "main.owl"], cwd=folder, capture_output=True,
                            text=True, timeout=300)
    assert result.stdout == "2\nfun area w Number h Number -> Number { + w h }\n0\n", result
    assert (folder / "shapes.owl").read_text() == (
        "; Shapes\n"
        "fun area w Number h Number -> Number { + w h }\n"
        "\n"
        "; The default size.\n"
        "size := 3\n"
        "\n"
        "fun perimeter w Number h Number -> Number { * 2 (+ w h) }\n"
    ), (folder / "shapes.owl").read_text()


with tempfile.TemporaryDirectory(prefix="owl-http-repl-") as directory:
    folder = Path(directory)
    executable = str(Path(sys.argv[1]).resolve())
    first_token = exercise_http(executable, folder, ["--repl", "--repl-port", "0"],
                                check_interactive_http)
    program = folder / "live.owl"
    program.write_text(
        'use owl.ReplEval import [start-http-repl]\n'
        'scope := (make-environment)\n'
        'counter := &+ 0\n'
        'fun identity x Number -> Number { x }\n'
        'behavior := &+ identity\n'
        'label := &+ "count"\n'
        'environment-define scope "counter" counter\n'
        'environment-define scope "behavior" behavior\n'
        'environment-define scope "label" label\n'
        'port := start-http-repl 0 scope\n'
        'echo "HTTP REPL listening on 127.0.0.1:" port\n'
        'while true {\n'
        '    line := read-line ">> "\n'
        '    when (== line nothing) { ^ nothing }\n'
        '    when (== line "wait") {\n'
        '        print ">> "\n'
        '        while (== (@ counter) 42) { (repl-poll) }\n'
        '    }\n'
        '    operation := @ behavior\n'
        '    echo (operation (@ counter))\n'
        '}\n'
    )
    second_token = exercise_http(executable, folder, ["--run", str(program)], check_program_http)
    assert first_token != second_token
    exercise_http(executable, folder, ["--run", str(program)],
                  lambda process, port, token: check_connected_http(executable, folder, process, port))


with tempfile.TemporaryDirectory(prefix="owl-module-browser-") as directory:
    folder = Path(directory)
    executable = str(Path(sys.argv[1]).resolve())
    (folder / "main.owl").write_text(
        'fun duck-view -> Int { 42 }\n'
        'while (not (== (read-line ">> ") nothing)) { nothing }\n'
    )
    (folder / 'extra"name.owl').write_text("fun extra-view -> Int { 7 }\n")
    (folder / "empty.owl").write_text("export []\n")
    client = folder / "client"
    client.mkdir()
    (client / "inspect.owl").write_text(
        "use owl.ReplEval import [connect-remote repl-modules repl-module-exports]\n"
        "connect-remote (check-type (number (argv).0) Int)\n"
        "for name (items (repl-modules)) {\n"
        "    exports := check-type (repl-module-exports name) (List (List String))\n"
        '    if (== name "Empty") { assert (== exports []), echo name } else {\n'
        "        assert (== (length exports.0) 2)\n"
        '        assert (contains-text exports.0.1 "Int")\n'
        '        echo name ":" exports.0.0\n'
        "    }\n"
        "}\n"
    )

    def check_module_browser(process, port, token):
        assert http_eval(port, "import Main", token) == (200, "nothing")
        result = subprocess.run(
            [executable, "--run", "inspect.owl", "--", str(port)], cwd=client,
            capture_output=True, text=True, timeout=60,
        )
        assert result.returncode == 0, result.stderr
        assert set(result.stdout.splitlines()) == {
            "Empty", 'Extra"name:extra-view', "Main:duck-view",
        }, result.stdout
        (folder / "session.owl").write_text("remote-loaded := 23\n")
        assert http_eval(port, 'load-session "session.owl"', token) == (200, "nothing")
        assert http_eval(port, "remote-loaded", token) == (200, "23")
        assert http_eval(port, "reset-session", token) == (200, "nothing")
        assert http_eval(port, "remote-loaded", token)[0] == 422
        assert http_eval(port, "in-module Main, (duck-view)", token) == (200, "42")

    exercise_http(executable, folder, ["--run", "--repl-port", "0", "main.owl"],
                  check_module_browser)
