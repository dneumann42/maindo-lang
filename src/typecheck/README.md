# Static type checking

The checker receives expanded Maindo syntax and a name-resolution interface for each module. It checks definitions and expressions, including the bindings imported by `eval`, and reports inferred types to lowering. It also describes inferred definition signatures for tooling.

| File | Responsibility |
| --- | --- |
| `typecheck.hpp` | Defines the compiler-facing module and binding descriptions and declares the checking and signature-description entry points. |
| `checker.hpp` | Holds internal checker state and data structures for scopes, closures, globals, and pending specializations. |
| `checker.cpp` | Runs the checking passes, reports inferred types, and formats type errors and definition signatures. It revisits the program when inferred module binding types change. |
| `modules.cpp` | Resolves definitions, declarations, and saved eval scopes. Indexes modules, collects method definitions, and checks top-level code and globals. |
| `types.cpp` | Implements checker-side type operations such as union construction, narrowing helpers, cached subtype queries, and record and struct field typing. |
| `flow.cpp` | Tracks branch facts and scope merges and analyzes conditionals, loops, and exception handlers. |
| `bindings.cpp` | Checks local bindings, assignments, nested field updates, and reference ownership and borrowing rules. |
| `expressions.cpp` | Infers expression and block types, resolves value names, and applies explicit annotations. |
| `functions.cpp` | Checks parameters, closures, and direct and indirect calls. Specializes function bodies against argument types and handles recursive inference. |
| `dispatch.cpp` | Checks calls to generics by selecting applicable methods for possible argument types and inferring their result types. |
| `primitives.cpp` | Parses primitive signatures, resolves type variables, and implements special typing rules for primitives. |

Module indexing gives expression checking the definitions and methods it can consult. Flow analysis refines the types visible at each expression, and function checking uses those types to analyze calls. Shared subtype rules come from [classes](../classes/README.md). The results feed back into [lowering](../lowering/README.md).
