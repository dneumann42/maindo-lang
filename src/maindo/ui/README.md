# Widget library

`maindo.Ui` provides reusable widgets and the state, layout, event, and input machinery needed to compose them. Its driver interface connects a widget tree to the terminal or an SDL3 window.

| File | Responsibility |
| --- | --- |
| `ui.maindo` | Assembles and exports the public `maindo.Ui` interface. |
| `uiModel.maindo` | Defines widgets, mounted entries, overlays, application state, inputs, events, and the driver contract. |
| `uiEvents.maindo` | Constructs application state and event kinds, looks up mounted widgets, and delivers and bubbles events with typed payloads. |
| `uiInput.maindo` | Routes pointer and keyboard input using hit testing, focus, tab order, and overlay boundaries. |
| `uiScene.maindo` | Builds the mounted scene from layout results, positions overlays, runs layout hooks, and reconciles focus with the new scene. |
| `uiWidgetDsl.maindo` | Expands component declarations and widget composition commands such as `widget`, `item`, and `slot` into ordinary Maindo code. |
| `uiPaint.maindo` | Builds an ordered draw queue of boxes, shadows, clipped text, and the caret from the mounted view. |
| `uiDriver.maindo` | Defines the view interface and coordinates drawing, one-step updates, and the input loop. |
| `uiControls.maindo` | Provides basic controls and text widgets such as buttons, labels, checkboxes, switches, and headings. |
| `uiChoices.maindo` | Implements tabs, combo boxes, and multiselect controls, with shared keyboard and disclosure behavior. |
| `uiScrolling.maindo` | Defines scroll panels, scroll areas, and scrollbars, all showing scrollbar tracks by default, with clamped positions and track interaction. |
| `uiKeymaps.maindo` | Binds key sequences in Emacs notation to command names, with prefix keys and keymaps that inherit from parents. |
| `uiEditing.maindo` | Defines editor state and the Emacs editing commands (motion, mark, kill ring, undo, search, arguments) and the default keymaps. |
| `uiEditors.maindo` | Implements text fields, multiline fields, code editors, and rope editors, which run their keys through a keymap. |
| `uiNumbers.maindo` | Builds numeric fields on the editor machinery and reconciles entered text with numeric values. |
| `uiDates.maindo` | Defines duration, time, and calendar models and the controls that edit them. |
| `uiComposites.maindo` | Composes controls into cards, sections, lists, toolbars, and nested menus. |
| `uiTables.maindo` | Defines data table columns and sort state and renders sortable headers, rows, and cells. |
| `uiCharts.maindo` | Defines chart series and a line-chart widget with text plotting and hover details. |

Widget commands expand at compile time. At runtime the view builds a widget tree, the scene mounts it using [layout](../layout/README.md), and the driver presents it. Input is routed through the mounted tree so handlers can update state for the next view. Compatible trees use the [native layout fast path](../../ui/README.md).

## Launch and style a widget app

`maindo.UiLaunch.run-app` takes a view function that receives the active
`Viewport`. The launcher defaults to the terminal. `--gui` selects SDL3 and
`--tui` explicitly selects the terminal. Both drivers consume the same draw
queue. The optional `theme` styles the terminal, and `gui-theme` supplies a
separate theme for SDL. With only `theme`, both drivers use the supplied colors. `maindo.Term` remains available for applications that need terminal
I/O directly.

```maindo
import maindo.Ui
use maindo.UiLaunch import [run-app]

run-app #viewport {
    column {
        padding = 2
        box {
            padding = 1
            border-thickness = 1
            rounding = Corners 1 0 0.5 1
            box-shadow = BoxShadow (x = 1) (y = 1) (opacity = 0.5)
            item (heading "Members") {
                font = Font (size = 20) (bold = true)
            }
        }
    }
} (title = "Members")
```

`Corners` takes top-left, top-right, bottom-right, and bottom-left radii in
layout units. SDL draws each corner with a feathered mesh edge. The terminal uses a rounded
glyph for each positive radius and a square glyph for zero. A terminal border
uses light strokes below thickness 2 and heavy strokes from thickness 2.
SDL measures border thickness in logical renderer pixels. Give a framed widget
padding to keep its content clear of its border.

`BoxShadow` supports offsets, blur, spread, and opacity. SDL draws translucent
shadows and the terminal uses shaded cells. `Font` supports a font file, size,
bold, and italic. SDL uses SDL3_ttf with bundled Inter for proportional text and a system
monospace font for editors. It measures text before layout and draws it at
native pixel size. Its bitmap fallback is available when SDL3_ttf is missing.
The terminal
uses its configured typeface and applies bold and italic attributes. Larger
font sizes reserve additional layout space on both drivers.

SDL uses Chicago by default when no theme is supplied. Chicago combines a
translucent window background with rounded surfaces and raised and sunken
bevels. Compositors such as Sway can show the desktop through the window
background. The gallery's theme picker changes the accent. Apps can also pass
an RGB accent to change the title gradient, selection, and focus colors with
`(gui-theme = #{ maindo.Sdl3.chicago-theme [0 72 128] })`.
