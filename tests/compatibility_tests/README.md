# Maindo compiler compatibility tests

Build Maindo and run the suite with Python 3.9 or later on Linux. The suite
uses Clang to link and run Maindo programs.

```sh
make
python3 tests/compatibility_tests/run.py bin/maindo
python3 tests/compatibility_tests/run.py /path/to/rebuilt/maindo
python3 tests/compatibility_tests/run.py bin/maindo --case 'diagnostic-*' --case 'reader-*'
```

The runner starts a separate temporary project for each case, supplies its own
library home, and captures stdout, stderr, and the process exit status for every
step. The fixture environment uses `C.UTF-8` and UTC. Use `--clang` or
`MAINDO_CLANG` to select the linker driver. Use the same compiler and system
toolchain for reference runs when investigating platform-dependent diagnostics.
Progress appears on stderr as cases finish. After five seconds without a
result, the runner lists the cases still running.
The original CLI locates runtime objects at its build-time path, so keep the
reference build and its runtime objects together at that location.

## Reference and comparisons

`expected.json` records the CLI built from commit
`7329d86cca5c8684956e813e3dbaec7185066b5a` using Clang 23.1.5 for linking.
Normal runs compare against that file and exit nonzero on a mismatch. Keep it
frozen while rebuilding the compiler. If you extend the fixture inventory,
record it with a trusted reference build and review the snapshot diff.

```sh
python3 tests/compatibility_tests/run.py /path/to/reference/bin/maindo --record
```

Comparisons preserve whitespace, final newlines, ANSI escapes, and binary
bytes. The runner replaces the temporary fixture root with `<CASE>` and
generated build-directory names under its cache with `<BUILD>`. When LLVM
encodes the root as hex escapes, the runner substitutes a fixed path of the
same length. Small
non-UTF-8 streams are encoded as base64. Streams and selected file artifacts
over 4 KiB are compared by byte length and SHA-256 after path substitution.
That includes emitted LLVM IR, so changing the text of emitted IR will fail the
corresponding cases even when both executables produce the same runtime output.

## Case inventory

`cases.json` lists commands, input, and fixture destinations. Inputs from the
language articles and existing tests are copied into `fixtures/` so changes to
those files cannot silently change the compatibility contract.

| Case names | Behavior exercised |
| --- | --- |
| `cli-*`, `repl-*` | CLI modes, aliases, option validation, arguments, stdin, native linking, saved executables, IR, cache lifecycle, and persistent REPL state |
| `reader-*`, `format-*` | AST output, lexical and syntax errors, nesting limits, Unicode and CRLF, formatting, and reformatting |
| `docs-*` | Published examples for language syntax, evaluation, types, classes, control flow, functions, commands, iterators, references, I/O, libraries, and CLI generation |
| `library-*` | Local and installed libraries, module cycles, exports, aliases, transitive dependencies, and loader errors |
| `diagnostic-*`, `arity-*` | Compile-time and runtime failures, source excerpts, stack traces, command expansion, and primitive arity |
| Other named fixtures | Runtime values, dispatch, closures, evaluation environments, error propagation, ownership, serialization, streams, subprocesses, and terminal escapes |

A passing run demonstrates equivalence for the recorded observations. The
suite does not establish 100% behavioral coverage over arbitrary programs,
host failures, or interactive terminal sessions. It exercises the command-line
interface. The repository's existing `make test` suite also exercises the C++
API and compiler internals.
