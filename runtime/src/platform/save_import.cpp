// Import of a Grandia III (USA) save from a PS2 memory card image or a save export into the port's
// folder memory card (memcards\slot1\BASLUS-21334Grandia3\...):
//   .ps2 / .mcd / .bin  PCSX2 (or raw) 8 MB memory card image, with or without the 16-byte ECC per page
//   .psu                EMS / uLaunchELF export (512-byte entries, data padded to 1 KB)
//   .max                Action Replay MAX export (LZARI compressed)
// The format is recognized by its content, not by the file name. An existing save on the port's card
// is moved to memcards\backup\<name>_<date> first.
#ifdef _WIN32  // PC only (Android builds every runtime file; it has no import yet)
#define UNICODE
#include "platform.h"
#include <windows.h>
#include <commdlg.h>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

namespace platform {

namespace {

struct SaveFile {
    std::string name;
    std::vector<u8> data;
};
struct Save {
    std::string dir;  // e.g. BASLUS-21334Grandia3
    std::vector<SaveFile> files;
};

u32 rd32(const u8* p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
u16 rd16(const u8* p) { return (u16)(p[0] | p[1] << 8); }
std::string cstr(const u8* p, size_t n) {
    size_t k = 0;
    while (k < n && p[k]) k++;
    return std::string((const char*)p, k);
}

const u16 DF_FILE = 0x0010, DF_DIR = 0x0020, DF_EXISTS = 0x8000;

// ---------------------------------------------------------------------------------------------
// memory card image (FAT file system of the PS2 card)
// ---------------------------------------------------------------------------------------------
struct Card {
    const std::vector<u8>& img;
    u32 page = 512, raw_page = 512, ppc = 2, alloc_off = 0, root = 0;
    u32 ifc[32] = {};
    explicit Card(const std::vector<u8>& d) : img(d) {}

    bool open(std::string& err) {
        if (img.size() < 0x200 || memcmp(img.data(), "Sony PS2 Memory Card Format ", 28) != 0) { err = "no card"; return false; }
        const u8* sb = img.data();
        page = rd16(sb + 0x28);
        ppc = rd16(sb + 0x2A);
        u32 clusters = rd32(sb + 0x30);
        alloc_off = rd32(sb + 0x34);
        root = rd32(sb + 0x3C);
        for (int i = 0; i < 32; i++) ifc[i] = rd32(sb + 0x50 + 4 * i);
        if (page != 512 || ppc == 0 || ppc > 16 || clusters == 0) { err = "unsupported card layout"; return false; }
        u64 pages = (u64)clusters * ppc;
        raw_page = img.size() >= pages * (page + 16) ? page + 16 : page;  // PCSX2 keeps the ECC bytes
        return true;
    }
    // one cluster (absolute number) without the ECC bytes
    bool cluster(u32 n, std::vector<u8>& out) const {
        out.assign((size_t)page * ppc, 0);
        for (u32 p = 0; p < ppc; p++) {
            u64 off = ((u64)n * ppc + p) * raw_page;
            if (off + page > img.size()) return false;
            memcpy(out.data() + (size_t)p * page, img.data() + off, page);
        }
        return true;
    }
    u32 fat(u32 n) const {  // FAT entry of the relative cluster n
        u32 per = page * ppc / 4;
        u32 fat_index = n / per, fat_off = n % per;
        u32 ind_index = fat_index / per, ind_off = fat_index % per;
        if (ind_index >= 32) return 0xFFFFFFFF;
        std::vector<u8> c;
        if (!cluster(ifc[ind_index], c)) return 0xFFFFFFFF;
        u32 fat_cluster = rd32(c.data() + 4 * ind_off);
        if (!cluster(fat_cluster, c)) return 0xFFFFFFFF;
        return rd32(c.data() + 4 * fat_off);
    }
    // the bytes of a chain of relative clusters, at most `len`
    bool chain(u32 first, u64 len, std::vector<u8>& out) const {
        out.clear();
        u32 n = first;
        std::vector<u8> c;
        int guard = 0;
        while (out.size() < len && guard++ < 20000) {
            if (!cluster(alloc_off + n, c)) return false;
            out.insert(out.end(), c.begin(), c.end());
            u32 e = fat(n);
            if (e == 0xFFFFFFFF || !(e & 0x80000000u)) break;
            n = e & 0x7FFFFFFF;
        }
        if (out.size() < len) return false;
        out.resize((size_t)len);
        return true;
    }
    // directory entries (512 bytes each) of a directory with `count` entries starting at cluster `first`
    bool dir(u32 first, u32 count, std::vector<u8>& out) const { return chain(first, (u64)count * 512, out); }
};

bool load_card(const std::vector<u8>& img, std::vector<Save>& saves, std::string& err) {
    Card c(img);
    if (!c.open(err)) return false;
    // the root directory: its first entry "." holds the number of entries
    std::vector<u8> one;
    if (!c.dir(c.root, 1, one)) { err = "root directory unreadable"; return false; }
    u32 n = rd32(one.data() + 4);
    std::vector<u8> root;
    if (n == 0 || n > 4096 || !c.dir(c.root, n, root)) { err = "root directory unreadable"; return false; }
    for (u32 i = 0; i < n; i++) {
        const u8* e = root.data() + (size_t)i * 512;
        u16 mode = rd16(e);
        if (!(mode & DF_EXISTS) || !(mode & DF_DIR)) continue;
        std::string name = cstr(e + 0x40, 32);
        if (name == "." || name == "..") continue;
        Save s;
        s.dir = name;
        u32 cnt = rd32(e + 4), first = rd32(e + 0x10);
        std::vector<u8> ents;
        if (cnt > 1024 || !c.dir(first, cnt, ents)) continue;
        for (u32 k = 0; k < cnt; k++) {
            const u8* f = ents.data() + (size_t)k * 512;
            u16 m = rd16(f);
            if (!(m & DF_EXISTS) || !(m & DF_FILE)) continue;
            SaveFile sf;
            sf.name = cstr(f + 0x40, 32);
            u32 len = rd32(f + 4);
            if (len && !c.chain(rd32(f + 0x10), len, sf.data)) { err = "file " + sf.name + " unreadable"; return false; }
            s.files.push_back(std::move(sf));
        }
        saves.push_back(std::move(s));
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// .psu (EMS / uLaunchELF)
// ---------------------------------------------------------------------------------------------
bool load_psu(const std::vector<u8>& d, std::vector<Save>& saves, std::string& err) {
    if (d.size() < 512 * 3) { err = "too short"; return false; }
    u16 mode = rd16(d.data());
    u32 count = rd32(d.data() + 4);
    if (!(mode & DF_DIR) || count < 2 || count > 1024) { err = "not a PSU file"; return false; }
    Save s;
    s.dir = cstr(d.data() + 0x40, 32);
    size_t off = 512 * 3;  // the directory, "." and ".."
    for (u32 i = 0; i + 2 < count; i++) {
        if (off + 512 > d.size()) { err = "truncated"; return false; }
        const u8* e = d.data() + off;
        off += 512;
        if (!(rd16(e) & DF_FILE)) { err = "unexpected entry"; return false; }
        SaveFile f;
        f.name = cstr(e + 0x40, 32);
        u32 len = rd32(e + 4);
        if (off + len > d.size()) { err = "truncated"; return false; }
        f.data.assign(d.begin() + off, d.begin() + off + len);
        off += (len + 1023) / 1024 * 1024;
        s.files.push_back(std::move(f));
    }
    saves.push_back(std::move(s));
    return true;
}

// ---------------------------------------------------------------------------------------------
// .max (Action Replay MAX): LZARI (Haruhiko Okumura's arithmetic-coded LZSS) after a 92-byte header
// ---------------------------------------------------------------------------------------------
struct Lzari {
    enum { N = 4096, F = 60, THRESHOLD = 2, N_CHAR = 256 - THRESHOLD + F, M = 15 };
    static constexpr u32 Q1 = 1u << M, Q2 = 2 * Q1, Q3 = 3 * Q1, Q4 = 4 * Q1, MAX_CUM = Q1 - 1;
    const u8* in;
    size_t in_n, in_pos = 0;
    u32 bitbuf = 0, mask = 0;
    u32 low = 0, high = Q4, value = 0;
    int char_to_sym[N_CHAR], sym_to_char[N_CHAR + 1];
    u32 sym_freq[N_CHAR + 1], sym_cum[N_CHAR + 1], position_cum[N + 1];

    int bit() {
        if ((mask >>= 1) == 0) {
            bitbuf = in_pos < in_n ? in[in_pos] : 0xFFFFFFFFu;
            in_pos++;
            mask = 128;
        }
        return (bitbuf & mask) != 0;
    }
    void start_model() {
        sym_cum[N_CHAR] = 0;
        for (int sym = N_CHAR; sym >= 1; sym--) {
            int ch = sym - 1;
            char_to_sym[ch] = sym;
            sym_to_char[sym] = ch;
            sym_freq[sym] = 1;
            sym_cum[sym - 1] = sym_cum[sym] + sym_freq[sym];
        }
        sym_freq[0] = 0;
        position_cum[N] = 0;
        for (int i = N; i >= 1; i--) position_cum[i - 1] = position_cum[i] + 10000 / (i + 200);
    }
    void update_model(int sym) {
        if (sym_cum[0] >= MAX_CUM) {
            u32 c = 0;
            for (int i = N_CHAR; i > 0; i--) {
                sym_cum[i] = c;
                c += (sym_freq[i] = (sym_freq[i] + 1) >> 1);
            }
            sym_cum[0] = c;
        }
        int i;
        for (i = sym; sym_freq[i] == sym_freq[i - 1]; i--) {}
        if (i < sym) {
            int ch_i = sym_to_char[i], ch_sym = sym_to_char[sym];
            sym_to_char[i] = ch_sym;
            sym_to_char[sym] = ch_i;
            char_to_sym[ch_i] = sym;
            char_to_sym[ch_sym] = i;
        }
        sym_freq[i]++;
        while (--i >= 0) sym_cum[i]++;
    }
    int search_sym(u32 x) {
        int i = 1, j = N_CHAR;
        while (i < j) {
            int k = (i + j) / 2;
            if (sym_cum[k] > x) i = k + 1;
            else j = k;
        }
        return i;
    }
    int search_pos(u32 x) {
        int i = 1, j = N;
        while (i < j) {
            int k = (i + j) / 2;
            if (position_cum[k] > x) i = k + 1;
            else j = k;
        }
        return i - 1;
    }
    void renorm() {
        for (;;) {
            if (low >= Q2) { value -= Q2; low -= Q2; high -= Q2; }
            else if (low >= Q1 && high <= Q3) { value -= Q1; low -= Q1; high -= Q1; }
            else if (high > Q2) break;
            low += low;
            high += high;
            value = 2 * value + bit();
        }
    }
    int decode_char() {
        u32 range = high - low;
        int sym = search_sym((u32)(((u64)(value - low + 1) * sym_cum[0] - 1) / range));
        high = low + (u32)((u64)range * sym_cum[sym - 1] / sym_cum[0]);
        low += (u32)((u64)range * sym_cum[sym] / sym_cum[0]);
        renorm();
        int ch = sym_to_char[sym];
        update_model(sym);
        return ch;
    }
    int decode_position() {
        u32 range = high - low;
        int pos = search_pos((u32)(((u64)(value - low + 1) * position_cum[0] - 1) / range));
        high = low + (u32)((u64)range * position_cum[pos] / position_cum[0]);
        low += (u32)((u64)range * position_cum[pos + 1] / position_cum[0]);
        renorm();
        return pos;
    }
    bool decode(const u8* src, size_t n, size_t out_len, std::vector<u8>& out) {
        in = src;
        in_n = n;
        for (int i = 0; i < M + 2; i++) value = 2 * value + bit();
        start_model();
        std::vector<u8> text(N, ' ');
        int r = N - F;
        out.clear();
        out.reserve(out_len);
        while (out.size() < out_len) {
            if (in_pos > in_n + 8) return false;  // ran far past the data
            int c = decode_char();
            if (c < 256) {
                out.push_back((u8)c);
                text[r++] = (u8)c;
                r &= N - 1;
            } else {
                int i = (r - decode_position() - 1) & (N - 1);
                int j = c - 255 + THRESHOLD;
                for (int k = 0; k < j && out.size() < out_len; k++) {
                    u8 b = text[(i + k) & (N - 1)];
                    out.push_back(b);
                    text[r++] = b;
                    r &= N - 1;
                }
            }
        }
        return true;
    }
};

bool load_max(const std::vector<u8>& d, std::vector<Save>& saves, std::string& err) {
    if (d.size() < 92 || memcmp(d.data(), "Ps2PowerSave", 12) != 0) { err = "not a MAX file"; return false; }
    Save s;
    s.dir = cstr(d.data() + 16, 32);
    u32 clen = rd32(d.data() + 80), files = rd32(d.data() + 84), len = rd32(d.data() + 88);
    if (clen < 4 || 92 + (size_t)(clen - 4) > d.size() || len > (64u << 20) || files > 1024) { err = "bad MAX header"; return false; }
    std::vector<u8> raw;
    auto lz = std::make_unique<Lzari>();
    if (!lz->decode(d.data() + 92, clen - 4, len, raw)) { err = "MAX data damaged"; return false; }
    size_t off = 0;
    for (u32 i = 0; i < files; i++) {
        if (off + 36 > raw.size()) { err = "MAX data damaged"; return false; }
        SaveFile f;
        u32 l = rd32(raw.data() + off);
        f.name = cstr(raw.data() + off + 4, 32);
        off += 36;
        if (off + l > raw.size()) { err = "MAX data damaged"; return false; }
        f.data.assign(raw.begin() + off, raw.begin() + off + l);
        off += l;
        off = (off + 8 + 15) / 16 * 16 - 8;
        s.files.push_back(std::move(f));
    }
    saves.push_back(std::move(s));
    return true;
}

bool read_all(const std::wstring& path, std::vector<u8>& d) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > (64l << 20)) { fclose(f); return false; }
    d.resize((size_t)n);
    bool ok = fread(d.data(), 1, d.size(), f) == d.size();
    fclose(f);
    return ok;
}

std::wstring wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

}  // namespace

static std::string memcard_root() {
    std::string dir = config().save_dir;
    if (dir.empty()) {
        char exe[MAX_PATH];
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        dir = exe;
        dir = dir.substr(0, dir.find_last_of("\\/")) + "\\memcards";
    }
    return dir;
}

// Reads a save from `path` and puts the Grandia III (USA) save into the card in slot 1. Returns a
// message for the player (German; the caller translates it).
bool import_ps2_save(const std::wstring& path, std::wstring& msg, HWND__* owner) {
    std::vector<u8> d;
    if (!read_all(path, d)) { msg = L"Die Datei lässt sich nicht lesen."; return false; }
    std::vector<Save> saves;
    std::string err;
    bool ok = memcmp(d.data(), "Sony PS2 Memory Card Format ", d.size() >= 28 ? 28 : 0) == 0 ? load_card(d, saves, err)
              : d.size() >= 12 && memcmp(d.data(), "Ps2PowerSave", 12) == 0              ? load_max(d, saves, err)
                                                                                          : load_psu(d, saves, err);
    log_write(LOG_MAIN, "save import: %s, %d saves%s%s", ok ? "read" : "failed", (int)saves.size(), err.empty() ? "" : ": ", err.c_str());
    if (!ok) { msg = L"Kein PS2-Spielstand erkannt (unterstützt: .ps2-Speicherkarte von PCSX2, .psu, .max)."; return false; }
    const Save* us = nullptr;
    bool other_region = false;
    for (const Save& s : saves) {
        log_write(LOG_MAIN, "save import:   %s (%d files)", s.dir.c_str(), (int)s.files.size());
        if (s.dir.rfind("BASLUS-21334", 0) == 0) us = &s;
        else if (s.dir.find("Grandia3") != std::string::npos || s.dir.find("GRANDIA") != std::string::npos) other_region = true;
    }
    if (!us) {
        msg = other_region ? L"Gefunden wurde nur ein Spielstand einer anderen Fassung (nicht USA); der passt nicht zu diesem Port."
                           : L"In der Datei ist kein Spielstand von Grandia III (USA, SLUS-21334).";
        return false;
    }
    std::string root = memcard_root();
    std::string slot = root + "\\slot1";
    std::string target = slot + "\\" + us->dir;
    CreateDirectoryA(root.c_str(), nullptr);
    CreateDirectoryA(slot.c_str(), nullptr);
    DWORD at = GetFileAttributesA(target.c_str());
    if (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)) {
        std::wstring q = std::wstring(tr(L"Auf der Speicherkarte des Spiels liegt schon ein Grandia-III-Spielstand.")) + L"\n\n" +
                         tr(L"Durch den importierten ersetzen? Der bisherige wird in memcards\\backup gesichert.");
        if (MessageBoxW((HWND)owner, q.c_str(), tr(L"Spielstand importieren"), MB_YESNO | MB_ICONQUESTION) != IDYES) {
            msg = L"Import abgebrochen.";
            return false;
        }
        std::string bdir = root + "\\backup";
        CreateDirectoryA(bdir.c_str(), nullptr);
        time_t t = time(nullptr);
        tm lt;
        localtime_s(&lt, &t);
        char stamp[32];
        strftime(stamp, sizeof stamp, "%Y%m%d_%H%M%S", &lt);
        std::string bak = bdir + "\\" + us->dir + "_" + stamp;
        if (!MoveFileA(target.c_str(), bak.c_str())) {
            msg = L"Der bisherige Spielstand ließ sich nicht sichern; nichts wurde geändert.";
            return false;
        }
        log_write(LOG_MAIN, "save import: old save moved to %s", bak.c_str());
    }
    if (!CreateDirectoryA(target.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        msg = L"Der Ordner auf der Speicherkarte ließ sich nicht anlegen.";
        return false;
    }
    for (const SaveFile& f : us->files) {
        if (f.name.empty() || f.name.find_first_of("\\/:*?\"<>|") != std::string::npos) continue;
        FILE* o = fopen((target + "\\" + f.name).c_str(), "wb");
        bool w = o && (f.data.empty() || fwrite(f.data.data(), 1, f.data.size(), o) == f.data.size());
        if (o) w = (fclose(o) == 0) && w;
        if (!w) { msg = std::wstring(tr(L"Schreiben fehlgeschlagen: ")) + wide(f.name); return false; }
    }
    log_write(LOG_MAIN, "save import: %s written (%d files)", target.c_str(), (int)us->files.size());
    msg = L"Spielstand importiert. Im Titelmenü „Laden“ wählen.";
    return true;
}

// file dialog + import; returns the message for the menu
std::wstring import_ps2_save_dialog(HWND__* owner) {
    wchar_t file[MAX_PATH] = L"";
    std::wstring filter = std::wstring(tr(L"PS2-Spielstände")) + L" (*.ps2, *.mcd, *.psu, *.max)" + L'\0' + L"*.ps2;*.mcd;*.bin;*.psu;*.max" + L'\0' +
                          tr(L"Alle Dateien") + L'\0' + L"*.*" + L'\0' + L'\0';
    OPENFILENAMEW of{};
    of.lStructSize = sizeof(of);
    of.hwndOwner = (HWND)owner;
    of.lpstrFilter = filter.c_str();
    of.lpstrFile = file;
    of.nMaxFile = MAX_PATH;
    of.lpstrTitle = tr(L"PS2-Spielstand importieren");
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&of)) return L"";
    std::wstring msg;
    import_ps2_save(file, msg, owner);
    return msg;
}

}  // namespace platform
#endif  // _WIN32
