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

// GR3_VENDOR_GLYPH_FIX_V02
// 0xAB/0xAC are the original fullwidth plus/minus, not unused kana.
// Keep the on-disk translation ABI. Assign physical slots using the active
// language's actual UTF-8 and legacy binary translations on every restart.
static int g_vendor_slots[26];
static bool g_vendor_ready = false;

static bool vendor_unhex(const std::string& str, std::vector<u8>& bytes) {
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    if (str.empty() || (str.size() & 1)) return false;
    bytes.clear();
    for (size_t i = 0; i < str.size(); i += 2) {
        int a = nibble(str[i]), b = nibble(str[i + 1]);
        if (a < 0 || b < 0) return false;
        bytes.push_back((u8)((a << 4) | b));
    }
    return true;
}

// Same byte grammar as tools/btl_text.py. Do not interpret command arguments
// as text bytes, including the 16-bit name argument after command 0x0016.
static bool vendor_scan_bytes(const std::vector<u8>& data, bool battle, bool used[26]) {
    for (size_t i = 0; i < data.size();) {
        const u8 b = data[i];
        if (battle && b < 0x20) {
            if (i + 1 >= data.size()) return false;
            const size_t n = b == 0x16 && data[i + 1] == 0 ? 4 : 2;
            if (data.size() - i < n) return false;
            i += n;
        } else {
            if (b >= 0xB8 && b <= 0xD1) used[b - 0xB8] = true;
            ++i;
        }
    }
    return true;
}

static bool vendor_scan_file(const std::string& path, int kind,
                             const Extra* letters, bool used[26]) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return true; // optional file, same behavior as the translation loaders
    char line[4096];
    bool ok = true;
    while (ok && fgets(line, sizeof line, f)) {
        std::string row(line);
        // Reject lines that would be split by the original loaders too.
        if (row.size() == sizeof(line) - 1 && row.back() != '\n' && !feof(f)) { ok = false; break; }
        while (!row.empty() && (row.back() == '\r' || row.back() == '\n')) row.pop_back();
        if (row.empty() || row[0] == '#') continue;
        size_t tab = row.rfind('\t');
        if (tab == std::string::npos) { ok = false; break; }
        std::string body = row.substr(tab + 1);
        if (kind == 2) { // radio: original hex TAB translated hex
            std::vector<u8> original, translated;
            if (!vendor_unhex(row.substr(0, tab), original) || !vendor_unhex(body, translated)
                || original.size() != translated.size()) { ok = false; break; }
            // Legacy files cannot distinguish an original +/- byte from an
            // accent occupying that same code. Do not guess in custom files.
            for (u8 b : original) if (b == 0xCB || b == 0xCC) ok = false;
            if (!vendor_scan_bytes(translated, false, used)) ok = false;
        } else if (kind == 1 && row[0] == 'k' && row.size() > 1 && row[1] == '\t') {
            // The checked-in battle files have one complete raw hex block per
            // k entry. Reject mixed/custom forms rather than double-remap.
            std::vector<u8> data;
            if (body.size() < 4 || body.front() != '{' || body.back() != '}' ||
                !vendor_unhex(body.substr(1, body.size() - 2), data) ||
                !vendor_scan_bytes(data, true, used)) { ok = false; break; }
        } else {
            for (int i = 0; i < 26; ++i)
                if (body.find(letters[i].utf8) != std::string::npos) used[i] = true;
        }
    }
    if (ferror(f)) ok = false;
    fclose(f);
    return ok;
}

static void prepare_vendor_glyphs() {
    if (g_vendor_ready) return;
    g_vendor_ready = true;
    for (int i = 0; i < 26; ++i) g_vendor_slots[i] = i;
    const std::string lang = platform::config().language;
    if (lang != "fr" && lang != "de" && lang != "es") return;
    const Extra* letters = lang == "es" ? EXTRA_ES : EXTRA;
    bool used[26] = {};
    const std::string base = exe_dir() + "\\lang\\" + lang;
    if (!vendor_scan_file(base + ".tsv", 0, letters, used) ||
        !vendor_scan_file(base + "_sys.tsv", 1, letters, used) ||
        !vendor_scan_file(base + "_btl.tsv", 1, letters, used) ||
        !vendor_scan_file(base + "_radio.tsv", 2, letters, used)) {
        log_write(LOG_MAIN, "vendor glyph fix: unsupported translation format (%s); original mapping kept", lang.c_str());
        return;
    }
    // Candidate slots are kana in the original FIELD_SJIS list. Never use
    // index 0: the existing font reload detector uses it as its sentinel.
    // Never use other original symbol slots (17..25).
    static const int candidates[] = {3,4,5,6,9,8,7,10,11,12,13,14,15,16,2,1};
    int plan[26];
    for (int i = 0; i < 26; ++i) plan[i] = i;
    for (int i : {19, 20}) {
        plan[i] = -1; // do not overwrite original sign
        if (!used[i]) continue;
        int slot = -1;
        for (int c : candidates) if (!used[c] && plan[c] == c) { slot = c; break; }
        if (slot < 0) {
            log_write(LOG_MAIN, "vendor glyph fix: no free kana slot (%s); original mapping kept", lang.c_str());
            return;
        }
        plan[slot] = -1; // that accent is absent from the installed translations
        plan[i] = slot;
    }
    for (int i = 0; i < 26; ++i) g_vendor_slots[i] = plan[i];
    log_write(LOG_MAIN, "vendor glyph fix: %s, plus/minus preserved, legacy CB/CC -> slots %d/%d",
              lang.c_str(), plan[19], plan[20]);
}

