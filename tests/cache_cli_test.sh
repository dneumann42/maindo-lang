#!/bin/sh
# Cache trust and location: compiled command objects are executed by the
# compiler, so only caches private to the user may be read or written.
set -eu

maindo=$1
fixture=$(mktemp -d)
trap 'chmod -R u+w "$fixture"; rm -rf "$fixture"' EXIT
export XDG_CACHE_HOME="$fixture/xdg"

write_project() {
    mkdir -p "$1"
    printf 'export [mk]\ncommand mk { `42 }\n' > "$1/macros.maindo"
    printf 'import Macros\necho (mk)\n' > "$1/main.maindo"
}

# The project cache follows the source, not the current directory.
write_project "$fixture/project"
mkdir "$fixture/project/.git" "$fixture/elsewhere"
cd "$fixture/elsewhere"
[ "$("$maindo" -r --no-eval "$fixture/project/main.maindo")" = 42 ]
[ ! -e "$fixture/elsewhere/.maindocache" ]
set -- "$fixture/project/.maindocache/commands"/*.o
[ -f "$1" ]
[ "$(stat -c %a "$fixture/project/.maindocache")" = 700 ]
[ "$(stat -c %a "$1")" = 600 ]
# A cached object is reused.
[ "$("$maindo" -r --no-eval "$fixture/project/main.maindo")" = 42 ]

# A cache writable by others is ignored, with one warning, and nothing in it
# is replaced.
chmod 777 "$fixture/project/.maindocache"
"$maindo" -r --no-eval "$fixture/project/main.maindo" > "$fixture/output" 2> "$fixture/error"
[ "$(cat "$fixture/output")" = 42 ]
[ "$(grep -c 'not private' "$fixture/error")" -eq 1 ]
set -- "$fixture/xdg/maindo/projects"/project-*
[ -d "$1" ]
chmod 700 "$fixture/project/.maindocache"

# Plant the object of a different command under the name the compiler looks
# for. A private object is trusted; one that others could write is not.
object=$(ls "$fixture/project/.maindocache/commands"/*.o)
printf 'export [mk]\ncommand mk { `99 }\n' > "$fixture/project/macros.maindo"
[ "$("$maindo" -r --no-eval "$fixture/project/main.maindo")" = 99 ]
planted=$(ls "$fixture/project/.maindocache/commands"/*.o)
cp "$planted" "$fixture/planted.o"
printf 'export [mk]\ncommand mk { `42 }\n' > "$fixture/project/macros.maindo"
cp "$fixture/planted.o" "$object"
chmod 600 "$object"
[ "$("$maindo" -r --no-eval "$fixture/project/main.maindo")" = 99 ]
cp "$fixture/planted.o" "$object"
chmod 666 "$object"
[ "$("$maindo" -r --no-eval "$fixture/project/main.maindo" 2> /dev/null)" = 42 ]
# A symlinked object is not followed.
object=$(ls "$fixture/project/.maindocache/commands"/*.o)
rm "$object"
ln -s "$fixture/elsewhere/missing.o" "$object"
[ "$("$maindo" -r --no-eval "$fixture/project/main.maindo" 2> /dev/null)" = 42 ]
rm "$object"

# Without a project root the cache is in the user's cache, never in the
# current or source directory.
write_project "$fixture/loose"
cd "$fixture/loose"
[ "$("$maindo" -r --no-eval main.maindo)" = 42 ]
[ ! -e "$fixture/loose/.maindocache" ]
[ "$(stat -c %a "$fixture/xdg/maindo")" = 700 ]

# Read-only projects build and run through the user's cache.
write_project "$fixture/readonly"
mkdir "$fixture/readonly/.git"
chmod 555 "$fixture/readonly"
cd "$fixture"
"$maindo" --build --no-eval -o "$fixture/readonly-program" "$fixture/readonly/main.maindo"
[ "$("$fixture/readonly-program")" = 42 ]
[ "$("$maindo" -r --no-eval "$fixture/readonly/main.maindo")" = 42 ]
[ ! -e "$fixture/readonly/.maindocache" ]
chmod 755 "$fixture/readonly"

# Idle connections to the HTTP REPL do not delay an authorized request, even
# while new idle connections keep arriving.
python3 - "$maindo" <<'PYTHON'
import os, re, select, socket, subprocess, sys, threading, time

process = subprocess.Popen([sys.argv[1], "--repl", "--repl-port", "0"], stdin=subprocess.PIPE,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
try:
    banner = b""
    deadline = time.monotonic() + 30
    while not re.search(rb"listening on 127\.0\.0\.1:(\d+)", banner) or not banner.endswith(b"> "):
        assert select.select([process.stdout], [], [], deadline - time.monotonic())[0], banner
        banner += os.read(process.stdout.fileno(), 4096)
    port = int(re.search(rb"listening on 127\.0\.0\.1:(\d+)", banner).group(1))
    with open(f"/tmp/maindo-repl-{os.geteuid()}/{port}.authorization") as credentials:
        token = credentials.read().split("Bearer ")[1].strip()

    def evaluate(source):
        body = source.encode()
        connection = socket.create_connection(("127.0.0.1", port), timeout=10)
        connection.sendall(b"POST /eval HTTP/1.1\r\nAuthorization: Bearer " + token.encode() +
                           b"\r\nContent-Length: " + str(len(body)).encode() + b"\r\n\r\n" + body)
        reply = b""
        while chunk := connection.recv(65536):
            reply += chunk
        connection.close()
        return reply

    assert evaluate("+ 20 22").endswith(b"\r\n\r\n42\n")
    idle = [socket.create_connection(("127.0.0.1", port)) for _ in range(5)]
    started = time.monotonic()
    assert evaluate("+ 1 2").endswith(b"\r\n\r\n3\n")
    assert time.monotonic() - started < 0.5, time.monotonic() - started

    stop = threading.Event()
    def flood():
        held = []
        while not stop.is_set():
            held.append(socket.create_connection(("127.0.0.1", port)))
            held = held[-64:]
            time.sleep(0.005)
        for connection in held:
            connection.close()
    thread = threading.Thread(target=flood)
    thread.start()
    try:
        time.sleep(0.5)
        for _ in range(5):
            started = time.monotonic()
            assert evaluate("+ 1 2").endswith(b"\r\n\r\n3\n")
            assert time.monotonic() - started < 0.5, time.monotonic() - started
    finally:
        stop.set()
        thread.join()
    for connection in idle:
        connection.close()
finally:
    process.kill()
    process.wait()
PYTHON
