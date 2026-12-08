"""Run with: python3 -B tools/test_ru_translation.py"""
import contextlib
import csv
import io
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import ru_translation as tr


class TranslationTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.lang = self.root / 'lang'
        self.lang.mkdir()
        self.table = self.lang / 'ru_translation.tsv'
        self.output = self.root / 'out'
        for _, de, fr, _ in tr.FILES:
            for name in (de, fr):
                (self.lang / name).write_text('# fixture\n', encoding='utf-8')
        (self.lang / 'de.tsv').write_text('aaa\tHallo\nbbb\tWelt\n', encoding='utf-8')
        (self.lang / 'fr.tsv').write_text('bbb\tMonde\naaa\tBonjour\n', encoding='utf-8')
        (self.lang / 'en.tsv').write_text('aaa\tHello\nbbb\tWorld\n', encoding='utf-8')
        (self.lang / 'en_sys.tsv').write_text(
            'i\t100\t5\t123\tYes\nm\t200\t0\t0\tPlace\nm\t200\t0\t0\tPlace\n'
            'w\t300\t400\t500\t{d000}{d000}\n', encoding='utf-8')
        (self.lang / 'de_sys.tsv').write_text(
            'i\t100\t5\t123\tJa\nm\t200\t0\t0\tOrt\nm\t200\t0\t0\tOrt\n', encoding='utf-8')
        (self.lang / 'fr_sys.tsv').write_text(
            'i\t100\t5\t123\tOui\nm\t200\t0\t0\tLieu\nm\t200\t0\t0\tLieu\n'
            'w\t300\t400\t500\t{d0}{d0}\n', encoding='utf-8')
        battle_de = bytes.fromhex('160003008048b8211f004f4b8080')
        battle_fr = bytes.fromhex('160003008048c2211f004f4b8080')
        battle_en = bytes.fromhex('16000300804869211f004f4b8080')
        for name, data in (('de_btl.tsv', battle_de), ('fr_btl.tsv', battle_fr), ('en_btl.tsv', battle_en)):
            (self.lang / name).write_text('k\t500\t%x\t123\t{%s}\n' % (len(data), data.hex()), encoding='utf-8')
        radio_en = b'Yuki\x08Hello!\x08'
        for name, data in (('de_radio.tsv', b'Yuki\x08Hallo!\x08'), ('fr_radio.tsv', b'Yuki\x08Salut!\x08')):
            (self.lang / name).write_text('%s\t%s\n' % (radio_en.hex(), data.hex()), encoding='utf-8')
        (self.lang / 'en_radio.tsv').write_text('%s\t%s\n' % (radio_en.hex(), radio_en.hex()), encoding='utf-8')
        for name, text in (('sub_de.tsv', 'Guten Tag!'), ('sub_fr.tsv', 'Bonjour !'), ('sub_en.tsv', 'Good day!')):
            (self.lang / name).write_text('53\t1.00\t2.00\t%s\n' % text, encoding='utf-8')
        self.pairs = tr.read_pairs(self.lang)
        with contextlib.redirect_stdout(io.StringIO()):
            tr.merge_table(self.pairs, self.table)

    def read_cells(self):
        with self.table.open(encoding='utf-8', newline='') as stream:
            return list(csv.reader(stream, delimiter='\t'))

    def write_cells(self, rows):
        with self.table.open('w', encoding='utf-8', newline='') as stream:
            csv.writer(stream, delimiter='\t', lineterminator='\n').writerows(rows)

    def translate(self, file, text):
        rows = self.read_cells()
        next(row for row in rows[1:] if row[0] == file)[-1] = text.replace(tr.BSN, tr.BR)
        self.write_cells(rows)


    def reload_sources(self):
        self.pairs = tr.read_pairs(self.lang)
        self.table = self.lang / 'regrouped.tsv'
        with contextlib.redirect_stdout(io.StringIO()):
            tr.merge_table(self.pairs, self.table)

    def export(self, check=False):
        with contextlib.redirect_stdout(io.StringIO()):
            tr.export_tables(self.pairs, self.table, self.output, check)

    def output_lines(self, name):
        return [line for line in (self.output / name).read_text(encoding='utf-8').splitlines() if not line.startswith('#')]

    def test_merge_aligns_by_key_not_position(self):
        rows = self.read_cells()
        self.assertEqual(rows[0], list(tr.COLUMNS))
        self.assertEqual(rows[1][tr.EN_INDEX:], ['Hello', 'Hallo', 'Bonjour', ''])
        self.assertEqual(rows[2][tr.EN_INDEX:], ['World', 'Welt', 'Monde', ''])
        self.assertTrue(all(not row[-1] for row in rows[1:]))

    def test_speaker_is_informative_and_ignored_by_export(self):
        self.export()
        before = {path.name: path.read_bytes() for path in self.output.iterdir()}
        rows = self.read_cells()
        for row in rows[1:]:
            row[tr.SPEAKER_INDEX] = 'Rotts; Юки {любой комментарий} \\n' + 'X' * 5000
        self.write_cells(rows)
        self.export(check=True)
        self.export()
        self.assertEqual(before, {path.name: path.read_bytes() for path in self.output.iterdir()})

    def test_merge_writes_speaker_names_in_sorted_unique_order(self):
        speakers = {'aaa': ('Yuki', 'Rotts', 'Yuki'), 'bbb': ()}
        with contextlib.redirect_stdout(io.StringIO()):
            tr.merge_table(self.pairs, self.table, speakers)
        rows = self.read_cells()
        self.assertEqual(rows[1][tr.SPEAKER_INDEX], 'Rotts; Yuki')
        self.assertEqual(rows[2][tr.SPEAKER_INDEX], '')
        self.assertTrue(all(not row[tr.SPEAKER_INDEX] for row in rows[1:] if row[0] != 'ru.tsv'))

    def test_english_duplicate_group_unions_speakers_of_every_key(self):
        (self.lang / 'en.tsv').write_text('aaa\tHello\nbbb\tHello\n', encoding='utf-8')
        self.reload_sources()
        with contextlib.redirect_stdout(io.StringIO()):
            tr.merge_table(self.pairs, self.table, {'aaa': ('Yuki',), 'bbb': ('Rotts',)})
        rows = [row for row in self.read_cells()[1:] if row[0] == 'ru.tsv']
        self.assertEqual(len(rows), 1)
        self.assertEqual(rows[0][tr.SPEAKER_INDEX], 'Rotts; Yuki')
        self.assertEqual(rows[0][5], '2')

    def test_merge_cli_collects_names_but_export_does_not_need_disc(self):
        with patch('dialogue_speakers.collect_speakers', return_value={'aaa': ('Rotts',)}) as collector:
            with contextlib.redirect_stdout(io.StringIO()):
                result = tr.main(['merge', '--lang-dir', str(self.lang), '--disc-dir', str(self.root / 'disc')])
            self.assertEqual(result, 0)
            self.assertEqual(set(collector.call_args.args[1]), {'aaa', 'bbb'})
            self.assertEqual(self.read_cells()[1][tr.SPEAKER_INDEX], 'Rotts')
        with patch('dialogue_speakers.collect_speakers', side_effect=AssertionError('scanner must not run')):
            with contextlib.redirect_stdout(io.StringIO()):
                result = tr.main(['--check', '--lang-dir', str(self.lang), '--disc-dir', str(self.root / 'missing')])
            self.assertEqual(result, 0)

    def test_failed_speaker_collection_does_not_overwrite_table(self):
        before = self.table.read_bytes()
        with patch('dialogue_speakers.collect_speakers', side_effect=ValueError('missing scenario')):
            with contextlib.redirect_stderr(io.StringIO()):
                status = tr.main(['merge', '--lang-dir', str(self.lang)])
        self.assertEqual(status, 1)
        self.assertEqual(self.table.read_bytes(), before)

    def test_english_order_controls_export_even_when_reference_orders_differ(self):
        (self.lang / 'en.tsv').write_text('bbb\tWorld\naaa\tHello\n', encoding='utf-8')
        self.reload_sources()
        rows = [row for row in self.read_cells()[1:] if row[0] == 'ru.tsv']
        self.assertEqual([row[tr.EN_INDEX:tr.EN_INDEX + 3] for row in rows],
                         [['World', 'Welt', 'Monde'], ['Hello', 'Hallo', 'Bonjour']])
        self.export()
        self.assertEqual(self.output_lines('ru.tsv'), ['bbb\tWorld', 'aaa\tHello'])

    def test_german_and_french_without_an_english_target_are_rejected(self):
        with (self.lang / 'fr.tsv').open('a', encoding='utf-8') as stream:
            stream.write('unknown\tBonjour\n')
        with self.assertRaisesRegex(ValueError, 'no English original'):
            tr.read_pairs(self.lang)

    def test_mismatched_english_metadata_is_rejected(self):
        (self.lang / 'fr_sys.tsv').write_text('i\t100\t9\t123\tOui\n', encoding='utf-8')
        with self.assertRaisesRegex(ValueError, 'no English original'):
            tr.read_pairs(self.lang)

    def test_english_only_target_can_be_translated(self):
        with (self.lang / 'en.tsv').open('a', encoding='utf-8') as stream:
            stream.write('ccc\tOnly English\n')
        self.reload_sources()
        rows = self.read_cells()
        row = next(row for row in rows if row[1] == 'ccc')
        self.assertEqual(row[tr.EN_INDEX:], ['Only English', '', '', ''])
        row[-1] = 'Только русский'
        self.write_cells(rows)
        self.export()
        self.assertEqual(self.output_lines('ru.tsv')[-1], 'ccc\tТолько русский')

    def test_duplicate_source_entries_are_preserved(self):
        keys = [pair.key for pair in self.pairs if pair.file == 'ru_sys.tsv']
        self.assertIn('m:200:0:0', keys)
        self.assertIn('m:200:0:0#2', keys)
        self.assertEqual(len(keys), 4)

    def test_decodes_letters_newlines_padding_and_controls(self):
        row = next(pair for pair in self.pairs if pair.file == 'ru_btl.tsv')
        self.assertEqual(row.de.text, '{16000300} Hä!\\nOK')
        self.assertEqual(row.fr.text, '{16000300} Hé!\\nOK')
        self.assertEqual(row.en.text, '{16000300} Hi!\\nOK  ')
        self.assertEqual(tr.decode_bytes(b'Power:I\xf0\x80{\\', 'radio', english=True), 'Power:{49f0} {7b}{5c}')
        self.assertEqual(tr.decode_bytes(b'Yuki\x08H\xc2!\x80\x80\x08', 'radio'), 'Yuki\\nHé!\\n')
        self.assertEqual(tr.decode_bytes(b'X\x82', 'battle'), 'X{82}')

    def test_export_uses_ru_then_english_and_keeps_metadata(self):
        self.translate('ru.tsv', 'Привет')
        self.export()
        self.assertEqual(self.output_lines('ru.tsv'), ['aaa\tПривет', 'bbb\tWorld'])
        self.assertEqual(self.output_lines('sub_ru.tsv'), ['53\t1.00\t2.00\tGood day!'])
        self.assertEqual(self.output_lines('ru_sys.tsv')[-1], 'w\t300\t400\t500\t{d000}{d000}')
        self.assertEqual(self.output_lines('ru_btl.tsv')[0].split('\t')[-1],
                         (self.lang / 'en_btl.tsv').read_text().strip().split('\t')[-1])
        self.assertEqual(self.output_lines('ru_radio.tsv')[0].split('\t')[-1],
                         (self.lang / 'en_radio.tsv').read_text().strip().split('\t')[-1])
        self.assertEqual((self.lang / 'de.tsv').read_text(encoding='utf-8'), 'aaa\tHallo\nbbb\tWelt\n')

    def test_byte_export_is_hex_with_glyph_pairs_and_exact_padding(self):
        self.translate('ru_btl.tsv', '{16000300}Э\\nДа')
        self.translate('ru_radio.tsv', 'Ю\\nДа\\n')
        self.export()
        battle = self.output_lines('ru_btl.tsv')[0].split('\t')[-1]
        radio = self.output_lines('ru_radio.tsv')[0].split('\t')[-1]
        self.assertEqual(battle, '{16000300' + tr.pair_bytes('Э').hex() + '1f00' +
                         tr.pair_bytes('Д').hex() + tr.pair_bytes('а').hex() + '8080}')
        self.assertEqual(radio, tr.pair_bytes('Ю').hex() + '08' + tr.pair_bytes('Д').hex() +
                         tr.pair_bytes('а').hex() + '8080808008')
        self.assertEqual(len(bytes.fromhex(battle[1:-1])), 14)
        self.assertEqual(len(bytes.fromhex(radio)), 12)
        self.assertNotIn('DRAFT', (self.output / 'ru_radio.tsv').read_text(encoding='utf-8'))

    def test_cyrillic_estimate_counts_actual_glyph_pairs(self):
        radio = next(pair.source for pair in self.pairs if pair.file == 'ru_radio.tsv')
        self.assertEqual(tr.estimated_bytes('Юки\\nПривет\\n', radio), 20)
        tr.validate_text('Ю\\nДа\\n', radio, True)
        battle = next(pair.source for pair in self.pairs if pair.file == 'ru_btl.tsv')
        self.assertEqual(tr.estimated_bytes('{16000300}Эй\\nДа', battle), 14)
        self.assertEqual(tr.estimated_bytes('œ', radio), 2)

    def test_byte_limit_error_includes_line_and_does_not_overwrite(self):
        self.export()
        before = {path.name: path.read_bytes() for path in self.output.iterdir()}
        self.translate('ru_radio.tsv', 'Юки\\n' + 'Я' * 20 + '\\n')
        with self.assertRaisesRegex(ValueError, 'byte limit exceeded') as error:
            self.export()
        self.assertIn(str(self.table) + ':', str(error.exception))
        self.assertIn('No output files were written', str(error.exception))
        self.assertEqual(before, {path.name: path.read_bytes() for path in self.output.iterdir()})

    def test_exact_byte_limit_is_allowed(self):
        radio = next(pair.source for pair in self.pairs if pair.file == 'ru_radio.tsv')
        self.assertEqual(radio.max_bytes, 12)
        tr.validate_text('Юки\\nДа\\n', radio, True)
        with self.assertRaisesRegex(ValueError, 'byte limit exceeded'):
            tr.validate_text('Юки\\nДая\\n', radio, True)

    def test_system_limit_includes_terminator_and_wide_units(self):
        source = next(pair.source for pair in self.pairs if pair.key.startswith('i:'))
        tr.validate_text('АБ', source, True)
        with self.assertRaisesRegex(ValueError, 'byte limit exceeded'):
            tr.validate_text('АБВ', source, True)
        wide = tr.SourceRow(('m', '0', '0', '0'), '', '', 'system', 510)
        tr.validate_text('Я' * 255, wide, True)
        with self.assertRaisesRegex(ValueError, 'byte limit exceeded'):
            tr.validate_text('Я' * 256, wide, True)
        field = tr.SourceRow(('j', '0', '5', '0'), '', '', 'system', 5)
        self.assertEqual(tr.estimated_bytes('ЯäA', field), 6)

    def test_too_many_lines_are_rejected(self):
        radio = next(pair.source for pair in self.pairs if pair.file == 'ru_radio.tsv')
        with self.assertRaisesRegex(ValueError, 'line limit exceeded'):
            tr.validate_text('А\\nБ\\nВ\\n', radio, True)
        battle = next(pair.source for pair in self.pairs if pair.file == 'ru_btl.tsv')
        tr.validate_text('{16000300}\\nА\\nБ', battle, True)
        with self.assertRaisesRegex(ValueError, 'line limit exceeded'):
            tr.validate_text('{16000300}\\nА\\nБ\\nВ', battle, True)

    def test_battle_trailing_break_counts_an_empty_line(self):
        battle = next(pair.source for pair in self.pairs if pair.file == 'ru_btl.tsv')
        tr.validate_text('{16000300}А\\nБ\\n', battle, True)
        with self.assertRaisesRegex(ValueError, 'line limit exceeded: 4 > 3'):
            tr.validate_text('{16000300}А\\nБ\\nВ\\n', battle, True)
        self.assertEqual(tr.line_count('А\\nБ\\nВ\\n', 'battle'), 4)
        self.assertEqual(tr.line_count('А\\nБ\\nВ\\n', 'radio'), 3)

    def test_battle_original_trailing_break_sets_correct_limit(self):
        raw = tr.byte_data('{16000300}A\\nB\\nC\\n', 'battle')
        path = self.lang / 'en_btl.tsv'
        path.write_text('k\t500\t%x\t123\t{%s}\n' % (len(raw), raw.hex()), encoding='utf-8')
        source = next(iter(tr.read_source(path, 'battle', english=True).values()))
        self.assertEqual(source.max_lines, 4)
        tr.validate_text(source.text, source, True)

    def test_name_length_field_is_limited_to_255_bytes(self):
        path = self.lang / 'names.tsv'
        path.write_text('n\t1\t2\t3\tName\n', encoding='utf-8')
        source = next(iter(tr.read_source(path, 'system').values()))
        self.assertEqual(source.max_bytes, 255)
        tr.validate_text('Я' * 127 + 'A', source, True)
        with self.assertRaisesRegex(ValueError, 'byte limit exceeded'):
            tr.validate_text('Я' * 128, source, True)

    def test_subtitles_treat_braces_as_literal_text(self):
        self.translate('sub_ru.tsv', '{вздох}\\nПривет!')
        self.export()
        self.assertEqual(self.output_lines('sub_ru.tsv'), ['53\t1.00\t2.00\t{вздох}\\nПривет!'])

    def test_utf8_transport_limit_is_separate_from_glyph_budget(self):
        self.translate('ru.tsv', 'Я' * 2045)
        self.export(check=True)
        self.translate('ru.tsv', 'Я' * 2046)
        with self.assertRaisesRegex(ValueError, 'TSV row limit exceeded'):
            self.export()
        self.assertFalse(self.output.exists())

    def test_output_cannot_overwrite_table_or_follow_symlinks(self):
        self.output.mkdir()
        alias = self.output / 'ru.tsv'
        alias.symlink_to(self.table)
        before = self.table.read_bytes()
        with self.assertRaisesRegex(ValueError, 'is a symbolic link'):
            self.export()
        self.assertEqual(before, self.table.read_bytes())
        alias.unlink()
        alias.write_bytes(before)
        with contextlib.redirect_stdout(io.StringIO()), self.assertRaisesRegex(ValueError, 'matches the editing table'):
            tr.export_tables(self.pairs, alias, self.output)
        self.assertEqual(before, alias.read_bytes())

    def test_radio_requires_final_newline(self):
        radio = next(pair.source for pair in self.pairs if pair.file == 'ru_radio.tsv')
        with self.assertRaisesRegex(ValueError, 'must end'):
            tr.validate_text('Юки\\nПривет', radio, True)

    def test_control_codes_cannot_be_removed_or_changed(self):
        battle = next(pair.source for pair in self.pairs if pair.file == 'ru_btl.tsv')
        for text in ('Эй!\\nДа', '{16000200}Эй!\\nДа'):
            with self.subTest(text=text), self.assertRaisesRegex(ValueError, 'control codes'):
                tr.validate_text(text, battle, True)
        for text in ('{abc}', '{xyz}', '{12', '}'):
            with self.subTest(text=text), self.assertRaises(ValueError):
                list(tr.tokens(text))

    def test_translated_commands_are_checked_against_english(self):
        # A reference translation may contain different technical tokens;
        # the original English is authoritative for the new Russian text.
        path = self.lang / 'fr_btl.tsv'
        path.write_text(path.read_text().replace('16000300', '16000200'), encoding='utf-8')
        self.reload_sources()
        self.translate('ru_btl.tsv', '{16000300}Да')
        self.export()
        self.translate('ru_btl.tsv', '{16000200}Да')
        with self.assertRaisesRegex(ValueError, 'control codes'):
            self.export()

    def test_reordering_table_does_not_change_output_order(self):
        self.export()
        expected = {path.name: path.read_bytes() for path in self.output.iterdir()}
        rows = self.read_cells()
        self.write_cells([rows[0], *reversed(rows[1:])])
        self.export()
        self.assertEqual(expected, {path.name: path.read_bytes() for path in self.output.iterdir()})

    def test_missing_duplicate_and_modified_metadata_are_rejected(self):
        original = self.read_cells()
        for rows in (
            original[:-1],
            original + [original[1]],
            [original[0], ['ru.tsv', 'no-such-key', *original[1][2:]], *original[2:]],
            [original[0], [*original[1][:3], '999', *original[1][4:]], *original[2:]],
        ):
            with self.subTest(rows=len(rows)):
                self.write_cells(rows)
                with self.assertRaises(ValueError):
                    self.export()
                self.assertFalse(self.output.exists())

    def test_literal_multiline_cells_are_rejected(self):
        self.translate('ru.tsv', 'Привет\nмир')
        with self.assertRaisesRegex(ValueError, 'literal newline'):
            self.export()
        self.assertFalse(self.output.exists())

    def test_bom_quotes_and_blank_translation_are_supported(self):
        self.translate('ru.tsv', '  ')
        rows = self.read_cells()
        rows[2][-1] = 'Мир "Grandia"'
        self.write_cells(rows)
        self.table.write_bytes(b'\xef\xbb\xbf' + self.table.read_bytes())
        self.export()
        self.assertEqual(self.output_lines('ru.tsv'), ['aaa\tHello', 'bbb\tМир "Grandia"'])

    def test_merge_resets_translation_without_backup(self):
        self.translate('ru.tsv', 'Перевод')
        with contextlib.redirect_stdout(io.StringIO()):
            tr.merge_table(self.pairs, self.table)
        self.assertTrue(all(not row[-1] for row in self.read_cells()[1:]))
        self.assertFalse(self.table.with_name(self.table.name + '.bak').exists())

    def test_no_old_format_or_migration_is_supported(self):
        rows = self.read_cells()
        rows[0].remove('en')
        self.write_cells(rows)
        with self.assertRaisesRegex(ValueError, 'invalid header'):
            self.export()
        self.assertFalse(hasattr(tr, 'migrate_table'))
        self.assertFalse(hasattr(tr, 'LEGACY_COLUMNS'))

    def test_english_german_and_french_columns_are_validated(self):
        original = self.read_cells()
        for index in range(tr.EN_INDEX, tr.EN_INDEX + 3):
            rows = [row[:] for row in original]
            rows[1][index] = 'Changed source'
            self.write_cells(rows)
            with self.subTest(column=tr.COLUMNS[index]), self.assertRaisesRegex(ValueError, 'EN/DE/FR differ'):
                self.export()
        self.assertFalse(self.output.exists())

    def test_check_and_failed_cli_do_not_write_files(self):
        self.export(check=True)
        self.assertFalse(self.output.exists())
        self.translate('ru_radio.tsv', 'X' * 30 + '\\n')
        with contextlib.redirect_stderr(io.StringIO()) as stderr:
            status = tr.main(['--lang-dir', str(self.lang), '--output-dir', str(self.output)])
        self.assertEqual(status, 1)
        self.assertIn('byte limit exceeded', stderr.getvalue())
        self.assertFalse(self.output.exists())

    def test_byte_and_line_errors_in_both_categories_fail_cli_without_writes(self):
        self.export()
        before = {path.name: path.read_bytes() for path in self.output.iterdir()}
        original = self.read_cells()
        cases = (
            ('ru_radio.tsv', 'Юки{br}Привет!{br}', 'byte limit exceeded'),
            ('ru_btl.tsv', '{16000300}Эй{br}Да!', 'byte limit exceeded'),
            ('ru_radio.tsv', 'А{br}Б{br}В{br}', 'line limit exceeded'),
            ('ru_btl.tsv', '{16000300}А{br}Б{br}В{br}', 'line limit exceeded'),
        )
        for file, text, message in cases:
            for check in (False, True):
                self.write_cells(original)
                self.translate(file, text)
                argv = ['--lang-dir', str(self.lang), '--output-dir', str(self.output)]
                if check:
                    argv.append('--check')
                with self.subTest(file=file, message=message, check=check):
                    with contextlib.redirect_stderr(io.StringIO()) as stderr:
                        status = tr.main(argv)
                    self.assertEqual(status, 1)
                    self.assertIn(message, stderr.getvalue())
                    self.assertIn(file, stderr.getvalue())
                    self.assertIn(str(self.table) + ':', stderr.getvalue())
                    self.assertIn('No output files were written', stderr.getvalue())
                    self.assertEqual(before, {path.name: path.read_bytes() for path in self.output.iterdir()})

    def test_missing_german_words_use_english(self):
        with (self.lang / 'en.tsv').open('a', encoding='utf-8') as stream:
            stream.write('ccc\tEnglish only\n')
        (self.lang / 'fr.tsv').write_text('bbb\tMonde\naaa\tBonjour\nccc\tFrançais\n', encoding='utf-8')
        pairs = tr.read_pairs(self.lang)
        table = self.lang / 'new.tsv'
        with contextlib.redirect_stdout(io.StringIO()):
            tr.merge_table(pairs, table)
        with contextlib.redirect_stdout(io.StringIO()):
            tr.export_tables(pairs, table, self.output)
        self.assertEqual(self.output_lines('ru.tsv')[-1], 'ccc\tEnglish only')


    def test_common_table_uses_br_and_export_restores_backslash_n(self):
        rows = self.read_cells()
        battle = next(row for row in rows[1:] if row[0] == 'ru_btl.tsv')
        self.assertEqual(battle[tr.DE_INDEX], '{16000300} Hä!{br}OK')
        self.assertFalse(any(tr.BSN in text for row in rows[1:] for text in row[tr.EN_INDEX:]))
        self.translate('ru_radio.tsv', 'Ю{br}Да{br}')
        self.translate('ru.tsv', 'Привет{br}мир')
        self.export()
        self.assertEqual(self.output_lines('ru.tsv')[0], 'aaa\tПривет\\nмир')
        radio = next(pair.source for pair in self.pairs if pair.file == 'ru_radio.tsv')
        self.assertTrue(self.output_lines('ru_radio.tsv')[0].endswith(
            '\t' + tr.encode_byte_text('Ю\\nДа\\n', radio)))
        for path in self.output.iterdir():
            self.assertNotIn(tr.BR, path.read_text(encoding='utf-8'))

    def test_duplicate_group_lists_all_targets_and_translates_every_copy(self):
        rows = self.read_cells()
        duplicates = next(row for row in rows[1:] if row[tr.DE_INDEX] == 'Ort')
        self.assertEqual(duplicates[5], '2')
        self.assertEqual(json.loads(duplicates[6]), [
            ['ru_sys.tsv', 'm:200:0:0'], ['ru_sys.tsv', 'm:200:0:0#2']])
        duplicates[-1] = 'Место'
        self.write_cells(rows)
        self.export()
        self.assertEqual(self.output_lines('ru_sys.tsv')[1:3], [
            'm\t200\t0\t0\tМесто', 'm\t200\t0\t0\tМесто'])
        self.assertEqual(len(rows) - 1, len(self.pairs) - 1)

    def test_cross_file_duplicates_validate_limits_for_each_target(self):
        (self.lang / 'en.tsv').write_text('aaa\tYes\nbbb\tWorld\n', encoding='utf-8')
        self.reload_sources()
        group = self.read_cells()[1]
        self.assertEqual(group[2], 'dialogue,system')
        self.assertEqual(group[3], '5')
        self.assertEqual(group[5], '2')
        self.translate('ru.tsv', 'Да')
        self.export()
        self.assertEqual(self.output_lines('ru.tsv')[0], 'aaa\tДа')
        self.assertEqual(self.output_lines('ru_sys.tsv')[0], 'i\t100\t5\t123\tДа')
        before = {path.name: path.read_bytes() for path in self.output.iterdir()}
        self.translate('ru.tsv', 'Я' * 5)
        with self.assertRaisesRegex(ValueError, 'ru_sys.tsv, i:100:5:123.*byte limit exceeded'):
            self.export()
        self.assertEqual(before, {path.name: path.read_bytes() for path in self.output.iterdir()})

    def test_same_english_merges_even_when_german_and_french_differ(self):
        (self.lang / 'en.tsv').write_text('aaa\tHello\nbbb\tHello\n', encoding='utf-8')
        (self.lang / 'de.tsv').write_text('aaa\tHallo\nbbb\tGuten Tag\n', encoding='utf-8')
        (self.lang / 'fr.tsv').write_text('aaa\tBonjour\nbbb\tSalut\n', encoding='utf-8')
        self.reload_sources()
        rows = [row for row in self.read_cells()[1:] if row[0] == 'ru.tsv']
        self.assertEqual(len(rows), 1)
        self.assertEqual(rows[0][5], '2')
        self.assertEqual(rows[0][tr.EN_INDEX:tr.EN_INDEX + 3], ['Hello', 'Hallo', 'Bonjour'])
        self.translate('ru.tsv', 'Привет')
        self.export()
        self.assertEqual(self.output_lines('ru.tsv'), ['aaa\tПривет', 'bbb\tПривет'])

    def test_different_english_keeps_identical_german_and_french_separate(self):
        (self.lang / 'de.tsv').write_text('aaa\tHallo\nbbb\tHallo\n', encoding='utf-8')
        (self.lang / 'fr.tsv').write_text('aaa\tBonjour\nbbb\tBonjour\n', encoding='utf-8')
        self.reload_sources()
        rows = [row for row in self.read_cells()[1:] if row[0] == 'ru.tsv']
        self.assertEqual([row[tr.EN_INDEX] for row in rows], ['Hello', 'World'])
        self.assertEqual([row[5] for row in rows], ['1', '1'])

    def test_different_english_control_codes_are_separate_groups(self):
        (self.lang / 'en.tsv').write_text('aaa\tHello{13ff00}\nbbb\tHello{13ff01}\n', encoding='utf-8')
        self.reload_sources()
        rows = [row for row in self.read_cells()[1:] if row[0] == 'ru.tsv']
        self.assertEqual(len(rows), 2)

    def test_english_whitespace_is_preserved_for_grouping_and_fallback(self):
        (self.lang / 'en.tsv').write_text('aaa\tHello\nbbb\tHello \n', encoding='utf-8')
        self.reload_sources()
        self.assertEqual(len([row for row in self.read_cells()[1:] if row[0] == 'ru.tsv']), 2)
        self.export()
        self.assertEqual(self.output_lines('ru.tsv'), ['aaa\tHello', 'bbb\tHello '])

    def test_battle_line_limit_comes_from_english(self):
        raw = tr.byte_data('{16000300}A\\nB\\nC\\nD', 'battle')
        for language in ('en', 'de', 'fr'):
            translated = raw if language == 'en' else tr.byte_data('{16000300}ABCD', 'battle').ljust(len(raw), b'\x80')
            (self.lang / (language + '_btl.tsv')).write_text(
                'k\t500\t%x\t123\t{%s}\n' % (len(raw), translated.hex()), encoding='utf-8')
        self.reload_sources()
        battle = next(pair for pair in self.pairs if pair.file == 'ru_btl.tsv')
        self.assertEqual(battle.en.max_lines, 4)
        self.assertEqual(battle.de.max_lines, 3)
        self.export()
        self.assertEqual(self.output_lines('ru_btl.tsv')[0].split('\t')[-1], '{%s}' % raw.hex())

    def test_copy_count_and_target_manifest_cannot_be_modified(self):
        original = self.read_cells()
        for index, value in ((5, '999'), (6, '[]')):
            rows = [row[:] for row in original]
            rows[1][index] = value
            self.write_cells(rows)
            with self.assertRaisesRegex(ValueError, 'copy count or targets list'):
                self.export()
            self.assertFalse(self.output.exists())

    def test_backslash_n_in_new_table_is_rejected(self):
        rows = self.read_cells()
        rows[1][-1] = 'Привет\\nмир'
        self.write_cells(rows)
        with self.assertRaisesRegex(ValueError, 'use \\{br\\}'):
            self.export()

    def test_byte_duplicate_is_reported_even_if_first_target_is_dialogue(self):
        battle = next(pair for pair in self.pairs if pair.file == 'ru_btl.tsv')
        for name, source in (('en.tsv', battle.en), ('de.tsv', battle.de), ('fr.tsv', battle.fr)):
            with (self.lang / name).open('a', encoding='utf-8') as stream:
                stream.write('ccc\t%s\n' % source.text)
        self.reload_sources()
        numbered = list(enumerate(tr.group_pairs(self.pairs), 2))
        line, group = next((line, group) for line, group in numbered if group.key == 'ccc')
        self.assertEqual(group.cells()[2], 'dialogue,battle')
        self.assertEqual(tr.byte_line_ranges(numbered)['ru_btl.tsv'], [(line, line)])
        rows = self.read_cells()
        next(row for row in rows[1:] if row[1] == 'ccc')[-1] = '{16000300}Э{br}Да'
        self.write_cells(rows)
        self.export()
        self.assertEqual(self.output_lines('ru.tsv')[-1], 'ccc\t{16000300}Э\\nДа')
        self.assertTrue(self.output_lines('ru_btl.tsv')[0].endswith(
            '\t' + tr.encode_byte_text('{16000300}Э\\nДа', battle.source)))

    def test_all_cyrillic_letters_use_mapping_in_both_byte_encoders(self):
        for char in tr.GLYPHS:
            for encoding in tr.BYTE_ENCODINGS:
                self.assertEqual(tr.byte_data(char, encoding), tr.pair_bytes(char))
        self.assertEqual(tr.byte_data('äé', 'radio'), bytes.fromhex('b8c2'))
        self.assertEqual(tr.byte_data('«Ё…»—œ', 'radio'), b'"' + tr.pair_bytes('Ё') + b'..."-oe')

    def test_unsupported_letters_fail_before_any_output(self):
        for file in ('ru.tsv', 'ru_sys.tsv', 'ru_btl.tsv', 'ru_radio.tsv'):
            rows = self.read_cells()
            target = next(row for row in rows[1:] if row[0] == file)
            original = target[-1]
            target[-1] = ('{16000300}' if file == 'ru_btl.tsv' else '') + 'Ї🙂'
            if file == 'ru_radio.tsv':
                target[-1] += '{br}'
            self.write_cells(rows)
            with self.subTest(file=file), self.assertRaisesRegex(ValueError, 'is missing'):
                self.export()
            self.assertFalse(self.output.exists())
            target[-1] = original
            self.write_cells(rows)

    def test_system_export_normalizes_before_runtime_encoding(self):
        self.translate('ru_sys.tsv', '«Я»')
        self.export()
        self.assertEqual(self.output_lines('ru_sys.tsv')[0], 'i\t100\t5\t123\t"Я"')

    def test_exact_byte_boundary_and_padding_do_not_touch_controls(self):
        for encoding, text, limit in (('battle', '{16000300}Эй\\nДа', 14),
                                       ('radio', 'Юки\\nДа\\n', 12)):
            source = tr.SourceRow((), '', '', encoding, limit)
            result = tr.encode_byte_text(text, source)
            data = bytes.fromhex(result.strip('{}'))
            self.assertEqual(data, tr.byte_data(text, encoding))
            with self.assertRaisesRegex(ValueError, 'byte limit exceeded'):
                tr.encode_byte_text('Я' + text, source)



