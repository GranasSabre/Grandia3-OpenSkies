"""Run with: python3 -B tools/test_ru_glyphs.py"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from ru_encoding import (
    ALPHABET, CHARLIST_PREFIX, EXTRA_GLYPHS, EXTRA_LATIN, GLYPHS,
    field_aliases, field_codes, pair_bytes, wide_unit,
)
from ru_font_metrics import METRICS, METRICS_BY_GLYPH


class RussianGlyphMapTests(unittest.TestCase):
    def test_all_cyrillic_letters_have_distinct_nonoverlapping_slots(self):
        self.assertEqual(len(ALPHABET), 66)
        self.assertEqual(len(GLYPHS), 66)
        self.assertEqual(len(set(GLYPHS.values())), 66)
        self.assertFalse(set(GLYPHS.values()) & {glyph + 0x20 for glyph in GLYPHS.values()})

    def test_pair_code_resolves_both_script_and_system_glyph_indices(self):
        for char, glyph in GLYPHS.items():
            lead, marker = pair_bytes(char)
            self.assertEqual(marker, 0xF0)
            # The game's F0 pair decoder yields font code lead + 0xB0;
            # subtracting the script's 0x20 bias must select this glyph.
            self.assertEqual(lead + 0xB0 - 0x20, glyph)
            self.assertEqual(wide_unit(char) - 0x20, glyph)

    def test_field_codes_are_read_by_actual_glyph_index(self):
        entries = [CHARLIST_PREFIX[i:i + 2] for i in range(0, len(CHARLIST_PREFIX), 2)]
        while len(entries) < max(GLYPHS.values()) - 0x98 + 1:
            index = len(entries)
            entries.append(bytes((0x81, 0x40 + index % 0x3F)))
        lines = [b"".join(entries[i:i + 16]) for i in range(0, len(entries), 16)]
        with tempfile.TemporaryDirectory() as directory:
            gr3 = Path(directory) / "GR3.MDT"
            gr3.write_bytes(b"header" + b"\r\n".join(lines) + b"\r\n")
            codes = field_codes(gr3)
        for char, glyph in GLYPHS.items():
            self.assertEqual(codes[char], entries[glyph - 0x98])

    def test_original_field_list_has_one_russian_alias(self):
        fixture = Path(__file__).with_name('testdata') / 'gr3_field_chars.hex'
        raw = bytes.fromhex(fixture.read_text(encoding='ascii'))
        with tempfile.TemporaryDirectory() as directory:
            gr3 = Path(directory) / 'GR3.MDT'
            # Adjacent subfile bytes must never be interpreted as more aliases.
            gr3.write_bytes(raw + b'\0' + bytes.fromhex('e079e079'))
            self.assertEqual(field_codes(gr3)['ю'], bytes.fromhex('e079'))
            self.assertEqual(field_aliases(gr3), {'ю': (0x15D,)})

    def test_field_alias_must_not_overwrite_another_russian_glyph(self):
        fixture = Path(__file__).with_name('testdata') / 'gr3_field_chars.hex'
        raw = bytes.fromhex(fixture.read_text(encoding='ascii'))
        lines = raw.split(b'\r\n')
        # Put another E079 in я's primary slot (font code glyph + 0x20).
        code = GLYPHS['я'] + 0x20
        line = bytearray(lines[code // 16])
        offset = (code % 16) * 2
        line[offset:offset + 2] = bytes.fromhex('e079')
        lines[code // 16] = bytes(line)
        with tempfile.TemporaryDirectory() as directory:
            gr3 = Path(directory) / 'GR3.MDT'
            gr3.write_bytes(b'\r\n'.join(lines))
            with self.assertRaisesRegex(ValueError, 'overlaps a reserved glyph'):
                field_aliases(gr3)


class RussianBuildToolsTests(unittest.TestCase):
    def test_build_encoders_metrics_and_german_fallback(self):
        root = Path(__file__).resolve().parents[1]
        code = r'''
import sys
sys.path.insert(0, 'tools')
import btl_text, make_lang, make_radio, make_sys
from ru_encoding import ALPHABET, pair_bytes
from ru_font_metrics import METRICS
for char in ALPHABET:
    pair = pair_bytes(char)
    assert btl_text.encode(char) == pair
    assert make_radio.encode(char) == pair
    assert make_lang.encode(char) == pair
    assert make_lang.controls(pair) == []
    assert make_sys.nbytes(char) == 3  # pair + NUL
    assert make_sys.nbytes(char, wide=True) == 2  # u16 units + NUL
wt = bytes([237, 4]) * 0x1C0  # signed offset must not be read as advance
assert btl_text.width('A', wt) == METRICS['A'][2] + 1
assert btl_text.width('Я', wt) == METRICS['Я'][2] + 1
assert make_sys.width('AЯ', wt) == METRICS['A'][2] + METRICS['Я'][2] + 2
assert make_lang.pages(make_lang.encode('AЯ'), wt) == [(METRICS['A'][2] + METRICS['Я'][2] + 2, 1)]
mixed = 'Я!.,:;a 12'
mixed_width = sum(METRICS[ch][2] + 1 for ch in mixed)
assert btl_text.width(mixed, wt) == mixed_width
assert make_sys.width(mixed, wt) == mixed_width
assert make_lang.pages(make_lang.encode(mixed), wt) == [(mixed_width, 1)]
assert make_lang.encode('ä') == bytes([0xD8])
assert btl_text.encode('ä') == bytes([0xB8])
assert make_radio.encode('ä') == bytes([0xB8])
'''
        result = subprocess.run([sys.executable, '-B', '-c', code], cwd=root,
                                env={**os.environ, 'G3_LANG': 'ru'}, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


class GeneratedHeaderTests(unittest.TestCase):
    def test_reused_french_slots_match_ascii_signs_with_their_metrics_and_shadows(self):
        header = Path(__file__).resolve().parents[1] / 'runtime/src/ee/ru_glyph_data.h'
        text = header.read_text(encoding='ascii')
        table = text.split('static const FontGlyph FONT_TABLE[] = {', 1)[1].split('};', 1)[0]
        entries = {int(glyph, 16): tuple(map(int, (offset, advance, bitmap, shadow)))
                   for glyph, offset, advance, bitmap, shadow in re.findall(
                       r'\{0x([0-9A-F]+), (-?\d+), (\d+), BITMAPS\[(\d+)\], SHADOW_BITMAPS\[(\d+)\]\}', table)}
        ink_section = text.split('static const unsigned char BITMAPS', 1)[1].split('};', 1)[0]
        shadow_section = text.split('static const unsigned char SHADOW_BITMAPS', 1)[1].split('};', 1)[0]
        ink = bytes(int(value, 16) for value in re.findall(r'0x([0-9A-F]{2})', ink_section))
        shadows = bytes(int(value, 16) for value in re.findall(r'0x([0-9A-F]{2})', shadow_section))
        for original, sign, slot in (('À', '+', 0xAB), ('Ç', '-', 0xAC)):
            with self.subTest(slot=hex(slot), sign=sign):
                self.assertEqual(METRICS[original], (slot, *METRICS[sign][1:]))
                offset, advance, bitmap, shadow = entries[slot]
                sign_offset, sign_advance, sign_bitmap, sign_shadow = entries[ord(sign) - 0x20]
                self.assertEqual((offset, advance), (sign_offset, sign_advance))
                self.assertEqual(ink[bitmap * 128:(bitmap + 1) * 128],
                                 ink[sign_bitmap * 128:(sign_bitmap + 1) * 128])
                self.assertEqual(shadows[shadow * 32:(shadow + 1) * 32],
                                 shadows[sign_shadow * 32:(sign_shadow + 1) * 32])

    def test_regeneration_renders_signs_only_in_the_two_reused_slots(self):
        try:
            from PIL import ImageFont
            from ru_glyphs import FONT_SIZE, SUPERSAMPLE, font_path, generate, render_character
        except ImportError as error:
            self.skipTest(str(error))
        from unittest.mock import patch

        font_file = font_path(None)
        font = ImageFont.truetype(font_file, round(FONT_SIZE * SUPERSAMPLE))
        codes = {char: bytes.fromhex('8140') for char in ALPHABET}
        with patch('ru_glyphs.read_font', return_value=({}, {})), \
                patch('ru_glyphs.field_codes', return_value=codes):
            _, _, entries, _ = generate('unused.MDT', font_file)
        entries = {entry[0]: entry for entry in entries}
        replacements = {'À': '+', 'Ç': '-'}
        for char in EXTRA_LATIN:
            with self.subTest(char=char):
                bitmap, offset, advance = render_character(font, replacements.get(char, char))
                entry = entries[char]
                self.assertEqual(entry[1], EXTRA_GLYPHS[char])
                self.assertEqual(entry[3:], (offset, advance, bitmap))

    def test_checked_in_header_covers_full_mapping_without_truncation(self):
        header = Path(__file__).resolve().parents[1] / 'runtime/src/ee/ru_glyph_data.h'
        text = header.read_text(encoding='ascii')
        entries = re.findall(
            r'\{"([^\"]+)", 0x([0-9A-F]+), 0x([0-9A-F]+), (-?\d+), (\d+), BITMAPS\[(\d+)\], SHADOW_BITMAPS\[(\d+)\]\}', text)
        self.assertEqual(len(entries), len(ALPHABET))
        for char, (utf8, glyph, field, offset, advance, index, shadow_index) in zip(ALPHABET, entries):
            self.assertEqual(bytes.fromhex(utf8.replace('\\x', '')).decode(), char)
            self.assertEqual(int(glyph, 16), GLYPHS[char])
            self.assertEqual(int(index), 95 + len(EXTRA_LATIN) + ALPHABET.index(char))
            self.assertEqual(index, shadow_index)
            self.assertEqual((int(glyph, 16), int(offset), int(advance)), METRICS[char])
        self.assertEqual(len(METRICS), 95 + len(EXTRA_LATIN) + len(ALPHABET))
        self.assertEqual(len(METRICS_BY_GLYPH), len(METRICS))
        self.assertEqual({char for char in METRICS if char in EXTRA_GLYPHS}, set(EXTRA_LATIN))
        self.assertIn('static const FontGlyph FONT_TABLE[]', text)
        aliases = text.split('static const FontGlyph FIELD_ALIASES[] = {', 1)[1].split('};', 1)[0]
        self.assertEqual(re.findall(
            r'\{0x([0-9A-F]+), (-?\d+), (\d+), BITMAPS\[(\d+)\], SHADOW_BITMAPS\[(\d+)\]\}', aliases),
            [('15D', str(METRICS['ю'][1]), str(METRICS['ю'][2]), '185', '185')])
        compiler = shutil.which('c++') or shutil.which('g++')
        if not compiler:
            self.skipTest('C++ compiler unavailable')
        result = subprocess.run([compiler, '-std=c++20', '-fsyntax-only', '-x', 'c++', str(header)],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_soft_masks_are_in_sync_with_every_generated_ink_cell(self):
        try:
            from ru_glyphs import packed, render_shadow
        except ImportError as error:
            self.skipTest(str(error))
        header = Path(__file__).resolve().parents[1] / 'runtime/src/ee/ru_glyph_data.h'
        text = header.read_text(encoding='ascii')
        ink_section = text.split('static const unsigned char BITMAPS', 1)[1].split('};', 1)[0]
        shadow_section = text.split('static const unsigned char SHADOW_BITMAPS', 1)[1].split('};', 1)[0]
        ink = bytes(int(v, 16) for v in re.findall(r'0x([0-9A-F]{2})', ink_section))
        shadow = bytes(int(v, 16) for v in re.findall(r'0x([0-9A-F]{2})', shadow_section))
        self.assertEqual(len(ink), len(METRICS) * 128)
        self.assertEqual(len(shadow), len(METRICS) * 32)
        for i, char in enumerate(METRICS):
            raw = ink[i * 128:(i + 1) * 128]
            cell = [[(raw[y * 8 + x // 2] >> (4 if x & 1 else 0)) & 15
                     for x in range(16)] for y in range(16)]
            self.assertEqual(packed(render_shadow(cell)), shadow[i * 32:(i + 1) * 32], char)

    def test_soft_mask_is_blank_for_space_and_surrounds_a_thin_stroke(self):
        try:
            from ru_glyphs import packed, render_shadow
        except ImportError as error:
            self.skipTest(str(error))
        blank = [[0] * 16 for _ in range(16)]
        self.assertEqual(packed(render_shadow(blank)), bytes(32))
        stroke = [row[:] for row in blank]
        for y in range(4, 12):
            stroke[y][7] = stroke[y][8] = 15
        mask = render_shadow(stroke)
        self.assertEqual(len(packed(mask)), 32)
        for row in mask:
            self.assertEqual(row, row[::-1])
            self.assertEqual(row[0], 0)
            self.assertEqual(row[-1], 0)
        self.assertGreater(mask[3][3], mask[3][2])
        self.assertGreater(mask[3][2], 0)  # halo extends sideways beyond the ink
        self.assertGreater(mask[1][3], 0)  # and above it
        self.assertEqual(mask, mask[::-1])

    def test_rasterization_pack_roundtrip_and_cell_width(self):
        try:
            from PIL import ImageFont
            from ru_glyphs import (
                ASCII, EXTRA_LATIN as GLYPH_EXTRA, FONT_SIZE, SUPERSAMPLE,
                font_path, packed, render_character,
            )
            font = ImageFont.truetype(font_path(None), round(FONT_SIZE * SUPERSAMPLE))
        except (ImportError, FileNotFoundError) as error:
            self.skipTest(str(error))
        for char in ASCII + GLYPH_EXTRA + ALPHABET:
            glyph, offset, advance = render_character(font, char)
            raw = packed(glyph)
            self.assertEqual(len(raw), 128)
            unpacked = [[(raw[y * 8 + x // 2] >> (4 if x & 1 else 0)) & 15
                         for x in range(16)] for y in range(16)]
            self.assertEqual(unpacked, glyph)
            columns = [x for x in range(16) if any(row[x] for row in glyph)]
            if char != ' ':
                self.assertTrue(columns, char)
                self.assertLessEqual(max(columns) - min(columns) + 1, 16, char)
            self.assertTrue(-128 <= offset <= 127, char)
            self.assertTrue(1 <= advance <= 12, (char, advance))


if __name__ == "__main__":
    unittest.main()
