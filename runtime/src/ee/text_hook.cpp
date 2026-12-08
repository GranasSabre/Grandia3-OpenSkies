// Translations: the field script's message opcode calls 0x001DA6A0(params, text) to open a message
// window. The hook looks the original text up (FNV-1a hash of its bytes up to the 0x0D terminator)
// in lang/<language>.tsv and hands the window a replacement placed in unused low EE memory.
// German letters: seven unused kana glyphs of the font are replaced in EE RAM by ä ö ü Ä Ö Ü ß
// (made from the game's own a o u A O U glyphs plus dots) with matching advance widths.
//
// Script text encoding: byte = font code + 0x20; ASCII letters keep their codes, space = 0xA0,
// line break 0x08, end 0x0D (0xFF and 0x00 follow; the text stops at the 0x00). Font: width table (s8 offset, u8 advance) per glyph,
// then 16x16 4 bpp glyphs; glyph = code - 0x20.
#include "../common.h"
#include <windows.h>
#include "../memory.h"
#include "../platform/platform.h"
#include "ee_recomp.h"
#include "ru_glyph_data.h"
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" void ee_001DA6A0(EEContext* c);
extern "C" void ee_001D5E20(EEContext* c);
namespace systext { void tick(); }
void watch_range_k(u32 lo, u32 hi);  // kernel.cpp (analysis)

namespace texthook {

static std::unordered_map<u64, std::vector<u8>> g_tr;
static bool g_loaded = false;
static bool g_ru = false;  // Cyrillic patches are enabled only for the Russian language.
static bool g_log_texts = false;
bool g_watch_msg = false;          // --watch-msg (analysis): log the code reading each message   // --text-log: every message seen goes to lang/seen.tsv
static FILE* g_seen = nullptr;

static const u32 BUF_BASE = 0x00040000, BUF_SLOT = 0x1000, BUF_SLOTS = 16;  // unused low EE RAM
static u32 g_slot = 0;

// Extra letters: glyph slots (unused kana) and the letters they are made from. German 0x98..0x9E
// (dots as before), French 0x9F..0xB1 (accent templates, see fr_glyphs.py for a preview).
// accent: 'd' dots, 'a' acute, 'g' grave, 'c' circumflex, 'k' cedilla, 't' tilde, 'r' the base
// character turned by 180 degrees (¡ ¿), 0 = ß
struct Extra { const char* utf8; u8 glyph; char base; bool upper; char accent; bool german; };
static const Extra EXTRA[] = {
    {"\xC3\xA4", 0x98, 'a', false, 'd', true}, {"\xC3\xB6", 0x99, 'o', false, 'd', true}, {"\xC3\xBC", 0x9A, 'u', false, 'd', true},
    {"\xC3\x84", 0x9B, 'A', true, 'd', true},  {"\xC3\x96", 0x9C, 'O', true, 'd', true},  {"\xC3\x9C", 0x9D, 'U', true, 'd', true},
    {"\xC3\x9F", 0x9E, 0, false, 0, true},
    {"\xC3\xA0", 0x9F, 'a', false, 'g', false}, {"\xC3\xA2", 0xA0, 'a', false, 'c', false}, {"\xC3\xA7", 0xA1, 'c', false, 'k', false},
    {"\xC3\xA9", 0xA2, 'e', false, 'a', false}, {"\xC3\xA8", 0xA3, 'e', false, 'g', false}, {"\xC3\xAA", 0xA4, 'e', false, 'c', false},
    {"\xC3\xAB", 0xA5, 'e', false, 'd', false}, {"\xC3\xAE", 0xA6, 'i', false, 'c', false}, {"\xC3\xAF", 0xA7, 'i', false, 'd', false},
    {"\xC3\xB4", 0xA8, 'o', false, 'c', false}, {"\xC3\xB9", 0xA9, 'u', false, 'g', false}, {"\xC3\xBB", 0xAA, 'u', false, 'c', false},
    {"\xC3\x80", 0xAB, 'A', true, 'g', false},  {"\xC3\x87", 0xAC, 'C', true, 'k', false},  {"\xC3\x89", 0xAD, 'E', true, 'a', false},
    {"\xC3\x88", 0xAE, 'E', true, 'g', false},  {"\xC3\x8A", 0xAF, 'E', true, 'c', false},  {"\xC3\x94", 0xB0, 'O', true, 'c', false},
    {"\xC3\x82", 0xB1, 'A', true, 'c', false},
};
// Spanish (language "es") reuses the slots of letters it does not need; é É ü Ü stay where they
// are (preview: tools/es_glyphs.py; tools/letters.py EXTRA_ES has the same order)
static const Extra EXTRA_ES[] = {
    {"\xC3\xA1", 0x98, 'a', false, 'a', false}, {"\xC3\xB3", 0x99, 'o', false, 'a', false}, {"\xC3\xBC", 0x9A, 'u', false, 'd', true},
    {"\xC3\x81", 0x9B, 'A', true, 'a', false},  {"\xC3\x93", 0x9C, 'O', true, 'a', false},  {"\xC3\x9C", 0x9D, 'U', true, 'd', true},
    {"\xC3\xB1", 0x9E, 'n', false, 't', false}, {"\xC3\xAD", 0x9F, 'i', false, 'a', false}, {"\xC3\xBA", 0xA0, 'u', false, 'a', false},
    {"\xC3\x91", 0xA1, 'N', true, 't', false},  {"\xC3\xA9", 0xA2, 'e', false, 'a', false}, {"\xC3\x8D", 0xA3, 'I', true, 'a', false},
    {"\xC3\x9A", 0xA4, 'U', true, 'a', false},  {"\xC2\xA1", 0xA5, '!', false, 'r', false}, {"\xC2\xBF", 0xA6, '?', false, 'r', false},
    {"\xC3\xAF", 0xA7, 'i', false, 'd', false}, {"\xC3\xB4", 0xA8, 'o', false, 'c', false}, {"\xC3\xB9", 0xA9, 'u', false, 'g', false},
    {"\xC3\xBB", 0xAA, 'u', false, 'c', false}, {"\xC3\x80", 0xAB, 'A', true, 'g', false},  {"\xC3\x87", 0xAC, 'C', true, 'k', false},
    {"\xC3\x89", 0xAD, 'E', true, 'a', false},  {"\xC3\x88", 0xAE, 'E', true, 'g', false},  {"\xC3\x8A", 0xAF, 'E', true, 'c', false},
    {"\xC3\x94", 0xB0, 'O', true, 'c', false},  {"\xC3\x82", 0xB1, 'A', true, 'c', false},
};
// the letters of the game language (chosen when the translation is loaded)
static const Extra* g_extra = EXTRA;
static size_t g_nextra = sizeof(EXTRA) / sizeof(EXTRA[0]);
// which of them the language's texts contain: only those glyph slots are drawn over. The slots are
// glyphs of the game font, and some are still in use - the shops show a stat going up or down with
// 0xAB (+) and 0xAC (-), the slots of A grave and C cedilla (German showed them there).
static bool g_use[32];
static size_t g_first = 0;  // first used slot (re-patch check)
static void choose_letters(const std::string& lang) {
    std::string all;
    for (const char* suf : {".tsv", "_sys.tsv"}) {
        FILE* f = fopen((exe_dir() + "\\lang\\" + lang + suf).c_str(), "rb");
        if (!f) continue;
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) all.append(buf, n);
        fclose(f);
    }
    g_first = g_nextra;
    for (size_t i = 0; i < g_nextra; i++) {
        g_use[i] = all.empty() || all.find(g_extra[i].utf8) != std::string::npos;
        if (g_use[i] && g_first == g_nextra) g_first = i;
    }
    if (g_first == g_nextra) g_first = 0;
    std::string list;
    for (size_t i = 0; i < g_nextra; i++)
        if (g_use[i]) list += g_extra[i].utf8;
    log_write(LOG_MAIN, "translation %s: extra letters %s", lang.c_str(), list.c_str());
}

