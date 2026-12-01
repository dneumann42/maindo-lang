#!/usr/bin/env python3
"""Compare Maindo CLI observations against a recorded reference."""

import argparse
import base64
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
import difflib
from fnmatch import fnmatchcase
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile

SUITE = Path(__file__).resolve().parent
SNAPSHOTS = SUITE / "expected.json"


def ir_linker(root):
    wrapper = root / "link-exported-ir"
    # Use the compiler's own link command and runtime objects, with the
    # previously exported IR in place of the temporary program's IR.
    wrapper.write_text("""#!/bin/sh
set -eu
for argument do
    case "$argument" in
        */program.ll)
            cp "$MAINDO_TEST_EXPORTED_IR" "$argument"
            exec "$MAINDO_TEST_CLANG" "$@"
            ;;
    esac
done
exec "$MAINDO_TEST_CLANG" "$@"
""")
    wrapper.chmod(0o755)
    return str(wrapper)


def capture(command, root, environment, stdin, timeout):
    with subprocess.Popen(
        command, cwd=root, env=environment, stdin=subprocess.PIPE,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=True,
    ) as process:
        try:
            stdout, stderr = process.communicate(stdin, timeout=timeout)
        except subprocess.TimeoutExpired as error:
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            process.communicate()
            raise RuntimeError(f"timed out after {timeout}s: {command}") from error
        return process.returncode, stdout, stderr


