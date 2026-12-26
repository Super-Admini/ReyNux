# Third-Party Notices — ReyNux

ReyNux original source code is licensed under Apache-2.0 (see LICENSE).

## Fonts (downloaded at build time by tools/genfont.py, not bundled)
- DejaVu Sans / DejaVu Sans Mono — Bitstream Vera / Arev font license (see
  tools/fonts/DEJAVU-LICENSE.txt).
- Noto Sans SC — SIL Open Font License 1.1.
- WenQuanYi Micro Hei — Apache-2.0 / GPLv3+ with font exception.

Generated glyph bitmaps (C arrays in include/, user/lib/, reyai/lib/) are
derived from the fonts used by the generator.

## Historical snapshots (versions/v1.0 .. versions/v3.0)
These are archived for historical reference. Their generated console/GUI glyph
tables were originally rasterized with Windows GDI system fonts (including
Microsoft Consolas) and are retained only for historical study; they are not
covered by the Apache-2.0 grant for original code. Before redistributing a
historical snapshot commercially or including it in a product, regenerate or
replace those glyph tables with ones produced from the open fonts listed above.
Snapshots v4.0 and later use open-source fonts only.

## Artwork data headers
user/apps/reyai_art.h, user/apps/dock_art.h and similar generated headers are
derived from the author's own presentation artwork.
