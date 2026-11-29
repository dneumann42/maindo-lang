#!/usr/bin/env python3
"""Compare prebuilt gallery executables under the same terminal workload."""

import argparse
import errno
import fcntl
import hashlib
import os
from pathlib import Path
import pty
import re
import select
import signal
import statistics
import struct
import termios
import time

ANSI = re.compile(rb"\x1b\[[0-9;?]*[A-Za-z]")
KEYS = b"+-+" * 3 + b"\x11"


def run_gallery(executable):
    started = time.monotonic()
    pid, terminal = pty.fork()
    if pid == 0:
        try:
            fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
            os.execve(executable, [str(executable)], {**os.environ, "TERM": "xterm"})
        finally:
            os._exit(127)

    output = bytearray()
    sent = False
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
            if not sent and b"Widget Gallery" in ANSI.sub(b"", output):
                os.write(terminal, KEYS)
                sent = True
        else:
            raise TimeoutError(f"{executable} did not finish the gallery workload in 60 seconds")
    except BaseException:
        os.kill(pid, signal.SIGKILL)
        os.waitpid(pid, 0)
        raise
    finally:
        os.close(terminal)

    _, status, usage = os.wait4(pid, 0)
    if status or not sent or b"Count: 3" not in ANSI.sub(b"", output):
        raise RuntimeError(f"{executable} did not complete the gallery workload (status {status})")
    return time.monotonic() - started, usage.ru_utime + usage.ru_stime, hashlib.sha256(output).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executables", type=Path, nargs="+")
    parser.add_argument("--runs", type=int, default=5)
    args = parser.parse_args()
    if args.runs < 1:
        parser.error("--runs must be positive")

    paths = [path.resolve(strict=True) for path in args.executables]
    results = [[] for _ in paths]
    for _ in range(args.runs):
        for path, samples in zip(paths, results):
            samples.append(run_gallery(path))

    hashes = set()
    for path, samples in zip(paths, results):
        wall, cpu, digests = zip(*samples)
        hashes.update(digests)
        print(f"{path}  {statistics.median(wall) * 1000:.1f} ms wall  "
              f"{statistics.median(cpu) * 1000:.1f} ms CPU")
    if len(hashes) != 1:
        parser.exit(1, "Gallery terminal output differed across runs\n")
    print(f"Identical terminal output (SHA-256 {hashes.pop()})")


if __name__ == "__main__":
    main()