int vendor_glyph_index(int index) {
    prepare_vendor_glyphs();
    return index >= 0 && index < 26 ? g_vendor_slots[index] : index;
}

// A non-mapped accent cannot occur in a successfully scanned translation.
// Warn explicitly if files changed while the game was loading.
char vendor_glyph_fallback(int index) {
    const Extra* letters = platform::config().language == "es" ? EXTRA_ES : EXTRA;
    log_write(LOG_MAIN, "vendor glyph fix: unexpected unmapped accent index %d; restart after changing translations", index);
    return index >= 0 && index < 26 && letters[index].base ? letters[index].base : '?';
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
        for (size_t x = 0; x < g_nextra; x++) {
            const Extra& e = g_extra[x];
            size_t n = strlen(e.utf8);
            if (s.compare(i, n, e.utf8) == 0) {
                const int index = e.glyph - 0x98;
                const int slot = vendor_glyph_index(index);
                out.push_back((u8)(slot < 0 ? vendor_glyph_fallback(index) + 0x20 : 0xD8 + slot));
                i += n; done = true; break;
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
    if (lang == "es") {
        g_extra = EXTRA_ES;
        g_nextra = sizeof(EXTRA_ES) / sizeof(EXTRA_ES[0]);
    }
    prepare_vendor_glyphs();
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

// GR3_VENDOR_SIGN_RESTORE_V04_BEGIN
// The relocated accents must never occupy either reserved sign glyph.
// Repair the bitmaps and their metrics from the same font's ASCII signs.
static void vendor_restore_signs(u32 tbl) {
    if (!g_vendor_ready || !tbl || tbl > 0x2000000u - (0x380u + 0xADu * 128u)) return;
    for (int i = 0; i < 26; ++i)
        if (g_vendor_slots[i] == 19 || g_vendor_slots[i] == 20) return;
    static unsigned logged = 0;
    static u32 last_tbl = 0;
    for (int n = 0; n < 2; ++n) {
        const int dst = 0xAB + n;
        const int src = (n == 0 ? '+' : '-') - 0x20;
        u8* d = glyph_ptr(tbl, dst);
        const u8* s = glyph_ptr(tbl, src);
        u8* dw = width_ptr(tbl, dst);
        const u8* sw = width_ptr(tbl, src);
        if (!d || !s || !dw || !sw) continue;
        bool ink = false;
        for (int i = 0; i < 128; ++i) if (s[i]) { ink = true; break; }
        if (!ink || sw[1] == 0 || sw[1] > 16) continue;
        const bool same = memcmp(d, s, 128) == 0 && memcmp(dw, sw, 2) == 0;
        if ((tbl != last_tbl || !same) && logged < 32) {
            log_write(LOG_MAIN, "VG04 sign %c table=%08x slot=%02x bitmap=%s width=%u->%u action=%s",
                      n == 0 ? '+' : '-', tbl, dst,
                      memcmp(d, s, 128) == 0 ? "same" : "different",
                      (unsigned)dw[1], (unsigned)sw[1], same ? "none" : "restore");
            ++logged;
        }
        if (!same) {
            memcpy(d, s, 128);
            memcpy(dw, sw, 2);
        }
    }
    last_tbl = tbl;
}
// GR3_VENDOR_SIGN_RESTORE_V04_END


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

static void make_glyphs(u32 tbl) {
    for (size_t n = 0; n < g_nextra; n++) {
        Extra e = g_extra[n];
        const int slot = vendor_glyph_index(e.glyph - 0x98);
        if (slot < 0) continue;  // leave the original signs intact
        e.glyph = (u8)(0x98 + slot);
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
    if (const u8* g = glyph_ptr(tbl, g_extra[0].glyph)) memcpy(g_patched, g, 128);
}

// called every few vertical blanks: find the font in EE RAM (after it was loaded) and keep it patched
void font_tick() {
    if (!g_loaded) load();
    systext::tick();
    if (g_tr.empty()) return;
    static const u8 sig[16] = {0xfb, 0x05, 0xfa, 0x03, 0xfe, 0x04, 0xfd, 0x0a, 0xfd, 0x0a, 0xfe, 0x0c, 0xfe, 0x0c, 0xfe, 0x02};
    if (g_font_tbl) {
        u8* t = mem::ee_ptr(g_font_tbl);
        if (t && memcmp(t, sig, 16) == 0) {
            // still there: re-patch if the game reloaded it
            const u8* g = glyph_ptr(g_font_tbl, g_extra[0].glyph);
            if (g && memcmp(g, g_patched, 128) != 0) make_glyphs(g_font_tbl);
            vendor_restore_signs(g_font_tbl);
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
            vendor_restore_signs(a);
            log_write(LOG_MAIN, "translation: font width table at %08x, extra letters added (%s)", a, g_extra == EXTRA_ES ? "es" : "de/fr");
            return;
        }
    }
}

}  // namespace texthook

using namespace texthook;

// GR3_DIALOGUE_WRAP_V01: use the same glyph metrics and token boundaries as fit_window.
// Do not change choice layout or create extra pages (which could alter script timing).
static std::vector<u8> wrap_translation(const std::vector<u8>& tx, u32 p, size_t pre) {
    if (!g_font_tbl || tx.empty() || tx.size() > BUF_SLOT - 3 - pre) return tx;
    if (p < 10 || !mem::ee_ptr(p - 10) || *mem::ee_ptr(p - 10) == 0x09) return tx;
    constexpr int limit = 256, max_lines = 4;
    struct Token { size_t pos, len; int width; bool space; u8 sep; };
    std::vector<Token> tokens;
    for (size_t i = 0; i < tx.size();) {
        u8 b = tx[i]; size_t len = 1; int width = 0; u8 sep = 0;
        if (b == 0x08 || b == 0x07) sep = b;
        else if (b < 0x20) len += ctrl_args(b);
        else if (i + 1 < tx.size() && tx[i+1] >= 0xF0) { len = 2; width = 13; }
        else if (b >= 0x40) width = width_ptr(g_font_tbl, b - 0x40)[1] + 1;
        if (i + len > tx.size()) return tx;
        tokens.push_back({i, len, width, b == 0xA0 && len == 1, sep});
        i += len;
    }
    std::vector<u8> out;
    int lines = 1, added = 0;
    auto append = [&](const Token& t) { out.insert(out.end(), tx.begin()+t.pos, tx.begin()+t.pos+t.len); };
    auto fail = [&]() {
        static unsigned warnings = 0;
        if (warnings++ < 40) log_write(LOG_MAIN, "DW01: cannot safely wrap message at %08x (word too wide or more than four lines); TSV needs manual breaks/pages", p);
        return tx;
    };
    for (size_t begin = 0; begin < tokens.size();) {
        if (tokens[begin].sep) {
            if (tokens[begin].sep == 7) lines = 1;
            else ++lines;
            append(tokens[begin++]);
            continue;
        }
        size_t end = begin;
        while (end < tokens.size() && !tokens[end].sep) ++end;
        size_t start = begin;
        while (start < end) {
            int width = 0;
            size_t i = start, space = end;
            for (; i < end; ++i) {
                const Token& t = tokens[i];
                // A space which itself exceeds the limit is also a valid split.
                if (t.space && i > start && width > 0) space = i;
                if (width + t.width > limit) break;
                width += t.width;
            }
            if (i == end) {
                for (size_t j = start; j < end; ++j) append(tokens[j]);
                break;
            }
            if (space == end || space <= start || space > i) return fail();
            for (size_t j = start; j < space; ++j) append(tokens[j]);
            out.push_back(8); ++added; ++lines;
            start = space + 1;
        }
        begin = end;
        // If a page already has more than four lines, do not introduce new layout there.
        if (lines > max_lines && added) return fail();
    }
    if (lines > max_lines && added) return fail();
    if (!added) return tx;
    if (out.size() > BUF_SLOT - 3 - pre) return fail();
    return out;
}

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
        if (i + 1 < m && tx[i + 1] >= 0xF0) { lw += 13; i++; continue; }  // button symbol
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
            auto wrapped = wrap_translation(it->second, p, pre);
            size_t m = std::min<size_t>(wrapped.size(), BUF_SLOT - 3 - pre);
            memcpy(d + pre, wrapped.data(), m);
            // end as in the script: 0D FF is a command, the text only stops at the 00 after it
            // (without it the window went on with the rest of the slot's earlier message)
            d[pre + m] = 0x0D;
            d[pre + m + 1] = 0xFF;
            d[pre + m + 2] = 0x00;
            c->r[5].ud[0] = dst;
            if (g_watch_msg) ::watch_range_k(dst, dst + (u32)it->second.size());
            fit_window(mem::ee_ptr(c->r[4].uw[0]), p, wrapped, m);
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
            if (it != g_tr.end()) {
                auto wrapped = wrap_translation(it->second, p, pre);
                fit_window(mem::ee_ptr(c->r[5].uw[0]), p, wrapped, std::min<size_t>(wrapped.size(), BUF_SLOT - 3 - pre));
            }
        }
    }
    ee_001D5E20(c);
}

void texthook_set_log(bool on) { texthook::g_log_texts = on; }
// GR3_DIALOGUE60_CLEAN
// GR3_VALIDATED_FIXES_CLEANUP_V01
