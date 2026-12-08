// HD texture packs. The GPU renderer computes a key for every texture it decodes from texel data
// and the palette entries it uses (gs_gpu.cpp). Dump mode writes each new texture as
// texdump\<key>.png; a file textures\<key>*.png (an integer multiple of the original size) is
// sampled instead of the original. PNG files are read and written with WIC on a worker thread.
// lang\de_tex\<key>*.png (translated labels) works the same way, wins over textures\ and stays
// active when the HD textures are switched off.
#include "gs_texrep.h"
#include "../platform/platform.h"
#include <windows.h>
#include <wincodec.h>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace gs {
namespace texrep {

static std::wstring g_rep_dir, g_dump_dir;
static bool g_dump = false;
static std::unordered_map<u64, std::wstring> g_files;  // replacement key -> file (read-only after init)

struct Job {
    bool load;
    u64 key;
    int w, h;
    std::vector<u32> px;
    std::string info;
    std::vector<u8> raw;
};
static std::mutex g_mu;
static std::condition_variable g_cv;
static std::deque<Job> g_jobs;
static std::unordered_map<u64, Image> g_ready;   // loaded replacements
static std::unordered_set<u64> g_requested;      // loads queued, running or finished
static std::unordered_set<u64> g_dumped;
static std::unordered_set<u64> g_lang;           // keys replaced from lang\de_tex
static std::unordered_set<u64> g_px2;            // keys of PCSX2 pack images (alpha stored GS-style: 0x80 = opaque)

u64 hash(const void* data, size_t bytes, u64 seed) {
    const u8* p = (const u8*)data;
    u64 h = seed ^ (bytes * 0x9E3779B97F4A7C15ull);
    size_t i = 0;
    for (; i + 8 <= bytes; i += 8) {
        u64 w;
        memcpy(&w, p + i, 8);
        h = (h ^ w) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 32;
    }
    for (; i < bytes; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    h ^= h >> 33;
    h *= 0xC4CEB9FE1A85EC53ull;
    h ^= h >> 33;
    return h;
}

// exe_dir() uses GetModuleFileNameA (the Windows ANSI code page), not UTF-8.
// Keep texture paths in UTF-16 from discovery through WIC and dump-file I/O.
static std::wstring image_exe_dir() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, path.data(), (DWORD)path.size());
        if (!n) {
            log_write(LOG_MAIN, "texrep: cannot get executable path (Win32 error %lu)", GetLastError());
            return {};
        }
        if (n < path.size()) {
            path.resize(n);
            size_t slash = path.find_last_of(L"\\/");
            if (slash != std::wstring::npos) return path.substr(0, slash);
            log_write(LOG_MAIN, "texrep: executable path has no directory");
            return {};
        }
        if (path.size() >= 32768) {
            log_write(LOG_MAIN, "texrep: executable path is too long");
            return {};
        }
        path.resize(path.size() * 2);
    }
}

static std::string path_utf8(const std::wstring& path) {
    int n = WideCharToMultiByte(CP_UTF8, 0, path.data(), (int)path.size(), nullptr, 0, nullptr, nullptr);
    std::string text(n, '\0');
    if (n) WideCharToMultiByte(CP_UTF8, 0, path.data(), (int)path.size(), text.data(), n, nullptr, nullptr);
    return text;
}

static bool parse_key(const wchar_t* name, u64& key) {
    u64 k = 0;
    for (int i = 0; i < 16; i++) {
        wchar_t c = name[i];
        int d = (c >= L'0' && c <= L'9') ? c - L'0' : (c >= L'a' && c <= L'f') ? c - L'a' + 10 : (c >= L'A' && c <= L'F') ? c - L'A' + 10 : -1;
        if (d < 0) return false;
        k = k << 4 | (u64)d;
    }
    key = k;
    return true;
}

u64 pcsx2_key(u64 tex0_hash, u64 clut_hash, u32 bits) {
    u64 v[3] = {tex0_hash, clut_hash, bits};
    return hash(v, sizeof v, 0x5043535832ull);
}

