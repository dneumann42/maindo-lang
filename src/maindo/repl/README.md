# REPL front ends

These modules present interactive evaluation through a simple prompt or a widget workspace in the terminal or an SDL3 window. They handle user input and display. The [JIT](../../jit/README.md) compiles input to native code, maintains the evaluation environment, and manages module versions.

| File | Responsibility |
| --- | --- |
| `repl.maindo` | Exposes `start-repl` and selects terminal or line mode. |
| `replEval.maindo` | Provides shared evaluation and output formatting for an input line, recognizes quit commands, and implements the line prompt. It starts HTTP listeners for a supplied environment or the REPL session, and forwards input to a connected program. |
| `replTerminal.maindo` | Runs the shared widget session, captures evaluation output, and handles editing, scrolling, module actions, staging and saving, and LLVM IR inspection. |
| `replEdits.maindo` | Stages definitions that run but differ from their files, finds a definition's source in its module's file, and saves staged definitions to their files. |
| `replWidgets.maindo` | Exposes the workspace widgets and models to the widget session. |
| `ui/` | Contains the workspace screen, history, prompt, menu, dialogs, and searchable module browser. |

All front ends use `replEval.maindo` to evaluate submitted input. The terminal and SDL3 drivers present the same widgets and handle module actions. HTTP clients can share the same session and environment. With `--connect`, all front ends send input to another program's listener. The workspace transcript also shows input from HTTP clients such as Emacs. Input enters the same compiler pipeline used for files. See [compiler and runtime](../../README.md) and [UI](../ui/README.md).


The **Session** menu offers **Load file**, **Reset session**, **Clear transcript**, **Refresh modules**, and **Exit REPL**. **Load file** evaluates a Maindo source file in the prompt scope and keeps its definitions and imports available for later input. Relative paths start in the evaluator’s project directory, including when the REPL is connected. **Reset session** restores the evaluator’s initial prompt bindings, removes prompt imports, and clears the client’s transcript and command history. Live project changes and staged edits remain available. **Clear transcript** clears the display and expression history while keeping the evaluation session.

Use **Alt+P** and **Alt+N** to browse expression cards, or click a card to edit it. **Alt+Enter** evaluates the prompt and replaces the active card. **Escape** returns to the draft. **Copy** sends the source to the clipboard using OSC 52 in the terminal or SDL3 in the window, and **Delete** removes the card from history.

The evaluator also accepts `load-session "path.maindo"` and `reset-session` as standalone inputs.
