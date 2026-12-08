"""Maintain the EN/DE/FR/RU table and export the Russian translation.

python3 tools/ru_translation.py merge
python3 tools/ru_translation.py --check
python3 tools/ru_translation.py

The editing table uses {br} for line breaks; export restores \\n.
Rows are grouped by English text only; DE/FR are reference translations.
An empty ru cell preserves the English original of each destination.
merge recreates the table with empty ru cells, overwriting the existing file.
The speaker column is collected from USA scripts and ignored during export.
Battle/radio export uses hex bytes from the ru_encoding glyph map.
Cyrillic letters occupy two bytes, or one u16 unit in wide strings.
See docs/CYRILLIC_SUPPORT.md.
"""
import argparse
import csv
import hashlib
import io
import json
import re
import subprocess
import sys
import tempfile
from collections import Counter
from dataclasses import dataclass
from pathlib import Path
from typing import Optional

from ru_encoding import GLYPHS, pair_bytes

ROOT = Path(__file__).resolve().parents[1]
BSN = '\\n'
BR = '{br}'
COLUMNS = ('file', 'key', 'encoding', 'max_bytes', 'max_lines', 'copies', 'targets', 'speaker', 'en', 'de', 'fr', 'ru')
SPEAKER_INDEX = COLUMNS.index('speaker')
EN_INDEX = COLUMNS.index('en')
DE_INDEX = COLUMNS.index('de')
FILES = (
    ('ru.tsv', 'de.tsv', 'fr.tsv', 'dialogue'),
    ('ru_sys.tsv', 'de_sys.tsv', 'fr_sys.tsv', 'system'),
    ('sub_ru.tsv', 'sub_de.tsv', 'sub_fr.tsv', 'subtitle'),
    ('ru_btl.tsv', 'de_btl.tsv', 'fr_btl.tsv', 'battle'),
    ('ru_radio.tsv', 'de_radio.tsv', 'fr_radio.tsv', 'radio'),
)
# Source DE/FR files use these slots even when G3_LANG=es is set for other tools.
FONT_LETTERS = 'äöüÄÖÜßàâçéèêëîïôùûÀÇÉÈÊÔÂ'
FONT_CODES = {0xB8 + i: ch for i, ch in enumerate(FONT_LETTERS)}
LETTER_CODES = {ch: code for code, ch in FONT_CODES.items()}
# Same substitutions as the UTF-8 runtime encoders. Apply to characters only,
# never to raw {hex} tokens or source keys.
SUBSTITUTIONS = dict(zip('„“”«»–—', '\"\"\"\"\"--'))
SUBSTITUTIONS.update({'…': '...', 'œ': 'oe', 'Œ': 'Oe', ' ': ' ', ' ': ' '})
HEX = re.compile(r'(?:[0-9a-fA-F]{2})+')
RAW_TOKEN = re.compile(r'\{((?:[0-9a-fA-F]{2})+)\}')
BYTE_ENCODINGS = ('battle', 'radio')


@dataclass
class SourceRow:
    prefix: tuple
    raw: str
    text: str
    encoding: str
    max_bytes: Optional[int] = None
    max_lines: Optional[int] = None


@dataclass
class TextPair:
    file: str
    key: str
    de: Optional[SourceRow]
    fr: Optional[SourceRow]
    en: Optional[SourceRow] = None

    @property
    def source(self):
        # English extraction uses the DE/FR catalog before EN exists.
        return self.en if self.en is not None else self.de if self.de is not None else self.fr


@dataclass
class TextGroup:
    pairs: list

    @property
    def file(self):
        return self.pairs[0].file

    @property
    def key(self):
        return self.pairs[0].key

    def cells(self, speakers=None):
        first = self.pairs[0]
        sources = [pair.source for pair in self.pairs]
        byte_limits = [source.max_bytes for source in sources if source.max_bytes is not None]
        line_limits = [source.max_lines for source in sources if source.max_lines is not None]
        names = {name for pair in self.pairs if pair.source.encoding == 'dialogue'
                 for name in (speakers or {}).get(pair.key, ())}
        return (
            self.file, self.key, ','.join(dict.fromkeys(source.encoding for source in sources)),
            str(min(byte_limits)) if byte_limits else '',
            str(min(line_limits)) if line_limits else '',
            str(len(self.pairs)),
            json.dumps([[pair.file, pair.key] for pair in self.pairs], ensure_ascii=False, separators=(',', ':')),
            '; '.join(sorted(names)),
            first.en.text.replace(BSN, BR),
            first.de.text.replace(BSN, BR) if first.de is not None else '',
            first.fr.text.replace(BSN, BR) if first.fr is not None else '',
            '',
        )


