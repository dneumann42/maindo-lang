#!/usr/bin/env python3
"""Benchmark prebuilt gallery executables with paired inputs and presentation samples."""

import argparse
import errno
import fcntl
import os
import json
from pathlib import Path
import pty
import re
import select
import signal
import subprocess
import resource
import tempfile
import statistics
import struct
import termios
import time

ANSI = re.compile(rb"\x1b\[[0-9;? ]*[A-Za-z]")
KEYS = b"+-+" * 3
EXPECTED = (1, 0, 1, 2, 1, 2, 3, 2, 3)
# The status bar's count cell is repainted once per interaction, always at the
# same position. The literal text "Count: N" appears only in the first full
# frame (diff repaints write the digit alone), so success is checked on the
# cell paints rather than the joined stream.
COUNT_CELL = re.compile(rb"\x1b\[29;35H(?:\x1b\[[0-9;? ]*[A-Za-z])*([0-9]+)")
ROWS, COLUMNS = 30, 100


def run_gallery(executable, environment):
    started = time.monotonic()
    pid, terminal = pty.fork()
    if pid == 0:
        try:
            fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLUMNS, 0, 0))
            os.execve(executable, [str(executable)], {**environment, "TERM": "xterm"})
        finally:
            os._exit(127)

    output = bytearray()
    paints = []
    latencies = []
    ready = None
    sent_at = None
    last_match = 0
    quitting = False
    deadline = started + 60
    try:
        while select.select([terminal], [], [], max(0, deadline - time.monotonic()))[0]:
            try:
                chunk = os.read(terminal, 65536)
            except OSError as error:
                if error.errno != errno.EIO:
                    raise
                break
            if not chunk:
                break
            output.extend(chunk)
            now = time.monotonic()
            if ready is None and b"Widget Gallery" in ANSI.sub(b"", output):
                ready = now
            for match in COUNT_CELL.finditer(output, last_match):
                last_match = match.end()
                count = int(match.group(1))
                if sent_at is None or len(paints) == len(EXPECTED):
                    continue
                if count != EXPECTED[len(paints)]:
                    raise RuntimeError(f"{executable}: unexpected count {count}")
                paints.append(count)
                latencies.append(now - sent_at)
                sent_at = None
            if ready is not None and sent_at is None and not quitting:
                index = len(paints)
                sent_at = time.monotonic()
                quitting = index == len(KEYS)
                os.write(terminal, b"\x11" if quitting else KEYS[index:index + 1])
        else:
            raise TimeoutError(f"{executable} did not finish the gallery workload in 60 seconds")
    except BaseException:
        os.kill(pid, signal.SIGKILL)
        os.waitpid(pid, 0)
        raise
    finally:
        os.close(terminal)

    _, status, usage = os.wait4(pid, 0)
    if status or ready is None or tuple(paints) != EXPECTED:
        raise RuntimeError(f"{executable}: gallery workload failed (status {status}, paints {paints})")
    return ready - started, usage.ru_utime + usage.ru_stime, latencies


