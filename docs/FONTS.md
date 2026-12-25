# Bundled Free Fonts and Paint Text Formatting

THE WRLD OS ships free, redistributable TrueType families in
`rootfs/WRLD/Fonts` (installed as `C:\WRLD\Fonts`). Each selectable family has
real Regular, Bold, Italic and BoldItalic outlines; Noto Naskh Arabic remains
the Arabic fallback face.

| Family | Style | Licence | Source |
|---|---|---|---|
| Liberation Sans / Serif / Mono | Sans, Serif, Mono | SIL OFL 1.1 | `liberationfonts/liberation-fonts` 2.1.5 |
| Noto Naskh Arabic | Arabic fallback (Regular) | SIL OFL 1.1 | Google Fonts |
| Lato | Sans | SIL OFL 1.1 | Google Fonts `ofl/lato` |
| PT Sans | Sans | SIL OFL 1.1 | Google Fonts `ofl/ptsans` |
| PT Serif | Serif | SIL OFL 1.1 | Google Fonts `ofl/ptserif` |
| Crimson Text | Serif | SIL OFL 1.1 | Google Fonts `ofl/crimsontext` |
| IBM Plex Mono | Monospace | SIL OFL 1.1 | Google Fonts `ofl/ibmplexmono` |
| Comic Neue | Display / comic | SIL OFL 1.1 | Google Fonts `ofl/comicneue` |
| Courier Prime | Monospace | SIL OFL 1.1 | Google Fonts `ofl/courierprime` |
| Atkinson Hyperlegible | Accessible sans | SIL OFL 1.1 | Google Fonts `ofl/atkinsonhyperlegible` |
| Ubuntu | Sans | Ubuntu Font Licence 1.0 | Google Fonts `ufl/ubuntu` |
| Fira Sans | Sans | SIL OFL 1.1 | Google Fonts `ofl/firasans` |
| Space Mono | Monospace display | SIL OFL 1.1 | Google Fonts `ofl/spacemono` |

The full licence texts and source notes are in
`rootfs/WRLD/Fonts/Licenses/` (`OFL` files for each OFL family and the Ubuntu
Font Licence for Ubuntu), alongside the existing Liberation and Noto licence
files. All files are unmodified static TrueType `.ttf` fonts with `glyf`
outlines, which the kernel's TrueType engine in `rust/src/ttf.rs` reads.

## Fonts in the system

- `font_family_count()`, `font_family_name()` and `font_family_index()` in
  `src/gui/gfx.c` expose the installed family catalogue. `font_sized(family,
  px, bold, italic)` returns a drawable font id at any 6–160 px size.
- Control Panel > Fonts previews every family; Character Map lists every
  family; WordPad's default font menus keep Liberation Sans/Serif/Mono.
- Paint's text tool (`src/apps/accessories/paint.c`) has a formatting bar when
  Text is selected: an installed-family dropdown, an editable size box
  (6–160 px, with `-`/`+` buttons), and independent **B** (bold), **I**
  (italic), **U** (underline) and **S** (strikethrough) toggles. Changing the
  font or style updates the text being typed and the committed text block;
  underline and strikethrough are drawn across each line, including multi-line
  text. Colour and transparent-background controls remain in the Paint sidebar.
- The size box applies on Enter or when focus leaves; typed tool shortcuts are
  suspended while it has focus.

## Validation and limits

- `make check-basic-display` / `make check-display` exercise the graphics and
  presenter paths; `gfxpresenttest` links the shared Rust TrueType engine.
- Every bundled `.ttf` is a valid sfnt with `glyf`/`loca`/`cmap` tables; the
  font engine's existing damaged-file and shaping tests remain in place.
- Real-hardware visual validation of every installed font and of Paint's text
  bar is still recommended on physical machines, like the rest of the GUI.
