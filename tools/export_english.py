"""Extract original English into TSVs with the DE/FR runtime keys.

python3 -B tools/export_english.py
python3 -B tools/export_english.py --disc-dir disc1 --output-dir /tmp/english

Requires an extracted USA disc directory and a C compiler (or --mdz-extractor).
See docs/ENGLISH_EXTRACTION.md. Does not change the game or other languages.
"""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import csv
from functools import lru_cache
import io
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

import scnr_text as scenario
from make_lang import fnv as fnv64
from radio_extract import is_text, occurrences
from ru_translation import read_catalog, read_source
from sys_extract import fnv32

ROOT = Path(__file__).resolve().parents[1]


def raw_token(raw):
    return '{' + raw.hex() + '}'


def decode(raw, mode):
    """Lossless original-game markup; unknown glyphs remain raw bytes."""
    if mode == 'dialogue':
        return ''.join(raw_token(data) if kind == 'c' else decode(data, 'dialogue-text')
                       for kind, data in scenario.tokens(raw))
    result, i = [], 0
    wide = mode == 'wide'
    while i < len(raw):
        size = 2 if wide else 1
        if i + size > len(raw):
            raise ValueError('odd-length wide text')
        value = int.from_bytes(raw[i:i + size], 'little')
        if mode == 'battle' and value < 0x20:
            size = 4 if value == 0x16 else 2
            if i + size > len(raw):
                raise ValueError('truncated battle command')
            result.append('\\n' if raw[i:i + size] == b'\x1f\x00' else raw_token(raw[i:i + size]))
        elif not wide and mode != 'field' and i + 1 < len(raw) and raw[i + 1] >= 0xF0:
            size = 2
            result.append(raw_token(raw[i:i + size]))
        elif value == (8 if mode in ('radio', 'dialogue-text') else 10):
            result.append('\\n')
        elif value == (0x20 if mode == 'field' else 0xA0 if mode == 'dialogue-text' else 0x80):
            result.append(' ')
        else:
            char = value - 0x20 if mode == 'dialogue-text' else value
            if 0x21 <= char < 0x7F and chr(char) not in '{}\\':
                result.append(chr(char))
            else:
                result.append(raw_token(raw[i:i + size]))
        i += size
    return ''.join(result)


def encode(text, mode):
    """Inverse of decode, matching the runtime's original English encoding."""
    out, i = bytearray(), 0
    while i < len(text):
        if text[i] == '{':
            end = text.index('}', i)
            out.extend(bytes.fromhex(text[i + 1:end]))
            i = end + 1
            continue
        if text.startswith('\\n', i):
            if mode == 'battle':
                out.extend(b'\x1f\x00')
                i += 2
                continue
            value = 8 if mode in ('radio', 'dialogue') else 0 if mode == 'description' else 10
            i += 2
        else:
            char = text[i]
            value = (0x20 if mode == 'field' else 0xA0 if mode == 'dialogue' else 0x80) if char == ' ' else ord(char)
            if mode == 'dialogue' and char != ' ':
                value += 0x20
            i += 1
        out.extend(value.to_bytes(2 if mode == 'wide' else 1, 'little'))
    return bytes(out)


def checked_text(raw, mode):
    text = decode(raw, mode)
    if encode(text, mode) != raw:
        raise ValueError('English markup does not round-trip: %s %s' % (mode, raw.hex()))
    return text


def cstring(data, offset, wide=False):
    if not 0 <= offset < len(data):
        raise ValueError('string offset outside source: %x' % offset)
    end, step = offset, 2 if wide else 1
    while end + step <= len(data):
        if not any(data[end:end + step]):
            return data[offset:end]
        end += step
    raise ValueError('unterminated string at %x' % offset)


def map_table(data):
    """Same original table fingerprint as sys_text.cpp::scan_maps()."""
    for offset, address, _ in scenario.chunks(data):
        if address != 0xA0001350:
            continue
        base = offset + 0x180
        count, _, lengths, offsets = struct.unpack_from('<4I', data, base)
        strings, end = [], 0
        for index in range(count):
            start, = struct.unpack_from('<I', data, base + offsets + 4 * index)
            stop = start + 2 * data[base + lengths + index]
            if base + stop > len(data):
                raise ValueError('map name outside source table')
            end = max(end, stop)
            strings.append(data[base + start:base + stop])
        return fnv32(data[base:base + end]), strings
    return None