class RealLanguageDataTests(unittest.TestCase):
    def test_all_482_byte_texts_accept_exact_length_and_reject_one_extra_byte(self):
        pairs = [pair for pair in tr.read_pairs(tr.ROOT / 'lang') if pair.source.encoding in tr.BYTE_ENCODINGS]
        self.assertEqual(len(pairs), 482)
        for pair in pairs:
            source = pair.source
            with self.subTest(file=pair.file, key=pair.key):
                self.assertEqual(tr.estimated_bytes(source.text, source), source.max_bytes)
                tr.validate_text(source.text, source, True)
                padded = tr.encode_byte_text(source.text, source)
                self.assertEqual(bytes.fromhex(padded.strip('{}')), bytes.fromhex(source.raw.strip('{}')))
                # Insert before the first break, preserving the existing layout.
                over = source.text.replace(tr.BSN, 'X' + tr.BSN, 1) if tr.BSN in source.text else source.text + 'X'
                self.assertEqual(tr.estimated_bytes(over, source), source.max_bytes + 1)
                with self.assertRaisesRegex(ValueError, 'exceeds by 1'):
                    tr.validate_text(over, source, True)
                with self.assertRaisesRegex(ValueError, 'exceeds by 1'):
                    tr.encode_byte_text(over, source)

    def test_all_482_byte_texts_reject_excess_lines_even_when_bytes_fit(self):
        pairs = [pair for pair in tr.read_pairs(tr.ROOT / 'lang') if pair.source.encoding in tr.BYTE_ENCODINGS]
        self.assertEqual(len(pairs), 482)
        for pair in pairs:
            source = pair.source
            commands = ''.join('{%s}' % code for code in tr.RAW_TOKEN.findall(source.text))
            # Keep original commands but use empty lines to avoid overflowing bytes.
            lines = source.max_lines + 1
            over = commands + tr.BSN * (lines if source.encoding == 'radio' else lines - 1)
            with self.subTest(file=pair.file, key=pair.key):
                self.assertLessEqual(tr.estimated_bytes(over, source), source.max_bytes)
                self.assertEqual(tr.line_count(over, source.encoding), lines)
                with self.assertRaisesRegex(ValueError, 'line limit exceeded'):
                    tr.validate_text(over, source, True)

    def test_all_source_rows_merge_validate_and_export(self):
        pairs = tr.read_pairs(tr.ROOT / 'lang')
        self.assertEqual(len(pairs), 17029)
        groups = tr.group_pairs(pairs)
        self.assertLess(len(groups), len(pairs))
        self.assertEqual(sum(len(group.pairs) for group in groups), len(pairs))
        identities = [(pair.file, pair.key) for group in groups for pair in group.pairs]
        self.assertCountEqual(identities, [(pair.file, pair.key) for pair in pairs])
        self.assertEqual(len(groups), 13859)
        texts = [group.cells()[tr.EN_INDEX] for group in groups]
        self.assertEqual(len(texts), len(set(texts)))
        with tempfile.TemporaryDirectory() as directory:
            table, output = Path(directory) / 'all.tsv', Path(directory) / 'out'
            with contextlib.redirect_stdout(io.StringIO()):
                tr.merge_table(pairs, table)
                tr.export_tables(pairs, table, output)
            for name, de_name, fr_name, kind in tr.FILES:
                english = tr.read_source(tr.ROOT / 'lang' / name.replace('ru', 'en'), kind, english=True)
                expected = []
                for source in english.values():
                    text = source.raw
                    expected.append('\t'.join((*source.prefix, text)))
                actual = [line for line in (output / name).read_text(encoding='utf-8').splitlines() if not line.startswith('#')]
                self.assertEqual(actual, expected, name)

    def test_english_table_matches_lossless_reference(self):
        with (tr.ROOT / 'lang/en_reference.tsv').open(encoding='utf-8') as stream:
            reference = {(row['file'], row['key']): row['en'] for row in csv.DictReader(stream, delimiter='\t')}
        for pair in tr.read_pairs(tr.ROOT / 'lang'):
            self.assertEqual(pair.en.text.replace(tr.BSN, tr.BR), reference[(pair.file.replace('ru', 'en'), pair.key)])



if __name__ == '__main__':
    unittest.main()
