"""Check that adding Russian leaves existing language paths unchanged.

Run with: python3 -B tools/test_language_compat.py
The runtime checks use the same native C++ harness as test_ru_runtime.py.
"""
import os
from pathlib import Path
import subprocess
import sys
import unittest

import test_ru_runtime as runtime_tests

ROOT = Path(__file__).resolve().parents[1]

TOOLS = r'''
import btl_text, letters, make_lang, make_radio, make_sys

wt = bytes([237, 4]) * 448
assert make_lang.encode('A\\n B') == bytes([0x61, 8, 0xa0, 0x62])
assert make_lang.controls(bytes.fromhex('44f0')) == [bytes.fromhex('44f0')]
assert make_lang.pages(bytes.fromhex('44f0'), wt) == [(13, 1)]
assert make_sys.nbytes('AB') == 3
# Preserve the original battle-tool estimate outside RU; correcting it globally
# is a separate change from adding generated Cyrillic metrics.
assert btl_text.width('A', wt) == 4
assert make_radio.encode('A B') == b'A\x80B'
if letters.G3_LANG == 'es':
    assert btl_text.encode('áñ¿') == bytes([0xb8, 0xbe, 0xc6])
    assert make_radio.encode('áñ¿') == bytes([0xb8, 0xbe, 0xc6])
else:
    assert btl_text.encode('äéÀ') == bytes([0xb8, 0xc2, 0xcb])
    assert make_radio.encode('äéÀ') == bytes([0xb8, 0xc2, 0xcb])
'''

RUNTIME = r'''
void log_write(int, const char*, ...) {}
std::string exe_dir() { return "compat"; }

int main() {
    std::vector<u8> ram(16 * 1024 * 1024, 0);
    mem::ram = ram.data();
    g_ee_pagemap[0] = ram.data();
    const u32 tbl = 0x1000;
    for (const char* language : {"en", "de", "fr", "es"}) {
        platform::config().language = language;
        texthook::g_ru = false;
        texthook::g_extra = std::string(language) == "es" ? texthook::EXTRA_ES : texthook::EXTRA;
        texthook::g_nextra = 26;
        for (unsigned i = 0; i < 26; ++i) {
            const auto& e = texthook::g_extra[i];
            assert(texthook::encode(e.utf8) == std::vector<u8>{(u8)(e.glyph + 0x40)});
            assert(systext::encode(e.utf8, false, false, false, false) == std::vector<u8>{(u8)(e.glyph + 0x20)});
        }
        // A Cyrillic letter is still unsupported outside RU, as in upstream.
        assert(texthook::encode("\xD0\xAF") == std::vector<u8>{'?' + 0x20});
        assert(systext::encode("\xD0\xAF", false, false, false, false) == std::vector<u8>{'?'});
        // Test actual file-based slot selection. Use only the second extra
        // letter, so the re-patch sentinel must follow g_first rather than 0.
        std::string filename = std::string("compat\\lang\\") + language + ".tsv";
        FILE* f = fopen(filename.c_str(), "wb");
        assert(f);
        fputs(texthook::g_extra[1].utf8, f);
        fclose(f);
        texthook::choose_letters(language);
        assert(texthook::g_first == 1);
        for (unsigned i = 0; i < 26; ++i) assert(texthook::g_use[i] == (i == 1));

        memset(mem::ee_ptr(tbl), 0x35, 0x380 + 448 * 128);
        memset(mem::ee_ptr(tbl + 0xe400), 0xa5, 0x380 + 448 * 32);
        // Leave headroom for accents, as in a real lowercase source glyph.
        u8* base = texthook::glyph_ptr(tbl, 'o' - 0x20);
        memset(base, 0, 128);
        for (int y = 6; y < 13; ++y)
            for (int x = 5; x < 10; ++x) texthook::put(base, x, y, 15);
        const std::vector<u8> before(mem::ee_ptr(tbl), mem::ee_ptr(tbl) + 0x380 + 448 * 128);
        texthook::make_glyphs(tbl);
        const unsigned selected = texthook::g_extra[1].glyph;
        assert(memcmp(texthook::glyph_ptr(tbl, selected), before.data() + 0x380 + selected * 128, 128) != 0);
        for (unsigned glyph = 0; glyph < 448; ++glyph) {
            if (glyph == selected) continue;
            assert(memcmp(texthook::glyph_ptr(tbl, glyph), before.data() + 0x380 + glyph * 128, 128) == 0);
            assert(memcmp(texthook::width_ptr(tbl, glyph), before.data() + glyph * 2, 2) == 0);
        }
        for (unsigned i = 0; i < 0x380 + 448 * 32; ++i)
            assert(mem::ee_ptr(tbl + 0xe400)[i] == 0xa5);
        assert(!texthook::font_changed(tbl));
        texthook::glyph_ptr(tbl, selected)[0] ^= 0xff;
        assert(texthook::font_changed(tbl));
        remove(filename.c_str());
    }
    std::cout << "Existing EN/DE/FR/ES encoders, slot selection, shop signs and shadow banks: OK\n";
}
'''


class LanguageCompatibilityTests(unittest.TestCase):
    def test_existing_language_tools(self):
        for language in ('en', 'de', 'fr', 'es'):
            with self.subTest(language=language):
                result = subprocess.run(
                    [sys.executable, '-B', '-c', TOOLS], cwd=ROOT / 'tools',
                    env={**os.environ, 'G3_LANG': language}, capture_output=True, text=True, timeout=15)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_existing_runtime_language_paths(self):
        # Upstream chooses the system alphabet once per process. Language
        # changes require a restart in the application, so test separate runs.
        for language in ('en', 'de', 'fr', 'es'):
            with self.subTest(language=language):
                main = RUNTIME.replace('{"en", "de", "fr", "es"}', '{"' + language + '"}')
                harness = runtime_tests.HARNESS.split('int main() {', 1)[0] + main
                runtime_tests.RuntimeTests.run_harness(self, harness)


if __name__ == '__main__':
    unittest.main()