def snapshot(data, root):
    root_bytes = os.fsencode(root)
    build = re.escape(root_bytes) + rb"/\.maindocache/build-[a-zA-Z0-9]{6}(?=/)"
    data = re.sub(build, b"<CASE>/.maindocache/<BUILD>", data)
    data = data.replace(root_bytes, b"<CASE>")
    # LLVM constants can store source paths as one backslash escape per byte.
    # Keep the placeholder the same length so the LLVM array size stays valid.
    escaped_root = b"".join(b"\\%02X" % byte for byte in root_bytes)
    escaped_placeholder = b"\\2F" + b"\\5F" * (len(root_bytes) - 1)
    data = data.replace(escaped_root, escaped_placeholder)
    if len(data) > 4096:
        return {"bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError:
        return {"base64": base64.b64encode(data).decode("ascii")}


def cache_tree(root):
    cache = root / ".maindocache"
    builds = sorted(
        sorted(str(path.relative_to(build)) for path in build.rglob("*"))
        for build in cache.glob("build-*") if build.is_dir()
    )
    other = []
    if cache.exists():
        other = sorted(path.name for path in cache.iterdir()
                       if not (path.name.startswith("build-") and path.is_dir()))
    return {"exists": cache.exists(), "builds": builds, "other": other}


def run_case(case, compiler, clang, native_ir, timeout):
    with tempfile.TemporaryDirectory(prefix="maindo-compat-", dir="/tmp") as directory:
        root = Path(directory)
        (root / "home").mkdir()
        (root / ".git").mkdir()
        environment = {
            "PATH": os.environ.get("PATH", os.defpath),
            "LC_ALL": "C.UTF-8",
            "TZ": "UTC",
            "HOME": str(root / "home"),
            "MAINDO_CLANG": clang,
        }
        for destination, fixture in case.get("files", {}).items():
            path = root / destination
            path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(SUITE / "fixtures" / fixture, path)
        observations = []
        previous_stdout = b""
        for step in case["steps"]:
            for path in step.get("remove", []):
                (root / path).unlink()
            if step.get("pipe_stdout"):
                stdin = previous_stdout
            elif "stdin_file" in step:
                stdin = (SUITE / "fixtures" / step["stdin_file"]).read_bytes()
            else:
                stdin = step.get("stdin", "").encode()
            executable = root / step["program"] if "program" in step else compiler
            step_environment = environment | step.get("env", {})
            arguments = list(step.get("args", []))
            if "link_ir" in step:
                ir = root / step["link_ir"]
                if not ir.is_file() or ir.stat().st_size == 0:
                    raise RuntimeError(f"missing or empty exported IR: {step['link_ir']}")
                if native_ir:
                    source_index = arguments.index("-")
                    arguments[source_index:source_index + 1] = ["--link-ir", str(ir)]
                else:
                    step_environment |= {
                        "MAINDO_CLANG": ir_linker(root),
                        "MAINDO_TEST_CLANG": clang,
                        "MAINDO_TEST_EXPORTED_IR": str(ir),
                    }
            status, stdout, stderr = capture(
                [str(executable), *arguments], root,
                step_environment, stdin, timeout,
            )
            previous_stdout = stdout
            if "save_stdout_ir" in step:
                destination = step["save_stdout_ir"]
                (root / destination).write_bytes(stdout)
                stdout_observation = {"llvm_ir": destination}
            else:
                stdout_observation = snapshot(stdout, root)
            result = {
                "exit": status,
                "stdout": stdout_observation,
                "stderr": snapshot(stderr, root),
            }
            if "artifacts" in step:
                result["artifacts"] = {
                    path: snapshot((root / path).read_bytes(), root)
                    if (root / path).is_file() else None
                    for path in step["artifacts"]
                }
            if step.get("cache"):
                result["cache"] = cache_tree(root)
            observations.append(result)
        return observations


def json_text(value):
    return json.dumps(value, indent=2, ensure_ascii=True) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path, help="Maindo executable to run")
    parser.add_argument("--clang", default=os.environ.get("MAINDO_CLANG", "clang++"))
    parser.add_argument("--case", action="append", default=[], help="case glob, repeatable")
    parser.add_argument("--jobs", type=int, default=min(4, os.cpu_count() or 1))
    parser.add_argument("--timeout", type=float, default=60, help="seconds per command")
    parser.add_argument("--record", action="store_true", help="replace snapshots from a trusted reference")
    args = parser.parse_args()
    if args.jobs < 1 or args.timeout <= 0:
        parser.error("--jobs and --timeout must be positive")
    if args.record and args.case:
        parser.error("--record requires the full suite")
    compiler = args.compiler.resolve()
    if not compiler.is_file() or not os.access(compiler, os.X_OK):
        parser.error(f"compiler is not executable: {compiler}")
    help_result = subprocess.run([str(compiler), "--help"], capture_output=True, timeout=args.timeout)
    native_ir = b"--link-ir" in help_result.stdout
    clang = args.clang
    if not native_ir:
        clang = shutil.which(clang)
        if clang is None:
            parser.error(f"Clang driver not found: {args.clang}")
        # Preserve the driver's basename, which selects C++ linking for clang++.
        clang = os.path.abspath(clang)

    cases = json.loads((SUITE / "cases.json").read_text())
    names = [case["name"] for case in cases]
    if len(set(names)) != len(names):
        parser.error("duplicate case names")
    selected = [case for case in cases if not args.case or
                any(fnmatchcase(case["name"], pattern) for pattern in args.case)]
    if not selected:
        parser.error("no matching cases")
    expected = {}
    if not args.record:
        try:
            expected = json.loads(SNAPSHOTS.read_text())
        except FileNotFoundError:
            parser.error(f"missing reference snapshot: {SNAPSHOTS}; restore it from the suite "
                         "or record it with the trusted reference compiler")
    if not args.record and set(names) != expected.keys():
        parser.error(f"snapshot inventory differs: {sorted(set(names) ^ expected.keys())}")

    actual = {}
    failed = 0
    completed = 0
    total = len(selected)
    print(f"Running {total} cases with up to {args.jobs} workers", file=sys.stderr, flush=True)
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futures = {pool.submit(run_case, case, compiler, clang, native_ir, args.timeout): case["name"]
                   for case in selected}
        pending = set(futures)
        while pending:
            done, pending = wait(pending, timeout=5, return_when=FIRST_COMPLETED)
            if not done:
                active = sorted(futures[future] for future in pending if future.running())
                print(f"[{completed}/{total}] Still running {', '.join(active)}",
                      file=sys.stderr, flush=True)
            for future in sorted(done, key=futures.__getitem__):
                name = futures[future]
                completed += 1
                try:
                    result = future.result()
                except (OSError, RuntimeError) as error:
                    print(f"[{completed}/{total}] FAIL {name}: {error}", file=sys.stderr, flush=True)
                    failed += 1
                    continue
                actual[name] = result
                matches = args.record or result == expected[name]
                status = ("RECORDED" if args.record else "PASS") if matches else "FAIL"
                print(f"[{completed}/{total}] {status} {name}", file=sys.stderr, flush=True)
                if not matches:
                    print("".join(difflib.unified_diff(
                        json_text(expected[name]).splitlines(keepends=True),
                        json_text(result).splitlines(keepends=True),
                        fromfile=f"{name} (expected)", tofile=f"{name} (actual)",
                    )), file=sys.stderr, end="")
                    failed += 1

    if args.record and not failed:
        temporary = SNAPSHOTS.with_suffix(".tmp")
        temporary.write_text(json_text({name: actual[name] for name in names}))
        temporary.replace(SNAPSHOTS)
    print(f"{len(selected) - failed}/{len(selected)} cases "
          f"{'recorded' if args.record else 'matched'}")
    return int(bool(failed))


if __name__ == "__main__":
    sys.exit(main())