// French accent templates: columns cx-2..cx+3 (cx = left of the two centre columns), '#' = ink
static const char* accent_tpl(char accent, int kind, int row) {
    static const char* LOW[5][3] = {{"...##.", "..##..", ".##..."}, {".##...", "..##..", "...##."},
                                    {"..##..", ".####.", "##..##"}, {"##..##", "##..##", "......"},
                                    {"......", ".##..#", "#..##."}};
    static const char* CAP[5][2] = {{"...##.", ".##..."}, {".##...", "...##."}, {"..##..", "##..##"}, {"##..##", "......"},
                                    {".##..#", "#..##."}};
    static const char* NARROW[3][2] = {{".#.", "#.#"}, {"#.#", "..."}, {"..#", ".#."}};  // over i: cx-1..cx+1
    int a = accent == 'a' ? 0 : accent == 'g' ? 1 : accent == 'c' ? 2 : accent == 't' ? 4 : 3;
    if (kind == 0) return row < 3 ? LOW[a][row] : nullptr;
    if (kind == 1) return row < 2 ? CAP[a][row] : nullptr;
    return row < 2 ? NARROW[a == 2 ? 0 : a == 0 ? 2 : 1][row] : nullptr;
}

// argument bytes of a control code inside message text (0E speaker/face, 13 FF pause, 12 style)
static inline size_t ctrl_args(u8 b) { return b == 0x0E ? 3 : b == 0x13 ? 2 : b == 0x12 ? 1 : 0; }

