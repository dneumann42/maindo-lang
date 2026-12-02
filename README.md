# Maindo

Run `make docs` from the repository root and open
[bin/docs/index.html](bin/docs/index.html). The searchable handbook is written
in Maindo under [docs/app/](docs/app/).

Run `make docs-check` with Python 3 to build the site and run its examples.

Run `make format` to format the repository's Maindo source files in place.

Building Maindo requires Linux, a C++23 compiler, `curl`, and `zstd`. The
first `make` downloads the official LLVM 23 release, about 1.2 GB, into
`.maindocache/deps/`. It verifies the archive's checksum and keeps only
`llvm-config`, the headers, and the static libraries. Maindo links LLVM, Clang,
and LLD statically, so the build is the same on every distribution and needs
no installed LLVM. `make clean` keeps the download. Set `LLVM_CONFIG` to use
another LLVM 23 installation with static libraries.

Maindo generates and links native code in-process. Standalone programs with
`eval` embed the Maindo compiler and link the LLVM libraries their JIT needs.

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
and click **Use**, **Reload**, or **Include**. **C-x C-b** toggles the module view.

The search box at the top of the sidebar looks through every module's
definitions. Modules with matching definitions open and show only those
definitions. Enter in the search box edits the first match, and **Escape**
clears it.

Click a definition to edit it. The REPL selects its module with `in-module`
and puts the definition's source in the prompt.

The prompt is a code editor with Emacs keys. **Return** starts a new line,
and **Alt+Return** runs the input.
**Up** and **Down** move between lines and reach the history from the first
and last lines, and **M-p** and **M-n** always browse it. **C-d** on an empty
prompt and **C-x C-c** exit. The footer shows a pending prefix such as `C-x-`,
the incremental search, and command messages, as Emacs's echo area does.

A definition that runs but differs from its file is *staged*. The badge on the
right of the top bar counts staged definitions, and the sidebar marks them
with ●. **Save**, or **C-x C-s**, writes each one in place of the definition
with the same name in its module's file, or at the end of the file for a new
one. Nothing is written until you save. Running a definition that matches its
file unstages it, and `reload` drops the module's staged definitions. With
`--connect`, the sidebar shows the connected program's modules, and saving
writes that program's files.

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
The rest of a line can follow a comma: `in-module Counter, fun number -> Int { 43 }`.

A line that holds only `in-module Counter` selects the module instead. The
prompt becomes `Counter> `, and the following input runs in `Counter` until
the next such line. `in-module` alone returns to the REPL's own scope. Input
that starts with its own `in-module` line runs in the module it names and
leaves the selection unchanged. `reload`, `use`, and `include` act on the
REPL session whichever module is selected.

### Editing keys

Text fields, multiline fields, code editors, and the REPL prompt share one
editor with Emacs keys: motion (`C-f`, `M-f`, `C-n`, `C-a`, `M-<`, `M-}`,
`C-M-f`), the mark and region (`C-SPC`, `C-x C-x`, `C-x h`), the kill ring
(`C-k`, `M-d`, `C-w`, `M-w`, `C-y`, `M-y`), undo (`C-/`) and redo (`C-?`,
`C-M-_`), prefix arguments (`C-u`, `M-5`, `M--`), incremental search (`C-s`,
`C-r`), transposition and case (`C-t`, `M-t`, `M-u`, `M-c`), indentation and
comments (`TAB`, `C-x TAB`, `M-;`, `C-x C-;`), `C-q`, `M-z`, `M-g g`, and more.
Shift with a motion key extends the selection, and typing replaces an active
region.

Each key runs a named command through a keymap, and the bindings and
commands are Maindo code in `src/maindo/ui/uiEditing.maindo`. A program can
define its own commands and keymaps. A keymap that does not bind a key asks
its parents. A command that no editor defines is emitted as
`ui.editor-command`, so the widgets around the editor can run it:

```maindo
use maindo.Ui as ui
use maindo.Ui import [EditorContext EditorCommandRequest]

ui.define-editor-command "insert-todo" (lambda ctx EditorContext n Number {
    ui.insert-text ctx "; TODO: "
}) (writes = true)

keys := ui.make-keymap [ui.editor-keymap]
ui.bind-keys keys ["C-c t" "insert-todo" "C-c C-c" "compile-buffer"]
; ui.code-editor "source" text state (keymap = keys)
; event ui.editor-command delivery { ... } runs compile-buffer.
```

Single-line fields use `ui.field-keymap`, where Return commits and Up and Down
go to the enclosing widgets. Binding a key to `"pass"` hands it on the same way.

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

In the REPL, enter `in-module Main` to select the program's module, then
`counter @= 42`. Press Enter in the program to see `count: 42`. Enter the
following line, then press Enter in the program again to see `total: 42`:

```maindo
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

### Walkthrough: change the project manager while it runs

This walkthrough uses [the project manager example](examples/project-manager/README.md),
a terminal UI that creates small Maindo projects. You run the program in one
terminal and the REPL in another, then change the program's code while it runs.

1. Build Maindo with `make`.
2. In the first terminal, start the program from its directory. The status line
   at the bottom reads `REPL on 127.0.0.1:8787`.

   ```sh
   cd examples/project-manager
   ../../bin/maindo --run main.maindo
   ```

3. In a second terminal, start a REPL connected to it from the repository root.
   The REPL's header reads `Maindo REPL → 127.0.0.1:8787`. The REPL also listens
   on port `8788` for Emacs.

   ```sh
   bin/maindo --connect 8787 --repl-port 8788
   ```

4. Enter these lines in the REPL one at a time and watch the first terminal.
   `Main` is `main.maindo` and `Templates` is `templates.maindo`. The sidebar
   lists both modules, and **▸** shows each one's definitions. Every line
   answers `nothing` when it succeeds.

   Select `Main`. The prompt becomes `Main> `, and the following input runs in
   `Main` until you select another module:

   ```maindo
   in-module Main
   ```

   Change a value. The heading becomes **Live projects**:

   ```maindo
   title := "Live projects"
   ```

   Change interface state. The status line at the bottom changes:

   ```maindo
   status @= "Hello from the REPL"
   ```

   Call the program's own function. The program creates `workspace/demo`, lists
   **• demo ◂**, and shows its source:

   ```maindo
   name @= "demo", (create-project)
   ```

   Redefine a function. The list now shows **→ DEMO ◂**:

   ```maindo
   fun project-label project String -> String { interpolate "→ " (uppercase project) }
   ```

   Select `Templates` and replace one of its values. The **Template** menu now
   offers only **empty**, described as *An empty project*:

   ```maindo
   in-module Templates
   templates := [(record [name = "empty", summary = "An empty project", source = "; NAME\n"])]
   ```

   Redefine one of its functions, then create a project with it. Input that
   starts with `in-module Main,` runs in `Main` once, and the prompt stays
   `Templates> `. The new project's source starts with `; created live`:

   ```maindo
   fun template-source index Number project String -> String { interpolate "; created live\n" (replace-text templates.[index].source "NAME" project) }
   in-module Main, name @= "live", (create-project)
   ```

   Return to `Main` and make a mistake. The REPL reports that `42` is not a
   `String`, and the program keeps the previous definition:

   ```maindo
   in-module Main
   fun project-label project String -> String { 42 }
   ```

5. Reload a module from its file. In `examples/project-manager/templates.maindo`,
   change `name    = "hello"` to `name    = "greeter"`. Then enter:

   ```maindo
   reload Templates
   ```

   The `Templates` module runs again from its file. Its templates return, and
   the first one is now named **greeter**. `reload Main` is refused because
   `Main` is still running its UI loop. Use `in-module Main` for its
   definitions.
6. Replace the whole screen. The UI loop holds `view` as a function value, so it
   draws the new definition on the next frame. The prompt is still `Main> `:

   ```maindo
   fun view -> Object { ui.column { padding = 1, ui.heading "A new view", ui.card "Projects" { (project-list) }, ui.caption (@ status) } }
   ```

7. To do the same from Emacs, load `maindo-mode.el` and open
   `examples/project-manager/main.maindo`. Press `C-c C-c` inside `fun view` to
   put the original screen back. Edit any definition and press `C-c C-c` again
   to send it. Emacs sends `in-module Main` with each form, so the REPL's
   selected module does not matter, and the input appears in its transcript.
   In `templates.maindo`, `C-c C-k` saves the file and reloads the module.
8. Edit from the sidebar. Click the search box and type `label`. `Main` opens
   and shows only `project-label`. Click it. The prompt holds its source:

   ```maindo
   fun project-label project String -> String { interpolate "• " project }
   ```

   Change `"• "` to `"★ "` and press **Alt+Return**. The program's list uses the new
   label. The badge on the right of the top bar counts the staged definitions,
   including those from steps 4 and 6, and the sidebar marks `project-label ●`.
   Click `view` in the sidebar to edit a definition that spans lines. Press
   **Alt+Return** to run it.

   Press **C-x C-s** or click **Save**. The REPL writes every staged definition
   to its file and reports each file it changed, and the badge reads
   **✓ saved**. Run `git diff examples/project-manager` to see the changes.
9. Press **Ctrl+Q** in the program and **C-x C-c** in the REPL to quit. Delete
   `examples/project-manager/workspace/` to remove the generated projects; Git
   ignores that directory. Run `git checkout examples/project-manager` to undo
   step 5 and the saved definitions.
