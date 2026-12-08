"""Native tests of the actual C++ encoders, font patch and text layout.

python3 -B tools/test_ru_runtime.py
Requires a host C++20 compiler. Windows APIs in unused hook code are stubbed;
section GC discards the rest of the game runtime. No ISO is needed. The field
lookup regression also uses four original functions from generated/main.
The battle regression uses the game's decoder, metric cache and width calculation.
"""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include "ee/text_hook.cpp"
#include "ee/sys_text.cpp"
#include <cassert>
#include <iostream>

uint8_t* g_ee_pagemap[256] = {};
namespace mem { u8* ram = nullptr; }
namespace platform {
Config& config() { static Config cfg; return cfg; }
}

int main() {
    platform::config().language = "ru";
    texthook::g_ru = true;
    for (unsigned i = 0; i < ru_glyphs::COUNT; ++i) {
        const auto& e = ru_glyphs::TABLE[i];
        const std::vector<u8> pair = {(u8)(e.glyph - 0x90), 0xF0};
        // The game's F0 decoder yields font code lead + 0xB0; script glyphs
        // are indexed after removing the 0x20 font-code bias.
        assert((unsigned)pair[0] + 0xB0 - 0x20 == e.glyph);
        assert(texthook::encode(e.utf8) == pair);
        assert(systext::encode(e.utf8, false, false, false, false) == pair);
        auto terminated = pair;
        terminated.push_back(0);
        assert(systext::encode(e.utf8, false, false, false, true) == terminated);
        const std::vector<u8> field = {(u8)(e.field >> 8), (u8)e.field};
        assert(systext::encode(e.utf8, true, false, false, false) == field);
        const unsigned wide = e.glyph + 0x20;
        const std::vector<u8> units = {(u8)wide, (u8)(wide >> 8)};
        assert(systext::encode(e.utf8, false, false, true, false) == units);
    }
    // German fallback is available while RU is selected, including field SJIS.
    for (unsigned i = 0; i < 26; ++i) {
        assert(texthook::encode(texthook::EXTRA[i].utf8) == std::vector<u8>{(u8)(0xD8 + i)});
        assert(systext::encode(systext::DE[i], false, false, false, false) == std::vector<u8>{(u8)(0xB8 + i)});
        const u16 code = systext::FIELD_SJIS[i];
        const std::vector<u8> field = {(u8)(code >> 8), (u8)code};
        assert(systext::encode(systext::DE[i], true, false, false, false) == field);
    }
    assert(texthook::encode("A\\n B") == (std::vector<u8>{0x61, 8, 0xA0, 0x62}));
    assert(systext::encode("A\\nB", false, true, false, true) == (std::vector<u8>{'A', 0, 'B', 0, 0}));
    assert(systext::encode("{16000300}", false, false, false, false) == (std::vector<u8>{0x16, 0, 3, 0}));

    // Exercise the real font patch on synthetic mapped EE memory, including
    // unified printable glyphs, indices above FF, both RU copies, and reloads.
    std::vector<u8> ram(16 * 1024 * 1024, 0);
    mem::ram = ram.data();
    g_ee_pagemap[0] = ram.data();
    const u32 tbl = 0x1000;
    const u8 main_header[20] = {
        0xa0, 3, 0, 0, 0x20, 0, 0, 0, 0xc0, 1, 0x10, 1,
        0x20, 0, 128, 0, 16, 16, 2, 2
    };
    const u8 shadow_header[20] = {
        0xa0, 3, 0, 0, 0x20, 0, 0, 0, 0xc0, 1, 0x10, 1,
        0x20, 0, 32, 0, 8, 8, 2, 2
    };
    memcpy(mem::ee_ptr(tbl - 0x20), main_header, sizeof(main_header));
    memcpy(mem::ee_ptr(tbl - 0x20 + 0xe400), shadow_header, sizeof(shadow_header));
    assert(texthook::font_tables_valid(tbl));
    // Fill all shadow cells and their metrics with canaries. In particular,
    // a shadow write must be exactly 32 bytes, not the ink font's 128 bytes.
    memset(mem::ee_ptr(tbl + 0xe400), 0xa5, 0x380 + 448 * 32);
    bool replaced_shadow[448] = {};
    // Give base Latin glyphs ink so accented fallback generation is testable.
    for (int g = 0; g < 0x98; ++g) {
        for (int y = 4; y < 12; ++y)
            for (int x = 4; x < 10; ++x) texthook::put(texthook::glyph_ptr(tbl, g), x, y, 15);
        texthook::width_ptr(tbl, g)[1] = 9;
    }
    for (int repeat = 0; repeat < 2; ++repeat) {
        texthook::make_glyphs(tbl);
        for (unsigned i = 0; i < ru_glyphs::COUNT; ++i) {
            const auto& e = ru_glyphs::TABLE[i];
            for (int copy = 0; copy < 2; ++copy) {
                const int glyph = e.glyph + copy * 0x20;
                assert(memcmp(texthook::glyph_ptr(tbl, glyph), e.bitmap, 128) == 0);
                assert(texthook::width_ptr(tbl, glyph)[0] == (u8)e.offset);
                assert(texthook::width_ptr(tbl, glyph)[1] == e.advance);
                assert(memcmp(mem::ee_ptr(tbl + 0xe400 + 0x380 + glyph * 32), e.shadow, 32) == 0);
                replaced_shadow[glyph] = true;
            }
        }
        for (unsigned i = 0; i < ru_glyphs::FONT_COUNT; ++i) {
            const auto& e = ru_glyphs::FONT_TABLE[i];
            assert(memcmp(texthook::glyph_ptr(tbl, e.glyph), e.bitmap, 128) == 0);
            assert(texthook::width_ptr(tbl, e.glyph)[0] == (u8)e.offset);
            assert(texthook::width_ptr(tbl, e.glyph)[1] == e.advance);
            assert(memcmp(mem::ee_ptr(tbl + 0xe400 + 0x380 + e.glyph * 32), e.shadow, 32) == 0);
            replaced_shadow[e.glyph] = true;
        }
        for (unsigned i = 0; i < ru_glyphs::FIELD_ALIAS_COUNT; ++i) {
            const auto& e = ru_glyphs::FIELD_ALIASES[i];
            assert(memcmp(texthook::glyph_ptr(tbl, e.glyph), e.bitmap, 128) == 0);
            assert(texthook::width_ptr(tbl, e.glyph)[0] == (u8)e.offset);
            assert(texthook::width_ptr(tbl, e.glyph)[1] == e.advance);
            assert(memcmp(texthook::shadow_glyph_ptr(tbl, e.glyph), e.shadow, 32) == 0);
            replaced_shadow[e.glyph] = true;
        }
        for (int g = 0x98; g <= 0xB1; ++g) {
            bool ink = false;
            for (int n = 0; n < 128; ++n) ink |= texthook::glyph_ptr(tbl, g)[n] != 0;
            assert(ink);
        }
        // Discovery uses immutable headers: replacing ASCII metrics must not
        // invalidate it, as happened with the former metrics signature.
        assert(texthook::font_tables_valid(tbl));
        assert(!texthook::font_changed(tbl));
        // RU restores the original field-menu +/- signs in the former A-grave
        // and C-cedilla slots, including bearings, advance and soft masks.
        for (unsigned slot : {0xABu, 0xACu}) {
            const unsigned ascii = (slot == 0xAB ? '+' : '-') - 0x20;
            assert(memcmp(texthook::glyph_ptr(tbl, slot), texthook::glyph_ptr(tbl, ascii), 128) == 0);
            assert(memcmp(texthook::width_ptr(tbl, slot), texthook::width_ptr(tbl, ascii), 2) == 0);
            assert(memcmp(texthook::shadow_glyph_ptr(tbl, slot), texthook::shadow_glyph_ptr(tbl, ascii), 32) == 0);
            // A savestate may have old French glyphs while the RU sentinel
            // and standalone metric table are already current.
            for (u8* stale : {texthook::glyph_ptr(tbl, slot),
                              texthook::shadow_glyph_ptr(tbl, slot),
                              texthook::width_ptr(tbl, slot),
                              texthook::width_ptr(tbl, slot) + 1}) {
                *stale ^= 0xff;
                assert(texthook::font_changed(tbl));
                texthook::make_glyphs(tbl);
                assert(!texthook::font_changed(tbl));
            }
        }
        const auto& sentinel = ru_glyphs::TABLE[0];
        memset(texthook::shadow_glyph_ptr(tbl, sentinel.glyph), 0xa5, 32);
        assert(memcmp(texthook::glyph_ptr(tbl, sentinel.glyph), sentinel.bitmap, 128) == 0);
        assert(texthook::font_changed(tbl));  // old savestate: new ink, stale shadow
        texthook::make_glyphs(tbl);
        assert(!texthook::font_changed(tbl));
        // Old savestates can have a current sentinel and still lack the yu
        // alias. Ink, shadow and metrics must each trigger its restoration.
        for (unsigned i = 0; i < ru_glyphs::FIELD_ALIAS_COUNT; ++i) {
            const auto& e = ru_glyphs::FIELD_ALIASES[i];
            for (u8* stale : {texthook::glyph_ptr(tbl, e.glyph),
                              texthook::shadow_glyph_ptr(tbl, e.glyph),
                              texthook::width_ptr(tbl, e.glyph)}) {
                *stale ^= 0xff;
                assert(memcmp(texthook::glyph_ptr(tbl, sentinel.glyph), sentinel.bitmap, 128) == 0);
                assert(texthook::font_changed(tbl));
                texthook::make_glyphs(tbl);
                assert(!texthook::font_changed(tbl));
            }
        }
        memset(texthook::glyph_ptr(tbl, sentinel.glyph), 0, 128);
        assert(texthook::font_changed(tbl));  // reloaded main font
        texthook::make_glyphs(tbl);
        assert(!texthook::font_changed(tbl));
    }
    for (int n = 0; n < 0x380; ++n) assert(mem::ee_ptr(tbl + 0xe400)[n] == 0xa5);
    for (int glyph = 0; glyph < 448; ++glyph) {
        if (!replaced_shadow[glyph]) {
            const u8* cell = mem::ee_ptr(tbl + 0xe400 + 0x380 + glyph * 32);
            for (int n = 0; n < 32; ++n) assert(cell[n] == 0xa5);
        }
    }
    mem::ee_ptr(tbl - 0x20 + 0xe400)[16] = 16;
    assert(!texthook::font_tables_valid(tbl));
    for (const char* language : {"de", "fr"}) {
        platform::config().language = language;
        texthook::g_ru = false;
        std::fill(std::begin(texthook::g_use), std::end(texthook::g_use), true);
        texthook::make_glyphs(tbl);
        for (unsigned slot : {0xABu, 0xACu}) {
            const unsigned ascii = (slot == 0xAB ? '+' : '-') - 0x20;
            assert(memcmp(texthook::glyph_ptr(tbl, slot), texthook::glyph_ptr(tbl, ascii), 128) != 0);
        }
    }
    std::cout << "ASCII, 66 RU glyphs, field aliases and 26 DE/FR fallbacks: ink/shadow banks, metrics, maps and reload OK\n";
}
'''


FIELD_STUBS = r'''
#include "ee_decls.h"
#include <cstdlib>
uint32_t g_ee_resume = 0;
volatile int g_ee_irq_pending = 0;
void ee_call(EEContext*, uint32_t) { std::abort(); }
void ee_break(EEContext*, uint32_t) { std::abort(); }
void ee_resume_fail(EEContext*, uint32_t) { std::abort(); }
void ee_irq_check_at(EEContext*, uint32_t) { std::abort(); }
uint8_t ee_io_rd8(uint32_t) { std::abort(); }
uint16_t ee_io_rd16(uint32_t) { std::abort(); }
uint32_t ee_io_rd32(uint32_t) { std::abort(); }
uint64_t ee_io_rd64(uint32_t) { std::abort(); }
void ee_io_rd128(uint32_t, r128*) { std::abort(); }
void ee_io_wr8(uint32_t, uint8_t) { std::abort(); }
void ee_io_wr16(uint32_t, uint16_t) { std::abort(); }
void ee_io_wr32(uint32_t, uint32_t) { std::abort(); }
void ee_io_wr64(uint32_t, uint64_t) { std::abort(); }
void ee_io_wr128(uint32_t, const r128*) { std::abort(); }
'''

FIELD_MAIN = r'''
int main() {
    platform::config().language = "ru";
    texthook::g_ru = true;
    std::vector<u8> ram(16 * 1024 * 1024, 0);
    mem::ram = ram.data();
    g_ee_pagemap[0] = ram.data();
    const u32 tbl = 0x1000, source = 0x10000, map = 0x20000;
    u8 header[20] = {
        0xa0, 3, 0, 0, 0x20, 0, 0, 0, 0xc0, 1, 0x10, 1,
        0x20, 0, 128, 0, 16, 16, 2, 2
    };
    memcpy(mem::ee_ptr(tbl - 0x20), header, sizeof(header));
    header[14] = 32; header[16] = header[17] = 8;
    memcpy(mem::ee_ptr(tbl - 0x20 + 0xe400), header, sizeof(header));
    // An untouched cell must fail the bitmap/metrics/shadow comparisons below.
    memset(mem::ee_ptr(tbl + 0x380), 0xa5, 448 * 128);
    memset(mem::ee_ptr(tbl + 0xe400 + 0x380), 0xa5, 448 * 32);
    texthook::make_glyphs(tbl);

    // Original US GR3.MDT character-list subfile, offset 0x46880, size 0x3E4.
    // Build and sort its 468 entries with the actual game code. Duplicate
    // Shift-JIS codes must survive, just as they do in the running game.
    memcpy(mem::ee_ptr(source), FIELD_CHARLIST, sizeof(FIELD_CHARLIST));
    ee_wr32(map + 4, 468);
    ee_wr16(map + 8, 0xffff);
    EEContext ctx{};
    ctx.r[29].uw[0] = 0xf00000;
    ctx.r[4].uw[0] = map; ctx.r[5].uw[0] = source;
    ctx.r[6].uw[0] = sizeof(FIELD_CHARLIST);
    ee_001B6C80(&ctx);
    ctx.r[4].uw[0] = map;
    ee_001B6E60(&ctx);

    for (unsigned i = 0; i < ru_glyphs::COUNT; ++i) {
        const auto& e = ru_glyphs::TABLE[i];
        auto field = systext::encode(e.utf8, true, false, false, true);
        memcpy(mem::ee_ptr(0x30000), field.data(), field.size());
        ctx.r[4].uw[0] = 0x40000; ctx.r[5].uw[0] = 4;
        ctx.r[6].uw[0] = 0x30000; ctx.r[7].uw[0] = map;
        ee_001B6A90(&ctx);
        assert(ctx.r[2].uw[0] == 1);
        const unsigned code = ee_rd16(0x40000);
        assert(code >= 0x20 && code - 0x20 < 448);
        const unsigned actual = code - 0x20;
        if (strcmp(e.utf8, "\xD1\x8E") == 0) {
            assert(e.glyph == 0x154 && e.field == 0xe079 && actual == 0x15d);
        }
        if (memcmp(texthook::glyph_ptr(tbl, actual), e.bitmap, 128) != 0) {
            std::cerr << e.utf8 << ": field lookup selects unpatched glyph "
                      << std::hex << actual << ", primary glyph " << e.glyph << '\n';
            return 1;
        }
        assert(texthook::width_ptr(tbl, actual)[0] == (u8)e.offset);
        assert(texthook::width_ptr(tbl, actual)[1] == e.advance);
        assert(memcmp(texthook::shadow_glyph_ptr(tbl, actual), e.shadow, 32) == 0);
    }
    // Original SJIS plus/minus codes must select signs through the real game
    // lookup, without rewriting the field-menu character list or its strings.
    for (unsigned slot : {0xABu, 0xACu}) {
        const u8 field[] = {0x81, (u8)(slot == 0xAB ? 0x7B : 0x7C), 0};
        memcpy(mem::ee_ptr(0x30000), field, sizeof(field));
        ctx.r[4].uw[0] = 0x40000; ctx.r[5].uw[0] = 4;
        ctx.r[6].uw[0] = 0x30000; ctx.r[7].uw[0] = map;
        ee_001B6A90(&ctx);
        assert(ctx.r[2].uw[0] == 1);
        assert(ee_rd16(0x40000) == slot + 0x20);
        const unsigned ascii = (slot == 0xAB ? '+' : '-') - 0x20;
        assert(memcmp(texthook::glyph_ptr(tbl, slot), texthook::glyph_ptr(tbl, ascii), 128) == 0);
        assert(memcmp(texthook::width_ptr(tbl, slot), texthook::width_ptr(tbl, ascii), 2) == 0);
        assert(memcmp(texthook::shadow_glyph_ptr(tbl, slot), texthook::shadow_glyph_ptr(tbl, ascii), 32) == 0);
    }
    std::cout << "Actual game field lookup: all 66 RU letters and +/- select matching ink, metrics and shadow\n";
}
'''


BATTLE_MAIN = r'''
int main() {
    platform::config().language = "ru";
    texthook::g_ru = true;
    std::vector<u8> ram(16 * 1024 * 1024, 0);
    mem::ram = ram.data();
    g_ee_pagemap[0] = ram.data();
    const u32 tbl = 0x1000, resource = tbl - 0x120;
    // GR3 resource 0x150000: main bank, soft bank, SJIS list, standalone metrics.
    ee_wr32(resource, 0x150000);
    ee_wr32(resource + 4, 0x12880);
    ee_wr32(resource + 16, 0x80);
    ee_wr32(resource + 20, 4);
    const u32 sizes[] = {0xe3a0, 0x3ba0, 0x3e4, 0x380};
    for (unsigned i = 0; i < 4; ++i) ee_wr32(resource + 0x80 + 4 * i, sizes[i]);
    u8 header[20] = {
        0xa0, 3, 0, 0, 0x20, 0, 0, 0, 0xc0, 1, 0x10, 1,
        0x20, 0, 128, 0, 16, 16, 2, 2
    };
    memcpy(mem::ee_ptr(tbl - 0x20), header, sizeof(header));
    header[14] = 32; header[16] = header[17] = 8;
    memcpy(mem::ee_ptr(tbl - 0x20 + 0xe400), header, sizeof(header));
    const u32 system = resource + 0x12500;
    // The directory locator must agree with the original GR3 layout.
    assert(texthook::system_width_table(tbl) == system);
    assert(texthook::system_width_table(0) == 0);
    assert(texthook::system_width_table(0xffffffff) == 0);
    memcpy(mem::ee_ptr(system), SYSTEM_METRICS, sizeof(SYSTEM_METRICS));
    memset(mem::ee_ptr(system - 16), 0xa5, 16);
    memset(mem::ee_ptr(system + 0x380), 0x5a, 16);

    // Synthetic cache objects, with the same pointer layout as battle_0037B2A0
    // and ee_0019E550. The standalone table has font-code indices (base zero).
    const u32 atlas = 0x20000, metrics = 0x21000, codes = 0x22000;
    const u32 cache = 0x23000, font = 0x24000, fragment = 0x25000;
    const u32 global_cache = 0x26000, object = 0x27000, dims = 0x28000, text = 0x29000;
    ee_wr32(0x218580, global_cache);
    ee_wr16(global_cache + 2, 16);
    ee_wr32(atlas + 4, metrics);
    ee_wr32(atlas + 8, codes);
    ee_wr8(atlas + 19, 16);
    ee_wr32(cache, atlas);
    ee_wr16(cache + 6, 447);
    ee_wr8(font + 1, 2);
    ee_wr32(font + 4, 0x3f800000);  // scale 1
    ee_wr32(font + 8, cache);
    ee_wr32(font + 16, system);
    ee_wr32(font + 36, 0x0019b270);  // raw font-code decoder selected by ee_0019A9C0
    ee_wr16(font + 28, 448);
    ee_wr16(font + 30, 448);
    ee_wr32(object + 60, font);
    ee_wr32(object + 64, dims);
    ee_wr32(object + 68, 0x40000000);  // original battle tracking: 2 px
    ee_wr32(object + 84, fragment);

    auto width = [&](const char* label, std::vector<u8> bytes, float expected) {
        bytes.push_back(0);
        memcpy(mem::ee_ptr(text), bytes.data(), bytes.size());
        ee_wr16(cache + 8, 0);
        ee_wr16(global_cache, 0);
        EEContext ctx{};
        ctx.r[29].uw[0] = 0xf00000;
        ctx.r[4].uw[0] = fragment;
        ctx.r[5].uw[0] = font;
        ctx.r[6].uw[0] = text;
        ee_0019AD70(&ctx);  // decoder -> standalone metrics -> per-glyph cache
        ctx.r[4].uw[0] = object;
        ee_00197550(&ctx);  // game's actual advance + tracking calculation
        float actual;
        memcpy(&actual, mem::ee_ptr(dims), sizeof(actual));
        if (actual != expected) {
            std::cerr << label << ": expected " << expected << " px, got " << actual << " px\n";
            std::abort();
        }
        return actual;
    };
    const auto first_line = systext::encode(
        "\xD0\x9D\xD0\xB0\xD1\x87\xD0\xBD\xD1\x91\xD0\xBC \xD1\x81 \xD0\xB0\xD0\xB7\xD0\xBE\xD0\xB2.",
        false, false, false, false);
    width("original stale battle metrics", first_line, 202);
    texthook::make_glyphs(tbl);
    width("patched battle metrics", first_line, 125);

    bool replaced[448] = {};
    auto check_metrics = [&](unsigned glyph, int offset, unsigned advance) {
        replaced[glyph] = true;
        assert(mem::ee_ptr(system)[2 * glyph] == (u8)offset);
        assert(mem::ee_ptr(system)[2 * glyph + 1] == advance);
    };
    for (const auto& e : ru_glyphs::TABLE) {
        for (unsigned copy = 0; copy < 2; ++copy)
            check_metrics(e.glyph + copy * 0x20, e.offset, e.advance);
        width(e.utf8, systext::encode(e.utf8, false, false, false, false), e.advance + 2);
    }
    for (const auto& e : ru_glyphs::FONT_TABLE) {
        check_metrics(e.glyph, e.offset, e.advance);
        const u8 code = (u8)(e.glyph + 0x20);
        width("ASCII / DE / FR", {code}, e.advance + 2);
    }
    width("reused plus slot", {0xCB}, texthook::width_ptr(tbl, '+' - 0x20)[1] + 2);
    width("reused minus slot", {0xCC}, texthook::width_ptr(tbl, '-' - 0x20)[1] + 2);
    for (const auto& e : ru_glyphs::FIELD_ALIASES)
        check_metrics(e.glyph, e.offset, e.advance);
    for (unsigned glyph = 0; glyph < 448; ++glyph)
        if (!replaced[glyph])
            assert(memcmp(mem::ee_ptr(system + 2 * glyph), SYSTEM_METRICS + 2 * glyph, 2) == 0);
    for (unsigned i = 0; i < 16; ++i) {
        assert(mem::ee_ptr(system - 16)[i] == 0xa5);
        assert(mem::ee_ptr(system + 0x380)[i] == 0x5a);
    }

    // Loading a savestate may restore only the old standalone table, while
    // the primary bitmap and its sentinel are already patched.
    const auto& e = ru_glyphs::TABLE[0];
    const unsigned stale[] = {e.glyph, e.glyph + 0x20u, ru_glyphs::FONT_TABLE[0].glyph,
                             ru_glyphs::FIELD_ALIASES[0].glyph};
    for (unsigned glyph : stale) {
        for (unsigned byte = 0; byte < 2; ++byte) {
            assert(!texthook::font_changed(tbl));
            mem::ee_ptr(system + 2 * glyph)[byte] ^= 0xff;
            assert(texthook::font_changed(tbl));
            texthook::make_glyphs(tbl);
            assert(!texthook::font_changed(tbl));
        }
    }
    memcpy(mem::ee_ptr(system), SYSTEM_METRICS, sizeof(SYSTEM_METRICS));
    assert(texthook::font_changed(tbl));
    texthook::make_glyphs(tbl);
    width("restored standalone table", first_line, 125);

    /* BATTLE_CASES */

    // Invalid resource directories must not cause writes into an unrelated
    // allocation adjacent to an otherwise recognizable bitmap font.
    const u32 invalid_fields[] = {resource, resource + 4, resource + 16, resource + 20,
                                 resource + 0x80, resource + 0x84,
                                 resource + 0x88, resource + 0x8c};
    for (u32 address : invalid_fields) {
        const u32 saved = ee_rd32(address);
        ee_wr32(address, 0xffffffff);
        memset(mem::ee_ptr(system), 0xa5, 0x380);
        texthook::make_glyphs(tbl);
        for (unsigned i = 0; i < 0x380; ++i) assert(mem::ee_ptr(system)[i] == 0xa5);
        ee_wr32(address, saved);
    }
    texthook::make_glyphs(tbl);
    width("valid directory after rejection", first_line, 125);

    // A different character-list size relocates subfile 3; the runtime must
    // follow the directory instead of assuming a fixed delta from the bitmap.
    ee_wr32(resource + 0x88, sizes[2] + 0x80);
    ee_wr32(resource + 4, 0x12900);
    memcpy(mem::ee_ptr(system + 0x80), SYSTEM_METRICS, sizeof(SYSTEM_METRICS));
    assert(texthook::system_width_table(tbl) == system + 0x80);
    texthook::make_glyphs(tbl);
    assert(!texthook::font_changed(tbl));
    ee_wr32(font + 16, system + 0x80);
    width("relocated standalone table", first_line, 125);
    const std::vector<u8> before(mem::ee_ptr(system + 0x80), mem::ee_ptr(system + 0x400));
    texthook::g_ru = false;
    texthook::make_glyphs(tbl);
    assert(memcmp(mem::ee_ptr(system + 0x80), before.data(), before.size()) == 0);
    std::cout << "Actual battle decoder/cache/layout: 66 RU letters, ASCII, DE/FR, aliases, reloads and bounds OK\n";
}
'''


WINDOW_MAIN = r'''
void log_write(int, const char*, ...) {}

