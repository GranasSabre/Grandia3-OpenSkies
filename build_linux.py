"""Build script: writes build.ninja and runs ninja.

Usage: python3 build_linux.py [--debug] [--out=NAME] [--gen-only] [target]
"""
import glob
import shutil
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.abspath(__file__))
TC = os.path.join(ROOT, 'toolchain', 'llvm-mingw-20261006-ucrt-ubuntu-22.04-x86_64', 'bin')
NINJA = shutil.which('ninja') or '/usr/bin/ninja'


def tool(name):
    # Ninja runs from ROOT; relative tool paths avoid spaces in the project path.
    return os.path.relpath(os.path.join(TC, name), ROOT).replace(os.sep, '/')


def p(path):
    return os.path.relpath(path, ROOT).replace('\\', '/')


def main():
    debug = '--debug' in sys.argv
    # --out=NAME builds into build/NAME with its own ninja file, so several builds can run concurrently
    out = next((a[6:] for a in sys.argv if a.startswith('--out=')), 'debug' if debug else 'release')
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
    lines = [
        f'builddir = {bdir}',
        f'cc = {tool("x86_64-w64-mingw32-clang")}',
        f'cxx = {tool("x86_64-w64-mingw32-clang++")}',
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
        '  command = ' + tool('x86_64-w64-mingw32-windres') + ' --include-dir runtime/res -O coff $in -o $out',
        '  description = RC $in',
        'rule ar',
        '  command = ' + tool('llvm-ar') + ' rcs $out @$out.rsp',
        '  rspfile = $out.rsp',
        '  rspfile_content = $in',
        '  description = AR $out',
    ]
    objs_gen = []
    files_txt = os.path.join(ROOT, 'generated', 'files.txt')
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
    lines.append(f'build {exe}: link ' + ' '.join(objs_rt) + f' {bdir}/libgen.a')
    lines.append(f'build gen: phony {bdir}/libgen.a')
    lines.append(f'default {exe}')
    ninja_file = os.path.join(ROOT, f'build-{out}.ninja')
    with open(ninja_file, 'w') as fh:
        fh.write('\n'.join(lines) + '\n')
    if '--gen-only' in sys.argv:
        return
    for name in ('x86_64-w64-mingw32-clang', 'x86_64-w64-mingw32-clang++',
                 'x86_64-w64-mingw32-windres', 'llvm-ar'):
        if not os.access(os.path.join(TC, name), os.X_OK):
            sys.exit(f'Missing or non-executable tool: {os.path.join(TC, name)}')
    if not os.access(NINJA, os.X_OK):
        sys.exit(f'Ninja not found: {NINJA}')
    if not objs_gen:
        sys.exit('No generated game sources found. Run the project recompilation tools first.')
    targets = [a for a in sys.argv[1:] if not a.startswith('--')]
    env = dict(os.environ)
    env['PATH'] = TC + os.pathsep + env['PATH']
    r = subprocess.call([NINJA, '-C', ROOT, '-f', ninja_file] + targets, env=env)
    sys.exit(r)


if __name__ == '__main__':
    main()
