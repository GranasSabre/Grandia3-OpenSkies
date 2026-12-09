"""Packs the release folder into a zip with '/' as folder separator.

PowerShell 5.1's Compress-Archive writes '\' into the entry names: Windows unpacks that fine, but
Linux tools (Ark on the Steam Deck, unzip) create files called 'lang\\de.tsv' instead of a lang
folder, so subtitles and translations went missing there (issue #25).

usage: python tools/make_release_zip.py <release folder> <zip file>
"""
import hashlib
import os
import sys
import zipfile


def main():
    src, out = sys.argv[1], sys.argv[2]
    if os.path.exists(out):
        os.remove(out)
    names = []
    with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for root, dirs, files in os.walk(src):
            dirs.sort()
            for f in sorted(files):
                p = os.path.join(root, f)
                name = os.path.relpath(p, src).replace(os.sep, '/')
                z.write(p, name)
                names.append(name)
    # check: no backslash in any entry name (raw central directory bytes)
    raw = open(out, 'rb').read()
    assert b'\\' not in b''.join(n.encode('utf-8') for n in names)
    with zipfile.ZipFile(out) as z:
        assert z.testzip() is None
    print(f'{out}: {len(names)} files, {os.path.getsize(out)} bytes')
    print('sha256', hashlib.sha256(raw).hexdigest())


if __name__ == '__main__':
    main()
