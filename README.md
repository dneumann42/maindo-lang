# Maindo

Maindo compiles to native executables with LLVM. You can rebind values, replace
functions and methods, define new types, and reload modules in a running
program from the REPL or Emacs. The same compiler JIT-compiles new code for
`eval` and the REPL, so you can change program state and behavior without a
restart.

The language uses prefix calls and structural types. The CLI and handbook are
written in Maindo.

## Install and run

Download and extract the [Linux x86-64 release](https://github.com/dneumann42/maindo-lang/releases).
From the extracted directory, run `sudo ./install.sh` to install under `/usr/local`.
For a user installation, run `./install.sh "$HOME/.local"` and add
`$HOME/.local/bin` to your `PATH`. You can also run `bin/maindo` directly from
the extracted directory.

The release targets glibc-based Linux. The release workflow checks it on
Ubuntu 24.04 and Debian 13. It uses the system C++ runtime, zlib,
and zstd. Building programs also requires the system C and C++ development
libraries (for example, `libstdc++-14-dev` on Ubuntu and Debian).

To build from source on Linux, run `make` from the repository root. You’ll need a C++23
compiler, `curl`, and `zstd`. The first build downloads LLVM 23 (about 1.2 GB).
Set `LLVM_CONFIG` to use an existing LLVM 23 installation with static libraries.

The commands below use a source build. With a release install on your
`PATH`, use `maindo` in place of `bin/maindo`.

Save this as `reading.maindo`:

```maindo
struct Reading label String amount Number
class HasAmount [amount Number]

fun total a HasAmount b HasAmount -> Number {
    + a.amount b.amount
}

outdoors := Reading "outdoors" 40
adjustment := record [amount = 2]
echo (total outdoors adjustment)
```

Calls put the operator or function first. Parentheses group a nested call, and
`:=` binds a name. `HasAmount` requires a numeric `amount` field, so the same
function accepts the struct and the record.

```sh
bin/maindo --run reading.maindo                 # prints 42
bin/maindo --build reading.maindo -o reading    # build an executable
bin/maindo --emit-ir reading.ll reading.maindo  # inspect the LLVM IR
bin/maindo --format reading.maindo              # print formatted source
```

## Native code and live evaluation

`--build` uses LLVM to emit native object code and LLD to link the executable.
By default, the executable also embeds the Maindo compiler. At runtime,
`eval` accepts source text or parsed syntax, lowers it to LLVM IR, and uses
LLVM's ORC JIT to compile and load machine code in the same process. The
evaluated code can read and update local bindings at the call site, use
definitions from the current module, and return a value.

```maindo
fun add-two base Int -> Int {
    eval "base @= + base 2"
    base
}

echo (add-two 40)
```

An optional environment created with `make-environment` keeps top-level
bindings between evaluations. The REPL uses this to retain definitions across
inputs. In a running program, replacing a module function updates its entry
in the module state, so existing callers and saved function values use the new
definition. Build with `--no-eval` to omit the runtime compiler and call project
functions directly.

## Run widget apps

The widget gallery uses the same views, layout, and event handlers with both
drivers. Pick the display when you launch it.

```sh
bin/maindo --run examples/gallery.maindo --gui
bin/maindo --run examples/gallery.maindo --tui
```

Applications use `maindo.UiLaunch.run-app` to select a driver at launch. An
already-built application accepts the same flags. See the [widget guide](src/maindo/ui/README.md)
for fonts, borders, and shadows.

## Work in the REPL

Run `bin/maindo --repl` from the directory containing your source files, or
use `bin/maindo --gui` to open the same workspace in an SDL3 window. GUI mode
requires the SDL3 shared library and a graphical session. Use **Ctrl+Shift+V**
to paste into the GUI prompt.
**Alt+Return** evaluates the input. Enter `use Reading` to load
`reading.maindo` or `reload Reading` to recompile it after an edit. In the
module sidebar, click a definition to edit it. Evaluate the change to try it,
then use **Ctrl+X Ctrl+S** to save it to the source file. Each evaluation can
also show its generated LLVM IR.

To try live editing, run the [project manager](examples/project-manager/README.md)
in one terminal and attach from another. Run both commands from the repository
root:

```sh
(cd examples/project-manager && ../../bin/maindo --run main.maindo)
bin/maindo --connect 8787
```

In the attached REPL, evaluate these lines to change the heading and replace a
function while the program runs:

```maindo
in-module Main
title := "Workshop"
fun project-label project String -> String { uppercase project }
```

For Emacs, load [maindo-mode.el](maindo-mode.el) and add `--repl-port 8788` to
the attach command. **C-c C-c** evaluates the definition at point in its module.
**C-c C-k** saves the file and reloads its module.

## Examples and handbook

- [Type system](examples/type-system.maindo) covers inference, unions, structural
  classes, and generic dispatch.
- [Terminal UI demo](examples/tui-demo.maindo) uses typed components, slots, and
  events. Run it with `bin/maindo --run examples/tui-demo.maindo`.
- [Widget gallery](examples/gallery.maindo) includes editable forms, a sortable
  table, and dialogs. Run it with `bin/maindo --run examples/gallery.maindo`.

Run `make docs` and open [bin/docs/index.html](bin/docs/index.html) for the
searchable handbook. `make docs-check` uses Python 3 to run its examples.
