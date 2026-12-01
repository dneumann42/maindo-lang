# REPL front ends

These modules present interactive evaluation through a simple prompt or a terminal workspace. They handle user input and display. The C++ evaluator compiles input, maintains the evaluation environment, and manages module versions.

| File | Responsibility |
| --- | --- |
| `repl.maindo` | Exposes `start-repl` and selects terminal or line mode. |
| `replEval.maindo` | Provides shared evaluation and output formatting for an input line, recognizes quit commands, and implements the line prompt, and starts the HTTP listener with a supplied environment. |
| `replTerminal.maindo` | Runs the terminal session, captures evaluation output, and handles editing, scrolling, module actions, and LLVM IR inspection. |
| `replWidgets.maindo` | Defines the models and rendering helpers for the prompt, transcript, result cards, and module tree. |

Both front ends use `replEval.maindo` to evaluate submitted input. Terminal mode uses the widget and terminal libraries to present the results and issue module actions. HTTP clients can share the same session and environment. Calls into the evaluator enter the same compiler pipeline used for files. See [compiler and runtime](../../README.md) and [UI](../ui/README.md).
