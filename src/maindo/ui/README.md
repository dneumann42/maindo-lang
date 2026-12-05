# Widget library

`maindo.Ui` provides reusable widgets and the state, layout, event, and input machinery needed to compose them. Its driver interface connects a widget tree to a display backend. The terminal implementation is in `../tui.maindo`.

| File | Responsibility |
| --- | --- |
| `ui.maindo` | Assembles and exports the public `maindo.Ui` interface. |
| `uiModel.maindo` | Defines widgets, mounted entries, overlays, application state, inputs, events, and the driver contract. |
| `uiEvents.maindo` | Constructs application state and event kinds, looks up mounted widgets, and delivers and bubbles events with typed payloads. |
| `uiInput.maindo` | Routes pointer and keyboard input using hit testing, focus, tab order, and overlay boundaries. |
| `uiScene.maindo` | Builds the mounted scene from layout results, positions overlays, runs layout hooks, and reconciles focus with the new scene. |
| `uiWidgetDsl.maindo` | Expands component declarations and widget composition commands such as `widget`, `item`, and `slot` into ordinary Maindo code. |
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