def add_unique(mapping, key, value, label):
    if key in mapping and mapping[key] != value:
        raise ValueError('%s hash collision: %s' % (label, key))
    mapping[key] = value


def unpack_game(disc, work, extractor, jobs):
    paths = sorted((disc / 'DATA').glob('*.MDZ')) + [disc / 'SYS' / 'GR3.MDZ']
    if len(paths) == 1:
        raise ValueError('no DATA/*.MDZ in %s' % disc)

    def unpack(path):
        output = work / (path.stem + '.MDT')
        subprocess.run([str(extractor), str(path), str(output)], check=True, capture_output=True)
        data = output.read_bytes()
        output.unlink()
        return path.stem, data

    messages, maps, radio, gr3 = {}, {}, set(), None
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        for number, (name, data) in enumerate(pool.map(unpack, paths), 1):
            for _, raw in scenario.texts(scenario.script(data), False):
                add_unique(messages, fnv64(raw), raw, 'dialogue')
            table = map_table(data)
            if table is not None:
                add_unique(maps, *table, 'map table')
            if name == '30000000':
                radio.update(raw for _, raw in occurrences(data) if is_text(raw))
            if name == 'GR3':
                gr3 = data
            if number % 40 == 0 or number == len(paths):
                print('MDZ: %d/%d' % (number, len(paths)), flush=True)
    return messages, maps, radio, gr3


@lru_cache(maxsize=4)
def overlays(disc):
    result = []
    for name in ('FIELD.BIN', 'BATTLE.BIN', 'FLIGHT.BIN'):
        data = (disc / name).read_bytes()
        base, = struct.unpack_from('<I', data, 8)
        result.append((base, data))
    return result


def overlay(disc, address):
    for base, data in overlays(disc):
        if base <= address < base + len(data):
            yield data, address - base


def system_text(prefix, gr3, maps, disc):
    kind, a, b, c = prefix
    a, b, c = (int(value, 16) for value in (a, b, c))
    if kind == 'm':
        return checked_text(maps[a][b], 'wide')
    if kind == 'w':
        if struct.unpack_from('<I', gr3, a)[0] != c:
            raise ValueError('speaker offset mismatch')
        return checked_text(cstring(gr3, b + c, wide=True), 'wide')
    if kind in 'def':
        raw = gr3[b:b + c]
        text = '\\n'.join(checked_text(line, 'system') for line in raw.split(b'\0'))
        if encode(text, 'description') != raw:
            raise ValueError('description does not round-trip')
        return text
    if kind in 'gn':
        raw = cstring(gr3, b)
        if fnv32(raw) != c:
            raise ValueError('resident string hash mismatch')
        return checked_text(raw, 'system')
    if kind in 'abcij':
        for data, offset in overlay(disc, a if kind in 'ij' else b):
            raw = cstring(data, offset)
            if fnv32(raw) != c:
                continue
            if kind == 'c':
                # The original extractor grouped up to three consecutive lines.
                # Match its data/code references to find the end of this block.
                import str_refs
                base, = struct.unpack_from('<I', data, 8)
                targets = {base + i for i in range(offset + len(raw) + 1, min(len(data), offset + 1024))}
                refs = {struct.unpack_from('<I', data, i)[0] for i in range(0, len(data) - 3, 4)}
                refs.update(v for _, v, _, _ in str_refs.refs(data, base, 0x80, targets))
                lines = [raw]
                end = offset + len(raw) + 1
                while len(lines) < 3 and base + end not in refs:
                    line = cstring(data, end)
                    if not line:
                        break
                    lines.append(line)
                    end += len(line) + 1
                raw = b'\0'.join(lines)
                text = '\\n'.join(checked_text(line, 'system') for line in lines)
                if encode(text, 'description') != raw:
                    raise ValueError('overlay description does not round-trip')
                return text
            if kind in 'ij' and len(raw) + 1 > b:
                raise ValueError('in-place string exceeds room')
            return checked_text(raw, 'field' if kind in 'aj' else 'system')
        raise ValueError('overlay string hash mismatch')
    raise ValueError('unsupported system kind: %s' % kind)


def runtime_table(rows, description):
    return '# extracted by tools/export_english.py - ' + description + '\n' + ''.join('\t'.join(row) + '\n' for row in rows)


