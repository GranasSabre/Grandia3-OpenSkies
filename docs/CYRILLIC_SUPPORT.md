# Cyrillic text and the Russian translation

Russian is selected with `language=ru` in `grandia3.ini`, or with **Language** in
the F1 menu followed by a restart. Keep `lang/ru.tsv`, `ru_sys.tsv`, `ru_btl.tsv`,
`ru_radio.tsv`, `sub_ru.tsv` and the `ru_tex` directory beside the other language
files. The port's settings interface continues to use its existing English or
German strings; the game text, subtitles and replacement textures use Russian.

## Runtime encoding and glyphs

All 66 Russian letters, including uppercase and lowercase Yo, are supported.
This is support for the Russian alphabet, rather than every Unicode Cyrillic
character. The runtime additions are enabled only for `ru`.

| Text path | Encoding of a Russian letter |
| --- | --- |
| Script dialogue | `[glyph - 0x90, 0xF0]` |
| Narrow system text, battle and flight radio | The same two-byte pair |
| Wide system strings | One little-endian `u16`, value `glyph + 0x20` |
| Field menus | The original Shift-JIS code for the mapped font slot |

`tools/ru_encoding.py` owns the Python mapping. The generated
`runtime/src/ee/ru_glyph_data.h` supplies the equivalent runtime table. Glyph
indices above `0xFF` must remain 16-bit values. Primary slots and their system
copies at `glyph + 0x20` must not overlap each other or existing extra letters.

The Russian font uses Source Sans 3 Medium for printable ASCII, Russian letters
and additional Latin slots, so mixed text has consistent metrics and shadows.
Its 187 generated cells include 66 Russian letters. Each cell contains 16x16
4-bit ink and a matching 8x8 4-bit soft-shadow mask. The runtime writes the
individual signed horizontal bearing and advance with the bitmaps.

Field-menu lookup can select another slot for a duplicate Shift-JIS code. The
generator discovers these aliases and checks for collisions. In the USA font,
the lowercase Yu alias occupies `0x15D`. Russian also restores the field menu's
plus and minus in `0xAB` and `0xAC`. Other languages retain upstream's selective
extra-letter patching and its shop-sign fix.

Russian font discovery uses immutable headers because its ASCII metrics replace
the old search signature. Bank bounds and resource directories are validated
before accessing additional tables. Reload checks repair stale shadows, aliases,
signs and battle metrics restored by older savestates.

## Battle spacing and dialogue window sizes

Battle/system text reads an independent metrics table in subfile 3 of font
resource `0x150000`. Updating only the metrics beside the ink leaves the original
Japanese advances in use. The Russian patch resolves this table from its aligned
subfile directory and updates only replaced glyphs. Unchanged glyphs retain their
original values. Invalid directories are rejected. The normal battle tracking of
2 pixels per character is preserved.

Script window sizing previously treated every `F0` pair as a 13-pixel special
symbol. For known Russian pairs, `fit_window()` now uses the actual font advance
plus the normal 1-pixel dialogue tracking. Genuine special symbols and unknown
pairs keep their existing width. The widest line across all pages determines
window width; the maximum line count on a page determines height at 20 pixels per
line. Coordinates, style, page breaks and the original frame/message hooks are
preserved.

Already-open messages may retain cached metrics or dimensions from a savestate.
Open a new message when checking these fixes.

## Rebuilding the font

The checked-in header and Python metrics allow normal builds without Pillow or
a font-generation step. To reproduce or change them, use Python 3 and Pillow
13.0.0, the version recorded in the generated header. For example, in a virtual
environment:

```sh
python3 -m venv .venv
.venv/bin/python -m pip install Pillow==13.0.0
```

On Windows, use `.venv\Scripts\python.exe` for the following Python commands.
Use your own extracted USA disc, following the project's normal source/data
preparation instructions. Decompress `SYS/GR3.MDZ` to a working `GR3.MDT`:

```sh
mkdir -p build/font
cc -O2 tools/mdz_extract.c -o build/font/mdz_extract
build/font/mdz_extract /path/to/disc1/SYS/GR3.MDZ build/font/GR3.MDT
.venv/bin/python tools/ru_glyphs.py build/font/GR3.MDT build/font/ru-preview.png \
  --font tools/SourceSans3-Medium.ttf \
  --emit-header runtime/src/ee/ru_glyph_data.h \
  --emit-metrics tools/ru_font_metrics.py
```

The extractor commands above use a POSIX shell and C compiler; a Windows build
of the same extractor accepts the same two file arguments. The MDT and disc are
read only. Do not commit extracted game files or generated game code.