def run_sdl(executable, probe, video_driver, duck, duck_lines, table, form_hover, environment):
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    started = time.monotonic_ns()
    env = {**environment, "LD_PRELOAD": str(probe), "SDL_VIDEODRIVER": video_driver}
    if duck:
        env["MAINDO_BENCH_DUCK"] = "1"
        if duck_lines:
            env["MAINDO_BENCH_DUCK_TEXT"] = "Duck benchmark document.\n" * duck_lines
    if table:
        env["MAINDO_BENCH_TABLE"] = "1"
    if form_hover:
        env["MAINDO_BENCH_FORM_HOVER"] = "1"
    process = subprocess.run([executable, "--gui"], env=env, capture_output=True, timeout=60)
    after = resource.getrusage(resource.RUSAGE_CHILDREN)
    records = re.findall(rb"^gallery-bench (ready|tab|input|enter|leave|frame) ([0-9]+)$",
                         process.stderr, re.MULTILINE)
    setup = [b"tab", b"frame"] * 2 if table or form_hover else []
    events = ([b"enter", b"frame", b"leave", b"frame"] * 15 if form_hover else
              [b"input", b"frame"] * (30 if table else 3 if duck else len(KEYS)))
    expected = [b"ready"] + setup + events
    menu_opened = not duck or b"gallery-bench menu " in process.stderr
    if process.returncode or [kind for kind, _ in records] != expected or not menu_opened:
        raise RuntimeError(f"{executable}: SDL workload failed\n{process.stderr.decode(errors='replace')}")
    stamps = [int(stamp) for _, stamp in records]
    samples = stamps[1 + len(setup):]
    latency = [(frame - event) / 1e9 for event, frame in zip(samples[::2], samples[1::2])]
    cpu = after.ru_utime - before.ru_utime + after.ru_stime - before.ru_stime
    if form_hover:
        latency = latency[::2]  # Measure entry onto the field. Leaving can take a different path.
    return (stamps[0] - started) / 1e9, cpu, latency[:1] if duck else latency


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executables", type=Path, nargs="+")
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--sdl", action="store_true", help="exercise SDL on Linux/glibc")
    workload = parser.add_mutually_exclusive_group()
    workload.add_argument("--duck", action="store_true", help="drive editor-to-File hover and click (requires --sdl)")
    workload.add_argument("--table", action="store_true", help="scroll the gallery inventory table (requires --sdl)")
    workload.add_argument("--form-hover", action="store_true", help="hover the gallery name field (requires --sdl)")
    parser.add_argument("--duck-lines", type=int, default=0, help="insert this many lines before timing Duck")
    parser.add_argument("--video-driver", default="dummy", help="SDL video driver for --sdl")
    parser.add_argument("--json", type=Path, help="write raw timings in milliseconds")
    parser.add_argument("--trace-directory", type=Path, help="write one UI stage trace per sample")
    args = parser.parse_args()
    if (args.duck or args.table or args.form_hover) and not args.sdl:
        parser.error("--duck, --table, and --form-hover require --sdl")
    if not 0 <= args.duck_lines <= 4000 or (args.duck_lines and not args.duck):
        parser.error("--duck-lines requires --duck and a line count between 0 and 4000")
    if args.runs < 1:
        parser.error("--runs must be positive")

    if args.trace_directory:
        args.trace_directory.mkdir(parents=True, exist_ok=True)
    paths = [path.resolve(strict=True) for path in args.executables]
    results = [[] for _ in paths]
    with tempfile.TemporaryDirectory(prefix="gallery-bench-") as directory:
        probe = Path(directory) / "probe.so"
        if args.sdl:
            source = Path(__file__).with_name("gallery_sdl_probe.c")
            subprocess.run(["cc", "-shared", "-fPIC", "-O2", "-o", probe, source, "-ldl"],
                           check=True)
        for run in range(args.runs):
            for index, (path, samples) in enumerate(zip(paths, results)):
                environment = os.environ.copy()
                if args.trace_directory:
                    trace = args.trace_directory / f"{index}-{path.name}-{run}.json"
                    environment.update(MAINDO_PROFILE_UI="1", MAINDO_PROFILE_JSON=str(trace.resolve()))
                samples.append(run_sdl(path, probe, args.video_driver, args.duck, args.duck_lines,
                                       args.table, args.form_hover, environment)
                               if args.sdl else run_gallery(path, environment))
    if args.json:
        data = [
            {"executable": str(path), "startup_ms": startup * 1000, "cpu_ms": cpu * 1000,
             "input_ms": [time * 1000 for time in latency]}
            for path, samples in zip(paths, results)
            for startup, cpu, latency in samples
        ]
        args.json.write_text(json.dumps(data, indent=2) + "\n")

    for path, samples in zip(paths, results):
        startup, cpu, interactions = zip(*samples)
        latency = sorted(time for run in interactions for time in run)
        p95 = latency[(95 * len(latency) + 99) // 100 - 1]
        print(f"{path}  {statistics.median(startup) * 1000:.1f} ms startup  "
              f"{statistics.median(cpu) * 1000:.1f} ms CPU  "
              f"{statistics.median(latency) * 1000:.1f} ms input median  "
              f"{p95 * 1000:.1f} ms input p95")


if __name__ == "__main__":
    main()
