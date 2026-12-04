#!/usr/bin/env python3
"""PC build preparation and FFmpeg integration for Grandia III: Open Skies.
Imported by build.py on Windows or Linux; the Windows executable is the target.
No system packages are installed, no game assets are downloaded, and the source
tree is not patched during compilation.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import platform
import re
import shutil
import shlex
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / '.build-cache'
LLVM_TAG = '20261006'
LLVM_BASE = f'https://github.com/mstorsjo/llvm-mingw/releases/download/{LLVM_TAG}/'
FFMPEG_NAME = 'ffmpeg-n8.1.4-win64-lgpl-shared-8.1.zip'
FFMPEG_URL = ('https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases/download/'
              'autobuild-2026-12-02-15-56/' + FFMPEG_NAME)
FFMPEG_SHA = '0bb240b7edbdc115c647ae84164180412c0efa47fadffd2ba4ab70119f7d8bbd'
NINJA_BASE = 'https://github.com/ninja-build/ninja/releases/download/v1.13.2/'
REQUIRED_DISC = {'SLUS_213.34', 'FIELD.BIN', 'BATTLE.BIN', 'FLIGHT.BIN', 'GS_IOP.IRX'}


def say(message):
    print(f'[build] {message}', flush=True)


def run(*args, env=None):
    subprocess.run([str(x) for x in args], cwd=ROOT, env=env, check=True)


def digest(path):
    h = hashlib.sha256()
    with path.open('rb') as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def download(url, sha, offline):
    folder = CACHE / 'downloads'
    folder.mkdir(parents=True, exist_ok=True)
    dst = folder / url.rsplit('/', 1)[-1]
    if dst.is_file() and digest(dst) == sha:
        return dst
    if offline:
        raise ValueError(f'Offline: missing verified archive {dst.name}')
    say(f'Downloading {url}')
    fd, temp = tempfile.mkstemp(dir=folder, suffix='.part')
    os.close(fd)
    temp = Path(temp)
    try:
        req = urllib.request.Request(url, headers={'User-Agent': 'Grandia3-OpenSkies-build'})
        with urllib.request.urlopen(req, timeout=90) as src, temp.open('wb') as out:
            shutil.copyfileobj(src, out, length=1024 * 1024)
        if digest(temp) != sha:
            raise ValueError(f'SHA-256 mismatch: {dst.name}')
        temp.replace(dst)
    finally:
        temp.unlink(missing_ok=True)
    return dst


def unpack(archive, dest):
    # Only verified upstream archives are accepted. Reject path traversal.
    if archive.suffix == '.zip':
        with zipfile.ZipFile(archive) as z:
            for info in z.infolist():
                p = (dest / info.filename).resolve()
                if not p.is_relative_to(dest.resolve()):
                    raise ValueError('Unsafe ZIP path')
            z.extractall(dest)
    else:
        with tarfile.open(archive, 'r:xz') as t:
            # LLVM's Linux archive contains relative symlinks. Use the stdlib's
            # data extraction filter (available in maintained Python releases).
            if not hasattr(tarfile, 'data_filter'):
                raise ValueError('A maintained Python with tarfile.data_filter is required for LLVM extraction.')
            t.extractall(dest, filter='data')


def install_archive(url, sha, destination, validator, offline, flat=False):
    if destination.exists():
        if validator(destination):
            return
        raise ValueError(f'Incomplete dependency at {destination}; move it aside and retry.')
    archive = download(url, sha, offline)
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='dependency-', dir=destination.parent) as tmp:
        stage = Path(tmp) / 'unpacked'
        stage.mkdir()
        unpack(archive, stage)
        choices = [stage] if flat else [stage] + [p for p in stage.iterdir() if p.is_dir()]
        if flat and os.name != 'nt':
            ninja = stage / 'ninja'
            if ninja.is_file():
                ninja.chmod(0o755)
        candidates = [p for p in choices if validator(p)]
        if len(candidates) != 1:
            raise ValueError(f'Unexpected archive structure: {archive.name}')
        candidates[0].rename(destination)
    say(f'Installed {destination.relative_to(ROOT)}')


def setup_dependencies(hd, offline, linux):
    if not ((linux and sys.platform.startswith('linux')) or (not linux and os.name == 'nt')) or platform.machine().lower() not in ('x86_64', 'amd64'):
        raise ValueError('Supported build hosts: Windows/Linux x86-64 only.')
    env = dict(os.environ)
    suffix = '' if linux else '.exe'
    tc_name = 'llvm-mingw-20261006-ucrt-' + ('ubuntu-22.04-x86_64' if linux else 'x86_64')
    archive = tc_name + ('.tar.xz' if linux else '.zip')
    sha = ('5f9c6ed95b2d4bdb2869a488c5fd5857fbdabcf288a0aa3eb1da43f6a08d8ab4' if linux else
           '317492c456aa27ee607a5919f1d2d38dcdc1112516a24d0bf4b00d078f52d17a')

    def valid_bin(b):
        def tool(n):
            return any((b / name).is_file() for name in
                       ([f'x86_64-w64-mingw32-{n}'] if linux else []) + [n + suffix])
        return all(tool(n) for n in ('clang', 'clang++', 'windres')) and (b / ('llvm-ar' + suffix)).is_file()

    tc = ROOT / 'toolchain' / tc_name
    if env.get('LLVM_MINGW_BIN'):
        b = Path(env['LLVM_MINGW_BIN']).expanduser().resolve()
        if not valid_bin(b):
            raise ValueError(f'Invalid LLVM_MINGW_BIN: {b}')
    else:
        install_archive(LLVM_BASE + archive, sha, tc, lambda p: valid_bin(p / 'bin'), offline)
        b = tc / 'bin'
    env['LLVM_MINGW_BIN'] = str(b)
    ninja = env.get('NINJA') or shutil.which('ninja')
    if ninja:
        ninja = shutil.which(ninja) or str(Path(ninja).expanduser().resolve())
        if not Path(ninja).is_file():
            raise ValueError(f'Ninja not found: {ninja}')
    else:
        filename = 'ninja' + suffix
        name = 'ninja-linux.zip' if linux else 'ninja-win.zip'
        sha = ('5749cbc4e668273514150a80e387a957f933c6ed3f5f11e03fb30955e2bbead6' if linux else
               '07fc8261b42b20e71d1720b39068c2e14ffcee6396b76fb7a795fb460b78dc65')
        dest = ROOT / 'toolchain' / 'ninja'
        install_archive(NINJA_BASE + name, sha, dest, lambda p: (p / filename).is_file(), offline, flat=True)
        ninja = str(dest / filename)
    env['NINJA'] = ninja
    run(ninja, '--version', env=env)
    if hd:
        def valid_sdk(p):
            headers = ('libavformat/avformat.h', 'libavcodec/avcodec.h',
                       'libavutil/hwcontext_d3d11va.h', 'libswscale/swscale.h')
            return (all((p / 'include' / h).is_file() for h in headers) and
                    all((p / 'bin' / f'{n}-{v}.dll').is_file() and
                        any((p / d / lib).is_file() for d in ('lib', 'bin')
                            for lib in (f'lib{n}.dll.a', f'{n}.lib'))
                        for n, v in COMPONENTS.items()))
        install_archive(FFMPEG_URL, FFMPEG_SHA, ROOT / 'third_party' / 'ffmpeg', valid_sdk, offline)
        configure(str(ROOT), True)
    return env, linux


def find_iso(value):
    if value:
        iso = Path(value).expanduser().resolve()
    else:
        preferred = ROOT / 'disc1.iso'
        if preferred.is_file():
            iso = preferred
        else:
            candidates = [p for p in ROOT.iterdir() if p.is_file() and p.suffix.lower() == '.iso'
                          and re.search(r'disc[ _.-]*1\b', p.stem, re.I)]
            if len(candidates) != 1:
                raise ValueError('Place your USA disc 1 ISO at disc1.iso or pass --iso PATH.')
            iso = candidates[0]
    if not iso.is_file():
        raise ValueError(f'ISO not found: {iso}')
    return iso


def extract_build_inputs(iso, dest):
    # Reuse the project's ISO9660 reader; extract only code-generation inputs.
    # The source ISO is opened read-only. No FMVs/audio are extracted.
    from tools.iso_extract import read_dir, SECTOR
    import struct
    size = iso.stat().st_size
    with iso.open('rb') as f:
        f.seek(16 * SECTOR)
        pvd = f.read(SECTOR)
        if len(pvd) != SECTOR or pvd[:7] != b'\x01CD001\x01':
            raise ValueError('Expected a PS2 ISO9660 DVD image.')
        lba, length = struct.unpack_from('<I', pvd, 158)[0], struct.unpack_from('<I', pvd, 166)[0]
        entries = read_dir(f, lba, length)
        files = {}
        for name, start, count, isdir in entries:
            p = PurePosixPath(name.lstrip('/'))
            if isdir or not (str(p) in REQUIRED_DISC or (len(p.parts) == 2 and p.parts[0] == 'BTL')):
                continue
            if '..' in p.parts or '\\' in str(p) or ':' in str(p):
                raise ValueError(f'Invalid ISO entry: {p}')
            if start * SECTOR + count > size:
                raise ValueError(f'Truncated ISO entry: {p}')
            files[str(p)] = (start, count)
        missing = REQUIRED_DISC - files.keys()
        if missing or not any(p.startswith('BTL/') for p in files):
            raise ValueError(f'Expected USA disc 1; missing files: {sorted(missing)}, or BTL/ directory.')
        for name, (start, count) in sorted(files.items()):
            target = dest / name
            target.parent.mkdir(parents=True, exist_ok=True)
            f.seek(start * SECTOR)
            with target.open('wb') as out:
                while count:
                    data = f.read(min(count, 4 * 1024 * 1024))
                    if not data:
                        raise ValueError(f'Truncated ISO: {name}')
                    out.write(data)
                    count -= len(data)
    say(f'Extracted {len(files)} code-generation inputs (temporary).')


def generation_key(iso):
    stat = iso.stat()
    # Hash generator inputs; ISO metadata avoids hashing multiple GB on every build.
    sources = sorted(list((ROOT / 'tools').glob('*.py')) + list((ROOT / 'config').rglob('*.json')))
    return {'version': 1, 'iso': str(iso), 'size': stat.st_size, 'mtime_ns': stat.st_mtime_ns,
            'sources': {p.relative_to(ROOT).as_posix(): digest(p) for p in sources}}


def valid_generated(folder):
    manifest = folder / 'files.txt'
    if not manifest.is_file() or not (folder / 'modules.c').is_file():
        return False
    files = manifest.read_text(encoding='utf-8').split()
    return bool(files and 'modules.c' in files and all((folder / f).is_file() for f in files)
                and any((folder / 'iop').glob('*.c')))


def generate(iso, force):
    target = ROOT / 'generated'
    stamp = target / '.oneclick.json'
    key = generation_key(iso)
    if not force and valid_generated(target) and stamp.is_file():
        try:
            if json.loads(stamp.read_text(encoding='utf-8')) == key:
                say('Generated game code is up to date.')
                return
        except (ValueError, OSError):
            pass
    say('Generating EE and IOP code from the local disc image...')
    with tempfile.TemporaryDirectory(prefix='generation-', dir=CACHE) as tmp:
        tmp = Path(tmp)
        disc, new = tmp / 'disc', tmp / 'generated'
        extract_build_inputs(iso, disc)
        run(sys.executable, ROOT / 'tools/gen_all.py', disc, new)
        run(sys.executable, ROOT / 'tools/iop_recomp.py', disc / 'GS_IOP.IRX', '0x00040000', new / 'iop', 'gsiop')
        if not valid_generated(new):
            raise ValueError('Code generation incomplete; missing manifest or EE/IOP files.')
        # Preserve optional manually generated VU code from the existing checkout.
        if (target / 'vu').is_dir() and not (new / 'vu').exists():
            shutil.copytree(target / 'vu', new / 'vu')
        (new / '.oneclick.json').write_text(json.dumps(key, sort_keys=True), encoding='utf-8')
        old = None
        if target.exists():
            old = Path(tempfile.mkdtemp(prefix='previous-generated-', dir=CACHE)) / 'generated'
            target.rename(old)
        try:
            new.rename(target)
        except OSError:
            if old:
                old.rename(target)
            raise
        if old:
            say(f'Previous generated code preserved in {old.relative_to(ROOT)}')
    say('Game code generation complete.')


def prepare(linux, out, argv):
    """Prepare PC dependencies and generated sources before the normal Ninja graph."""
    parser = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
    parser.add_argument('--iso')
    parser.add_argument('--offline', action='store_true')
    parser.add_argument('--regenerate', action='store_true')
    parser.add_argument('--copy-iso', action='store_true')
    args, remaining = parser.parse_known_args(argv)
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_.-]*', out):
        raise ValueError('Invalid --out name')
    # Already-generated source trees remain usable without the original ISO.
    try:
        iso = find_iso(args.iso)
    except ValueError:
        if args.iso or args.regenerate or args.copy_iso or not valid_generated(ROOT / 'generated'):
            raise
        iso = None
        say('Using existing generated game code (no ISO provided).')
    CACHE.mkdir(parents=True, exist_ok=True)
    env, _ = setup_dependencies(True, args.offline, linux)
    if iso is not None:
        generate(iso, args.regenerate)
    if not valid_generated(ROOT / 'generated'):
        raise ValueError('Generated game code incomplete. Supply a USA disc 1 ISO with --iso PATH.')
    bdir = ROOT / 'build' / out
    # Avoid stale members in the generated static library after regeneration.
    archive = bdir / 'libgen.a'
    manifest = ROOT / 'generated/files.txt'
    if archive.exists() and archive.stat().st_mtime_ns < manifest.stat().st_mtime_ns:
        archive.unlink()
    return env, remaining, iso, args.copy_iso


def finish(out, iso, copy_iso, require_exe=True):
    bdir = ROOT / 'build' / out
    exe = bdir / 'Grandia3.exe'
    if not exe.is_file() or not exe.stat().st_size:
        if require_exe:
            raise ValueError(f'Expected executable missing: {exe}')
        return
    (bdir / 'movies').mkdir(exist_ok=True)
    if copy_iso:
        dst = bdir / 'disc1.iso'
        if not dst.exists():
            with tempfile.NamedTemporaryFile(dir=bdir, delete=False) as t:
                temp = Path(t.name)
            try:
                shutil.copyfile(iso, temp)
                temp.replace(dst)
            finally:
                temp.unlink(missing_ok=True)
        else:
            say('Existing output disc1.iso preserved.')
    say(f'Build complete: {exe}')


def host_tools(linux):
    """Use a host-specific LLVM-MinGW installation for the same Windows target."""
    default_tc = ('llvm-mingw-20261006-ucrt-ubuntu-22.04-x86_64' if linux
                  else 'llvm-mingw-20261006-ucrt-x86_64')
    tc = os.path.abspath(os.path.expanduser(os.environ.get(
        'LLVM_MINGW_BIN', os.path.join(ROOT, 'toolchain', default_tc, 'bin'))))
    default_ninja = (shutil.which('ninja') or 'ninja') if linux else os.path.join(ROOT, 'toolchain', 'ninja', 'ninja.exe')
    ninja = os.environ.get('NINJA', default_ninja)
    def tool(name, target=False):
        suffix = '' if linux else '.exe'
        names = ([f'x86_64-w64-mingw32-{name}{suffix}'] if linux and target else []) + [name + suffix]
        for candidate in names:
            path = os.path.join(tc, candidate)
            if os.path.isfile(path):
                return shell_arg(path).replace('$', '$$')
        raise SystemExit(f'Missing LLVM-MinGW tool: {names[0]} in {tc}. Set LLVM_MINGW_BIN.')
    cc, cxx = tool('clang', True), tool('clang++', True)
    # Explicit target also covers LLVM-MinGW installations without target-prefixed clang wrappers.
    if linux:
        cc += ' --target=x86_64-w64-mingw32'
        cxx += ' --target=x86_64-w64-mingw32'
    return tc, ninja, cc, cxx, tool('windres', True), tool('llvm-ar')


# FFmpeg 8.x shared Windows x86-64 SDK, matching headers and import libraries.
# Linux is a build host, not the target ABI.
COMPONENTS = {'avformat': 62, 'avcodec': 62, 'avutil': 60, 'swscale': 9}


def shell_arg(value):
    value = str(value)
    return subprocess.list2cmdline([value]) if os.name == 'nt' else shlex.quote(value)


def configure(root, enabled):
    if not enabled:
        return '', '', [], []
    sdk = Path(root) / 'third_party' / 'ffmpeg'
    headers = ('libavformat/avformat.h', 'libavcodec/avcodec.h',
               'libavutil/hwcontext_d3d11va.h', 'libswscale/swscale.h')
    for header in headers:
        if not (sdk / 'include' / header).is_file():
            raise SystemExit(f'Missing FFmpeg SDK header: {header}. See docs/HD_MOVIES.md.')
    def rel(path):
        return path.relative_to(root).as_posix()
    imports = []
    for name, major in COMPONENTS.items():
        choices = [sdk / directory / filename for directory in ('lib', 'bin')
                   for filename in (f'lib{name}.dll.a', f'{name}.lib')]
        lib = next((p for p in choices if p.is_file()), None)
        if lib is None or not (sdk / 'bin' / f'{name}-{major}.dll').is_file():
            raise SystemExit(f'Missing FFmpeg 8.x Windows import library or DLL for {name}. See docs/HD_MOVIES.md.')
        imports.append(rel(lib))
    dlls = sorted(rel(p) for p in (sdk / 'bin').glob('*.dll') if p.is_file())
    # All matching SDK DLLs are deployed together, including transitive dependencies.
    return ' -DGR3_HD_MOVIES=1 -Ithird_party/ffmpeg/include', ' ' + ' '.join(imports), imports, dlls


def deployment_rules(bdir, dlls):
    if not dlls:
        return [], []
    lines = ['rule copy_ffmpeg',
             '  command = ' + shell_arg(sys.executable).replace('$', '$$') + ' tools/hdmovies.py --copy $in $out',
             '  description = COPY $out', '  restat = 1']
    outputs = []
    for src in dlls:
        dst = f'{bdir}/{Path(src).name}'
        lines.append(f'build {dst}: copy_ffmpeg {src} | tools/hdmovies.py')
        outputs.append(dst)
    return lines, outputs




# One-time migration for existing development checkouts. Normal builds never
# edit build.py or any C++ source file.
def once(s, old, new):
    if s.count(old) != 1:
        raise ValueError(f'Unrecognized build.py anchor: {old[:100]!r}')
    return s.replace(old, new, 1)


def _patch_build_base(s):
    if 'from tools.hdmovies_build import' in s or 'from tools.hdmovies import' in s:
        return s
    s = once(s, 'import sys\n', 'import sys\nfrom tools.hdmovies_build import configure, deployment_rules, shell_arg\n')
    s, count = re.subn(r"(?m)^TC = .*\nNINJA = .*\n", '', s)
    if count != 1:
        raise ValueError('Unrecognized build.py toolchain definitions')
    s = once(s, 'def main():\n', 'def main(linux=False):\n    TC, NINJA, cc, cxx, windres, ar = host_tools(linux)\n')
    s = once(s, '    lines = [\n', '''    hd_flags, hd_libs, hd_imports, hd_dlls = configure(ROOT, '--hd-movies' in sys.argv)
    cxx_flags += hd_flags
    libs += hd_libs
    lines = [
''')
    for old, new in [
        ('{os.path.join(TC, "clang.exe")}', '{cc}'),
        ('{os.path.join(TC, "clang++.exe")}', '{cxx}'),
        ("os.path.join(TC, 'windres.exe')", 'windres'),
        ("os.path.join(TC, 'llvm-ar.exe')", 'ar')]:
        s = once(s, old, new)
    s = once(s, "    lines.append(f'build {exe}: link ' + ' '.join(objs_rt) + f' {bdir}/libgen.a')", '''    copy_lines, dll_outputs = deployment_rules(bdir, hd_dlls)
    lines.extend(copy_lines)
    implicit = (' | ' + ' '.join(hd_imports)) if hd_imports else ''
    order_only = (' || ' + ' '.join(dll_outputs)) if dll_outputs else ''
    lines.append(f'build {exe}: link ' + ' '.join(objs_rt) + f' {bdir}/libgen.a' + implicit + order_only)''')
    s = once(s, '    env[\'PATH\'] = TC + os.pathsep + env[\'PATH\']', "    env['PATH'] = TC + os.pathsep + env.get('PATH', '')")
    s = s.replace('Usage: python build.py [--debug]', 'Usage: python build.py [--hd-movies] [--debug]', 1)
    return s


def wire_build(s):
    if 'from tools.hdmovies import prepare, finish, configure, deployment_rules, host_tools' in s:
        return s
    if 'from tools.hdmovies_build import' not in s:
        s = _patch_build_base(s)
    # Remove the old inline host_tools implementation only when it is exactly
    # the one generated by our previous installer.
    if '\ndef host_tools(linux):' in s:
        start = s.index('def host_tools(linux):')
        end = s.index('def main(', start)
        if hashlib.sha256(s[start:end].encode()).hexdigest() != HOST_TOOLS_HASH:
            raise ValueError('Local host_tools differs from the previous installer; merge manually.')
        s = s[:start] + s[end:]
    if 'from tools.pc_build import prepare, finish\n' in s:
        s = once(s, 'from tools.pc_build import prepare, finish\n', '')
    s = once(s, 'from tools.hdmovies_build import configure, deployment_rules, shell_arg\n',
             'from tools.hdmovies import prepare, finish, configure, deployment_rules, host_tools\n')
    if 'prepared_env, remaining, iso, copy_iso = prepare(' not in s:
        s = once(s, 'def main(linux=False):\n    TC, NINJA, cc, cxx, windres, ar = host_tools(linux)\n',
                 "def main(linux=None):\n    if linux is None:\n        linux = sys.platform.startswith('linux')\n")
        s = once(s, "    bdir = f'build/{out}'\n", """    if '--help' in sys.argv:
        print(__doc__)
        return
    try:
        prepared_env, remaining, iso, copy_iso = prepare(linux, out, sys.argv[1:])
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as exc:
        raise SystemExit(f'Build preparation failed: {exc}') from exc
    os.environ.update(prepared_env)
    sys.argv[1:] = remaining
    TC, NINJA, cc, cxx, windres, ar = host_tools(linux)
    bdir = f'build/{out}'
