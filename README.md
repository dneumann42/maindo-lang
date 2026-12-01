# Maindo

Run `make docs` from the repository root and open
[bin/docs/index.html](bin/docs/index.html). The searchable handbook is written
in Maindo under [docs/app/](docs/app/).

Run `make docs-check` with Python 3 to build the site and run its examples.

Run `make format` to format the repository's Maindo source files in place.

Building Maindo requires a C++23 compiler and LLVM 23, Clang, and LLD
development libraries. Set `LLVM_CONFIG` when `llvm-config` is outside your
path. Maindo generates and links native code in-process. Standalone programs
with `eval` embed the Maindo compiler and use the LLVM runtime library.

Run `make` and then `bin/maindo -r examples/tui-demo.maindo` to try Maindo UI
in a terminal. The demo uses typed components, slots, and event handlers.
Tab moves focus, arrow keys change the active tab or control, and Ctrl+Q exits.

Run `bin/maindo -r examples/gallery.maindo` for the Ellipse widget gallery
adapted to the terminal. It includes sortable inventory, theme presets,
scrolling examples, and a team-member dialog with validation. Menus and
selects open above or below their controls without shifting the page.
The team-member form demonstrates selects inside a dialog.

Use `ui.popover anchor id width height dismiss body` for anchored content
or `ui.dialog anchor id width height dismiss body` for a centered modal.
Return the decorated anchor from the view while the overlay is open.
The body callback receives the available content width and height in cells.

```maindo
use maindo.Ui as ui

ui.widget settings-panel title String body Callable {
    ui.card-panel title body
}

view := lambda {
    settings-panel "Settings" (ui.slot (with {
        ui.column {
            ui.label "Notifications"
            ui.caption "Changes take effect immediately."
        }
    }))
}
```

Use `ui.widget name parameters { ... }` to declare a component. Its body
builds a root widget. Inside a view, use `ui.item "name" { ... }` to create a
layout node or `ui.item existing-widget { ... }` to set properties on an
existing node.

Put `emits` and `event` sections directly in a component declaration.
`emits Selection [index Number]` declares a typed payload and the event kind
`event-Selection`. `emits existing-kind` reuses an existing event kind.
Use `event event-Selection delivery { ... }` to register a handler.
A handler consumes the event by default. Call `ui.reemit delivery` to continue
to the parent with the current payload, including changes made by
`ui.set-payload`. Use `ui.emit-from` with the mounted source key to emit a
declared event. An emission from a handler starts at its parent.

Keep editable values in `&+` references. Stateful controls such as dropdowns
and editors take a model that you create once and reuse each frame.

An application can also be a struct with a `build-view` method. The gallery
uses this interface to pass its model to the UI loop. A zero-argument view
function still works for smaller examples.

### Project modules and LLVM IR in the REPL

Start `bin/maindo --repl` from the directory containing your module files.
For example, load `counter.maindo` with `use Counter`. After editing the file,
enter `reload Counter` to compile and publish the replacement. Use
`include Counter` to bring the module’s exports into the unqualified REPL scope.

The interactive terminal shows project modules in a sidebar. Select a module
and click **Use**, **Reload**, or **Include**. **Ctrl+B** toggles the module view.

Click an evaluation card to reveal the toolbar above its code and output.
**LLVM IR** groups the generated instructions by function, block, and Maindo
source expression.
**Full IR** shows the entire generated LLVM module. Scroll with the mouse wheel
or **Page Up** and **Page Down**.

A reload runs the module's top level again, along with the modules that use
it. Every caller then uses the new definitions, including code compiled
earlier, saved function values, and generic dispatch. Module values start over
from their new initializers. A struct keeps its class when its declaration is
unchanged. A changed declaration creates a new class, and existing values keep
the old one. A compilation or initialization failure restores the previous
definitions and values. Output and other external effects from a failed
initializer may persist.

To replace individual definitions without running the module again, start the
input with an `in-module` line:

```maindo
in-module Counter
fun number -> Int { 43 }
```

The definitions after that line replace the module's own, as if they were in
its file. Values are rebound, and methods are registered for the module.

