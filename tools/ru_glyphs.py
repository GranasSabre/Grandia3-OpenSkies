#!/usr/bin/env python3
"""Build the RU-mode bitmap font and a preview from one Cyrillic-capable TTF/OTF.

Usage:
  python ru_glyphs.py <GR3.MDT> <preview.png> [text ...]
      --emit-header runtime/src/ee/ru_glyph_data.h
      --emit-metrics tools/ru_font_metrics.py

All printable ASCII, Russian letters, and the German/French fallback slots are
rasterized from the same font. In RU, the À/Ç slots render +/- respectively.
Original game glyph indices and the field-menu character map are retained.
The generated bitmaps are 16x16 4 bpp cells,
with matching 8x8 masks for the game's separate soft-shadow font.
"""
import argparse
from pathlib import Path

from PIL import Image, ImageDraw, ImageFilter, ImageFont, __version__ as PILLOW_VERSION

from ru_encoding import (
    ALPHABET, EXTRA_GLYPHS, EXTRA_LATIN, GLYPHS, field_aliases, field_codes,
)

CELL = 16
SHADOW_CELL = 8
SHADOW_BLUR = 1.0  # native 16px cell; the game enlarges this mask when drawing
SHADOW_FONT_DELTA = 0xE400  # align128(0x20 + 0x380 + 448 * 128)
SUPERSAMPLE = 4
FONT_SIZE = 14.5
BASELINE = 12.25
SPACE_ADVANCE = 4
MAX_ADVANCE = 12
DEFAULT_LINES = (
    "Привет, мир! Ёжик съел яблоко.",
    "Широкий тест: АБВГДЕЁЖЗИЙКЛМНОПРСТУФХЦЧШЩЪЫЬЭЮЯ",
    "абвгдеёжзийклмнопрстуфхцчшщъыьэюя",
    "ABC abc 0123456789 !?.:,; ()[]{}+-=/\\",
    "ЖЩЫЙ / Ялта: 100%? - нет. \"Цифры 123, знаки!\"",
    "AVATAR To Wa Yo / 11.11.2026 / ёж, Ёлка, шрифт.",
    "äöü ÄÖÜ ß - немецкий fallback",
    "Слоты 0xAB / 0xAC: 10 À 5 = 15; 10 Ç 5 = 5.",
)
ASCII = ''.join(chr(code) for code in range(0x20, 0x7F))
ASCII_GLYPHS = {
    char: (0x60 if char == ' ' else ord(char) - 0x20)
    for char in ASCII
}
# Restore the field menu's original SJIS 817B/817C signs in RU only.
# Keep the input keys/slots so encoders and width checks use the same mapping;
# rasterize both the ink and its metrics from the replacement character.
RU_GLYPH_REPLACEMENTS = {'À': '+', 'Ç': '-'}