def group_pairs(pairs):
    groups = {}
    for pair in pairs:
        if pair.en is None:
            raise ValueError('%s [%s]: English original is missing' % (pair.file, pair.key))
        texts = (pair.en.text, pair.de.text if pair.de is not None else None, pair.fr.text if pair.fr is not None else None)
        if any(text is not None and BR in text for text in texts):
            raise ValueError('%s [%s]: source text already contains the reserved {br} tag' % (pair.file, pair.key))
        if pair.en.text not in groups:
            groups[pair.en.text] = TextGroup([])
        groups[pair.en.text].pairs.append(pair)
    return list(groups.values())


def decode_bytes(data, encoding, english=False):
    out, i = [], 0
    while i < len(data):
        b = data[i]
        if encoding == 'battle' and b == 0x16:
            if i + 4 > len(data):
                raise ValueError('truncated control code 16')
            out.append('{%s}' % data[i:i + 4].hex())
            i += 4
            continue
        if encoding == 'battle' and data[i:i + 2] == b'\x1f\x00':
            out.append(BSN)
            i += 2
            continue
        if english:
            if encoding == 'battle' and b < 0x20:
                if i + 2 > len(data):
                    raise ValueError('truncated two-byte battle command')
                out.append('{%s}' % data[i:i + 2].hex())
                i += 2
                continue
            if i + 1 < len(data) and data[i + 1] >= 0xF0:
                out.append('{%s}' % data[i:i + 2].hex())
                i += 2
                continue
        if encoding == 'radio' and b == 8:
            out.append(BSN)
        elif b == 0x80:
            out.append(' ')
        elif not english and b in FONT_CODES:
            out.append(FONT_CODES[b])
        elif 0x21 <= b < 0x7F and (not english or chr(b) not in '{}\\'):
            out.append(chr(b))
        else:
            out.append('{%02x}' % b)
        i += 1
    text = ''.join(out)
    return text if english else BSN.join(line.rstrip(' ') for line in text.split(BSN))


def tokens(text):
    i = 0
    while i < len(text):
        if text.startswith(BSN, i):
            yield 'newline', BSN
            i += 2
        elif text[i] == '{':
            end = text.find('}', i + 1)
            if end == -1 or HEX.fullmatch(text[i + 1:end]) is None:
                raise ValueError('invalid {hex} token near position %d' % (i + 1))
            yield 'raw', bytes.fromhex(text[i + 1:end])
            i = end + 1
        elif text[i] == '}':
            raise ValueError('unmatched closing brace }')
        elif text[i] in '\t\r\n\x00':
            raise ValueError('tab, NUL or literal newline inside text; use \\n')
        else:
            yield 'char', text[i]
            i += 1


def normalized_tokens(text):
    for kind, value in tokens(text):
        if kind != 'char':
            yield kind, value
            continue
        for char in SUBSTITUTIONS.get(value, value):
            if char not in GLYPHS and char not in LETTER_CODES and not 0x20 <= ord(char) < 0x7F:
                raise ValueError('character %r is missing from the Russian game font' % char)
            yield 'char', char


def byte_data(text, encoding):
    """Unpadded system-font bytes for battle/radio, independent of G3_LANG."""
    out = bytearray()
    for kind, value in normalized_tokens(text):
        if kind == 'raw':
            out.extend(value)
        elif kind == 'newline':
            out.extend(b'\x1f\x00' if encoding == 'battle' else b'\x08')
        elif value in GLYPHS:
            out.extend(pair_bytes(value))
        elif value in LETTER_CODES:
            out.append(LETTER_CODES[value])
        else:
            out.append(0x80 if value == ' ' else ord(value))
    return bytes(out)


