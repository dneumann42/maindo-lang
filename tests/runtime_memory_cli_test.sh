#!/bin/sh
# Runtime checks only visible from a standalone program.
# usage: sh tests/runtime_memory_cli_test.sh /path/to/maindo
set -eu
maindo=$1
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# read-input-line leaves the stdin file description it shares with the parent
# blocking, even when the program is killed while it waits.
cat > "$work/read.maindo" <<'EOF'
line := read-input-line ""
echo line
EOF
"$maindo" -b "$work/read.maindo" -o "$work/read" > /dev/null
python3 - "$work/read" <<'EOF'
import fcntl, os, signal, subprocess, sys, time
r, w = os.pipe()
child = subprocess.Popen([sys.argv[1]], stdin=r, stdout=subprocess.DEVNULL)
time.sleep(0.5)
waiting = fcntl.fcntl(r, fcntl.F_GETFL) & os.O_NONBLOCK
child.send_signal(signal.SIGTERM)
child.wait()
after = fcntl.fcntl(r, fcntl.F_GETFL) & os.O_NONBLOCK
if waiting or after:
    sys.exit("read-input-line left stdin nonblocking")
EOF

# Open file streams do not leak into processes that exec starts.
cat > "$work/fds.maindo" <<EOF
out := open-file-stream "$work/f.txt" "w"
in := open-file-stream "$work/f.txt" "r"
echo (exec-words ["/bin/sh" "-c" "ls /proc/\$\$/fd | tr '\\\\n' ' '"])
EOF
"$maindo" -b "$work/fds.maindo" -o "$work/fds" > /dev/null
fds=$("$work/fds")
[ "$fds" = "0 1 2 " ] || { echo "exec child inherited descriptors: $fds"; exit 1; }
echo "runtime memory CLI tests passed"
