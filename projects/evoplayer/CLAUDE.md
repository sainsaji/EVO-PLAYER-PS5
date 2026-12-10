# EVO player code

Loaded when working under `projects/evoplayer/`. Root rules in `/CLAUDE.md` still apply.

- **App-module traps.** Never `#include <iostream>` (its static init null-derefs at
  load, no log). Only call libc functions EVO already uses: a missing one (e.g.
  `strcasestr`) is a null import and SIGSEGVs at address 0.
- **Framebuffer colours are `0xAABBGGRR`** (BGRA in memory). Wrong order swaps
  colours silently; nothing crashes. A raw `0xFF00D7FF` is yellow.
- **Every release raises `contentVersion` in `sce_sys/param.json`** (0.11.0 →
  `01.011.000`), or ProsperoStore never offers the update. → [release.md](../../docs/build/release.md)
- **Before editing `.rml`/`.rcss` in `assets/rml/`, read [ui_rml/CLAUDE.md](ui_rml/CLAUDE.md)**
  (RmlUi traps). It can't live in `assets/rml/`: the bundler embeds every file there.
