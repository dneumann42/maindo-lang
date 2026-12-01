# Native layout and widget support

This directory implements the C++ layout fast path used by the bundled Maindo layout and UI libraries. It keeps their layout-specific assumptions, measurement checks, and mounted-tree operations together.

| File | Responsibility |
| --- | --- |
| `layout.hpp` | Declares native layout and mounted-tree lookup and defines the numeric operators whose expected implementations lowering records. |
| `layout.cpp` | Checks whether native layout applies, resolves units and constraints, measures content, distributes space, and places children. It builds placement or mounted widget trees and searches mounted keys. It also registers the numeric implementations used by the fast-path guard. |

The Maindo libraries call this code through the native layout primitives. Layout checks the program's active numeric methods and the widget measurement method before proceeding. Unsupported inputs use the Maindo implementation. See [layout](../maindo/layout/README.md) and [UI](../maindo/ui/README.md).