def estimated_bytes(text, source):
    """Exact encoded length before in-place padding (not UTF-8 size)."""
    if source.encoding in BYTE_ENCODINGS:
        return len(byte_data(text, source.encoding))
    total = 0
    field = source.encoding == 'system' and source.prefix[0] in ('a', 'j')
    wide = source.encoding == 'system' and source.prefix[0] in ('w', 'm')
    for kind, value in normalized_tokens(text):
        if kind == 'raw':
            total += len(value)
        elif kind == 'newline':
            total += 2 if source.encoding == 'battle' or wide else 1
        elif wide or value in GLYPHS or (field and value in LETTER_CODES):
            total += 2
        else:
            total += 1
    if source.encoding == 'system' and source.prefix[0] in ('i', 'j'):
        total += 1
    return total


def line_count(text, encoding):
    # Radio ends every message with a mandatory 08 separator. Battle 001F
    # always starts another line, including an empty line at the end.
    return text.count(BSN) + (0 if encoding == 'radio' and text.endswith(BSN) else 1)


def read_source(path, kind, english=False):
    result, occurrences = {}, Counter()
    with path.open(encoding='utf-8-sig') as stream:
        for line_number, line in enumerate(stream, 1):
            line = line.rstrip('\r\n')
            if not line or line.startswith('#'):
                continue
            try:
                count = {'dialogue': 2, 'system': 5, 'subtitle': 4, 'battle': 5, 'radio': 2}[kind]
                parts = line.split('\t', count - 1)
                if len(parts) != count:
                    raise ValueError('expected %d columns' % count)
                prefix, raw = tuple(parts[:-1]), parts[-1]
                encoding, max_bytes, max_lines, text = kind, None, None, raw
                if kind == 'radio':
                    if HEX.fullmatch(prefix[0]) is None or HEX.fullmatch(raw) is None:
                        raise ValueError('expected two hex sequences')
                    original, translated = bytes.fromhex(prefix[0]), bytes.fromhex(raw)
                    if len(original) != len(translated):
                        raise ValueError('original and translation byte lengths differ')
                    if english and original != translated:
                        raise ValueError('English radio must contain the original in both columns')
                    text = decode_bytes(translated, 'radio', english=english)
                    max_bytes = len(original)
                    max_lines = line_count(decode_bytes(original, 'radio'), 'radio')
                    key = hashlib.sha256(original).hexdigest()
                else:
                    key = ':'.join(prefix)
                    if kind in ('system', 'battle'):
                        for value in prefix[1:]:
                            int(value, 16)
                        if prefix[0] == 'k':
                            encoding = 'battle'
                            match = RAW_TOKEN.fullmatch(raw)
                            if match is None:
                                raise ValueError('expected bytes inside {hex}')
                            data = bytes.fromhex(match.group(1))
                            max_bytes = int(prefix[2], 16)
                            if len(data) != max_bytes:
                                raise ValueError('{hex} size does not match the byte budget')
                            text = decode_bytes(data, 'battle', english=english)
                            max_lines = max(3, line_count(text, 'battle'))
                        elif kind == 'battle':
                            raise ValueError('unknown battle text kind: %s' % prefix[0])
                        elif prefix[0] in ('i', 'j'):
                            max_bytes = int(prefix[2], 16)
                        elif prefix[0] == 'n':
                            max_bytes = 255
                        elif prefix[0] == 'm':
                            max_bytes = 255 * 2
                occurrences[key] += 1
                if occurrences[key] > 1:
                    key += '#%d' % occurrences[key]
                result[key] = SourceRow(prefix, raw, text, encoding, max_bytes, max_lines)
            except ValueError as error:
                raise ValueError('%s:%d: %s' % (path, line_number, error)) from error
    return result


def read_catalog(lang_dir):
    """DE/FR locations for export_english.py; needs no pre-existing EN files."""
    pairs = []
    for target, de_name, fr_name, kind in FILES:
        de, fr = read_source(lang_dir / de_name, kind), read_source(lang_dir / fr_name, kind)
        for key in dict.fromkeys((*de, *fr)):
            german, french = de.get(key), fr.get(key)
            if german is not None and french is not None:
                if german.prefix != french.prefix or german.max_bytes != french.max_bytes:
                    raise ValueError('%s: metadata mismatch %s' % (target, key))
                if german.encoding == 'battle':
                    german.max_lines = french.max_lines = max(german.max_lines, french.max_lines)
            pairs.append(TextPair(target, key, german, french))
    return pairs