""")
        s = once(s, '    sys.exit(r)\n', """    if r == 0:
        try:
            finish(out, iso, copy_iso, require_exe=not targets)
        except (OSError, ValueError) as exc:
            raise SystemExit(f'Build output failed: {exc}') from exc
    sys.exit(r)
""")
    s = s.replace("configure(ROOT, '--hd-movies' in sys.argv)", 'configure(ROOT, True)')
    s = s.replace('Generated game code missing. Run build_full.py first.', 'Generated game code missing. Supply a USA disc 1 ISO to build.py.')
    s = re.sub(r'Usage: python build.py [^\n]+',
               'Usage: python build.py [--iso PATH] [--offline] [--regenerate] [--copy-iso] [--debug] [--out=NAME] [--gen-only] [target]', s, count=1)
    compile(s, 'build.py', 'exec')
    return s


# Hashes of the exact old generated files; never remove a locally edited file.
HOST_TOOLS_HASH = '388ae4d6cba6d5f7f20cc1119cb7058dffa50e455e22a63b09859a86cd37cd25'
OBSOLETE = {'tools/pc_build.py': ['23a80fc748eefcbb09d085f419a2e06f2d0109dcd86ee728cc27ece7c53b6094'], 'tools/hdmovies_build.py': ['4ab32e68693c53ffd5de4c998aab040c1dd0b6f8587e04d32c7a389d77abb3eb'], 'build_linux.py': ['38eac5398088573451208cbc49dd5fd6705a35138cd423e391f10a1d1dcae86c', '7ca021377a69ea36dfaca00af730556039bcf918f18c07e2adafdaed5cdcdb25'], 'build_full.py': ['448193c59d91b12a04a5b80d077fc791502cdfca49ba0a0955bfda8e1ba3da38']}


def integrate():
    for name in ('hdmovies.cpp', 'hdmovies.h'):
        if not (ROOT / 'runtime/src/platform' / name).is_file():
            raise ValueError('HD Movies C++ sources are missing. Apply the existing HD Movies source patch first. No files changed.')
    for name in ('platform.cpp', 'overlay.cpp', 'subtitles.cpp'):
        text = (ROOT / 'runtime/src/platform' / name).read_text(encoding='utf-8')
        if 'hdmovies' not in text and 'hd_preload_hint' not in text:
            raise ValueError(f'Missing HD Movies runtime integration in {name}. Apply the existing source patch first.')
    path = ROOT / 'build.py'
    old = path.read_text(encoding='utf-8')
    new = wire_build(old)
    updates = {path: new} if new != old else {}
    # Refresh the HD-specific documentation without touching unrelated sections.
    doc = ROOT / 'docs/HD_MOVIES.md'
    if doc.is_file():
        text = doc.read_text(encoding='utf-8')
        if 'HD Movies replaces only the displayed FMV image' in text and '## Building\n' in text and '## Implementation\n' in text:
            updated = text[:text.index('## Building\n')] + '## Building\n\nHD Movies support is built into the PC executable by default. Android remains outside the scope of this feature. The existing build.py produces a Windows x86-64 executable; Linux is a cross-compilation host for Wine/Proton.\n\nInstall a maintained Python 3 (3.10 or later; Linux toolchain extraction requires `tarfile.data_filter`). Place your own USA disc 1 ISO at the repository root as `disc1.iso`, then run:\n\nWindows:\n\n```sh\npython build.py\n```\n\nLinux (x86-64):\n\n```sh\npython3 build.py\n```\n\nBoth operating systems use the existing build.py Ninja generator. `tools/hdmovies.py` prepares dependencies and the original EE/IOP code before Ninja runs. Missing LLVM-MinGW, Ninja and FFmpeg Windows x64 LGPL shared SDK archives are downloaded from pinned releases and SHA-256 checked. Existing installations are reused when compatible. Only the inputs necessary for code generation are extracted temporarily from the local ISO. The ISO is never modified, and generated sources are cached locally. An existing complete generated tree can be used without the ISO. No additional build script is needed.\n\nThe default output is `build/release/Grandia3.exe`, with matching FFmpeg DLLs and a `movies/` directory. Select the ISO in the game or use `--copy-iso` to copy it beside the executable (an existing output ISO is preserved). `--iso PATH` selects a different ISO, `--offline` prevents downloads, `--regenerate` refreshes generated code. Existing flags `--debug`, `--symbols`, `--out=NAME`, `--gen-only` and Ninja targets remain available. `LLVM_MINGW_BIN` and `NINJA` can override tool locations. `--gen-only` prepares inputs and writes the Ninja graph, but does not compile.\n\nThe FFmpeg SDK is stored in `third_party/ffmpeg/`; it must contain matching Windows headers, import libraries and DLLs (FFmpeg 8.1 ABI). Linux-native FFmpeg libraries cannot be linked into this Windows executable. No SDK binaries are committed.\n\nA distributor of the FFmpeg-enabled executable must also ship its required DLLs and comply with the applicable FFmpeg and dependency license notices and source availability obligations. See [FFmpeg legal information](https://ffmpeg.org/legal.html). Merely selecting an LGPL archive does not complete redistribution compliance. Release packaging and licensing review are left to the maintainer; these scripts do not modify the release workflow.\n\n' + text[text.index('## Implementation\n'):]
            updated = updated.replace('The option is available in PC builds compiled with `--hd-movies`; it defaults to enabled in the feature-enabled build.', 'The option is built into PC builds and defaults to enabled on a new configuration.')
            updated = updated.replace('build/hdmovies/grandia3.log', 'build/release/grandia3.log').replace('build\\hdmovies\\grandia3.log', 'build\\release\\grandia3.log')
            if updated != text:
                updates[doc] = updated
    readme = ROOT / 'README.md'
    if readme.is_file():
        text = readme.read_text(encoding='utf-8')
        pattern = r'(?ms)^## HD movie replacements \(optional\)|^## HD movie replacements \(PC\)'
        match = re.search(pattern, text)
        if match:
            next_section = re.search(r'(?m)^## ', text[match.end():])
            end = match.end() + next_section.start() if next_section else len(text)
            section = ('## HD movie replacements (PC)\n\n'
                       'Place your USA disc 1 ISO at the repository root as `disc1.iso`. Run `python build.py` on Windows or `python3 build.py` on Linux. The normal build prepares dependencies and generated sources through `tools/hdmovies.py`. HD Movies is built in; replacement videos remain optional. See [HD Movies setup and build instructions](docs/HD_MOVIES.md).\n\n')
            updated = text[:match.start()] + section + text[end:]
            if updated != text:
                updates[readme] = updated
    ignore = ROOT / '.gitignore'
    if ignore.is_file():
        text = ignore.read_text(encoding='utf-8')
        updated = text.rstrip() + '\n'
        for entry in ('/.build-cache/', '/generated/', '/extracted/', '/toolchain/', '/build/', '/build-*.ninja', '*.iso', '*.ISO', '/third_party/ffmpeg/'):
            if entry not in updated.splitlines():
                updated += entry + '\n'
        if updated != text:
            updates[ignore] = updated
    obsolete = []
    for name, hashes in OBSOLETE.items():
        p = ROOT / name
        if not p.exists():
            continue
        if p.is_file() and not p.is_symlink() and hashlib.sha256(p.read_text(encoding='utf-8').encode()).hexdigest() in hashes:
            obsolete.append(p)
        else:
            say(f'Preserving locally modified file: {name}')
    if not updates and not obsolete:
        say('build.py already uses tools/hdmovies.py.')
        return
    backup = Path(tempfile.mkdtemp(prefix='hdmovies-build-backup-', dir=ROOT.parent))
    for p in list(updates) + obsolete:
        dest = backup / p.relative_to(ROOT)
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(p, dest)
    try:
        for p, text in updates.items():
            p.write_text(text, encoding='utf-8')
        for p in obsolete:
            p.unlink()
    except OSError:
        for p in list(updates) + obsolete:
            shutil.copy2(backup / p.relative_to(ROOT), p)
        raise
    say(f'Build integration complete. Backup: {backup}')
    say('Compile with python build.py (Windows) or python3 build.py (Linux).')

def export_patch(base='HEAD'):
    """Export only the feature's source changes using an independent Git index."""
    def git(*args, env=None):
        return subprocess.check_output(['git', *args], cwd=ROOT, env=env)
    base = git('rev-parse', '--verify', base + '^{commit}').decode().strip()
    run('git', 'merge-base', '--is-ancestor', base, 'HEAD')
    paths = ['.gitignore', 'README.md', 'build.py', 'tools/hdmovies.py', 'docs/HD_MOVIES.md']
    paths += ['runtime/src/platform/' + f for f in ('hdmovies.cpp', 'hdmovies.h', 'overlay.cpp', 'platform.cpp', 'platform.h', 'subtitles.cpp', 'subtitles.h')]
    if git('ls-tree', '--name-only', base, '--', 'runtime/src/platform/hdmovies.cpp').strip():
        raise ValueError('Selected base already includes HD Movies. Use --base with the original upstream commit.')
    with tempfile.TemporaryDirectory(prefix='hdmovies-index-') as tmp:
        env = dict(os.environ, GIT_INDEX_FILE=str(Path(tmp) / 'index'))
        git('read-tree', base, env=env)
        git('add', '-f', '--', *paths, env=env)
        git('diff', '--cached', '--check', base, '--', *paths, env=env)
        data = git('diff', '--cached', '--binary', '--full-index', base, '--', *paths, env=env)
        stat = git('diff', '--cached', '--stat', base, '--', *paths, env=env)
    if not data:
        raise ValueError('No feature changes to export.')
    dest = ROOT.parent / 'grandia3-hd-movies-final.patch'
    with tempfile.NamedTemporaryFile(dir=dest.parent, delete=False) as f:
        tmp = Path(f.name)
        f.write(data)
    try:
        tmp.replace(dest)
    finally:
        tmp.unlink(missing_ok=True)
    print(stat.decode(errors='replace'), flush=True)
    say(f'Pull request patch: {dest}')
    say('The real Git index and commits were not changed.')


if __name__ == '__main__':
    try:
        if '--integrate' in sys.argv[1:]:
            parser = argparse.ArgumentParser(description='One-time integration into a checkout containing HD Movies.')
            parser.add_argument('--integrate', action='store_true')
            parser.add_argument('--export-patch', action='store_true')
            parser.add_argument('--base', default='HEAD')
            parser.add_argument('--source-patch', type=Path, help='Apply an existing HD Movies patch if starting from a clean checkout')
            args = parser.parse_args()
            if args.source_patch:
                if (ROOT / 'runtime/src/platform/hdmovies.cpp').exists():
                    raise ValueError('HD Movies is already installed; omit --source-patch.')
                source = args.source_patch.expanduser().resolve()
                run('git', 'apply', '--check', source)
                run('git', 'apply', source)
            integrate()
            if args.export_patch:
                export_patch(args.base)
        elif len(sys.argv) == 4 and sys.argv[1] == '--copy':
            src, dst = map(Path, sys.argv[2:])
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src, dst)
        else:
            raise ValueError('This module is called by build.py. One-time migration: --integrate.')
    except (OSError, ValueError, SyntaxError, subprocess.CalledProcessError) as exc:
        raise SystemExit(str(exc)) from exc