def export(disc, lang, output, extractor, jobs, check=False):
    pairs = read_catalog(lang)
    with tempfile.TemporaryDirectory(prefix='grandia3-english-') as temporary:
        work = Path(temporary)
        if extractor is None:
            compiler = shutil.which('cc') or shutil.which('clang') or shutil.which('gcc')
            if compiler is None:
                raise ValueError('C compiler missing; provide --mdz-extractor')
            extractor = work / 'mdz_extract'
            subprocess.run([compiler, '-O2', str(ROOT / 'tools/mdz_extract.c'), '-o', str(extractor)], check=True)
        messages, maps, radio, gr3 = unpack_game(disc, work, extractor, jobs)

    files = {name: [] for name in ('en.tsv', 'en_sys.tsv', 'en_btl.tsv', 'en_radio.tsv')}
    reference, seen = [], set()
    for pair in pairs:
        name = pair.file.replace('ru', 'en')
        if name == 'sub_en.tsv':
            continue  # the existing English subtitles are already the source of truth
        prefix = pair.source.prefix
        try:
            if name == 'en.tsv':
                key = int(prefix[0], 16)
                text = checked_text(messages[key], 'dialogue')
                seen.add(key)
                row = (*prefix, text)
            elif name == 'en_sys.tsv':
                text = system_text(prefix, gr3, maps, disc)
                row = (*prefix, text)
            elif name == 'en_btl.tsv':
                kind, offset, length, fingerprint = prefix
                if kind != 'k':
                    raise ValueError('unsupported battle kind: %s' % kind)
                offset, length, fingerprint = (int(value, 16) for value in (offset, length, fingerprint))
                raw = gr3[offset:offset + length]
                if len(raw) != length or fnv32(raw) != fingerprint:
                    raise ValueError('battle source length/hash mismatch')
                text = checked_text(raw, 'battle')
                row = (*prefix, raw_token(raw))
            else:
                raw = bytes.fromhex(prefix[0])
                if raw not in radio:
                    raise ValueError('radio source not found in flight script')
                text = checked_text(raw, 'radio')
                row = (raw.hex(), raw.hex())
            files[name].append(row)
            reference.append((name, pair.key, text.replace('\\n', '{br}')))
        except (ValueError, KeyError, IndexError, struct.error) as error:
            raise ValueError('%s %s: %s' % (name, pair.key, error)) from error

    # Preserve original messages even if no translated TSV contains their key.
    for key in sorted(messages.keys() - seen):
        text = checked_text(messages[key], 'dialogue')
        files['en.tsv'].append(('%016x' % key, text))
        reference.append(('en.tsv', '%016x' % key, text.replace('\\n', '{br}')))
    for key, source in read_source(lang / 'sub_en.tsv', 'subtitle').items():
        reference.append(('sub_en.tsv', key, source.raw.replace('\\n', '{br}')))

    rendered = {name: runtime_table(rows, 'original English; same keys as DE/FR') for name, rows in files.items()}
    stream = io.StringIO(newline='')
    writer = csv.writer(stream, delimiter='\t', lineterminator='\n')
    writer.writerow(('file', 'key', 'en'))
    writer.writerows(reference)
    rendered['en_reference.tsv'] = stream.getvalue()
    # Validate all sources before writing any output.
    if not check:
        output.mkdir(parents=True, exist_ok=True)
    for name, text in rendered.items():
        if check:
            if (output / name).read_bytes() != text.encode('utf-8'):
                raise ValueError('%s differs from extracted original' % (output / name))
        else:
            (output / name).write_text(text, encoding='utf-8', newline='\n')
    for name, count in Counter(row[0] for row in reference).items():
        print('%s: %d texts' % (name, count))
    print('en_reference.tsv: %d texts; %d English dialogue keys absent from DE/FR' % (len(reference), len(messages.keys() - seen)))
    print('Verified existing files.' if check else 'Written to %s' % output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disc-dir', type=Path, default=ROOT / 'disc1')
    parser.add_argument('--lang-dir', type=Path, default=ROOT / 'lang')
    parser.add_argument('--output-dir', type=Path, default=ROOT / 'lang')
    parser.add_argument('--mdz-extractor', type=Path)
    parser.add_argument('--jobs', type=int, default=4)
    parser.add_argument('--check', action='store_true', help='compare extraction with existing output; do not write')
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    try:
        export(args.disc_dir.resolve(), args.lang_dir.resolve(), args.output_dir.resolve(),
               args.mdz_extractor.resolve() if args.mdz_extractor else None, args.jobs, args.check)
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, '%s\n' % error)


if __name__ == '__main__':
    main()
