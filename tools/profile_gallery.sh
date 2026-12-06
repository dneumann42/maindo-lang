#!/usr/bin/env bash
# Profile the widget gallery end to end.
#
#   tools/profile_gallery.sh              scripted pty workload under perf
#   tools/profile_gallery.sh --live       you drive a real gallery; perf captures
#   tools/profile_gallery.sh --rebuild    force a fresh gallery executable
#
# Workload: the gallery starts, then keys are sent like tools/benchmark_gallery.py
# (+ - + ... then ctrl-q to quit). Every run also collects the in-program
# MAINDO_PROFILE stage trace: a Chrome trace (trace.json, open in
# https://ui.perfetto.dev) and a stage table on stderr. Zero compile/eval
# stages during hover means the stall is in runtime layout/paint, not the
# language pipeline; use perf.data for the hotspots either way.
#
# Options: --runs N (default 3, pty mode only), --keys STRING (raw bytes,
# printf-escaped; default '+-+' x6), --no-perf (stage trace only),
# --report (open perf report afterwards).
set -euo pipefail
cd "$(dirname "$0")/.."

MAINDO=bin/maindo
SOURCE=examples/gallery.maindo
BINARY=bin/gallery
OUT=.maindocache/gallery-profile
RUNS=3
KEYS=$'+-+\x11'   # widget +-+ interactions plus ctrl-q quit; override with --keys
LIVE=0
REBUILD=0
USE_PERF=1
SHOW_REPORT=0

while [ $# -gt 0 ]; do
  case "$1" in
    --live) LIVE=1 ;;
    --rebuild) REBUILD=1 ;;
    --runs) RUNS="$2"; shift ;;
    --keys) KEYS="$2"; shift ;;
    --no-perf) USE_PERF=0 ;;
    --report) SHOW_REPORT=1 ;;
    -h|--help) sed -n '2,21p' "$0"; exit 0 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
  shift
done

mkdir -p "$OUT"
trace_env=(MAINDO_PROFILE=1 "MAINDO_PROFILE_JSON=$OUT/trace.json")

build_gallery() {
  [ -x "$MAINDO" ] || { echo "build bin/maindo first (make)" >&2; exit 1; }
  if [ $REBUILD = 1 ] || [ ! -x "$BINARY" ] || [ "$SOURCE" -nt "$BINARY" ]; then
    echo "== building $BINARY (compiler stage profile below) =="
    # The compiler process itself emits its stage table when profiled.
    MAINDO_PROFILE=1 "$MAINDO" --build -o "$BINARY.tmp" "$SOURCE"
    mv "$BINARY.tmp" "$BINARY"
  fi
}

perf_check() {
  command -v perf >/dev/null || { echo "perf not found; continuing with stage trace only" >&2; return 1; }
  local paranoid
  paranoid=$(cat /proc/sys/kernel/perf_event_paranoid 2>/dev/null || echo 2)
  # perf exits 0 even when the events were dropped, so verify a real recording.
  if perf record -g -o "$OUT/probe.perf.data" -- true >/dev/null 2>&1 \
     && [ -s "$OUT/probe.perf.data" ]; then
    rm -f "$OUT/probe.perf.data"
    return 0
  fi
  rm -f "$OUT/probe.perf.data"
  echo "perf record is blocked (kernel.perf_event_paranoid=$paranoid; -1..0 needed for users)." >&2
  echo "  For CPU profiles run once: sudo sysctl kernel.perf_event_paranoid=0" >&2
  echo "  Continuing with the MAINDO_PROFILE stage trace only." >&2
  return 1
}

run_pty_workload() {
  # Drives the gallery in a pty: waits for the first frame, sends the keys,
  # reaps the process. Same shape as tools/benchmark_gallery.py.
  local perf_prefix=()
  if [ $USE_PERF = 1 ]; then
    if perf_check; then
      perf_prefix=(perf record -g -o "$OUT/perf.data")
    else
      USE_PERF=0
      rm -f "$OUT/perf.data"
    fi
  fi
  echo "== running $RUNS scripted gallery workloads =="
  env "${trace_env[@]}" "${perf_prefix[@]}" python3 - "$BINARY" "$RUNS" "$KEYS" <<'PY'
import errno, fcntl, os, pty, re, select, struct, sys, termios, time

executable, runs, keys = sys.argv[1], int(sys.argv[2]), sys.argv[3].encode()
ansi = re.compile(rb"\x1b\[[0-9;?]*[A-Za-z]")
for run in range(runs):
    started = time.monotonic()
    pid, terminal = pty.fork()
    if pid == 0:
        try:
            fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
            os.execve(executable, [executable], {**os.environ, "TERM": "xterm"})
        finally:
            os._exit(127)
    seen, sent = bytearray(), False
    try:
        while select.select([terminal], [], [], max(0, 60 - (time.monotonic() - started)))[0]:
            try:
                chunk = os.read(terminal, 65536)
            except OSError as error:
                if error.errno != errno.EIO: raise
                break
            if not chunk: break
            seen.extend(chunk)
            if not sent and b"Widget Gallery" in ansi.sub(b"", seen):
                time.sleep(0.3)          # let the first frame settle, then interact
                os.write(terminal, keys)
                sent = True
        if not sent: raise SystemExit("gallery never rendered its first frame")
    finally:
        os.close(terminal)
    _, status = os.waitpid(pid, 0)
    print(f"run {run + 1}: {time.monotonic() - started:.2f}s status={status}", file=sys.stderr)
PY
}

run_live() {
  perf_check || USE_PERF=0
  echo "== live gallery: hover, scroll, and edit; quit with ctrl-q =="
  echo "   trace: $OUT/trace.json  perf: $OUT/perf.data"
  if [ $USE_PERF = 1 ]; then
    env "${trace_env[@]}" perf record -g -o "$OUT/perf.data" -- "$BINARY"
  else
    env "${trace_env[@]}" "$BINARY"
  fi
}

summarize() {
  echo
  if [ $USE_PERF = 1 ] && [ -f "$OUT/perf.data" ]; then
    echo "== hottest symbols (full: perf report -i $OUT/perf.data) =="
    perf report -i "$OUT/perf.data" --stdio --quiet 2>/dev/null | grep -v '^#' | head -n 20
    echo
    echo "flamegraph: perf script -i $OUT/perf.data | inferno-flamegraph > $OUT/gallery.svg"
  fi
  if [ -f "$OUT/trace.json" ]; then
    echo "compiler/eval stage trace: $OUT/trace.json (https://ui.perfetto.dev)"
    echo "the stage table printed on stderr above shows compile+eval time inside the program"
  fi
  [ $SHOW_REPORT = 1 ] && [ -f "$OUT/perf.data" ] && perf report -i "$OUT/perf.data"
}

build_gallery
if [ $LIVE = 1 ]; then run_live; else run_pty_workload; fi
summarize