def read_pairs(lang_dir):
    """Align EN/DE/FR by target key, never by their physical row positions."""
    pairs = []
    for target, de_name, fr_name, kind in FILES:
        en_name = target.replace('ru', 'en')
        en = read_source(lang_dir / en_name, kind, english=True)
        de = read_source(lang_dir / de_name, kind)
        fr = read_source(lang_dir / fr_name, kind)
        extra = (de.keys() | fr.keys()) - en.keys()
        if extra:
            raise ValueError('%s: %d DE/FR destinations have no English original: %s' % (
                target, len(extra), ', '.join(sorted(extra)[:5])))
        for key, original in en.items():
            german, french = de.get(key), fr.get(key)
            for source in (german, french):
                if source is not None and (source.prefix != original.prefix or source.max_bytes != original.max_bytes):
                    raise ValueError('%s: EN/DE/FR metadata mismatch %s' % (target, key))
            pairs.append(TextPair(target, key, german, french, original))
    return pairs


def byte_line_ranges(numbered_groups):
    ranges = {}
    for line, group in numbered_groups:
        files = dict.fromkeys(pair.file for pair in group.pairs if pair.source.encoding in BYTE_ENCODINGS)
        for file in files:
            spans = ranges.setdefault(file, [])
            if spans and spans[-1][1] == line - 1:
                spans[-1] = (spans[-1][0], line)
            else:
                spans.append((line, line))
    return ranges


def report_ranges(numbered_groups):
    for name, ranges in byte_line_ranges(numbered_groups).items():
        print('%s: byte-encoded text on rows %s (1-based, including the header)' % (
            name, ', '.join('%d–%d' % span for span in ranges)))


def table_text(rows):
    stream = io.StringIO(newline='')
    writer = csv.writer(stream, delimiter='\t', lineterminator='\n')
    writer.writerow(COLUMNS)
    writer.writerows(rows)
    return stream.getvalue()


def merge_table(pairs, table, speakers=None):
    groups = group_pairs(pairs)
    if table.is_symlink():
        raise ValueError('%s is a symbolic link; table recreation cancelled' % table)
    table.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(mode='w', encoding='utf-8', newline='', dir=table.parent,
                                         prefix=table.name + '.', suffix='.tmp', delete=False) as stream:
            temporary = Path(stream.name)
            stream.write(table_text(group.cells(speakers) for group in groups))
        temporary.replace(table)
    finally:
        if temporary is not None and temporary.exists():
            temporary.unlink()
    print('Created %s: %d unique rows for %d source records; the final ru column is empty.' % (
        table, len(groups), len(pairs)))
    for name, _, _, _ in FILES:
        group = [pair for pair in pairs if pair.file == name]
        print('%s: %d; missing DE: %d; missing FR: %d' % (
            name, len(group), sum(pair.de is None for pair in group), sum(pair.fr is None for pair in group)))
    report_ranges(enumerate(groups, 2))


def read_table(table, pairs):
    entries = group_pairs(pairs)
    columns = COLUMNS
    metadata_count = SPEAKER_INDEX
    expected = {(entry.file, entry.key): entry for entry in entries}
    seen, result = set(), []
    with table.open(encoding='utf-8-sig', newline='') as stream:
        reader = csv.reader(stream, delimiter='\t')
        header = next(reader, None)
        if header != list(columns):
            raise ValueError('%s: invalid header; expected %s' % (table, '\t'.join(columns)))
        for cells in reader:
            line = reader.line_num
            if len(cells) != len(columns):
                raise ValueError('%s:%d: expected %d columns, including an empty ru cell' % (table, line, len(columns)))
            identity = tuple(cells[:2])
            if identity not in expected or identity in seen:
                raise ValueError('%s:%d: unknown or duplicate key %s' % (table, line, identity))
            entry = expected[identity]
            original = entry.cells()
            if tuple(cells[:metadata_count]) != original[:metadata_count]:
                raise ValueError('%s:%d: metadata columns, copy count or targets list were changed' % (table, line))
            # speaker is purely informative: neither its value nor its contents
            # participate in grouping, validation of translations, or export.
            for text in cells[EN_INDEX:]:
                if any(ch in text for ch in '\t\r\n\x00'):
                    raise ValueError('%s:%d: literal newline, tab or NUL inside a cell; use {br}' % (table, line))
                if BSN in text:
                    raise ValueError('%s:%d: use {br} instead of \\n in the editing table' % (table, line))
            actual_texts = tuple(cells[EN_INDEX:EN_INDEX + 3])
            source_texts = original[EN_INDEX:EN_INDEX + 3]
            if actual_texts != source_texts:
                raise ValueError('%s:%d: EN/DE/FR differ from the sources; edit only ru' % (table, line))
            result.append((line, cells, entry))
            seen.add(identity)
    if seen != expected.keys():
        raise ValueError('%s: %d rows are missing; do not delete table rows' % (table, len(expected.keys() - seen)))
    return result