// PCSX2 replacement names: <tex0>-<bits>, <tex0>-<clut>-<bits> (hex, the hashes without leading zeros);
// region (-r<w>x<h>-) and mip level files (-mip<n>) are not used (the renderer makes its own mips)
static bool parse_pcsx2(const wchar_t* name, u64& key) {
    std::wstring s(name);
    size_t dot = s.rfind(L'.');
    if (dot == std::wstring::npos) return false;
    s.resize(dot);
    std::vector<std::wstring> part;
    size_t a = 0;
    for (;;) {
        size_t d = s.find(L'-', a);
        part.push_back(s.substr(a, d == std::wstring::npos ? std::wstring::npos : d - a));
        if (d == std::wstring::npos) break;
        a = d + 1;
    }
    if (part.size() != 2 && part.size() != 3) return false;
    u64 v[3] = {0, 0, 0};
    for (size_t i = 0; i < part.size(); i++) {
        const std::wstring& p = part[i];
        if (p.empty() || p.size() > 16) return false;
        for (wchar_t c : p) {
            int d = (c >= L'0' && c <= L'9') ? c - L'0' : (c >= L'a' && c <= L'f') ? c - L'a' + 10 : (c >= L'A' && c <= L'F') ? c - L'A' + 10 : -1;
            if (d < 0) return false;
            v[i] = v[i] << 4 | (u64)d;
        }
    }
    if (part.back().size() != 8) return false;  // bits: %08x
    u64 tex0 = v[0], clut = part.size() == 3 ? v[1] : 0;
    u32 bits = (u32)(part.size() == 3 ? v[2] : v[1]);
    bits &= ~(1u << 14);  // was TCC in older PCSX2 versions (packs still carry it), ignored like PCSX2 does
    key = pcsx2_key(tex0, clut, bits);
    return true;
}

static bool is_png(const wchar_t* name) {
    size_t n = wcslen(name);
    return n > 4 && _wcsicmp(name + n - 4, L".png") == 0;
}
static bool is_dds(const wchar_t* name) {
    size_t n = wcslen(name);
    return n > 4 && _wcsicmp(name + n - 4, L".dds") == 0;
}

// DDS (PCSX2 packs): BC1/BC2/BC3/BC7 stay compressed (the GPU decodes them), 32-bit RGB(A) is
// converted; only the top level is used. Alpha as in PCSX2: GS scale, no alpha = 0x80.
static bool load_dds(const std::wstring& path, Image& img) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    std::vector<u8> d;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n > 148) {
        d.resize((size_t)n);
        if (fread(d.data(), 1, d.size(), f) != d.size()) d.clear();
    }
    fclose(f);
    if (d.size() < 128 || memcmp(d.data(), "DDS ", 4) != 0) return false;
    auto u32at = [&](size_t o) { u32 v; memcpy(&v, d.data() + o, 4); return v; };
    u32 h = u32at(12), w = u32at(16), pf_flags = u32at(80), fourcc = u32at(84), rgb_bits = u32at(88);
    u32 rm = u32at(92), gm = u32at(96), bm = u32at(100), am = u32at(104);
    if (w == 0 || h == 0 || w > 8192 || h > 8192) return false;
    size_t off = 128;
    u32 fmt = 0, bb = 16;
    if (pf_flags & 4) {  // DDPF_FOURCC
        if (fourcc == MAKEFOURCC('D', 'X', '1', '0')) {
            if (d.size() < 148) return false;
            u32 dx = u32at(128);
            off = 148;
            switch (dx) {
            case 71: case 72: fmt = 71; bb = 8; break;   // BC1
            case 74: case 75: fmt = 74; break;           // BC2
            case 77: case 78: fmt = 77; break;           // BC3
            case 98: case 99: fmt = 98; break;           // BC7
            case 28: case 29: fmt = 0; rgb_bits = 32; rm = 0xFF; gm = 0xFF00; bm = 0xFF0000; am = 0xFF000000u; pf_flags = 0x41; break;
            case 87: case 91: fmt = 0; rgb_bits = 32; rm = 0xFF0000; gm = 0xFF00; bm = 0xFF; am = 0xFF000000u; pf_flags = 0x41; break;
            default: return false;
            }
        } else if (fourcc == MAKEFOURCC('D', 'X', 'T', '1')) { fmt = 71; bb = 8; }
        else if (fourcc == MAKEFOURCC('D', 'X', 'T', '3')) fmt = 74;
        else if (fourcc == MAKEFOURCC('D', 'X', 'T', '5')) fmt = 77;
        else return false;
    }
    img.w = (int)w;
    img.h = (int)h;
    if (fmt) {
        size_t bytes = (size_t)((w + 3) / 4) * ((h + 3) / 4) * bb;
        if (d.size() < off + bytes) return false;
        img.dxgi = fmt;
        img.blocks.assign(d.begin() + off, d.begin() + off + bytes);
        return true;
    }
    if (!(pf_flags & 0x40) || rgb_bits != 32) return false;  // DDPF_RGB, 32 bit only
    if (d.size() < off + (size_t)w * h * 4) return false;
    auto shift = [](u32 m) { int s = 0; if (!m) return 0; while (!(m & 1)) { m >>= 1; s++; } return s; };
    int rs = shift(rm), gs_ = shift(gm), bs = shift(bm), as = shift(am);
    bool alpha = (pf_flags & 1) && am;
    img.px.resize((size_t)w * h);
    const u8* p = d.data() + off;
    for (size_t i = 0; i < img.px.size(); i++) {
        u32 v;
        memcpy(&v, p + i * 4, 4);
        u32 r = (v & rm) >> rs, g = (v & gm) >> gs_, b = (v & bm) >> bs, a = alpha ? (v & am) >> as : 0x80;
        img.px[i] = (r & 255) | (g & 255) << 8 | (b & 255) << 16 | (a & 255) << 24;
    }
    return true;
}

