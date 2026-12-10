"""Run with: python3 -B tools/test_dialogue_speakers.py"""
import contextlib
import io
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import dialogue_speakers as speakers
import scnr_text as scenario


def game_chunk(address, payload):
    chunk = struct.pack('<II', address, 0x180 + len(payload)) + bytes(0x178) + payload
    return bytes(0x80) + chunk


def gr3_fixture():
    names = ('??', 'Yuki', 'Rotts', 'Alfina', 'Wrong Portrait Field')
    indexes = (0, 1, 1, 2, 3)
    records_offset = 16
    names_offset = records_offset + 8 * len(indexes)
    data = bytearray(names_offset + 4 * len(names))
    struct.pack_into('<4I', data, 0, len(indexes), len(names), names_offset, records_offset)
    for code, index in enumerate(indexes):
        # A wrong +2 lookup would return the same incorrect name for everyone.
        struct.pack_into('<4H', data, records_offset + code * 8, 0, 4, 0, index)
    for index, name in enumerate(names):
        struct.pack_into('<I', data, names_offset + 4 * index, len(data))
        for char in name:
            data.extend(struct.pack('<H', 0x80 if char == ' ' else ord(char)))
        data.extend(b'\0\0')
    return game_chunk(0x03900000, data)


def text_bytes(text):
    return bytes(0xA0 if char == ' ' else ord(char) + 0x20 for char in text)


def message(code, raw, choice=False):
    return (b'\x0d' + (b'\x09' if choice else b'\x00')
            + struct.pack('<4HB', 0xFFFF, 0xFFFF, 120, 60, 2)
            + b'\x0e\x00' + struct.pack('<H', code) + raw + b'\x0d\xff\x00')


class SpeakerParsingTests(unittest.TestCase):
    def setUp(self):
        self.names = speakers.speaker_table(gr3_fixture())

    def resolve(self, code, raw, choice=False):
        script = bytes(0x80) + message(code, raw, choice)
        offset, actual = scenario.texts(script, False)[0]
        return speakers.message_speakers(script, offset, actual, self.names)

    def test_reads_name_at_descriptor_plus_six(self):
        self.assertEqual(self.names, (None, 'Yuki', 'Yuki', 'Rotts', 'Alfina'))

    def test_resolves_initial_speaker_and_expression_variants(self):
        for code in (1, 2):
            self.assertEqual(self.resolve(code, text_bytes('Hi')), ('Yuki',))
        self.assertEqual(self.resolve(3, text_bytes('Hi')), ('Rotts',))

    def test_zero_code_does_not_expose_technical_name(self):
        self.assertEqual(self.resolve(0, text_bytes('System')), ())

    def test_choice_default_character_is_not_a_speaker(self):
        self.assertEqual(self.resolve(1, text_bytes('Yes') + b'\x08' + text_bytes('No'), choice=True), ())

    def test_changes_inside_message_and_duplicate_expressions(self):
        raw = (text_bytes('First') + bytes.fromhex('070e000300') + text_bytes('Second')
               + bytes.fromhex('070e000200') + text_bytes('Third'))
        self.assertEqual(self.resolve(1, raw), ('Rotts', 'Yuki'))

    def test_pause_arguments_do_not_become_speaker_commands(self):
        self.assertEqual(self.resolve(3, text_bytes('Hi') + bytes.fromhex('130e00')), ('Rotts',))

    def test_out_of_range_speaker_is_an_error(self):
        with self.assertRaisesRegex(ValueError, 'outside table bounds'):
            self.resolve(100, text_bytes('Hi'))

    def test_missing_and_invalid_speaker_tables_are_errors(self):
        with self.assertRaisesRegex(ValueError, 'speaker table'):
            speakers.speaker_table(bytes(0x100))
        data = bytearray(gr3_fixture())
        struct.pack_into('<I', data, 0x200 + 8, len(data) + 10)
        with self.assertRaisesRegex(ValueError, 'invalid speaker table bounds'):
            speakers.speaker_table(bytes(data))

    def test_invalid_name_index_is_an_error(self):
        data = bytearray(gr3_fixture())
        struct.pack_into('<H', data, 0x200 + 16 + 8 + 6, 500)
        with self.assertRaisesRegex(ValueError, 'invalid name index'):
            speakers.speaker_table(bytes(data))


class SpeakerCollectionTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.disc = Path(temporary.name)
        (self.disc / 'SYS').mkdir()
        (self.disc / 'DATA').mkdir()
        (self.disc / 'SYS/GR3.MDZ').write_bytes(gr3_fixture())
        self.raw = text_bytes('Hello')
        self.key = '%016x' % speakers.fnv(self.raw)

    def add_map(self, name, *messages):
        (self.disc / 'DATA' / (name + '.MDZ')).write_bytes(game_chunk(scenario.SCRIPT_DST, b''.join(messages)))

    def collect(self, keys=None):
        def fake_unpack(argv, **kwargs):
            shutil.copyfile(argv[1], argv[2])
            return subprocess.CompletedProcess(argv, 0)
        with patch.object(speakers.subprocess, 'run', side_effect=fake_unpack), contextlib.redirect_stdout(io.StringIO()):
            return speakers.collect_speakers(self.disc, {self.key} if keys is None else keys,
                                             self.disc / 'extractor', jobs=2)

    def test_unions_every_occurrence_and_ignores_unrequested_keys(self):
        self.add_map('001', message(1, self.raw), message(2, self.raw))
        self.add_map('002', message(3, self.raw), message(4, text_bytes('Other')))
        self.assertEqual(self.collect(), {self.key: ('Rotts', 'Yuki')})

    def test_key_with_no_speaker_is_found_but_empty(self):
        self.add_map('001', message(0, self.raw))
        self.assertEqual(self.collect(), {self.key: ()})

    def test_missing_dialogue_is_an_error(self):
        self.add_map('001', message(1, text_bytes('Other')))
        with self.assertRaisesRegex(ValueError, 'missing 1 English keys'):
            self.collect()

    def test_invalid_speaker_error_includes_file_and_key(self):
        self.add_map('001', message(100, self.raw))
        with self.assertRaisesRegex(ValueError, '001.MDZ.*' + self.key + '.*outside table bounds'):
            self.collect()

    def test_invalid_jobs_and_missing_data_are_errors(self):
        with self.assertRaisesRegex(ValueError, '--jobs'):
            speakers.collect_speakers(self.disc, {self.key}, jobs=0)
        with self.assertRaisesRegex(ValueError, 'no DATA'):
            self.collect()


if __name__ == '__main__':
    unittest.main()
