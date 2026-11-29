# Maindo

Run `make docs` from the repository root and open
[bin/docs/index.html](bin/docs/index.html). The searchable handbook is written
in Maindo under [docs/app/](docs/app/).

Run `make docs-check` with Python 3 to build the site and run its examples.

Run `make format` to format the repository's Maindo source files in place.

Run `make` and then `bin/maindo -r examples/tui-demo.maindo` to try Maindo UI
in a terminal. The demo uses typed components, slots, and event handlers.
Tab moves focus, arrow keys change the active tab or control, and Ctrl+Q exits.

Run `bin/maindo -r examples/gallery.maindo` for the Ellipse widget gallery
adapted to the terminal. It includes sortable inventory, theme presets,
scrolling examples, and a team-member form with validation.

```maindo
use maindo.Ui as ui

ui.define-widget (component settings-panel title String body Callable {
    ui.card-panel title body
})

view := lambda {
    settings-panel "Settings" (ui.slot (with {
        ui.column {
            ui.label "Notifications"
            ui.caption "Changes take effect immediately."
        }
    }))
}
```

Keep editable values in `&+` references. Stateful controls such as dropdowns
and editors take a model that you create once and reuse each frame.

An application can also be a struct with a `build-view` method. The gallery
uses this interface to pass its model to the UI loop. A zero-argument view
function still works for smaller examples.