static void scan(const std::wstring& dir, int depth, bool replacements) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
            log_write(LOG_MAIN, "texrep: cannot scan %s (Win32 error %lu)", path_utf8(dir).c_str(), error);
        return;
    }
    do {
        if (fd.cFileName[0] == L'.') continue;
        std::wstring path = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth < 8) scan(path, depth + 1, replacements);
            continue;
        }
        u64 key;
        bool dds = is_dds(fd.cFileName);
        if (!is_png(fd.cFileName) && !dds) continue;
        if (replacements && parse_pcsx2(fd.cFileName, key)) {
            if (g_files.emplace(key, path).second) g_px2.insert(key);
            continue;
        }
        if (dds || !parse_key(fd.cFileName, key)) continue;
        if (replacements) g_files.emplace(key, path);
        else g_dumped.insert(key);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// alpha: GS 0..128 <-> PNG 0..255
static inline u32 a_to_png(u32 a) { return a >= 128 ? 255 : (a * 255 + 64) / 128; }
static inline u32 a_from_png(u32 a) { return (a * 128 + 127) / 255; }

static thread_local IWICImagingFactory* g_wic = nullptr;  // per worker thread
static std::mutex g_index_mu;

static bool load_png(const std::wstring& path, Image& img, bool gs_alpha) {
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    bool ok = false;
    if (SUCCEEDED(g_wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(g_wic->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) {
        UINT w = 0, h = 0;
        conv->GetSize(&w, &h);
        if (w > 0 && h > 0 && w <= 8192 && h <= 8192) {
            img.w = (int)w;
            img.h = (int)h;
            img.px.resize((size_t)w * h);
            if (SUCCEEDED(conv->CopyPixels(nullptr, w * 4, w * h * 4, (BYTE*)img.px.data()))) {
                if (!gs_alpha) {
                    for (u32& p : img.px) p = (p & 0xFFFFFF) | a_from_png(p >> 24) << 24;
                } else {
                    // PCSX2 packs keep the GS alpha (0x80 = opaque) in the PNG; images without alpha are opaque
                    bool has_alpha = true;
                    WICPixelFormatGUID pf;
                    IWICComponentInfo* ci = nullptr;
                    IWICPixelFormatInfo2* pi = nullptr;
                    if (SUCCEEDED(frame->GetPixelFormat(&pf)) && SUCCEEDED(g_wic->CreateComponentInfo(pf, &ci)) &&
                        SUCCEEDED(ci->QueryInterface(IID_PPV_ARGS(&pi)))) {
                        BOOL t = TRUE;
                        if (SUCCEEDED(pi->SupportsTransparency(&t))) has_alpha = t != FALSE;
                    }
                    if (pi) pi->Release();
                    if (ci) ci->Release();
                    if (!has_alpha)
                        for (u32& p : img.px) p = (p & 0xFFFFFF) | 0x80000000u;
                }
                ok = true;
            }
        }
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    return ok;
}

static bool save_png(const std::wstring& path, int w, int h, const std::vector<u32>& px) {
    std::vector<u32> bgra(px.size());
    for (size_t i = 0; i < px.size(); i++) {
        u32 p = px[i];
        bgra[i] = (p & 0xFF) << 16 | (p & 0xFF00) | ((p >> 16) & 0xFF) | a_to_png(p >> 24) << 24;
    }
    std::wstring tmp = path + L".tmp";
    IWICStream* st = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    bool ok = false;
    if (SUCCEEDED(g_wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(tmp.c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(g_wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->SetSize(w, h))) {
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
        if (SUCCEEDED(fr->SetPixelFormat(&fmt)) && IsEqualGUID(fmt, GUID_WICPixelFormat32bppBGRA) &&
            SUCCEEDED(fr->WritePixels(h, w * 4, w * h * 4, (BYTE*)bgra.data())) && SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit()))
            ok = true;
    }
    if (fr) fr->Release();
    if (enc) enc->Release();
    if (st) st->Release();
    if (ok) ok = MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
    else DeleteFileW(tmp.c_str());
    return ok;
}

static void worker() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_wic)))) {
        log_write(LOG_GS, "texrep: WIC unavailable, no texture dumps or replacements");
        g_wic = nullptr;
    }
    static FILE* index = nullptr;
    for (;;) {
        Job j;
        {
            std::unique_lock<std::mutex> lk(g_mu);
            g_cv.wait(lk, [] { return !g_jobs.empty(); });
            j = std::move(g_jobs.front());
            g_jobs.pop_front();
        }
        if (!g_wic) continue;
        if (j.load) {
            Image img;
            auto it = g_files.find(j.key);
            bool ok = false;
            if (it != g_files.end()) ok = is_dds(it->second.c_str()) ? load_dds(it->second, img) : load_png(it->second, img, g_px2.count(j.key) != 0);
            if (!ok) {
                log_write(LOG_GS, "texrep: cannot read replacement %016llx", (unsigned long long)j.key);
                img.w = img.h = 0;
            }
            std::lock_guard<std::mutex> lk(g_mu);
            g_ready[j.key] = std::move(img);
        } else {
            wchar_t name[32];
            swprintf(name, 32, L"\\%016llx.png", (unsigned long long)j.key);
            if (!j.raw.empty()) {
                wchar_t bn[32];
                swprintf(bn, 32, L"\\%016llx.bin", (unsigned long long)j.key);
                if (FILE* f = _wfopen((g_dump_dir + bn).c_str(), L"wb")) {
                    fwrite(j.raw.data(), 1, j.raw.size(), f);
                    fclose(f);
                }
            }
            if (save_png(g_dump_dir + name, j.w, j.h, j.px)) {
                std::lock_guard<std::mutex> lk(g_index_mu);
                if (!index) index = _wfopen((g_dump_dir + L"\\index.txt").c_str(), L"a");
                if (index) {
                    fprintf(index, "%016llx %dx%d %s\n", (unsigned long long)j.key, j.w, j.h, j.info.c_str());
                    fflush(index);
                }
            }
        }
    }
}