u64 fnv(const u8* p, size_t n) {
    u64 h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

// UTF-8 translation text -> script bytes
static std::vector<u8> encode(const std::string& s) {
    std::vector<u8> out;
    for (size_t i = 0; i < s.size();) {
        unsigned char ch = (unsigned char)s[i];
        if (ch == '\\' && i + 1 < s.size() && s[i + 1] == 'n') { out.push_back(0x08); i += 2; continue; }
        if (ch == '{') {  // control sequence kept from the original: {hex bytes}
            size_t e = s.find('}', i);
            if (e != std::string::npos) {
                for (size_t k = i + 1; k + 1 < e; k += 2) out.push_back((u8)strtoul(s.substr(k, 2).c_str(), nullptr, 16));
                i = e + 1;
                continue;
            }
        }
        if (ch == ' ') { out.push_back(0xA0); i++; continue; }
        if (ch < 0x80) { out.push_back((u8)(ch + 0x20)); i++; continue; }
        bool done = false;
        if (g_ru) {
            for (size_t x = 0; x < ru_glyphs::COUNT; x++) {
                const ru_glyphs::Glyph& e = ru_glyphs::TABLE[x];
                if (s.compare(i, 2, e.utf8) == 0) {
                    out.push_back((u8)(e.glyph - 0x90));
                    out.push_back(0xF0);
                    i += 2;
                    done = true;
                    break;
                }
            }
        }
        if (!done) {
            for (size_t x = 0; x < g_nextra; x++) {
                const Extra& e = g_extra[x];
                size_t n = strlen(e.utf8);
                if (s.compare(i, n, e.utf8) == 0) { out.push_back((u8)(e.glyph + 0x40)); i += n; done = true; break; }
            }
        }
        if (!done) {
            // typographic quotes/dashes -> ASCII
            if (s.compare(i, 3, "\xE2\x80\x9E") == 0 || s.compare(i, 3, "\xE2\x80\x9C") == 0 || s.compare(i, 3, "\xE2\x80\x9D") == 0) { out.push_back('"' + 0x20); i += 3; }
            else if (s.compare(i, 3, "\xE2\x80\x93") == 0 || s.compare(i, 3, "\xE2\x80\x94") == 0) { out.push_back('-' + 0x20); i += 3; }
            else if (s.compare(i, 3, "\xE2\x80\xA6") == 0) { for (int k = 0; k < 3; k++) out.push_back('.' + 0x20); i += 3; }
            // French: guillemets -> ", oe ligature spelled out, narrow/no-break spaces -> space
            else if (s.compare(i, 2, "\xC2\xAB") == 0 || s.compare(i, 2, "\xC2\xBB") == 0) { out.push_back('"' + 0x20); i += 2; }
            else if (s.compare(i, 2, "\xC5\x93") == 0) { out.push_back('o' + 0x20); out.push_back('e' + 0x20); i += 2; }
            else if (s.compare(i, 2, "\xC5\x92") == 0) { out.push_back('O' + 0x20); out.push_back('e' + 0x20); i += 2; }
            else if (s.compare(i, 2, "\xC2\xA0") == 0) { out.push_back(0xA0); i += 2; }
            else if (s.compare(i, 3, "\xE2\x80\xAF") == 0) { out.push_back(0xA0); i += 3; }
            else { out.push_back('?' + 0x20); i++; while (i < s.size() && ((unsigned char)s[i] & 0xC0) == 0x80) i++; }
        }
    }
    return out;
}

static void load() {
    g_loaded = true;
    // the game's own text is English: other languages come from lang\<code>.tsv
    std::string lang = platform::config().language;
    g_ru = lang == "ru";
    if (lang == "es") {
        g_extra = EXTRA_ES;
        g_nextra = sizeof(EXTRA_ES) / sizeof(EXTRA_ES[0]);
    }
    if (lang != "en") choose_letters(lang);
    std::string path = exe_dir() + "\\lang\\" + lang + ".tsv";
    FILE* f = lang == "en" ? nullptr : fopen(path.c_str(), "rb");
    if (f) {
        char line[4096];
        int n = 0;
        while (fgets(line, sizeof line, f)) {
            if (line[0] == '#' || strlen(line) < 18 || line[16] != '\t') continue;
            u64 key = strtoull(std::string(line, 16).c_str(), nullptr, 16);
            std::string text(line + 17);
            while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
            if (text.empty()) continue;
            g_tr[key] = encode(text);
            n++;
        }
        fclose(f);
        log_write(LOG_MAIN, "translation %s: %d texts", lang.c_str(), n);
    }
    if (g_log_texts) g_seen = fopen((exe_dir() + "\\lang\\seen.tsv").c_str(), "ab");
}

// ---------------------------------------------------------------- font
static u32 g_font_tbl = 0;   // EE address of the width table (0: not found yet)

static inline u8* glyph_ptr(u32 tbl, int g) { return mem::ee_ptr(tbl + 0x380 + (u32)g * 128); }
static inline u8* width_ptr(u32 tbl, int g) { return mem::ee_ptr(tbl + (u32)g * 2); }

// Each font has a 0x20-byte header, 0x380 bytes of metrics and 448 cells.
// The next bank starts on a 128-byte boundary: align(0x3a0 + 448 * 128).
static const u32 SHADOW_FONT_DELTA = 0xE400;
static inline u8* shadow_glyph_ptr(u32 tbl, int g) {
    return mem::ee_ptr(tbl + SHADOW_FONT_DELTA + 0x380 + (u32)g * 32);
}

static bool font_header_matches(u32 addr, bool shadow) {
    if (addr > mem::RAM_SIZE - 0x20) return false;
    const u8* p = mem::ee_ptr(addr);
    const u8 header[20] = {
        0xa0, 0x03, 0, 0, 0x20, 0, 0, 0, 0xc0, 0x01, 0x10, 0x01,
        0x20, 0, (u8)(shadow ? 32 : 128), 0,
        (u8)(shadow ? 8 : 16), (u8)(shadow ? 8 : 16), 2, 2
    };
    return p && memcmp(p, header, sizeof(header)) == 0;
}

static bool font_tables_valid(u32 tbl) {
    // Both complete banks must fit, not just their recognizable headers.
    return tbl >= 0x20 && tbl <= mem::RAM_SIZE - SHADOW_FONT_DELTA - 0x380 - 448 * 32 &&
        font_header_matches(tbl - 0x20, false) &&
        font_header_matches(tbl - 0x20 + SHADOW_FONT_DELTA, true);
}

// GR3 resource 0x150000 also holds a standalone metric table (subfile 3).
// Battle/system text uses it instead of the metrics beside the bitmap bank.
// Resolve the aligned subfiles from their directory, not an absolute EE address;
// validate the resource before writing outside the two recognized font banks.
static u32 system_width_table(u32 tbl) {
    if (tbl < 0x120 || !font_tables_valid(tbl)) return 0;
    const u32 resource = tbl - 0x120;
    if (resource > mem::RAM_SIZE - 0x100) return 0;
    const u8* directory = mem::ee_ptr(resource);
    if (!directory) return 0;
    auto word = [&](u32 offset) {
        u32 value;
        memcpy(&value, directory + offset, sizeof(value));
        return value;
    };
    if (word(0) != 0x150000 || word(16) != 0x80 || word(20) != 4) return 0;
    const u32 length = word(4);
    if (length < 0x100 || length > mem::RAM_SIZE - resource) return 0;
    u32 offset = 0x100;
    for (unsigned i = 0; i < 4; ++i) {
        const u32 size = word(0x80 + 4 * i);
        if (!size || (i == 0 && size != 0xE3A0) || (i == 1 && size != 0x3BA0) ||
            (i == 3 && size != 0x380) || offset > length || size > length - offset) return 0;
        if (i == 3) return resource + offset;
        offset = (offset + size + 0x7F) & ~0x7Fu;
    }
    return 0;
}

static void put(u8* gl, int x, int y, int v) {
    if (x < 0 || x > 15 || y < 0 || y > 15) return;
    u8& b = gl[y * 8 + x / 2];
    if (x & 1) b = (u8)((b & 0x0F) | (v << 4));
    else b = (u8)((b & 0xF0) | v);
}
static int get(const u8* gl, int x, int y) { u8 b = gl[y * 8 + x / 2]; return (x & 1) ? b >> 4 : b & 15; }

// ß, 16x16 hex rows (drawn to match the font's stroke)
static const char* SZ[16] = {
    "0000000000000000", "0000000000000000", "0000000000000000", "00000059a9500000", "000006ffffe40000",
    "00000ed1015f9000", "00001f6000af8000", "00001f5007fb1000", "00001f504fc10000", "00001f5007fb3000",
    "00001f50002df100", "00001f50000af500", "00001f54007ff200", "00001f5effffa000", "0000085669830000",
    "0000000000000000"};

static u8 g_patched[128];  // the first extra glyph as written (the game may reload its font)

static void patch_ru_font_glyph(u32 tbl, const ru_glyphs::FontGlyph& e, int glyph) {
    u8* dst = glyph_ptr(tbl, glyph);
    if (!dst) return;
    memcpy(dst, e.bitmap, 128);
    const u8 wd[2] = {(u8)e.offset, e.advance};
    memcpy(width_ptr(tbl, glyph), wd, 2);
    if (u32 system = system_width_table(tbl)) memcpy(width_ptr(system, glyph), wd, 2);
    if (font_header_matches(tbl - 0x20 + SHADOW_FONT_DELTA, true)) {
        if (u8* shadow = shadow_glyph_ptr(tbl, glyph)) memcpy(shadow, e.shadow, 32);
    }
}

// RU has its own complete font; retain selective DE/FR/ES slot patching below.
static void make_ru_glyphs(u32 tbl) {
    for (const auto& e : ru_glyphs::TABLE)
        for (unsigned copy = 0; copy < 2; ++copy)
            patch_ru_font_glyph(tbl, {e.glyph, e.offset, e.advance, e.bitmap, e.shadow}, e.glyph + copy * 0x20);
    // A duplicate SJIS code may resolve to an alternate cell in field menus.
    for (unsigned i = 0; i < ru_glyphs::FIELD_ALIAS_COUNT; ++i) {
        const auto& e = ru_glyphs::FIELD_ALIASES[i];
        patch_ru_font_glyph(tbl, e, e.glyph);
    }
    // Match ASCII, punctuation and fallback letters to the same typeface.
    // The generated RU table also restores the field menu's +/- cells.
    for (const auto& e : ru_glyphs::FONT_TABLE) patch_ru_font_glyph(tbl, e, e.glyph);
    memcpy(g_patched, glyph_ptr(tbl, ru_glyphs::TABLE[0].glyph), sizeof(g_patched));
}

static void make_glyphs(u32 tbl) {
    if (g_ru) { make_ru_glyphs(tbl); return; }
    for (size_t n = 0; n < g_nextra; n++) {
        const Extra& e = g_extra[n];
        if (!g_use[n]) continue;  // the game's own glyph stays (e.g. the shops' + and -)
        u8* dst = glyph_ptr(tbl, e.glyph);
        if (!dst) return;
        u8 tmp[128];
        if (e.accent == 'r') {
            // ¡ ¿: the base sign turned by 180 degrees, in the same columns, its bottom one row
            // below the original's bottom
            const u8* src = glyph_ptr(tbl, e.base - 0x20);
            int x0 = 16, x1 = -1, y1 = -1, b2 = -1;
            for (int y = 0; y < 16; y++)
                for (int x = 0; x < 16; x++)
                    if (get(src, x, y) > 4) { x0 = std::min(x0, x); x1 = std::max(x1, x); y1 = std::max(y1, y); }
            for (int y = 0; y < 16; y++)
                for (int x = 0; x < 16; x++)
                    if (get(src, 15 - x, 15 - y) > 4) b2 = std::max(b2, y);
            int dx = x0 - (15 - x1), dy = (y1 + 1) - b2;
            memset(tmp, 0, 128);
            for (int y = 0; y < 16; y++)
                for (int x = 0; x < 16; x++) {
                    int v = get(src, 15 - x, 15 - y);
                    if (v) put(tmp, x + dx, y + dy, v);
                }
            memcpy(dst, tmp, 128);
            memcpy(width_ptr(tbl, e.glyph), width_ptr(tbl, e.base - 0x20), 2);
        } else if (e.base && !e.german) {
            int bg = e.base - 0x20;
            memcpy(tmp, glyph_ptr(tbl, bg), 128);
            u8 wd[2];
            memcpy(wd, width_ptr(tbl, bg), 2);
            int top = 16, x0 = 16, x1 = -1;
            for (int y = 0; y < 16; y++)
                for (int x = 0; x < 16; x++)
                    if (get(tmp, x, y) > 4) { top = std::min(top, y); x0 = std::min(x0, x); x1 = std::max(x1, x); }
            int cx = (x0 + x1) / 2, kind = 0, left = cx - 2, row0 = top - 4;
            if (e.base == 'i') {  // no dot, two pixels wider for the accent (the acute leans right: one)
                memset(tmp, 0, 5 * 8);
                top = 5;
                if (e.accent != 'a') wd[0] = (u8)(wd[0] + 1);
                wd[1] = (u8)(wd[1] + (e.accent == 'a' ? 1 : 2));
                kind = 2, left = cx - 1, row0 = top - 3;
            } else if (e.accent == 'k') {
                left = cx - 2, row0 = 14;
            } else if (e.upper) {
                // squeeze the capital: drop the two rows most like the row above them (not adjacent)
                int drop[2] = {-1, -1};
                for (int n = 0; n < 2; n++) {
                    int best = -1, bd = 1 << 30;
                    for (int y = top + 1; y < 15; y++) {
                        if (y == drop[0] || y == drop[0] - 1 || y == drop[0] + 1) continue;
                        int d = 0;
                        for (int x = 0; x < 16; x++) d += abs(get(tmp, x, y) - get(tmp, x, y - 1));
                        int score = d * 16 + abs(y - 8);
                        if (score < bd) bd = score, best = y;
                    }
                    drop[n] = best;
                }
                u8 sq[128];
                memset(sq, 0, 128);
                int out = 15;
                for (int y = 15; y >= 0 && out >= 2; y--) {
                    if (y == drop[0] || y == drop[1]) continue;
                    memcpy(sq + out * 8, tmp + y * 8, 8);
                    out--;
                }
                memcpy(tmp, sq, 128);
                kind = 1, row0 = 0;
            }
            for (int r = 0; r < 3; r++) {
                const char* line = e.accent == 'k' ? (r < 2 ? (r ? ".##..." : "..##..") : nullptr) : accent_tpl(e.accent, kind, r);
                if (!line) break;
                for (int c = 0; line[c]; c++)
                    if (line[c] == '#') put(tmp, left + c, row0 + r, 15);
            }
            memcpy(dst, tmp, 128);
            memcpy(width_ptr(tbl, e.glyph), wd, 2);
        } else if (e.base) {
            int bg = e.base - 0x20;
            memcpy(tmp, glyph_ptr(tbl, bg), 128);
            // ink extent of the base letter
            int top = 16, x0 = 16, x1 = -1;
            for (int y = 0; y < 16; y++)
                for (int x = 0; x < 16; x++)
                    if (get(tmp, x, y) > 4) { top = std::min(top, y); x0 = std::min(x0, x); x1 = std::max(x1, x); }
            int cx = (x0 + x1) / 2, dx = std::max(2, (x1 - x0 + 1) / 3);
            int dy = e.upper ? std::max(0, top - 2) : top - 3;
            int h = e.upper ? 1 : 2;
            for (int k = -1; k <= 1; k += 2) {
                int px = cx + k * dx - (k < 0 ? 1 : 0);
                for (int yy = 0; yy < h; yy++)
                    for (int xx = 0; xx < 2; xx++) put(tmp, px + xx, dy + yy, 15);
            }
            memcpy(dst, tmp, 128);
            memcpy(width_ptr(tbl, e.glyph), width_ptr(tbl, bg), 2);
        } else {
            memset(tmp, 0, 128);
            for (int y = 0; y < 16; y++)
                for (int x = 0; x < 16; x++) {
                    char c = SZ[y][x];
                    put(tmp, x, y, c <= '9' ? c - '0' : c - 'a' + 10);
                }
            memcpy(dst, tmp, 128);
            memcpy(width_ptr(tbl, e.glyph), width_ptr(tbl, 'B' - 0x20), 2);
        }
    }
    if (const u8* g = glyph_ptr(tbl, g_extra[g_first].glyph)) memcpy(g_patched, g, 128);
}

static bool font_changed(u32 tbl) {
    const u8* g = glyph_ptr(tbl, (g_ru ? ru_glyphs::TABLE[0].glyph : g_extra[g_first].glyph));
    if (!g || memcmp(g, g_patched, 128) != 0) return true;
    if (g_ru) {
        // Old savestates may already contain the new ink but still have the
        // Japanese soft font. Check that bank independently on every tick.
        const auto& e = ru_glyphs::TABLE[0];
        const u8* shadow = shadow_glyph_ptr(tbl, e.glyph);
        const u8* wd = width_ptr(tbl, e.glyph);
        if (!shadow || memcmp(shadow, e.shadow, 32) != 0 ||
            wd[0] != (u8)e.offset || wd[1] != e.advance) return true;
        // Older RU savestates can still contain French letters in the new
        // +/- slots even when the Cyrillic sentinel is already current.
        for (const auto& sign : ru_glyphs::FONT_TABLE) {
            if (sign.glyph != 0xAB && sign.glyph != 0xAC) continue;
            const u8* ink = glyph_ptr(tbl, sign.glyph);
            const u8* mask = shadow_glyph_ptr(tbl, sign.glyph);
            const u8* metrics = width_ptr(tbl, sign.glyph);
            if (!ink || !mask || !metrics || memcmp(ink, sign.bitmap, 128) != 0 ||
                memcmp(mask, sign.shadow, 32) != 0 ||
                metrics[0] != (u8)sign.offset || metrics[1] != sign.advance) return true;
        }
        // A savestate from before alias support can have the current primary
        // glyphs and shadows but still contain a Japanese glyph in an alias.
        for (unsigned n = 0; n < ru_glyphs::FIELD_ALIAS_COUNT; n++) {
            const auto& alias = ru_glyphs::FIELD_ALIASES[n];
            const u8* ink = glyph_ptr(tbl, alias.glyph);
            const u8* mask = shadow_glyph_ptr(tbl, alias.glyph);
            const u8* metrics = width_ptr(tbl, alias.glyph);
            if (!ink || !mask || !metrics || memcmp(ink, alias.bitmap, 128) != 0 ||
                memcmp(mask, alias.shadow, 32) != 0 ||
                metrics[0] != (u8)alias.offset || metrics[1] != alias.advance) return true;
        }
        // A savestate can contain the current bitmap/shadow banks but the
        // original standalone widths. Check every replaced slot independently.
        if (u32 system = system_width_table(tbl)) {
            auto changed = [&](unsigned glyph, int offset, unsigned advance) {
                const u8* metrics = width_ptr(system, glyph);
                return metrics[0] != (u8)offset || metrics[1] != advance;
            };
            for (const auto& e : ru_glyphs::TABLE)
                for (unsigned copy = 0; copy < 2; ++copy)
                    if (changed(e.glyph + copy * 0x20, e.offset, e.advance)) return true;
            for (const auto& e : ru_glyphs::FONT_TABLE)
                if (changed(e.glyph, e.offset, e.advance)) return true;
            for (const auto& e : ru_glyphs::FIELD_ALIASES)
                if (changed(e.glyph, e.offset, e.advance)) return true;
        }
    }
    return false;
}

// RU changes ASCII metrics, so discover fonts by immutable bank headers.
static void ru_font_tick() {
    if (g_font_tbl) {
        if (font_tables_valid(g_font_tbl)) {
            // still there: re-patch if the game reloaded it
            if (font_changed(g_font_tbl)) make_glyphs(g_font_tbl);
            return;
        }
        g_font_tbl = 0;
    }
    static int skip = 0;
    if (skip-- > 0) return;
    skip = 30;
    // Metrics are patched in RU mode, including the old 16-byte search
    // signature. Recognize the two immutable bank headers instead, so fonts
    // loaded from a patched savestate remain discoverable.
    for (u32 a = 0x100000; a + SHADOW_FONT_DELTA + 0x20 < mem::RAM_SIZE; a += 4) {
        const u8* p = mem::ram + a;
        if (p[0] == 0xa0 && font_tables_valid(a + 0x20)) {
            g_font_tbl = a + 0x20;
            make_glyphs(g_font_tbl);
            log_write(LOG_MAIN, "translation: font width table at %08x, glyphs patched (%s)", g_font_tbl, g_ru ? "ru" : g_extra == EXTRA_ES ? "es" : "de/fr");
            return;
        }
    }
}

// called every few vertical blanks: find the font in EE RAM (after it was loaded) and keep it patched
void font_tick() {
    if (!g_loaded) load();
    systext::tick();
    if (g_ru) { ru_font_tick(); return; }
    if (g_tr.empty()) return;
    static const u8 sig[16] = {0xfb, 0x05, 0xfa, 0x03, 0xfe, 0x04, 0xfd, 0x0a, 0xfd, 0x0a, 0xfe, 0x0c, 0xfe, 0x0c, 0xfe, 0x02};
    if (g_font_tbl) {
        u8* t = mem::ee_ptr(g_font_tbl);
        if (t && memcmp(t, sig, 16) == 0) {
            // still there: re-patch if the game reloaded it
            const u8* g = glyph_ptr(g_font_tbl, g_extra[g_first].glyph);
            if (g && memcmp(g, g_patched, 128) != 0) make_glyphs(g_font_tbl);
            return;
        }
        g_font_tbl = 0;
    }
    static int skip = 0;
    if (skip-- > 0) return;
    skip = 30;
    for (u32 a = 0x100000; a + 16 < 32u * 1024 * 1024; a += 4) {
        const u8* p = mem::ram + a;
        if (p[0] == 0xfb && memcmp(p, sig, 16) == 0) {
            g_font_tbl = a;
            make_glyphs(a);
            log_write(LOG_MAIN, "translation: font width table at %08x, extra letters added (%s)", a, g_extra == EXTRA_ES ? "es" : "de/fr");
            return;
        }
    }
}

}  // namespace texthook

