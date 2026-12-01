# Classes, types, and generic dispatch

This directory supplies class identities, subtype relations, runtime type checks, and method dispatch. The static checker uses the subtype rules with its own declaration scope. Generated code reaches runtime checks and dispatch through the runtime API.

| File | Responsibility |
| --- | --- |
| `detail.hpp` | Shares built-in type metadata, ancestry and value-type helpers, conformance declarations, and cache bookkeeping within this implementation. |
| `registry.cpp` | Constructs built-in classes, classifies values, builds classes from type expressions, and looks up fields inherited through capabilities. It also provides the type scope backed by runtime module declarations. |
| `subtyping.cpp` | Compares type expressions, including aliases, unions, intersections, function signatures, structural fields, and capability requirements. |
| `type_checks.cpp` | Checks actual values against types, including reference contents and record fields. Caches structural proofs tied to immutable storage and invalidates them when declarations change. |
| `methods.hpp` | Declares the read guard for method tables. Nested type and capability checks can reuse the same read lock. |
| `methods.cpp` | Registers typed generic and class methods, handles reload bookkeeping, looks up inherited methods, and checks whether capabilities satisfy generic requirements. |
| `dispatch.cpp` | Selects the most specific applicable method, reports ambiguity, and caches eligible selections. It also verifies when generated code can call a proposed native implementation directly. |

The registry supplies the class and type information used by the two kinds of checks. Method lookup participates in conformance checks and dynamic calls. Registration and module changes invalidate cached decisions so subsequent calls can see new declarations. See [typecheck](../typecheck/README.md) and [runtime](../runtime/README.md).