def read_font(path):
    data = Path(path).read_bytes()
    signature = bytes.fromhex("fb05fa03fe04fd0afd0afe0cfe0cfe02")
    table = data.find(signature)
    if table < 0:
        raise ValueError("font signature not found in GR3.MDT")
    glyphs, widths = {}, {}
    for index in range(0x1C0):
        raw = data[table + 0x380 + index * 128:table + 0x380 + (index + 1) * 128]
        glyphs[index] = [[(raw[y * 8 + x // 2] >> (4 if x & 1 else 0)) & 15
                          for x in range(16)] for y in range(16)]
        offset = data[table + index * 2]
        widths[index] = (offset - 256 if offset > 127 else offset,
                         data[table + index * 2 + 1])
    return glyphs, widths


def font_path(value):
    if value:
        return value
    bundled = Path(__file__).with_name("SourceSans3-Medium.ttf")
    if bundled.exists():
        return str(bundled)
    for path in (
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
    ):
        if Path(path).exists():
            return path
    raise FileNotFoundError("no Cyrillic-capable TTF/OTF found; pass --font")


def _quantize(image, size=CELL):
    small = image.resize((size, size), Image.Resampling.BOX)
    return [[min(15, (small.getpixel((x, y)) * 15 + 127) // 255)
             for x in range(size)] for y in range(size)]


def render_shadow(glyph):
    """Build the soft-font mask from the final ink, in the same cell coordinates.

    Grow by one native pixel before blurring so thin strokes have a continuous
    backdrop. Downsample only afterwards: the game stores the soft font at half
    resolution and draws it enlarged around the main glyph's centre.
    """
    ink = Image.frombytes("L", (CELL, CELL),
                          bytes(value * 17 for row in glyph for value in row))
    ink = ink.filter(ImageFilter.MaxFilter(3))
    return _quantize(ink.filter(ImageFilter.GaussianBlur(SHADOW_BLUR)), SHADOW_CELL)


def render_character(font, char):
    """Return (4bpp pixels, signed x bearing, integer advance) for a glyph.

    Ink is centred in its 16px source cell. The metric offset reverses that
    centring at draw time, preserving the TTF's left bearing and per-character
    advance while keeping the atlas layout compact.
    """
    box = ImageDraw.Draw(Image.new("L", (1, 1))).textbbox(
        (0, 0), char, font=font, anchor="ls")
    raw_advance = font.getlength(char) / SUPERSAMPLE
    if char == ' ':
        blank = [[0] * CELL for _ in range(CELL)]
        return blank, 0, max(SPACE_ADVANCE, int(round(raw_advance)))

    ink_width = box[2] - box[0]
    if ink_width <= 0:
        raise ValueError("font has an empty glyph for %r" % char)
    raw_ink_width = ink_width / SUPERSAMPLE
    x_scale = min(1.0, MAX_ADVANCE / raw_advance, (CELL - 1) / raw_ink_width)
    scaled_width = max(1, int(round(ink_width * x_scale)))
    advance = max(1, int(round(raw_advance * x_scale)))

    # Rasterize against the TTF origin, then centre the cropped ink. The metric
    # offset reverses that centring so the game places it at the font's bearing.
    ink = Image.new("L", (ink_width, CELL * SUPERSAMPLE), 0)
    ImageDraw.Draw(ink).text((-box[0], BASELINE * SUPERSAMPLE),
                             char, font=font, fill=255, anchor="ls")
    if scaled_width != ink_width:
        ink = ink.resize((scaled_width, CELL * SUPERSAMPLE), Image.Resampling.BOX)
    cell_x = int(round((CELL - scaled_width / SUPERSAMPLE) / 2))
    canvas = Image.new("L", (CELL * SUPERSAMPLE, CELL * SUPERSAMPLE), 0)
    canvas.paste(ink, (cell_x * SUPERSAMPLE, 0))
    bearing = box[0] / SUPERSAMPLE * x_scale
    offset = int(round(bearing - cell_x))
    if not -128 <= offset <= 127:
        raise ValueError("horizontal bearing for %r does not fit the game metric" % char)
    return _quantize(canvas), offset, advance


def render_cyrillic(font, char):
    """Compatibility helper used by the rasterization tests."""
    return render_character(font, char)[0]


def packed(glyph):
    out = bytearray()
    for row in glyph:
        for x in range(0, len(row), 2):
            out.append(row[x] | (row[x + 1] << 4))
    return out


def utf8_literal(char):
    return "".join("\\x%02X" % byte for byte in char.encode("utf-8"))


def generate(gr3, font_file):
    game_glyphs, widths = read_font(gr3)
    codes = field_codes(gr3)
    font = ImageFont.truetype(font_file, round(FONT_SIZE * SUPERSAMPLE))

    font_entries = []
    for char in ASCII:
        bitmap, offset, advance = render_character(font, char)
        font_entries.append((char, ASCII_GLYPHS[char], 0, offset, advance, bitmap))
    for char in EXTRA_LATIN:
        bitmap, offset, advance = render_character(font, RU_GLYPH_REPLACEMENTS.get(char, char))
        font_entries.append((char, EXTRA_GLYPHS[char], 0, offset, advance, bitmap))

    russian_entries = []
    for char in ALPHABET:
        bitmap, offset, advance = render_character(font, char)
        russian_entries.append((char, GLYPHS[char], int.from_bytes(codes[char], "big"),
                                offset, advance, bitmap))
    return game_glyphs, widths, font_entries, russian_entries


def preview(game_glyphs, widths, font_entries, russian_entries, lines, out):
    entries = {entry[0]: entry for entry in font_entries + russian_entries}
    scale = 4
    margin_x, margin_y, line_height = 8, 2, 20
    rendered = []
    for text in lines:
        width = sum(entries[ch][4] for ch in text) + 2 * margin_x
        image = Image.new("RGB", ((width + 24) * scale, line_height * scale),
                          (20, 30, 60))
        pen_x = margin_x
        for char in text:
            entry = entries.get(char)
            if entry:
                glyph, offset, advance = entry[5], entry[3], entry[4]
                for y, row in enumerate(glyph):
                    for x, value in enumerate(row):
                        if value:
                            color = (value * 17,) * 3
                            px, py = (pen_x + offset + x) * scale, (margin_y + y) * scale
                            image.paste(color, (px, py, px + scale, py + scale))
                pen_x += advance
            else:
                glyph, (offset, advance) = game_glyphs[ord(char) - 0x20], widths[ord(char) - 0x20]
                for y, row in enumerate(glyph):
                    for x, value in enumerate(row):
                        if value:
                            color = (value * 17,) * 3
                            px, py = (pen_x + offset + x) * scale, (margin_y + y) * scale
                            image.paste(color, (px, py, px + scale, py + scale))
                pen_x += advance
        rendered.append(image)

    result = Image.new("RGB", (max(im.width for im in rendered), sum(im.height for im in rendered)),
                       (20, 30, 60))
    y = 0
    for image in rendered:
        result.paste(image, (0, y))
        y += image.height
    result.save(out)


def shadow_preview(gr3, font_entries, russian_entries, lines, out, font_file):
    """Illustrate stale Japanese masks vs matching masks; not a GS screenshot.

    The field renderer draws the soft cell around the ink cell's centre at
    4/3 of its size, offset by +1,+1. Native blending, atlas padding and the
    sharp-text shader are not emulated here; in-game review is still needed.
    """
    data = Path(gr3).read_bytes()
    tbl = data.find(bytes.fromhex("fb05fa03fe04fd0afd0afe0cfe0cfe02"))
    header = tbl - 0x20 + SHADOW_FONT_DELTA
    expected = bytes.fromhex("a003000020000000c00110012000200008080202")
    if tbl < 0 or data[header:header + 20] != expected:
        raise ValueError("matching 8x8 soft-font bank not found in GR3.MDT")
    entries = {entry[0]: entry for entry in font_entries + russian_entries}
    scale, margin, line_height = 4, 12, 23
    width = max(sum(entries[ch][4] for ch in line) for line in lines) + 2 * margin
    title_height = 36
    panel_height = title_height + (len(lines) * line_height + 8) * scale
    result = Image.new("RGB", (width * scale, panel_height * 2), (151, 139, 119))
    title_font = ImageFont.truetype(font_file, 22)
    font_label = " ".join(title_font.getname())
    for fixed in (False, True):
        panel = Image.new("RGBA", (width * scale, panel_height), (151, 139, 119, 255))
        ImageDraw.Draw(panel).text(
            (margin * scale, 4),
            "После: маска " + font_label if fixed else "До: маска исходного японского символа",
            font=title_font, fill=(25, 22, 32, 255))
        for line_no, text in enumerate(lines):
            pen = margin
            y = title_height + (line_no * line_height + 3) * scale
            ink_cells = []
            for char in text:
                _, glyph, _, offset, advance, bitmap = entries[char]
                if fixed:
                    soft = packed(render_shadow(bitmap))
                else:
                    start = header + 0x3A0 + glyph * 32
                    soft = data[start:start + 32]
                alpha = Image.frombytes("L", (SHADOW_CELL, SHADOW_CELL), bytes(
                    ((byte >> shift) & 15) * 17 for byte in soft for shift in (0, 4)))
                soft_size = round(CELL * 4 / 3 * scale)
                alpha = alpha.resize((soft_size, soft_size), Image.Resampling.BILINEAR)
                shade = Image.new("RGBA", alpha.size, (12, 9, 35, 0))
                shade.putalpha(alpha)
                x = (pen + offset) * scale
                shift = round((CELL / 2 + 1) * scale - soft_size / 2)
                panel.alpha_composite(shade, (x + shift, y + shift))
                ink_cells.append((x, bitmap))
                pen += advance
            for x, bitmap in ink_cells:
                alpha = Image.frombytes("L", (CELL, CELL), bytes(
                    value * 17 for row in bitmap for value in row))
                alpha = alpha.resize((CELL * scale, CELL * scale), Image.Resampling.BILINEAR)
                ink = Image.new("RGBA", alpha.size, (255, 246, 192, 0))
                ink.putalpha(alpha)
                panel.alpha_composite(ink, (x, y))
        result.paste(panel.convert("RGB"), (0, panel_height if fixed else 0))
    result.save(out)


def write_header(font_entries, russian_entries, aliases, path, font_file):
    ordered = font_entries + russian_entries
    bitmap_indices = {(entry[0], entry[1]): i for i, entry in enumerate(ordered)}
    lines = [
        "#ifndef GRANDIA3_RU_GLYPH_DATA_H",
        "#define GRANDIA3_RU_GLYPH_DATA_H",
        "",
        "// Generated by tools/ru_glyphs.py; do not edit by hand.",
        "// Source: %s; em %.1f px; baseline %.2f px; max advance %d px; Pillow %s." %
        (Path(font_file).name, FONT_SIZE, BASELINE, MAX_ADVANCE, PILLOW_VERSION),
        "namespace ru_glyphs {",
        "struct Glyph { const char* utf8; unsigned short glyph; unsigned short field; signed char offset; unsigned char advance; const unsigned char* bitmap; const unsigned char* shadow; };",
        "struct FontGlyph { unsigned short glyph; signed char offset; unsigned char advance; const unsigned char* bitmap; const unsigned char* shadow; };",
        "",
        "static const unsigned char BITMAPS[%d][128] = {" % len(ordered),
    ]
    for entry in ordered:
        data = packed(entry[5])
        lines.append("    {")
        for row in range(8):
            chunk = ", ".join("0x%02X" % x for x in data[row * 16:(row + 1) * 16])
            lines.append("        %s," % chunk)
        lines.append("    },")
    lines += ["};", "", "// Matching soft-font cells: 8x8, 4 bpp; grow 1 px, blur %.1f px." % SHADOW_BLUR,
              "static const unsigned char SHADOW_BITMAPS[%d][32] = {" % len(ordered)]
    for entry in ordered:
        data = packed(render_shadow(entry[5]))
        lines.append("    {")
        for row in range(2):
            chunk = ", ".join("0x%02X" % x for x in data[row * 16:(row + 1) * 16])
            lines.append("        %s," % chunk)
        lines.append("    },")
    lines += ["};", "", "static const FontGlyph FONT_TABLE[] = {"]
    for char, glyph, _field, offset, advance, _bitmap in font_entries:
        idx = bitmap_indices[(char, glyph)]
        lines.append("    {0x%03X, %d, %d, BITMAPS[%d], SHADOW_BITMAPS[%d]}," %
                     (glyph, offset, advance, idx, idx))
    lines += ["};", "static const unsigned FONT_COUNT = sizeof(FONT_TABLE) / sizeof(FONT_TABLE[0]);",
              "", "static const Glyph TABLE[] = {"]
    for char, glyph, field, offset, advance, _bitmap in russian_entries:
        idx = bitmap_indices[(char, glyph)]
        lines.append('    {"%s", 0x%03X, 0x%04X, %d, %d, BITMAPS[%d], SHADOW_BITMAPS[%d]},' %
                     (utf8_literal(char), glyph, field, offset, advance, idx, idx))
    lines += ["};", "static const unsigned COUNT = sizeof(TABLE) / sizeof(TABLE[0]);",
              "", "// All duplicate Shift-JIS slots must show the same letter in field menus.",
              "static const FontGlyph FIELD_ALIASES[] = {"]
    count = 0
    for char, glyph, _field, offset, advance, _bitmap in russian_entries:
        idx = bitmap_indices[(char, glyph)]
        for alias in aliases.get(char, ()):
            lines.append("    {0x%03X, %d, %d, BITMAPS[%d], SHADOW_BITMAPS[%d]}," %
                         (alias, offset, advance, idx, idx))
            count += 1
    if not count:
        lines.append("    {},")  # Standard C++ does not allow zero-sized arrays.
    lines += [
        "};",
        "static const unsigned FIELD_ALIAS_COUNT = %d;" % count,
        "}  // namespace ru_glyphs",
        "",
        "#endif",
        "",
    ]
    Path(path).write_text("\n".join(lines), encoding="utf-8", newline="\n")
    print("generated %d printable/fallback glyphs and %d Russian glyphs from %s -> %s" %
          (len(font_entries), len(russian_entries), Path(font_file).name, path))


def write_metrics(font_entries, russian_entries, path, font_file):
    lines = [
        '"""Generated metrics for the RU-mode bitmap font; do not edit by hand."""',
        "FONT_NAME = %r" % Path(font_file).name,
        "FONT_SIZE = %.1f" % FONT_SIZE,
        "BASELINE = %.2f" % BASELINE,
        "MAX_ADVANCE = %d" % MAX_ADVANCE,
        "# Keys retain input characters; replaced RU slots use the rendered sign's metrics.",
        "METRICS = {",
    ]
    for char, glyph, _field, offset, advance, _bitmap in font_entries + russian_entries:
        lines.append("    %r: (0x%03X, %d, %d)," % (char, glyph, offset, advance))
    lines += [
        "}",
        "METRICS_BY_GLYPH = {glyph: (offset, advance) for glyph, offset, advance in METRICS.values()}",
        "",
    ]
    Path(path).write_text("\n".join(lines), encoding="utf-8", newline="\n")
    print("generated Python metrics -> %s" % path)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("gr3")
    parser.add_argument("preview")
    parser.add_argument("text", nargs="*")
    parser.add_argument("--font")
    parser.add_argument("--emit-header")
    parser.add_argument("--emit-metrics")
    parser.add_argument("--shadow-preview", help="illustration of old and matching soft masks")
    args = parser.parse_args()
    selected_font = font_path(args.font)
    aliases = field_aliases(args.gr3)
    game_glyphs, widths, font_entries, russian_entries = generate(args.gr3, selected_font)
    lines = args.text or list(DEFAULT_LINES)
    supported = set(ASCII) | set(EXTRA_LATIN) | set(ALPHABET)
    if any(char not in supported for line in lines for char in line):
        raise ValueError("preview text contains an unsupported character")
    preview(game_glyphs, widths, font_entries, russian_entries, lines, args.preview)
    if args.shadow_preview:
        shadow_preview(args.gr3, font_entries, russian_entries, lines, args.shadow_preview, selected_font)
        print("shadow comparison (illustration, not in-game capture): %s" % args.shadow_preview)
    if args.emit_header:
        write_header(font_entries, russian_entries, aliases, args.emit_header, selected_font)
    if args.emit_metrics:
        write_metrics(font_entries, russian_entries, args.emit_metrics, selected_font)
    print("preview: %s" % args.preview)


if __name__ == "__main__":
    main()
