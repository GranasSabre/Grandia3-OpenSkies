"""Read informative English speaker names from the original USA scenarios.

Used by ru_translation.py merge. Export/check need neither the disc nor this
scanner. Speaker code -> GR3 descriptor +6 -> wide English name (FIELD 2A1760).
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

import scnr_text as scenario
from make_lang import fnv

ROOT = Path(__file__).resolve().parents[1]


def speaker_table(gr3):
    """One name per scenario speaker code; 0 means no named speaker."""
    for offset, address, size in scenario.chunks(gr3):
        if address == 0x03900000:
            data = gr3[offset + 0x180:offset + size]
            break
    else:
        raise ValueError('GR3.MDT: speaker table 0x03900000 not found')
    if len(data) < 16:
        raise ValueError('GR3.MDT: truncated speaker table header')
    count, name_count, names_offset, records_offset = struct.unpack_from('<4I', data)
    if (not count or not name_count or names_offset < 16 or records_offset < 16
            or names_offset + 4 * name_count > len(data)
            or records_offset + 8 * count > len(data)):
        raise ValueError('GR3.MDT: invalid speaker table bounds')
    names = []
    for index in range(name_count):
        start, = struct.unpack_from('<I', data, names_offset + 4 * index)
        if start >= len(data):
            raise ValueError('GR3.MDT: name %d outside table bounds' % index)
        chars = []
        for position in range(start, len(data) - 1, 2):
            code, = struct.unpack_from('<H', data, position)
            if code == 0:
                break
            chars.append(' ' if code == 0x80 else chr(code) if 0x21 <= code < 0x7F
                         else '{%s}' % data[position:position + 2].hex())
        else:
            raise ValueError('GR3.MDT: name %d has no terminating NUL' % index)
        names.append(''.join(chars))
    result = []
    for code in range(count):
        # +2 is a separate portrait field. The name used by FIELD is at +6.
        index, = struct.unpack_from('<H', data, records_offset + 8 * code + 6)
        if index >= name_count:
            raise ValueError('GR3.MDT: invalid name index for code %d' % code)
        result.append(names[index] if code and index else None)
    return tuple(result)


def message_speakers(script, offset, raw, names):
    """Union of named characters in this occurrence, including in-text 0E."""
    # Choice windows carry a default character code but have no speaker label.
    if offset >= 15 and script[offset - 15:offset - 13] == b'\x0d\x09':
        return ()
    codes = [struct.unpack_from('<H', script, offset - 2)[0]]
    for kind, token in scenario.tokens(raw):
        if kind == 'c' and token[0] == 0x0E:
            if len(token) != 4:
                raise ValueError('truncated speaker command 0E')
            codes.append(struct.unpack_from('<H', token, 2)[0])
    result = set()
    for code in codes:
        if code >= len(names):
            raise ValueError('speaker code %d outside table bounds in GR3.MDT' % code)
        if names[code]:
            result.add(names[code])
    return tuple(sorted(result))


def collect_speakers(disc_dir, expected_keys, extractor=None, jobs=4):
    """Scan every occurrence and require coverage of all English dialogue keys."""
    if jobs < 1:
        raise ValueError('--jobs must be positive')
    paths = sorted((disc_dir / 'DATA').glob('*.MDZ'))
    if not paths:
        raise ValueError('%s: no DATA/*.MDZ files for speaker collection' % disc_dir)
    expected_keys = set(expected_keys)
    found, result = {}, {}
    count = 0
    with tempfile.TemporaryDirectory(prefix='grandia3-speakers-') as temporary:
        work = Path(temporary)
        if extractor is None:
            compiler = shutil.which('cc') or shutil.which('clang') or shutil.which('gcc')
            if compiler is None:
                raise ValueError('no C compiler; supply --mdz-extractor')
            extractor = work / 'mdz_extract'
            subprocess.run([compiler, '-O2', str(ROOT / 'tools/mdz_extract.c'), '-o', str(extractor)], check=True)

        def unpack(path):
            output = work / (path.stem + '.MDT')
            try:
                subprocess.run([str(extractor), str(path), str(output)], check=True, capture_output=True)
                return output.read_bytes()
            except subprocess.CalledProcessError as error:
                raise ValueError('%s: MDZ extraction failed: %s' % (
                    path, error.stderr.decode('utf-8', errors='replace').strip())) from error
            finally:
                output.unlink(missing_ok=True)

        names = speaker_table(unpack(disc_dir / 'SYS' / 'GR3.MDZ'))

        def read_script(path):
            return path.name, scenario.script(unpack(path))

        with ThreadPoolExecutor(max_workers=jobs) as pool:
            for number, (filename, script) in enumerate(pool.map(read_script, paths), 1):
                for offset, raw in scenario.texts(script, False):
                    key = '%016x' % fnv(raw)
                    if key not in expected_keys:
                        continue
                    if key in found and found[key] != raw:
                        raise ValueError('%s: dialogue key collision %s' % (filename, key))
                    found[key] = raw
                    try:
                        result.setdefault(key, set()).update(message_speakers(script, offset, raw, names))
                    except ValueError as error:
                        raise ValueError('%s +0x%x [%s]: %s' % (filename, offset, key, error)) from error
                    count += 1
                if number % 80 == 0 or number == len(paths):
                    print('Speakers: scripts %d/%d' % (number, len(paths)), flush=True)
    missing = expected_keys - result.keys()
    if missing:
        raise ValueError('scripts are missing %d English keys: %s' % (
            len(missing), ', '.join(sorted(missing)[:5])))
    print('Speakers: %d English keys, %d occurrences; multiple names for %d keys.' % (
        len(result), count, sum(len(value) > 1 for value in result.values())))
    return {key: tuple(sorted(value)) for key, value in result.items()}