using namespace texthook;

// Window size of a translation like the game's converter: widest line of (advance + 1) per character,
// 20 px per line, over all pages. pa: window parameters (x y w h style from +2), p: the text in the
// loaded script (the same parameters precede it there and are updated too).
static void fit_window(u8* pa, u32 p, const std::vector<u8>& tx, size_t m) {
    if (!pa) return;
    u16 ow = (u16)(pa[6] | pa[7] << 8), oh = (u16)(pa[8] | pa[9] << 8);
    if (!g_font_tbl || ow == 0 || ow >= 1000 || oh == 0 || oh >= 1000) return;
    // widest line and most lines over all pages (07 = next page); control sequences skipped
    int w = 0, lw = 0, lines = 1, maxlines = 1;
    for (size_t i = 0; i < m; i++) {
        u8 b = tx[i];
        if (b == 0x08) { w = std::max(w, lw); lw = 0; lines++; maxlines = std::max(maxlines, lines); continue; }
        if (b == 0x07) { w = std::max(w, lw); lw = 0; lines = 1; continue; }
        if (b < 0x20) { i += ctrl_args(b); continue; }
        if (i + 1 < m && tx[i + 1] >= 0xF0) {
            int advance = 13;  // special symbols keep their original width
            if (g_ru && tx[i + 1] == 0xF0) {
                // RU letters share the pair encoding with symbols, but use
                // the same individual font metrics as the rendered text.
                unsigned glyph = b + 0x90;
                for (const auto& letter : ru_glyphs::TABLE) {
                    if (letter.glyph == glyph) {
                        advance = width_ptr(g_font_tbl, glyph)[1] + 1;
                        break;
                    }
                }
            }
            lw += advance;
            i++;
            continue;
        }
        if (b < 0x40) continue;
        int g = b - 0x40;
        lw += width_ptr(g_font_tbl, g)[1] + 1;
    }
    w = std::max(w, lw);
    int h = maxlines * 20;
    if (w == ow && h == oh) return;
    pa[6] = (u8)w;
    pa[7] = (u8)(w >> 8);
    pa[8] = (u8)h;
    pa[9] = (u8)(h >> 8);
    u8* sc = mem::ee_ptr(p - 9);
    if (sc && (sc[4] | sc[5] << 8) == ow && (sc[6] | sc[7] << 8) == oh) {
        sc[4] = (u8)w; sc[5] = (u8)(w >> 8);
        sc[6] = (u8)h; sc[7] = (u8)(h >> 8);
    }
    static int logged = 0;
    if (logged++ < 20) log_write(LOG_MAIN, "translation: window %ux%u -> %dx%d (%d lines)", ow, oh, w, h, maxlines);
}

