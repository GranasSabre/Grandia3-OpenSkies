"""Exercise the real Windows texture loader in ASCII and Cyrillic directories.

python3 -B tools/test_texrep_paths.py

Requires LLVM-MinGW, Wine (on Linux), Pillow and the project's lang images.
Builds a small executable in a temporary folder; no game/ISO/GPU is needed.
Checks discovery, language/HD priority, WIC decoding, reload and dump files.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from PIL import Image

ROOT = Path(__file__).resolve().parents[1]


def find_compiler():
    """Use LLVM_MINGW (root or bin directory), a bundled toolchain, or PATH."""
    selected = os.environ.get('LLVM_MINGW')
    candidates = [Path(selected)] if selected else []
    for parent in (ROOT / 'toolchain', ROOT):
        candidates.extend(sorted(parent.glob('llvm-mingw-*'), reverse=True))
    suffix = '.exe' if os.name == 'nt' else ''
    for directory in candidates:
        if directory.name != 'bin':
            directory /= 'bin'
        compiler = directory / ('x86_64-w64-mingw32-clang++' + suffix)
        if compiler.is_file():
            return str(compiler)
    compiler = shutil.which('x86_64-w64-mingw32-clang++')
    if compiler:
        return compiler
    raise unittest.SkipTest('LLVM-MinGW unavailable; set LLVM_MINGW')


HARNESS = r'''
#include "gs/gs_texrep.cpp"

void log_write(int, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    puts("");
}
namespace platform { Config& config() { static Config cfg; return cfg; } }
// Keep the production implementation's old dependency available as a regression
// check: using this ANSI path as UTF-8 breaks the Cyrillic test under a non-UTF8 ACP.
std::string exe_dir() {
    char path[MAX_PATH];
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    std::string text(path);
    return text.substr(0, text.find_last_of("\\/"));
}
static void require(bool condition, const char* message) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        fflush(nullptr);
        ExitProcess(1);
    }
}
static void check_image(u64 key, int w, int h) {
    using namespace gs::texrep;
    const Image* image = nullptr;
    ULONGLONG deadline = GetTickCount64() + 10000;
    State state;
    do {
        state = lookup(key, &image);
        if (state != LOADING) break;
        Sleep(10);
    } while (GetTickCount64() < deadline);
    require(state == READY, "PNG must load through WIC");
    require(image && image->w == w && image->h == h && !image->px.empty(), "PNG dimensions/priority");
}
int main(int argc, char** argv) {
    using namespace gs::texrep;
    platform::config().language = argc > 1 ? argv[1] : "ru";
    platform::config().hd_textures = false;
    bool ru = platform::config().language == "ru";
    init(true);
    require(have_pack(), "replacement images must be discovered");
    const u64 menu = 0x1717ef0abed60adeULL, press = 0xb06517f8d3d6e93dULL;
    const u64 logo = 0x16450f57978f8788ULL, copyright = 0x90caf764fe05e3bcULL;
    if (ru) {
        const struct { u64 key; int w, h; } expected[] = {
            {menu, 512, 256}, {press, 256, 256},
            {0x18086150807bb821ULL, 512, 512}, {0x4de6c1d475a7416bULL, 512, 512},
            {0x5b59d8730a741ed9ULL, 512, 128}, {0x6a87dc3c5e1fd296ULL, 1024, 1024},
            {0x9070334be3aa17c5ULL, 2048, 1024},
            {logo, 256, 256}, {copyright, 512, 512}, {0xfcbf099c6ca34984ULL, 512, 512},
        };
        require(g_files.size() == 13 && g_lang.size() == 11, "10 RU + 1 common + 1 HD + 1 PCSX2 image");
        for (const auto& e : expected) {
            require(translated(e.key), "RU image stays eligible with HD disabled");
            check_image(e.key, e.w, e.h);
        }
        // Python marks only the temporary PNG copies. Check actual replacement
        // pixels, so identical originals cannot conceal a bypass of these files.
        const Image* image = nullptr;
        require(lookup(logo, &image) == READY && image->px[0] == 0x803264c8,
                "modified RU logo PNG must supply the pixels");
        require(lookup(copyright, &image) == READY && image->px[0] == 0x80785028,
                "modified RU copyright PNG must supply the pixels");
    } else {
        require(g_files.size() == 4 && g_lang.size() == 1, "en_tex must be ignored");
        require(!translated(menu), "English uses the optional HD menu, not ru_tex/en_tex");
        const Image* image = nullptr;
        require(lookup(press, &image) == NONE, "English press_start reference must not load");
        require(lookup(logo, &image) == NONE && lookup(copyright, &image) == NONE,
                "RU logo/copyright replacements must not apply to English");
        check_image(menu, 128, 64);
    }
    const u64 px2 = pcsx2_key(0x1234, 0x5678, 0x13);
    require(have_pcsx2() && g_px2.count(px2), "PCSX2 names remain supported");
    check_image(px2, 1, 1);
    const Image* px2_image = nullptr;
    require(lookup(px2, &px2_image) == READY && px2_image->px[0] == 0x80030201,
            "PCSX2 GS alpha must remain unchanged");
    require(translated(0x2fcf534e5a0ca4b5ULL), "common title image");
    require(!translated(0xfeed000000000001ULL), "HD image is not a language replacement");
    check_image(0xfeed000000000001ULL, 64, 64);
    release(menu);
    check_image(menu, ru ? 512 : 128, ru ? 256 : 64);

    const u64 dump_key = 0xfeed000000000002ULL;
    dump(dump_key, 1, 1, {0x800000ff}, "unicode_path_test", {1, 2, 3, 4});
    require(dumped(dump_key), "dump marked as queued");
    ULONGLONG deadline = GetTickCount64() + 10000;
    bool indexed = false;
    do {
        if (FILE* f = _wfopen((g_dump_dir + L"\\index.txt").c_str(), L"r")) {
            char line[256];
            while (fgets(line, sizeof line, f))
                if (strstr(line, "feed000000000002 1x1 unicode_path_test")) indexed = true;
            fclose(f);
        }
        if (indexed) break;
        Sleep(10);
    } while (GetTickCount64() < deadline);
    require(indexed, "dump PNG/raw/index must be written in the executable directory");
    printf("PASS: language=%s, ACP=%u, discovery/WIC/priority/reload/dump\n",
           platform::config().language.c_str(), GetACP());
    fflush(nullptr);
    ExitProcess(0);  // worker threads intentionally live for the process lifetime
}
'''


class TexturePathTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.runner = [] if os.name == 'nt' else [shutil.which('wine') or '']
        if cls.runner == ['']:
            raise unittest.SkipTest('Wine unavailable')
        compiler = find_compiler()
        cls.temporary = tempfile.TemporaryDirectory(prefix='grandia3-texrep-test-')
        cls.addClassCleanup(cls.temporary.cleanup)
        cls.work = Path(cls.temporary.name)
        source = cls.work / 'test.cpp'
        source.write_text(HARNESS, encoding='ascii')
        cls.executable = cls.work / 'test.exe'
        result = subprocess.run([
            compiler, '-std=c++20', '-O1', '-static', '-DNOMINMAX',
            '-I' + str(ROOT / 'runtime/src'), str(source), '-o', str(cls.executable),
            '-lole32', '-lwindowscodecs', '-luuid',
        ], capture_output=True, text=True, timeout=60)
        if result.returncode:
            raise RuntimeError(result.stdout + result.stderr)

    def run_case(self, name, language):
        folder = self.work / name
        folder.mkdir()
        executable = folder / 'test.exe'
        shutil.copy2(self.executable, executable)
        for code in ('ru', 'all'):
            shutil.copytree(ROOT / 'lang' / (code + '_tex'), folder / 'lang' / (code + '_tex'))
        for key, marker in (('16450f57978f8788', (200, 100, 50, 255)),
                            ('90caf764fe05e3bc', (40, 80, 120, 255))):
            path = folder / 'lang/ru_tex' / (key + '.png')
            with Image.open(path) as source:
                marked = source.convert('RGBA')
            marked.putpixel((0, 0), marker)
            marked.save(path)
        (folder / 'lang/en_tex').mkdir()
        Image.new('RGBA', (8, 8), (255, 0, 0, 255)).save(folder / 'lang/en_tex/b06517f8d3d6e93d.png')
        # A conflicting HD image must lose to RU; a unique HD image is indexed
        # separately. The nested directory itself also contains Cyrillic.
        hd = folder / 'textures' / 'Вложенная папка'
        hd.mkdir(parents=True)
        Image.new('RGBA', (128, 64), (20, 40, 60, 255)).save(hd / '1717ef0abed60ade.png')
        Image.new('RGBA', (64, 64), (30, 50, 70, 255)).save(hd / 'feed000000000001.png')
        Image.new('RGBA', (1, 1), (1, 2, 3, 128)).save(hd / '1234-5678-00000013.png')
        result = subprocess.run([*self.runner, str(executable), language], cwd=self.work,
                                env={**os.environ, 'WINEDEBUG': '-all'},
                                capture_output=True, text=True, errors='replace', timeout=45)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('PASS:', result.stdout)
        dump = folder / 'texdump'
        self.assertEqual((dump / 'feed000000000002.bin').read_bytes(), bytes((1, 2, 3, 4)))
        with Image.open(dump / 'feed000000000002.png') as image:
            self.assertEqual(image.convert('RGBA').getpixel((0, 0)), (255, 0, 0, 255))
        self.assertIn('unicode_path_test', (dump / 'index.txt').read_text())
        self.assertIn('feed000000000002.bin', {p.name for p in dump.iterdir()})
        print(name + ': ' + result.stdout.strip())

    def test_ascii_directory(self):
        self.run_case('ascii-folder', 'ru')

    def test_cyrillic_directory(self):
        self.run_case('Загрузки с пробелом', 'ru')

    def test_english_reference_is_not_loaded(self):
        self.run_case('Английский референс', 'en')


if __name__ == '__main__':
    unittest.main()
