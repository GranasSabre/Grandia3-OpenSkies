"""Build script: writes build.ninja and runs ninja.

Usage: python build.py [--iso PATH] [--offline] [--regenerate] [--copy-iso] [--debug] [--out=NAME] [--gen-only] [target]
"""
import glob
import os
import subprocess
import sys
import shutil
from tools.hdmovies import prepare, finish, configure, deployment_rules, host_tools

ROOT = os.path.dirname(os.path.abspath(__file__))


def p(path):
    return os.path.relpath(path, ROOT).replace('\\', '/')


def main(linux=None):
    if linux is None:
        linux = sys.platform.startswith('linux')
    debug = '--debug' in sys.argv
    # --out=NAME builds into build/NAME with its own ninja file, so several builds can run concurrently
    out = next((a[6:] for a in sys.argv if a.startswith('--out=')), 'debug' if debug else 'release')
    if '--help' in sys.argv:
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
    opt = '-O1 -g' if debug else '-O2'
    if '--symbols' in sys.argv and not debug:
        opt += ' -g'  # optimized build with debug info, for line-level profiling (tools/perfmap.py --lines)
    common = f'{opt} -msse4.1 -mpopcnt -fwrapv -fno-strict-aliasing -ffp-contract=off -Iruntime/include -Igenerated'
    gen_flags = common + ' -w -Igenerated/main'
    if debug:
        gen_flags += ' -DEE_TRACE_FUNCS'
    cxx_flags = common + ' -std=c++20 -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -DNOMINMAX -Wall -Wno-unused-variable -Wno-unused-function -Wno-unused-but-set-global -Wno-unused-but-set-variable -Iruntime/src'
    if debug:
        cxx_flags += ' -DGR3_DEBUG=1'
    ldflags = ('-static -mwindows' if not debug else '-static') + f' -Wl,-Map={bdir}/Grandia3.map'
    libs = '-ld3d11 -ldxgi -ld3dcompiler -lxinput1_4 -lole32 -lwinmm -luser32 -lgdi32 -lshell32 -lavrt -lksuser -luuid -lcomctl32 -lwindowscodecs -lcomdlg32 -lwinhttp -lbcrypt -ldwmapi'
    hd_flags, hd_libs, hd_imports, hd_dlls = configure(ROOT, True)
    cxx_flags += hd_flags
    # FFmpeg functions are resolved explicitly at runtime. Do not link its
    # import libraries: missing optional DLLs must not prevent startup.
    lines = [
        f'builddir = {bdir}',
        f'cc = {cc}',
        f'cxx = {cxx}',
        f'genflags = {gen_flags}',
        f'cxxflags = {cxx_flags}',
        f'ldflags = {ldflags}',
        f'libs = {libs}',
        'rule cc',
        '  command = $cc $genflags -MD -MF $out.d -c $in -o $out',
        '  depfile = $out.d',
        '  deps = gcc',
        '  description = CC $in',
        'rule cxx',
        '  command = $cxx $cxxflags -MD -MF $out.d -c $in -o $out',
        '  depfile = $out.d',
        '  deps = gcc',
        '  description = CXX $in',
        'rule link',
        '  command = $cxx $ldflags -o $out @$out.rsp $libs',
        '  rspfile = $out.rsp',
        '  rspfile_content = $in',
        '  description = LINK $out',
        'rule rc',
        '  command = ' + windres + ' --include-dir runtime/res -O coff $in -o $out',
        '  description = RC $in',
        'rule ar',
        '  command = ' + ar + ' rcs $out @$out.rsp',
        '  rspfile = $out.rsp',
        '  rspfile_content = $in',
        '  description = AR $out',
    ]
    objs_gen = []
    files_txt = os.path.join(ROOT, 'generated', 'files.txt')
    if not os.path.isfile(files_txt) or not open(files_txt).read().strip():
        raise SystemExit('Generated game code missing. Supply a USA disc 1 ISO to build.py.')
    if os.path.exists(files_txt):
        for f in open(files_txt).read().split():
            src = 'generated/' + f
            obj = f'{bdir}/gen/' + f.replace('.c', '.o')
            lines.append(f'build {obj}: cc {src}')
            objs_gen.append(obj)
    import glob as _g
    for src in sorted(_g.glob(os.path.join(ROOT, 'generated', 'iop', '*.c'))):
        rel = p(src)
        obj = f'{bdir}/gen/' + rel[len('generated/'):].replace('.c', '.o')
        lines.append(f'build {obj}: cc {rel}')
        objs_gen.append(obj)
    objs_rt = []
    for src in sorted(glob.glob(os.path.join(ROOT, 'runtime', 'src', '**', '*.cpp'), recursive=True)):
        rel = p(src)
        obj = f'{bdir}/rt/' + rel[len('runtime/src/'):].replace('.cpp', '.o')
        lines.append(f'build {obj}: cxx {rel}')
        objs_rt.append(obj)
    for src in sorted(glob.glob(os.path.join(ROOT, 'runtime', 'src', '**', '*.c'), recursive=True)):
        rel = p(src)
        obj = f'{bdir}/rt/' + rel[len('runtime/src/'):].replace('.c', '.oc')
        lines.append(f'build {obj}: cc {rel}')
        objs_rt.append(obj)
    # translated VU microprograms register themselves via static initializers: link them directly
    # (objects in a static library would be dropped as unreferenced)
    for src in sorted(glob.glob(os.path.join(ROOT, 'generated', 'vu', '*.cpp'))):
        rel = p(src)
        obj = f'{bdir}/gen/vu/' + os.path.basename(rel).replace('.cpp', '.o')
        lines.append(f'build {obj}: cxx {rel}')
        objs_rt.append(obj)
    lines.append(f'build {bdir}/rt/grandia3_res.o: rc runtime/res/grandia3.rc | runtime/res/grandia3.manifest runtime/res/grandia3.ico runtime/res/updater.jpg runtime/src/version.h')
    objs_rt.append(f'{bdir}/rt/grandia3_res.o')
    lines.append(f'build {bdir}/libgen.a: ar ' + ' '.join(objs_gen))
    exe = f'{bdir}/Grandia3.exe'
    copy_lines, dll_outputs = deployment_rules(f'{bdir}/ffmpeg', hd_dlls)
    lines.extend(copy_lines)
    implicit = (' | ' + ' '.join(hd_imports)) if hd_imports else ''
    order_only = (' || ' + ' '.join(dll_outputs)) if dll_outputs else ''
    lines.append(f'build {exe}: link ' + ' '.join(objs_rt) + f' {bdir}/libgen.a' + implicit + order_only)
    lines.append(f'build gen: phony {bdir}/libgen.a')
    lines.append(f'default {exe}')
    ninja_file = os.path.join(ROOT, f'build-{out}.ninja')
    with open(ninja_file, 'w') as fh:
        fh.write('\n'.join(lines) + '\n')
    if '--gen-only' in sys.argv:
        return
    targets = [a for a in sys.argv[1:] if not a.startswith('--')]
    env = dict(os.environ)
    env['PATH'] = TC + os.pathsep + env.get('PATH', '')
    r = subprocess.call([NINJA, '-C', ROOT, '-f', ninja_file] + targets, env=env)
    if r == 0:
        try:
            finish(out, iso, copy_iso, require_exe=not targets)
        except (OSError, ValueError) as exc:
            raise SystemExit(f'Build output failed: {exc}') from exc
    sys.exit(r)


if __name__ == '__main__':
    main()