The source font comes from [Adobe Source Sans](https://github.com/adobe-fonts/source-sans).
Its copyright and SIL Open Font License 1.1 are included in
[`tools/SourceSans3-LICENSE.md`](../tools/SourceSans3-LICENSE.md). Other bundled
code licenses do not replace the font license.

Current generator settings are `FONT_SIZE=14.5`, `BASELINE=12.25`,
`SUPERSAMPLE=4`, `MAX_ADVANCE=12`, `SPACE_ADVANCE=4` and `SHADOW_BLUR=1.0`.
The generator retains proportional advances and compresses overly wide glyphs
to fit the game cells. Shadow masks are derived from the final ink.

Pass another TTF/OTF with `--font` to change the typeface. Regenerate **both**
outputs together, inspect the preview for accents and descenders, run the tests,
and rebuild the program. `--shadow-preview build/font/shadows.png` adds a
comparison of original and matching soft masks.

To add letters, extend the mapping in `ru_encoding.py` and allocate free slots
with room for system copies. Check the complete field character list for aliases
and collisions. Update the runtime UTF-8 matching if characters outside the
current two-byte UTF-8 alphabet are introduced. Keep encoding, glyph tables,
metrics and tests in agreement; do not edit generated bitmaps by hand.

## Translation sources and export

`lang/ru_translation.tsv` is the editable EN/DE/FR/RU table. Edit its `ru` column;
`speaker` is informational. Other columns preserve destination keys and budgets.
Use `{br}` inside this table for line breaks and preserve raw `{hex}` commands.
Empty Russian cells fall back to each destination's own English original.

The table and the English references `en.tsv`, `en_sys.tsv`, `en_btl.tsv`,
`en_radio.tsv` and `en_reference.tsv` are local work files and are not part of
the repository, because they contain the original English game text (everyone
brings their own disc). `tools/export_english.py` recreates the references from
an extracted USA disc; the translators keep the table. The runtime files
`ru.tsv`, `ru_sys.tsv`, `ru_btl.tsv`, `ru_radio.tsv` and `sub_ru.tsv` are in the
repository.

Validate without writing any output:

```sh
python3 -B tools/ru_translation.py --check
```

Export validated translations to a separate directory for review:

```sh
python3 -B tools/ru_translation.py --output-dir build/ru-export
```

Omitting `--output-dir` updates the five runtime TSVs in `lang`. Battle and radio
exports contain encoded bytes padded to the original byte budget. The tools
validate commands, line limits and encoded sizes before writing any output.
The current table covers 13,859 groups and 17,029 destination records.

`python3 -B tools/ru_translation.py merge --disc-dir /path/to/disc1` recreates
the editing table with **empty Russian cells**, including speaker information
from the USA scripts. Preserve your existing translated table before using this
initialization command. It is not needed for ordinary translation edits.

## Russian textures

The ten PNGs in `lang/ru_tex` use the upstream content-key naming scheme and are
selected only for `ru`. They take precedence over optional HD replacements and
remain active with HD textures disabled. Upstream's shared `lang/all_tex` images
are retained. The Windows texture loader keeps filesystem paths in UTF-16, so
discovery, WIC decoding and texture dumps work in Cyrillic directories too.
Existing PCSX2 PNG/DDS parsing, GS alpha handling and pack priorities are retained.

## Validation

From the project root:

```sh
python3 -B tools/test_ru_glyphs.py
python3 -B tools/test_ru_runtime.py
python3 -B tools/test_language_compat.py
python3 -B tools/test_ru_translation.py
python3 -B tools/test_dialogue_speakers.py
python3 -B tools/test_export_english.py
python3 -B tools/test_texrep_paths.py
python3 -B tools/ru_translation.py --check
```

The basic C++ runtime tests require a native C++20 compiler with GNU-compatible
section garbage collection. They use temporary synthetic EE memory and stub
unused Windows APIs. Font-layout samples are independent of the complete Russian
translation. Field lookup and battle layout tests additionally use the project's
locally generated `generated/main` functions; they explicitly skip if those are
absent. No ISO is needed at test execution time.

The texture tests require LLVM-MinGW and Windows, or Wine on Linux, plus Pillow.
Set `LLVM_MINGW` to the toolchain root or its `bin` directory if it is not bundled
or on PATH. They test actual WIC decoding, language/HD priority, PCSX2 PNG alpha,
reload and dumps in ASCII and Cyrillic paths. They do not require a GPU or ISO.

Finish by building with the project's normal toolchain and checking new messages
in game: mixed Latin/Cyrillic text, all letters, battle tutorial, shop signs,
field-menu Yu, multiple dialogue pages and subtitles. Automated layout and loader
checks do not replace visual validation of the complete game renderer.

### Recorded validation

The implementation at source revision
`29dd80f0130a3c1be0685ba560db48f0537162e3` passed 109 tests across the seven
suites listed above, including the generated-game field and battle regressions
and the Windows texture-loader tests under Wine with ANSI code page 1252.
The compatibility tests exercise the existing EN/DE/FR/ES encoding paths,
selective extra-letter patching, shop signs and shadow-bank preservation.

Translation validation accepted all 13,859 editing groups and 17,029 destination
records. Export to a temporary directory reproduced all five checked-in Russian
runtime TSVs byte for byte. Regenerating the font with the bundled Source Sans 3
Medium and Pillow 13.0.0 reproduced both the C++ header and Python metrics
exactly.

A complete Windows x64 cross-build with LLVM-MinGW 20261202 on Linux succeeded.
The fork maintainer then launched that executable from the local
`build/release` directory and reported that the game worked correctly. This is
a general manual play check of the tested build, supplementing the automated
encoding, layout and texture-loader regressions.

The tested executable has SHA-256
`0d2c8317bd0e89f5aff38448ad8a945b395db919d6f5544b7e0f27c350cef367`.
Build output and generated game sources remain local and are excluded from Git.
