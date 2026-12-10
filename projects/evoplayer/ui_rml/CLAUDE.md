# RmlUi facts (measured on EVO's vendored RmlUi)

Each cost a debug cycle; none is inferable from HTML. Full write-up:
[provider-architecture.md](../../../docs/providers/architecture.md) §6.3.

- **`rgba()` alpha is 0-255**, so `rgba(0,205,255,0.30)` is invisible with no
  error. Use `#rrggbbaa`, in RCSS and in C++ `SetProperty`. Some older `.rcss`
  files still carry float alphas.
- **Text binds with `{{ expr }}`.** `data-value` is only for a form control's
  value; on a div it renders nothing.
- **Focus needs RCSS `tab-index: auto`** (there is no `tabindex` attribute) and
  **`nav: auto`** for D-pad movement (default `none`). Without them the screen
  looks hung.
- **`display` defaults to `inline`** for every element (no HTML default sheet);
  set it, or block layout and padding collapse.
- **`data-event` resolves once**: inside `data-for` it bakes the first row's
  alias. Put the row id on `data-attr-rowid="row.id"` and read it from
  `event.GetCurrentElement()`.
- Transform functions: only `to_lower`, `to_upper`, `format`. Single-quoted
  literals work.
- **`filter:` / `backdrop-filter:` work on the console (blur only) but not in the
  host preview** ("Could not compile filter"). Otherwise the host preview is faithful.
- **Several `Rml::Context`s coexist fine** (main, toast, keyboard, debug).
