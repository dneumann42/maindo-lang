# Flex layout

Import `maindo.Layout` to describe a tree and compute its rectangles. This
example lays out a toolbar above a body that takes the remaining height.

```maindo
use maindo.Layout
use maindo.Layout import [column row box pt grow center end]

tree := column {
    id = "window"
    padding = (pt 0.5)
    gap = 8

    row {
        id = "toolbar"
        width = (grow)
        height = (pt 2)
        gap = 8
        align = center

        box {
            id = "menu"
            width = 48
            height = 24
        }
        box {
            id = "title"
            width = 96
            height = 24
            justify-self = center
        }
        box {
            id = "settings"
            width = 64
            height = 24
            justify-self = end
        }
    }

    box {
        id = "body"
        width = (grow)
        height = (grow)
    }
}

placed := Layout.layout tree (Layout.Viewport 800 600 16)
echo placed.children.[0].children.[1].bounds
```

## Authoring

- `row` lays out children horizontally. `column` lays them out vertically.
  `box` commonly describes a leaf and uses the row direction if given children.
  Blocks accept child expressions, lists of children, and `nothing` for
  conditional omissions. Properties and child expressions evaluate in the
  caller's scope. You can construct a `Node` directly as well.
- `width` and `height` default to `fit`. A number means a fixed pixel size,
  a length means a fixed size in its unit, and `(grow)` takes a share of
  available space. Use `(grow 2)` for twice the default weight and
  `(limits (grow) (px 40) (vw 30))` to set a minimum and maximum. The
  minimum wins if it resolves above the maximum.
- Length constructors are `px`, `vw`, `vh`, and `pt`. The viewport units
  represent percentages of viewport width and height. `(pt 1)` is the
  viewport's base text size. Both `gap` and uniform `padding` accept either a
  number or a length. Use `Edges` in top, left, bottom, right order for
  individual sides.
- `align` and `align-self` position children on the cross axis. `justify` and
  `justify-self` position them on the main axis. All four accept `start`,
  `center`, and `end`. The parent also accepts `between`, `around`, and
  `evenly` for `justify`. A main-axis override groups siblings in source order
  and switches distribution modes to a `start` fallback.
- To measure a leaf, set `content` to a callable or a value that implements
  the `Measurable` class through a `measure` method. It receives the available
  content width in pixels and returns `(Extent width height)` excluding padding.
  Infinity requests the unwrapped width, zero requests the widest unbreakable
  run, and the final content width determines the wrapped height.

## Results

The root fills the viewport at `(0, 0)`. The result is a tree of `Placement`
structs with `id`, `bounds`, and `children`. Each `Rect` contains absolute
`x`, `y`, `width`, and `height` in logical pixels. The engine keeps fractional
coordinates. For raster rendering, round each edge separately.

The engine resolves units, fits and distributes widths, fits and distributes
heights, then places children. Layout is single-line per container. Fixed
sizes and minimum-content floors can leave a container overflowing. Run
`Layout.layout` again with the same tree when the viewport or text size changes.

## Source modules

The layout library turns a declarative node tree into a tree of rectangles. It separates authoring, constraint resolution, sizing, and placement so the same model can be used by widgets or by code that only needs geometry.

| File | Responsibility |
| --- | --- |
| `layout.maindo` | Exports the public layout API and runs the layout passes. It tries the native primitive and uses the Maindo passes when that primitive declines the input. |
| `layoutModel.maindo` | Defines axes, units, sizes, edges, nodes, and placement records, along with the measurement contract. |
| `layoutDsl.maindo` | Expands `row`, `column`, and `box` commands into node construction and property updates. |
| `layoutResolve.maindo` | Resolves lengths, constraints, and padding against the viewport, producing the working tree used by sizing and placement. |
| `layoutSize.maindo` | Fits content and distributes space among children on each axis, accounting for growth, shrinkage, and size bounds. |
| `layoutPlace.maindo` | Packs aligned and justified children and converts the working tree into absolute placement rectangles. |

The layout DSL runs during compilation. At runtime the resulting nodes feed the resolver, then the sizing and placement passes. The public entry point also connects to the [native fast path](../../ui/README.md). For how widgets use the resulting geometry, see [UI](../ui/README.md).