void init(bool dump) {
    const std::wstring dir = image_exe_dir();
    if (dir.empty()) return;
    g_rep_dir = dir + L"\\textures";
    g_dump_dir = dir + L"\\texdump";
    g_dump = dump;
    // translated labels (lang\<code>_tex) win over the HD textures; English keeps the originals.
    // lang\all_tex: the port's own images for every language (the title screen's "Open Skies"); like
    // the translated ones they win over the HD textures and stay when those are switched off.
    const std::string lang = platform::config().language;
    if (lang != "en") scan(dir + L"\\lang\\" + std::wstring(lang.begin(), lang.end()) + L"_tex", 0, true);
    scan(dir + L"\\lang\\all_tex", 0, true);  // emplace keeps a translated image
    for (auto& [k, f] : g_files) g_lang.insert(k);
    scan(g_rep_dir, 0, true);  // emplace keeps the translated images
    if (dump) {
        CreateDirectoryW(g_dump_dir.c_str(), nullptr);
        scan(g_dump_dir, 0, false);
    }
    for (auto& [k, f] : g_files) g_dumped.insert(k);
    if (!g_files.empty() || dump) {
        // PNG decoding is the slow part of a scene change: a few threads
        int n = (int)std::thread::hardware_concurrency() / 2;
        n = n < 2 ? 2 : (n > 8 ? 8 : n);
        for (int i = 0; i < n; i++) std::thread(worker).detach();
    }
    log_write(LOG_MAIN, "HD textures: %zu replacement images (%zu translated, %zu PCSX2 names)%s", g_files.size(), g_lang.size(),
              g_px2.size(), dump ? ", dumping new textures to texdump" : "");
}

bool have_pack() { return !g_files.empty(); }
bool has(u64 key) { return g_files.count(key) != 0; }
bool have_pcsx2() { return !g_px2.empty(); }
bool translated(u64 key) { return g_lang.count(key) != 0; }
bool dumping() { return g_dump; }

State lookup(u64 key, const Image** img) {
    if (g_files.find(key) == g_files.end()) return NONE;
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_ready.find(key);
    if (it != g_ready.end()) {
        if (it->second.w == 0) return NONE;  // unreadable file
        *img = &it->second;
        return READY;
    }
    if (g_requested.insert(key).second) {
        g_jobs.push_back(Job{true, key, 0, 0, {}, {}, {}});
        g_cv.notify_one();
    }
    return LOADING;
}

void release(u64 key) {
    // forget a loaded image (unreadable files stay marked): a later lookup reads the file again
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_ready.find(key);
    if (it != g_ready.end() && it->second.w != 0) {
        g_ready.erase(it);
        g_requested.erase(key);
    }
}

bool dumped(u64 key) { return g_dumped.count(key) != 0; }

void dump(u64 key, int w, int h, std::vector<u32>&& px, const std::string& info, std::vector<u8>&& raw) {
    if (!g_dump || !g_dumped.insert(key).second) return;
    std::lock_guard<std::mutex> lk(g_mu);
    g_jobs.push_back(Job{false, key, w, h, std::move(px), info, std::move(raw)});
    g_cv.notify_one();
}

}  // namespace texrep
}  // namespace gs
