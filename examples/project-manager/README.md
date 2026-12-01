# Project manager

A terminal UI that creates small Maindo projects from templates in
`./workspace`. You can redefine its functions and values while it runs, from
the terminal REPL or from Emacs.

## Run it

From this directory, start the program. An optional argument chooses the
REPL port, which defaults to `8787`:

```sh
../../bin/maindo --run main.maindo
```

In a second terminal, start a REPL that evaluates in the program and listens
for Emacs on `8788`:

```sh
../../bin/maindo --connect 8787 --repl-port 8788
```

Enter these lines in the REPL. The first selects the `Main` module, and the
prompt becomes `Main> `. The program's heading then changes without a key
press:

```maindo
in-module Main
title := "Workshop"
```

Input runs in `Main` until another `in-module` line. `in-module` alone returns
to the REPL's own scope.

## Change it from Emacs

Load `maindo-mode.el` from the repository root and open `main.maindo`.
`maindo-repl-port` defaults to `8788`. Use `C-c C-p` to choose another port.
`C-c C-c` sends the top-level form at point to the module named after the
file, in this case `Main`.

1. Change `title := "Maindo projects"` and press `C-c C-c` on it. The heading
   changes.
2. Change `project-label` to `interpolate "→ " (uppercase project)` and press
   `C-c C-c` inside it. The project list uses the new label.
3. Edit `view`. For example, move `ui.caption (@ status)` above the heading.
   Then press `C-c C-c` inside the function. The program draws with the new
   view on the next frame, because the UI loop holds `view` as a function
   value, and function values call the current definition.
4. Open `templates.maindo`, add a record to `templates`, and press `C-c C-k`.
   Emacs saves the file and reloads the `Templates` module. The new template
   appears in the **Template** menu. `C-c C-c` on the `templates` form works
   too.
5. In `main.maindo`, press `C-c :` and enter `name @= "demo", (create-project)`.
   The command runs in `Main` and creates the project. You can also enter these
   lines in the REPL at the `Main> ` prompt.

Each input appears in the REPL transcript. Results appear in the echo area,
and errors open `*maindo-eval*`.

`Main` runs the UI loop, so it cannot be reloaded as a whole. `C-c C-k` in
`main.maindo` reports that. Use `C-c C-c` on its definitions instead.