extern "C" void hook_msg_open(EEContext* c) {
    if (!g_loaded) load();
    u32 p = c->r[5].uw[0];
    const u8* t = mem::ee_ptr(p);
    // a choice (script command 9 before the window parameters) needs the player: the skip stops
    if (t && p >= 10 && platform::skip_active() && *mem::ee_ptr(p - 10) == 0x09) platform::skip_stop("choice");
    if (g_log_texts && t && p >= 12) {
        const u8* b = mem::ee_ptr(p - 12);
        log_write(LOG_MAIN, "msg_open %08x ra=%08x: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x", p, c->r[31].uw[0],
                  b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], t[0], t[1], t[2], t[3]);
        void* fr[16];
        USHORT k = RtlCaptureStackBackTrace(0, 16, fr, nullptr);
        u64 base = (u64)GetModuleHandleW(nullptr);
        std::string st;
        for (USHORT j = 0; j < k; j++) { char x[24]; snprintf(x, sizeof x, " %llx", (unsigned long long)((u64)fr[j] - base)); st += x; }
        log_write(LOG_MAIN, "msg_open stack:%s", st.c_str());
    }
    if (t && (!g_tr.empty() || g_seen)) {
        // end of the message: 0x0D, control arguments skipped (a speaker id can be 0x0D)
        size_t n = 0;
        while (n < 2048 && t[n] != 0x0D) n += 1 + ctrl_args(t[n]);
        n = std::min<size_t>(n, 2048);
        // speaker prefix 0E 00 <id u16> stays; the key covers the visible text
        size_t pre = (n >= 4 && t[0] == 0x0E) ? 4 : 0;
        u64 key = fnv(t + pre, n - pre);
        if (g_seen) {
            std::string en;
            for (size_t i = pre; i < n; i++) {
                u8 b = t[i];
                if (b == 8) en += "\\n";
                else if (b == 0xA0) en += ' ';
                else if (b < 0x40 || (i + 1 < n && t[i + 1] >= 0xF0)) {  // control sequence / symbol as {hex}
                    size_t k = b < 0x20 ? 1 + ctrl_args(b) : 2;
                    if (b >= 0x20 && !(i + 1 < n && t[i + 1] >= 0xF0)) k = 1;
                    char hx[4];
                    en += '{';
                    for (size_t j = 0; j < k && i + j < n; j++) { snprintf(hx, sizeof hx, "%02x", t[i + j]); en += hx; }
                    en += '}';
                    i += k - 1;
                } else en += (char)(b - 0x20);
            }
            fprintf(g_seen, "%016llx\t%s\n", (unsigned long long)key, en.c_str());
            fflush(g_seen);
        }
        auto it = g_tr.find(key);
        if (it != g_tr.end()) {
            u32 dst = BUF_BASE + (g_slot++ % BUF_SLOTS) * BUF_SLOT;
            u8* d = mem::ee_ptr(dst);
            memcpy(d, t, pre);
            size_t m = std::min<size_t>(it->second.size(), BUF_SLOT - 3 - pre);
            memcpy(d + pre, it->second.data(), m);
            // end as in the script: 0D FF is a command, the text only stops at the 00 after it
            // (without it the window went on with the rest of the slot's earlier message)
            d[pre + m] = 0x0D;
            d[pre + m + 1] = 0xFF;
            d[pre + m + 2] = 0x00;
            c->r[5].ud[0] = dst;
            if (g_watch_msg) ::watch_range_k(dst, dst + (u32)it->second.size());
            fit_window(mem::ee_ptr(c->r[4].uw[0]), p, it->second, m);
        }
    }
    ee_001DA6A0(c);
}

// The frame of a new window is queued (0x1D5E20, from the message opcode at 0x1DAE44) with the
// script's size just before the message opens: it gets the translation's size here already (the
// height only takes effect this way, the frame does not follow a later change).
extern "C" void hook_msg_frame(EEContext* c) {
    if (c->r[31].uw[0] == 0x1DAE4C) {
        if (!g_loaded) load();
        u32 p = c->r[16].uw[0];  // the text (passed to 0x1DA6A0 next)
        const u8* t = mem::ee_ptr(p);
        if (t && !g_tr.empty()) {
            size_t n = 0;
            while (n < 2048 && t[n] != 0x0D) n += 1 + ctrl_args(t[n]);
            n = std::min<size_t>(n, 2048);
            size_t pre = (n >= 4 && t[0] == 0x0E) ? 4 : 0;
            auto it = g_tr.find(fnv(t + pre, n - pre));
            if (it != g_tr.end())
                fit_window(mem::ee_ptr(c->r[5].uw[0]), p, it->second, std::min<size_t>(it->second.size(), BUF_SLOT - 3 - pre));
        }
    }
    ee_001D5E20(c);
}

void texthook_set_log(bool on) { texthook::g_log_texts = on; }
