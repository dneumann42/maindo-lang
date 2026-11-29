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

`expected.json` tracks the expected CLI behavior. It started with observations
from commit `7329d86cca5c8684956e813e3dbaec7185066b5a` and includes intentional
changes such as distinct `Int` and `Real` types. Normal runs compare against it
and exit nonzero on a mismatch. When behavior changes intentionally or the
fixture inventory grows, review every snapshot change against the expected result.

```sh
python3 tests/compatibility_tests/run.py /path/to/reference/bin/maindo --record
```

Comparisons preserve whitespace, final newlines, ANSI escapes, and binary
bytes. The runner replaces the temporary fixture root with `<CASE>` and
generated build-directory names under its cache with `<BUILD>`. When LLVM
encodes the root as hex escapes, the runner substitutes a fixed path of the
same length. Small
non-UTF-8 streams are encoded as base64. Ordinary streams and selected file
artifacts over 4 KiB are compared by byte length and SHA-256 after path
substitution.

IR export cases feed the IR received on stdout or written to the export file
back to Clang through Maindo's normal linker invocation. The suite checks the
resulting executable's output, including named arguments, lazy defaults, and
runtime evaluation. A different source program supplies the link command, so
the output also confirms that Clang used the exported IR.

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

A passing run confirms the recorded observations. Examples with no output
generally use Maindo assertions to check their results. The repository's
`make test` suite also exercises the C++ API and compiler internals.