int main() {
    texthook::g_ru = true;
    std::vector<u8> ram(16 * 1024 * 1024, 0);
    mem::ram = ram.data();
    g_ee_pagemap[0] = ram.data();
    texthook::g_font_tbl = 0x1000;
    texthook::make_glyphs(texthook::g_font_tbl);

    auto check = [](const char* label, const std::vector<u8>& text, int width, int height,
                    size_t limit = SIZE_MAX) {
        // Exercise both the live parameters and their original script copy.
        // Position/style canaries also verify that measuring text only changes size.
        u8 pa[12] = {0xa1, 0xa2, 0x34, 0x12, 0x78, 0x56, 200, 0, 80, 0, 0xa3, 0xa4};
        const u32 p = 0x100000;
        u8* script = mem::ee_ptr(p - 9);
        memcpy(script, pa + 2, 9);
        fit_window(pa, p, text, std::min(limit, text.size()));
        int actual_width = pa[6] | pa[7] << 8;
        int actual_height = pa[8] | pa[9] << 8;
        if (actual_width != width || actual_height != height) {
            std::cerr << label << ": expected " << width << "x" << height
                      << ", got " << actual_width << "x" << actual_height << "\n";
            std::abort();
        }
        assert(memcmp(script, pa + 2, 9) == 0);
        assert(pa[0] == 0xa1 && pa[1] == 0xa2);
        assert(pa[2] == 0x34 && pa[3] == 0x12 && pa[4] == 0x78 && pa[5] == 0x56);
        assert(pa[10] == 0xa3 && pa[11] == 0xa4);
        return actual_width;
    };

    // Every encoded RU letter must use the advance that the font patch installs.
    // This includes narrow letters, wide letters and glyph indices above FF.
    for (const auto& letter : ru_glyphs::TABLE)
        check(letter.utf8, texthook::encode(letter.utf8), letter.advance + 1, 20);

    // Genuine symbols, unknown F0 pairs and the non-RU path retain their width.
    check("button symbol", {0x82, 0xf3}, 13, 20);
    check("non-RU F0 pair", {0x41, 0xf0}, 13, 20);
    const auto& letter = ru_glyphs::TABLE[0];
    std::vector<u8> pair = {(u8)(letter.glyph - 0x90), 0xf0};
    texthook::g_ru = false;
    check("F0 pair with RU disabled", pair, 13, 20);
    texthook::g_ru = true;

    // Speaker/pause/style arguments deliberately contain line/page-break bytes.
    // Only actual controls may affect the size; the widest page need not be first.
    auto controls = pair;
    const u8 suffix[] = {8, 7, 0x0e, 0, 0x0d, 0, 0x13, 0xff, 8, 0x12, 7};
    controls.insert(controls.end(), std::begin(suffix), std::end(suffix));
    controls.insert(controls.end(), pair.begin(), pair.end());
    controls.insert(controls.end(), pair.begin(), pair.end());
    check("pages and control arguments", controls, 2 * (letter.advance + 1), 40);
    check("encoded length limit", controls, letter.advance + 1, 20, pair.size());

    /* WINDOW_CASES */
    std::cout << "All 66 RU letters, symbols, controls and six reported dialogue windows: sizing OK\n";
}
'''


class RuntimeTests(unittest.TestCase):
    def run_harness(self, harness, extra_includes=()):
        compiler = shutil.which('c++') or shutil.which('g++')
        if not compiler:
            self.skipTest('host C++ compiler unavailable')
        with tempfile.TemporaryDirectory(prefix='grandia3-ru-test-') as directory:
            tmp = Path(directory)
            (tmp / 'windows.h').write_text(
                '#pragma once\nusing USHORT = unsigned short;\n'
                'inline USHORT RtlCaptureStackBackTrace(unsigned, unsigned, void**, unsigned long*) { return 0; }\n'
                'inline void* GetModuleHandleW(const wchar_t*) { return nullptr; }\n',
                encoding='ascii')
            source = tmp / 'runtime_test.cpp'
            source.write_text(harness, encoding='ascii')
            executable = tmp / 'runtime_test'
            result = subprocess.run([
                compiler, '-std=c++20', '-O1', '-ffunction-sections', '-fdata-sections',
                '-I' + str(tmp), '-I' + str(ROOT / 'runtime/src'),
                '-I' + str(ROOT / 'runtime/include'),
                *('-I' + str(path) for path in extra_includes), str(source),
                '-Wl,--gc-sections', '-o', str(executable),
            ], capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(executable)], cwd=tmp, capture_output=True, text=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            print(result.stdout.strip())

    def test_actual_cpp_encoders_and_font_patch(self):
        self.run_harness(HARNESS)

    def test_actual_cpp_dialogue_window_sizes(self):
        # Compare the C++ encoder/fit_window with the existing Python tool's
        # independent encoding and metric calculation on representative text samples.
        import make_lang
        from unittest.mock import patch

        translations = {'1822cab8e36cd0b9': 'Этот винт Роттс вырезал\\nсовсем один...{07}{0e000b00}Он потрясающий.\\nЯ бы никогда не справился\\nс такой тонкой работой...', 'f61bfc4b29718c82': 'Экспериментальный двигатель\\nномер 1...{07}{0e000200}Я тогда понятия не имел,\\nчто делаю, и вышел полный провал...\\nНо без него у нас сегодня\\nне было бы Номера 19!', '5bfb15041af2791e': 'Быстрее забери Полётный\\nмодуль! Мне нужно закончить\\nналадку перед твоим вылетом!', 'a07a5986d060bcc8': 'Мы с Роттсом чуть не надорвались,\\nпока зарабатывали деньги на этот\\nПолётный модуль!', '968b86185193130a': 'Привет, Коппе!', 'b1a0adeffeea9005': 'Небесный капитан Шмидт...\\nЕдинственный человек в мире,\\nпересёкший океан\\nна самолёте...{07}{0e000900}Всё это время мы пытались\\nповторить его подвиг...{07}{0e000a00}И сегодня ночью у нас\\nнаконец получится!'}
        keys = tuple(translations)
        cases = []
        with patch.object(make_lang, 'G3_LANG', 'ru'):
            for key in keys:
                text = translations[key]
                pages = make_lang.pages(make_lang.encode(text), bytes(0x380))
                width = max(page[0] for page in pages)
                height = max(page[1] for page in pages) * 20
                literal = ''.join('\\x%02x' % byte for byte in text.encode('utf-8'))
                cases.append('check("%s", texthook::encode("%s"), %d, %d);' %
                             (key, literal, width, height))
                cases.append('std::cout << "%s: %dx%d\\n";' % (key, width, height))
        preamble = HARNESS.split('int main() {', 1)[0]
        self.run_harness(preamble + WINDOW_MAIN.replace('/* WINDOW_CASES */', '\n'.join(cases)))

    def test_actual_game_field_lookup_and_font_patch(self):
        game_source = ROOT / 'generated/main/ee_017.c'
        if not game_source.exists():
            self.skipTest('generated game functions unavailable')
        game = game_source.read_text(encoding='utf-8')
        functions = []
        for name in ('ee_001B6C80', 'ee_001B6D60', 'ee_001B6E60', 'ee_001B6A90'):
            start = game.index('void ' + name + '(')
            end = game.find('\nvoid ', start + 1)
            functions.append(game[start:end if end >= 0 else len(game)])
        fixture = ROOT / 'tools/testdata/gr3_field_chars.hex'
        raw = bytes.fromhex(fixture.read_text(encoding='ascii'))
        self.assertEqual(len(raw), 0x3e4)
        charlist = 'static const u8 FIELD_CHARLIST[] = {' + ','.join(map(str, raw)) + '};\n'
        preamble = HARNESS.split('int main() {', 1)[0]
        self.run_harness(preamble + FIELD_STUBS + '\n'.join(functions) + charlist + FIELD_MAIN,
                         (ROOT / 'generated/main',))

    def test_actual_game_battle_metrics_and_spacing(self):
        game_source = ROOT / 'generated/main/ee_013.c'
        if not game_source.exists():
            self.skipTest('generated game functions unavailable')
        game = game_source.read_text(encoding='utf-8')
        functions = []
        for name in ('ee_0019AD70', 'ee_0019AE80', 'ee_0019B270', 'ee_0019AB10',
                     'ee_0019A910', 'ee_0019A860', 'ee_00197550'):
            start = game.index('void ' + name + '(')
            end = game.find('\nvoid ', start + 1)
            functions.append(game[start:end if end >= 0 else len(game)])
        stubs = FIELD_STUBS.replace(
            'void ee_call(EEContext*, uint32_t) { std::abort(); }',
            'void ee_call(EEContext* c, uint32_t target) {\n'
            '    if (target == 0x0019b270) ee_0019B270(c);\n'
            '    else { std::cerr << "unexpected call: " << std::hex << target; std::abort(); }\n'
            '}\nvoid ee_0019B5E0(EEContext*) { std::abort(); }')
        raw = bytes.fromhex((ROOT / 'tools/testdata/gr3_system_font_metrics.hex').read_text(encoding='ascii'))
        self.assertEqual(len(raw), 0x380)
        metrics = 'static const u8 SYSTEM_METRICS[] = {' + ','.join(map(str, raw)) + '};\n'

        # Use a fixed tutorial sample, so both encoding and the actual
        # game's cached widths are checked against the generated RU metrics.
        from ru_font_metrics import METRICS
        from ru_encoding import ALPHABET, pair_bytes
        pair_advances = {pair_bytes(char): METRICS[char][2] for char in ALPHABET}
        payload = bytes.fromhex('52f085f09df093f08bf092f08097f08085f08df094f087f02e1f0048f08af098f08ef0808df094f087f099f098f080a3f098f094f01f002294f086f099f09df08af093f08ef08af092f0222e8080')
        cases = []
        for index, data in enumerate(payload.rstrip(b'\x80').split(b'\x1f\x00')):
            expected, cursor = 0, 0
            while cursor < len(data):
                if data[cursor:cursor + 2] in pair_advances:
                    expected += pair_advances[data[cursor:cursor + 2]] + 2
                    cursor += 2
                else:
                    char = ' ' if data[cursor] == 0x80 else chr(data[cursor])
                    expected += METRICS[char][2] + 2
                    cursor += 1
            cases.append('width("tutorial line %d", {%s}, %d);' %
                         (index + 1, ','.join(map(str, data)), expected))
        preamble = HARNESS.split('int main() {', 1)[0]
        self.run_harness(preamble + stubs + '\n'.join(functions) + metrics +
                         BATTLE_MAIN.replace('/* BATTLE_CASES */', '\n'.join(cases)),
                         (ROOT / 'generated/main',))


if __name__ == '__main__':
    unittest.main()
