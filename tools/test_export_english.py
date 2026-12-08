"""Run with: python3 -B tools/test_export_english.py"""
import contextlib
import csv
import io
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch

import export_english as english


class EnglishExtractionTests(unittest.TestCase):
    def test_dialogue_keeps_control_arguments_and_special_glyphs(self):
        raw = bytes.fromhex('688941a008130dff49f0070e000d00')
        text = english.checked_text(raw, 'dialogue')
        self.assertEqual(text, 'Hi! \\n{130dff}{49f0}{07}{0e000d00}')

    def test_system_special_glyph_is_not_an_ascii_letter(self):
        raw = b'Power:I\xf0I\xf0\x80!'
        self.assertEqual(english.checked_text(raw, 'system'), 'Power:{49f0}{49f0} !')

    def test_spaces_differ_between_field_and_font_codes(self):
        self.assertEqual(english.checked_text(b'A B\n', 'field'), 'A B\\n')
        self.assertEqual(english.checked_text(b'A\x80B\n', 'system'), 'A B\\n')
        self.assertEqual(english.checked_text(b'A B', 'system'), 'A{20}B')

    def test_wide_unknown_glyph_keeps_both_bytes(self):
        self.assertEqual(english.checked_text(bytes.fromhex('59008000d000'), 'wide'), 'Y {d000}')
        with self.assertRaisesRegex(ValueError, 'odd-length'):
            english.decode(b'A', 'wide')

    def test_battle_name_placeholder_and_line_break(self):
        raw = bytes.fromhex('1600030080476f211f004f4b82')
        self.assertEqual(english.checked_text(raw, 'battle'), '{16000300} Go!\\nOK{82}')
        with self.assertRaisesRegex(ValueError, 'truncated'):
            english.decode(b'\x16\x00\x03', 'battle')

    def test_radio_keeps_speaker_padding_and_final_break(self):
        self.assertEqual(english.checked_text(b'Yuki\x08Go!\x80\x80\x08', 'radio'), 'Yuki\\nGo!  \\n')

    def test_literal_markup_characters_are_escaped(self):
        raw = b'{a}\\n'
        self.assertEqual(english.checked_text(raw, 'field'), '{7b}a{7d}{5c}n')

    def test_descriptions_preserve_empty_lines_and_original_length(self):
        raw = b'One\0\0Two\0'
        gr3 = b'\0' * 0x20 + raw
        prefix = ('d', '0', '20', '%x' % len(raw))
        text = english.system_text(prefix, gr3, {}, Path('.'))
        self.assertEqual(text, 'One\\n\\nTwo\\n')
        self.assertEqual(english.encode(text, 'description'), raw)

    def test_resident_strings_are_checked_against_original_hash(self):
        raw = b'Potion'
        gr3 = b'\0' * 0x20 + raw + b'\0'
        self.assertEqual(english.system_text(('g', '0', '20', '%x' % english.fnv32(raw)), gr3, {}, Path('.')), 'Potion')
        with self.assertRaisesRegex(ValueError, 'hash mismatch'):
            english.system_text(('g', '0', '20', '0'), gr3, {}, Path('.'))

    def test_speaker_offset_is_verified(self):
        gr3 = bytearray(0x40)
        struct.pack_into('<I', gr3, 4, 0x10)
        gr3[0x20:0x24] = b'Y\0\0\0'
        self.assertEqual(english.system_text(('w', '4', '10', '10'), gr3, {}, Path('.')), 'Y')
        with self.assertRaisesRegex(ValueError, 'offset mismatch'):
            english.system_text(('w', '4', '10', '12'), gr3, {}, Path('.'))

    def test_map_fingerprint_matches_runtime_and_preserves_units(self):
        data = bytearray(0x300)
        struct.pack_into('<II', data, 0x80, 0xA0001350, 0x280)
        base = 0x200
        struct.pack_into('<4I', data, base, 1, 0, 0x10, 0x14)
        data[base + 0x10] = 2
        struct.pack_into('<I', data, base + 0x14, 0x18)
        data[base + 0x18:base + 0x1C] = bytes.fromhex('59008000')
        key, strings = english.map_table(bytes(data))
        self.assertEqual(key, english.fnv32(data[base:base + 0x1C]))
        self.assertEqual(english.system_text(('m', '%x' % key, '0', '0'), b'', {key: strings}, Path('.')), 'Y ')

    def test_missing_terminator_and_hash_collision_are_rejected(self):
        with self.assertRaisesRegex(ValueError, 'unterminated'):
            english.cstring(b'abc', 0)
        with self.assertRaisesRegex(ValueError, 'outside source'):
            english.cstring(b'abc', 4)
        with self.assertRaisesRegex(ValueError, 'hash collision'):
            english.add_unique({1: b'a'}, 1, b'b', 'dialogue')


class EnglishExportTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.lang = self.root / 'lang'
        self.lang.mkdir()
        self.output = self.root / 'english'
        self.dialogue = bytes.fromhex('68858c8c8f41')  # Hello!
        self.key = '%016x' % english.fnv64(self.dialogue)
        self.battle = bytes.fromhex('16000300804f4b1f00476f21')
        self.radio = b'Yuki\x08Go!\x08'
        self.gr3 = b'\0' * 0x40 + b'Potion\0'
        self.gr3 = self.gr3.ljust(0x80, b'\0') + self.battle
        for language in ('de', 'fr'):
            (self.lang / (language + '.tsv')).write_text(self.key + '\tTranslation\n', encoding='utf-8')
            (self.lang / (language + '_sys.tsv')).write_text('g\t4\t40\t%x\tTranslation\n' % english.fnv32(b'Potion'), encoding='utf-8')
            (self.lang / (language + '_btl.tsv')).write_text('k\t80\t%x\t%x\t{%s}\n' % (len(self.battle), english.fnv32(self.battle), self.battle.hex()), encoding='utf-8')
            (self.lang / (language + '_radio.tsv')).write_text('%s\t%s\n' % (self.radio.hex(), self.radio.hex()), encoding='utf-8')
            (self.lang / ('sub_' + language + '.tsv')).write_text('1\t0.00\t1.00\tTranslation\n', encoding='utf-8')
        (self.lang / 'sub_en.tsv').write_text('1\t0.00\t1.00\tEnglish subtitle!\n', encoding='utf-8')
        self.messages = {english.fnv64(self.dialogue): self.dialogue}

    def export(self, check=False, radio=None):
        game = (self.messages, {}, {self.radio} if radio is None else radio, self.gr3)
        with patch.object(english, 'unpack_game', return_value=game), contextlib.redirect_stdout(io.StringIO()):
            english.export(self.root, self.lang, self.output, self.root / 'unused-extractor', 1, check)

    def test_full_export_uses_original_text_and_preserves_source_files(self):
        before = {p.name: p.read_bytes() for p in self.lang.iterdir()}
        self.export()
        self.assertIn(self.key + '\tHello!\n', (self.output / 'en.tsv').read_text())
        self.assertIn('{%s}' % self.battle.hex(), (self.output / 'en_btl.tsv').read_text())
        self.assertIn('%s\t%s' % (self.radio.hex(), self.radio.hex()), (self.output / 'en_radio.tsv').read_text())
        with (self.output / 'en_reference.tsv').open() as stream:
            rows = list(csv.DictReader(stream, delimiter='\t'))
        self.assertEqual(len(rows), 5)
        self.assertEqual(next(r['en'] for r in rows if r['file'] == 'en_btl.tsv'), '{16000300} OK{br}Go!')
        self.assertEqual(rows[-1]['en'], 'English subtitle!')
        self.assertEqual(before, {p.name: p.read_bytes() for p in self.lang.iterdir()})

    def test_dialogue_without_a_translation_is_also_exported(self):
        extra = bytes.fromhex('628f8e959341')  # Bonus!
        self.messages[english.fnv64(extra)] = extra
        self.export()
        self.assertIn('%016x\tBonus!\n' % english.fnv64(extra), (self.output / 'en.tsv').read_text())

    def test_subtitles_with_identical_times_keep_distinct_target_keys(self):
        (self.lang / 'sub_en.tsv').write_text(
            '1\t0.00\t1.00\tFirst\n1\t0.00\t1.00\tSecond\n', encoding='utf-8')
        self.export()
        with (self.output / 'en_reference.tsv').open() as stream:
            rows = [row for row in csv.DictReader(stream, delimiter='\t') if row['file'] == 'sub_en.tsv']
        self.assertEqual([(row['key'], row['en']) for row in rows],
                         [('1:0.00:1.00', 'First'), ('1:0.00:1.00#2', 'Second')])

    def test_source_verification_failure_does_not_write_outputs(self):
        with self.assertRaisesRegex(ValueError, 'radio source not found'):
            self.export(radio=set())
        self.assertFalse(self.output.exists())

    def test_check_detects_modified_output_without_rewriting(self):
        self.export()
        self.export(check=True)
        output = self.output / 'en.tsv'
        changed = output.read_bytes().replace(b'Hello!', b'Other!')
        output.write_bytes(changed)
        with self.assertRaisesRegex(ValueError, 'differs from extracted original'):
            self.export(check=True)
        self.assertEqual(output.read_bytes(), changed)


if __name__ == '__main__':
    unittest.main()