### Attach to a running program over HTTP

Start the interactive REPL with an HTTP listener to connect to the same
session from another terminal.

```sh
bin/maindo --repl --repl-port 8787
```

Connect from another terminal using the same port. Maindo publishes the
authorization header in a private directory keyed by your user ID. The
listener works the same way when the program runs a TUI.

```sh
port=8787
curl -sS --fail-with-body \
  --header "@/tmp/maindo-repl-$(id -u)/$port.authorization" \
  --data-binary 'fun twice x Int -> Int { * x 2 }' \
  "http://127.0.0.1:$port/eval"
```

Now enter `twice 21` in either client. Definitions, bindings, and module
reloads are shared. Each `POST /eval` takes UTF-8 Maindo source and returns
plain text with captured output and the result or diagnostic. Evaluation
errors return HTTP 422. The listener binds to IPv4 loopback and accepts one
request at a time. Use an SSH tunnel to connect from another machine. The
bearer token grants permission to execute code with the program’s privileges.
Each listener generates a fresh token. Maindo removes its credential file on
clean exit. After an abrupt stop, a stale file can remain. Starting a listener
on the same port replaces it with a fresh credential.

A compiled program serves its own modules. For example, save this source as
`main.maindo` in an empty directory and run `bin/maindo --run main.maindo`:

```maindo
use maindo.ReplEval import [start-http-repl]

fun describe count Number -> String { interpolate "count: " count }
counter := &+ 0
start-http-repl 8787 (make-environment)
while true {
    line := read-line "Press Enter to show the count> "
    when (== line nothing) { ^ nothing }
    echo (describe (@ counter))
}
```

Send `in-module Main` and `counter @= 42` on separate lines, then press Enter
to see `count: 42`. Send the following input, then press Enter again to see
`total: 42`:

```maindo
in-module Main
fun describe count Number -> String { interpolate "total: " count }
```

A program built with evaluation enabled calls its project functions through
cells that redefinition updates. Functions stored as values call the new
definitions too. A REPL in the program loads modules from the directory of the
program's entry module. It shares the program's module values, so `reload` and
`in-module` change the running program. A module whose top level is still
running, such as one in its main loop, cannot be reloaded. Use `in-module` to
replace its definitions instead. Programs built with `--no-eval` call functions
directly.

The HTTP thread handles the connection. Evaluation runs under the existing
program lock while waiting for terminal input or when your event loop calls
`(repl-poll)`. A request that waits two seconds for a checkpoint receives HTTP
503. Terminal input is unavailable inside HTTP evaluations. Use port `0`
to let the operating system assign a port. `start-http-repl` returns the
bound port, and the listener closes when the program exits.

A terminal UI redraws after each HTTP evaluation, so changes appear without a
key press. Error reports leave out the program frames that were waiting at the
checkpoint.

### Drive a running program from the terminal REPL and Emacs

`--connect PORT` starts the REPL against a program's listener instead of a
local environment. Add `--repl-port` so an editor can send code through the
same REPL, where each input joins the transcript.

```sh
bin/maindo --run examples/project-manager/main.maindo   # serves port 8787
bin/maindo --connect 8787 --repl-port 8788              # in another terminal
```

`maindo-mode.el` sends code to `maindo-repl-port` (default `8788`):

| Key | Command |
| --- | --- |
| `C-c C-c`, `C-M-x` | Evaluate the top-level form at point in the file's module |
| `C-c C-r` | Evaluate the region in the file's module |
| `C-c C-k` | Save the file and reload its module |
| `C-c :` | Evaluate code from the minibuffer in the file's module |
| `C-c C-p` | Choose the REPL port |
| `C-c C-z` | Show the evaluation log |

Results appear in the echo area. Errors and multiline output open
`*maindo-eval*`. Input that contains only `use` and `import` lines stays in
effect for later input.

Code from a file is sent with `in-module` and the module named after the
file, so `C-c C-c` on a `fun`, value, `struct`, or `method` replaces that
definition in the running program. See
[the project manager example](examples/project-manager/README.md).