FIELD_GLYPH = re.compile(
    r'\{(8[1-9a-f]|9[0-9a-f]|e[0-9a-f]|f[0-9a-c])\}'
    r'(?:\{([0-9a-f]{2})\}|([\x40-\x5b\x5d-\x7a\x7c\x7e]))',
    re.IGNORECASE,
)


def is_field_text(source):
    return (
        source.encoding == 'system'
        and source.prefix
        and source.prefix[0] in ('a', 'j')
    )


def code_signature(text, source):
    if is_field_text(source):
        def join_glyph(match):
            lead = int(match.group(1), 16)
            trail = (
                int(match.group(2), 16)
                if match.group(2) is not None
                else ord(match.group(3))
            )
            if 0x40 <= trail <= 0xFC and trail != 0x7F:
                return '{%02x%02x}' % (lead, trail)
            return match.group(0)

        text = FIELD_GLYPH.sub(join_glyph, text)

    result = Counter(code.lower() for code in RAW_TOKEN.findall(text))

    if source.encoding == 'dialogue':
        # Font glyphs !! and !?, not script commands.
        result.pop('a1', None)
        result.pop('a2', None)

    return result

def validate_text(text, source, translated, references=()):
    if source.encoding == 'subtitle':
        return

    lines = line_count(text, source.encoding)
    if source.max_lines is not None and lines > source.max_lines:
        raise ValueError(
            'line limit exceeded: %d > %d'
            % (lines, source.max_lines)
        )

    if translated:
        candidates = [source]

        # Alternative localized glyphs are allowed only in field text.
        # Dialogue/battle commands remain checked against English.
        if is_field_text(source):
            candidates.extend(
                ref for ref in references
                if ref is not None
                and ref.text.strip()
                and ref.encoding == source.encoding
                and ref.prefix == source.prefix
            )

        actual = code_signature(text, source)
        if not any(
            actual == code_signature(ref.text, ref)
            for ref in candidates
        ):
            raise ValueError(
                'control codes {hex} were changed; '
                'preserve them including repeated occurrences'
            )

        if source.encoding == 'radio' and not text.endswith(BSN):
            raise ValueError(
                'radio text must end with the {br} tag'
            )

    size = estimated_bytes(text, source)
    if source.max_bytes is not None and size > source.max_bytes:
        raise ValueError(
            'byte limit exceeded: %d bytes > %d (exceeds by %d)'
            % (size, source.max_bytes, size - source.max_bytes)
        )


def encode_byte_text(text, source):
    """Encode, check and pad an in-place replacement to exactly its byte budget."""
    data = byte_data(text, source.encoding)
    if source.max_bytes is None:
        raise ValueError('no byte budget specified for %s' % source.encoding)
    padding = source.max_bytes - len(data)
    if padding < 0:
        raise ValueError('byte limit exceeded: %d bytes > %d (exceeds by %d)' % (
            len(data), source.max_bytes, -padding))
    if source.encoding == 'radio':
        if not data.endswith(b'\x08'):
            raise ValueError('radio text must end with the {br} tag')
        # Pad the last text line, never after its terminating newline.
        data = data[:-1] + b'\x80' * padding + data[-1:]
        return data.hex()
    data += b'\x80' * padding
    return '{%s}' % data.hex()


