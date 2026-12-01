# REPL front ends

These modules present interactive evaluation through a simple prompt or a terminal workspace. They handle user input and display. The [JIT](../../jit/README.md) compiles input to native code, maintains the evaluation environment, and manages module versions.

| File | Responsibility |
| --- | --- |
| `repl.maindo` | Exposes `start-repl` and selects terminal or line mode. |
| `replEval.maindo` | Provides shared evaluation and output formatting for an input line, recognizes quit commands, and implements the line prompt. It starts HTTP listeners for a supplied environment or the REPL session, and forwards input to a connected program. |
| `replTerminal.maindo` | Runs the terminal session, captures evaluation output, and handles editing, scrolling, module actions, staging and saving, and LLVM IR inspection. |
| `replEdits.maindo` | Stages definitions that run but differ from their files, finds a definition's source in its module's file, and saves staged definitions to their files. |
| `replWidgets.maindo` | Defines the models and rendering helpers for the menu bar, status badge, prompt, transcript, result cards, and the searchable module tree. The module panel and menu bar declare events for what the user chooses, and the terminal handles them. |

Both front ends use `replEval.maindo` to evaluate submitted input. Terminal mode uses the widget and terminal libraries to present the results and issue module actions. HTTP clients can share the same session and environment. With `--connect`, both front ends send input to another program's listener. The terminal transcript also shows input from HTTP clients such as Emacs. Input enters the same compiler pipeline used for files. See [compiler and runtime](../../README.md) and [UI](../ui/README.md).