def export_tables(pairs, table, output_dir, check=False):
    rows = read_table(table, pairs)
    rendered = {name: [] for name, _, _, _ in FILES}
    errors, translated = [], 0
    for line, cells, group in rows:
        is_translation = bool(cells[-1].strip())
        common_text = (cells[-1] if is_translation else cells[EN_INDEX]).replace(BR, BSN)
        for pair in group.pairs:
            text = common_text
            try:
                validate_text(
                    text,
                    pair.source,
                    is_translation,
                    references=(pair.de, pair.fr),
                )
                if not is_translation:
                    # Copy each destination's original EN markup/hex exactly,
                    # including padding; group representatives are only for editing.
                    text = pair.en.raw
                elif pair.source.encoding in BYTE_ENCODINGS:
                    text = encode_byte_text(text, pair.source)
                elif pair.source.encoding != 'subtitle':
                    text = text.translate(str.maketrans(SUBSTITUTIONS))
                output_line = '\t'.join((*pair.source.prefix, text))
                row_limit = 2047 if pair.source.encoding == 'radio' else 4095
                row_bytes = len(output_line.encode('utf-8')) + 1
                if row_bytes > row_limit:
                    raise ValueError('TSV row limit exceeded: %d > %d UTF-8 bytes, including metadata and newline' % (
                        row_bytes, row_limit))
                rendered[pair.file].append((pair.key, output_line))
            except ValueError as error:
                errors.append('%s:%d [%s, %s]: %s' % (table, line, pair.file, pair.key, error))
        translated += is_translation
    if errors:
        raise ValueError('\n'.join(errors) + '\nNo output files were written.')
    report_ranges((line, group) for line, _, group in rows)
    if check:
        print('Validation passed: %d unique rows -> %d records; %d groups translated. No files were written.' % (
            len(rows), len(pairs), translated))
        return
    for name, _, _, _ in FILES:
        output_path = output_dir / name
        if output_path.is_symlink() or output_path.resolve() == table.resolve():
            raise ValueError('output file %s is a symbolic link or matches the editing table' % output_path)
    output_dir.mkdir(parents=True, exist_ok=True)
    for name, _, _, _ in FILES:
        contents = dict(rendered[name])
        lines = [contents[pair.key] for pair in pairs if pair.file == name]
        header = '# ru_translation.py: RU translation, empty ru falls back to EN\n'
        (output_dir / name).write_text(header + '\n'.join(lines) + '\n', encoding='utf-8')
        print('Created %s (%d rows)' % (output_dir / name, len(lines)))
    print('Battle and radio use ru_encoding; a runtime with Russian language support is required.')


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('command', nargs='?', choices=('merge', 'export'), default='export')
    parser.add_argument('--lang-dir', type=Path, default=ROOT / 'lang')
    parser.add_argument('--table', type=Path, help='editing table (default: lang/ru_translation.tsv)')
    parser.add_argument('--output-dir', type=Path, help='export directory (default: source TSV directory)')
    parser.add_argument('--check', action='store_true', help='validate export without writing files')
    parser.add_argument('--disc-dir', type=Path, default=ROOT / 'disc1', help='extracted USA disc for speaker collection during merge')
    parser.add_argument('--mdz-extractor', type=Path, help='existing MDZ extractor for merge, instead of compiling one')
    parser.add_argument('--jobs', type=int, default=4, help='script extraction workers during merge (default: 4)')
    args = parser.parse_args(argv)
    table = args.table if args.table is not None else args.lang_dir / 'ru_translation.tsv'
    try:
        pairs = read_pairs(args.lang_dir)
        if args.command == 'merge':
            if args.check:
                raise ValueError('--check is only supported with export')
            from dialogue_speakers import collect_speakers
            speakers = collect_speakers(
                args.disc_dir.resolve(), (pair.key for pair in pairs if pair.source.encoding == 'dialogue'),
                args.mdz_extractor.resolve() if args.mdz_extractor else None, args.jobs)
            merge_table(pairs, table, speakers)
        else:
            export_tables(pairs, table, args.output_dir if args.output_dir is not None else args.lang_dir, args.check)
    except (OSError, ValueError, csv.Error, subprocess.CalledProcessError) as error:
        print('Error: %s' % error, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
