// GPU renderer: the GS pixel pipeline in a pixel shader on rasterizer ordered views (Direct3D 11.3),
// at an integer multiple S of the native resolution.
//
// Memory model (in the spirit of a hardware GS renderer with a texture cache):
//  - shadow: a CPU copy of the 4MB local memory, current for host->local uploads, CLUT loads and
//    texture decoding
//  - surfaces: frame and z buffers as R32_UINT textures at S x S resolution holding raw GS pixel
//    values (32-bit color words, 16-bit color, z). The draw shader performs texturing, texture
//    function, fog, alpha test, destination alpha test, depth test, blending, dithering, masking
//    and format conversion like the software rasterizer, with per-pixel ordered read-modify-write
//  - per 256-byte block: the surface holding the newest data (or the shadow copy) and whether
//    the shadow copy is current. Before a surface is drawn to or sampled, its stale blocks are
//    refreshed from the shadow copy (reading back the owning surface first if needed). Textures
//    come from a surface when the memory was drawn in the same layout, otherwise they are
//    decoded from the shadow copy (cached until the memory changes).
// Commands arrive in queue order on the renderer thread (gs_draw.cpp); the software rasterizer
// keeps running in parallel and still serves local->host readbacks.
#include "gs_gpu.h"
#include "gs_drawstate.h"
#include "gs_gpu_shaders.h"
#include "gs_texrep.h"
#include "../platform/platform.h"
#include "../ee/kernel.h"
#include <d3d11_3.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <map>
#include <cstdio>

namespace gs {
namespace gpu {

static bool g_enabled = false;
static int S = 1;
static ID3D11Device* dev = nullptr;
static ID3D11DeviceContext* ctx = nullptr;
static u32* shadow = nullptr;
static bool g_texrep_on = false;   // HD textures: dumping, or a texture pack exists
double g_hud_log_at = 0;
bool g_hd_ab = false;              // --hd-ab: screenshot pairs with HD textures on/off
static int g_last_ow = 0, g_last_oh = 0;  // size of the last presented picture (re-present)
bool g_sharpen_ab = false;         // --sharpen-ab: window screenshot pairs with sharpening on/off
static size_t REP_BUDGET = (size_t)1536 << 20;  // video memory for HD textures (set from the adapter in init)

template <class T> static void release(T*& p) { if (p) { p->Release(); p = nullptr; } }
static void unbind_draw();
static void init_uav_overlap();

// ---------------------------------------------------------------------------
// Layouts
// ---------------------------------------------------------------------------
enum Layout { L_C32, L_C16, L_C16S, L_Z32, L_Z16, L_Z16S, L_NONE };
static Layout layout_of(u32 psm) {
    switch (psm) {
    case PSMCT32: case PSMCT24: case PSMT8H: case PSMT4HL: case PSMT4HH: return L_C32;
    case PSMCT16: return L_C16;
    case PSMCT16S: return L_C16S;
    case PSMZ32: case PSMZ24: return L_Z32;
    case PSMZ16: return L_Z16;
    case PSMZ16S: return L_Z16S;
    }
    return L_NONE;
}
static inline bool is16(Layout l) { return l == L_C16 || l == L_C16S || l == L_Z16 || l == L_Z16S; }
static int psm_family(u32 psm) {
    switch (psm) {
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMT8: return 8;
    case PSMT4: return 4;
    }
    return 32;
}
static inline u32 raw_addr(Layout l, int x, int y, u32 bp, u32 bw) {
    switch (l) {
    case L_C32: return addr32(x, y, bp, bw);
    case L_Z32: return addr32z(x, y, bp, bw);
    case L_C16: return addr16(x, y, bp, bw);
    case L_C16S: return addr16s(x, y, bp, bw);
    case L_Z16: return addr16z(x, y, bp, bw);
    default: return addr16sz(x, y, bp, bw);
    }
}
static inline u32 raw_block(Layout l, int x, int y, u32 bp, u32 bw) {
    u32 a = raw_addr(l, x, y, bp, bw);
    return (is16(l) ? (a >> 7) : (a >> 6)) & 16383;
}
static inline u32 shadow_read_raw(Layout l, int x, int y, u32 bp, u32 bw) {
    u32 a = raw_addr(l, x, y, bp, bw);
    return is16(l) ? ((const u16*)shadow)[a] : shadow[a];
}
static inline void shadow_write_raw(Layout l, int x, int y, u32 bp, u32 bw, u32 v) {
    u32 a = raw_addr(l, x, y, bp, bw);
    if (is16(l)) ((u16*)shadow)[a] = (u16)v;
    else shadow[a] = v;
}
// block geometry of any pixel format (for uploads and textures)
static void psm_block_dims(u32 psm, int& bw, int& bh) {
    switch (psm) {
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: bw = 16; bh = 8; break;
    case PSMT8: bw = 16; bh = 16; break;
    case PSMT4: bw = 32; bh = 16; break;
    default: bw = 8; bh = 8; break;
    }
}
static u32 psm_block(u32 psm, int x, int y, u32 bp, u32 bw) {
    switch (psm) {
    case PSMCT16: return (addr16(x, y, bp, bw) >> 7) & 16383;
    case PSMCT16S: return (addr16s(x, y, bp, bw) >> 7) & 16383;
    case PSMZ16: return (addr16z(x, y, bp, bw) >> 7) & 16383;
    case PSMZ16S: return (addr16sz(x, y, bp, bw) >> 7) & 16383;
    case PSMT8: return (addr8(x, y, bp, bw) >> 8) & 16383;
    case PSMT4: return (addr4(x, y, bp, bw) >> 9) & 16383;
    case PSMZ32: case PSMZ24: return (addr32z(x, y, bp, bw) >> 6) & 16383;
    default: return (addr32(x, y, bp, bw) >> 6) & 16383;
    }
}
// blocks of the rectangle [x0, x1) x [y0, y1) in format psm; full: whether the block lies completely inside
template <class F>
static void for_rect_blocks(u32 psm, u32 bp, u32 bw, int x0, int y0, int x1, int y1, F f) {
    int cw, ch;
    psm_block_dims(psm, cw, ch);
    x0 = std::max(0, x0); y0 = std::max(0, y0);
    x1 = std::min(2048, x1); y1 = std::min(2048, y1);
    for (int y = y0 & ~(ch - 1); y < y1; y += ch)
        for (int x = x0 & ~(cw - 1); x < x1; x += cw) {
            bool full = x >= x0 && y >= y0 && x + cw <= x1 && y + ch <= y1;
            f(psm_block(psm, x, y, bp, bw), full);
        }
}

// ---------------------------------------------------------------------------
// Per-block state
// ---------------------------------------------------------------------------
static s16 g_owner[16384];     // surface with the newest data, -1: the shadow copy
static u8 g_shadow_ok[16384];  // shadow copy holds the newest data
static u64 g_stamp[16384];     // last write (texture cache validation)
static u64 g_stamp_next = 1;
// per 8KB page (32 blocks): blocks whose shadow copy is stale, and the newest write stamp
static u16 g_page_stale[512];
static u64 g_page_stamp[512];
static inline void set_shadow_ok(u32 b, bool ok) {
    if (g_shadow_ok[b] == (u8)ok) return;
    g_shadow_ok[b] = ok;
    if (ok) g_page_stale[b >> 5]--;
    else g_page_stale[b >> 5]++;
}
static inline void stamp_block(u32 b) {
    g_stamp[b] = g_stamp_next++;
    g_page_stamp[b >> 5] = g_stamp[b];
}

// statistics
static u64 st_draws, st_batches, st_prims, st_refresh_cells, st_readback_cells, st_readbacks, st_tex_decodes, st_tex_hits,
    st_stale_texels, st_self, st_surfaces;

// ---------------------------------------------------------------------------
// Surfaces
// ---------------------------------------------------------------------------
struct Surface {
    int id = -1;
    u32 bp = 0, bw = 0;
    Layout lay = L_C32;
    int w = 0, h = 0;      // native size
    int cbw = 8, cbh = 8;  // cell (block) size in pixels
    int cw = 0, ch = 0;    // cells per row / column
    ID3D11Texture2D* tex = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    std::vector<u16> cell_block;   // block of each cell
    std::vector<u8> dirty;         // cell content stale
    std::vector<int> block_cell;   // block -> cell (-1: not part of this surface)
    int ndirty = 0;
    u64 last_use = 0;
};
static std::vector<Surface*> g_surf;  // index = id; nullptr for free ids
static u64 g_frame = 0;

static Surface* surf_by_id(int id) { return (id >= 0 && id < (int)g_surf.size()) ? g_surf[id] : nullptr; }

static bool create_tex(Surface* s) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = s->w * S;
    td.Height = s->h * S;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32_UINT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &s->tex))) return false;
    dev->CreateUnorderedAccessView(s->tex, nullptr, &s->uav);
    dev->CreateShaderResourceView(s->tex, nullptr, &s->srv);
    return true;
}

static void build_cells(Surface* s) {
    int ph = is16(s->lay) ? 64 : 32;
    s->cbw = is16(s->lay) ? 16 : 8;
    s->cbh = 8;
    s->h = (s->h + ph - 1) / ph * ph;
    s->cw = s->w / s->cbw;
    s->ch = s->h / s->cbh;
    s->cell_block.assign((size_t)s->cw * s->ch, 0);
    s->block_cell.assign(16384, -1);
    for (int cy = 0; cy < s->ch; cy++)
        for (int cx = 0; cx < s->cw; cx++) {
            u32 b = raw_block(s->lay, cx * s->cbw, cy * s->cbh, s->bp, s->bw);
            int ci = cy * s->cw + cx;
            s->cell_block[ci] = (u16)b;
            if (s->block_cell[b] < 0) s->block_cell[b] = ci;
        }
}

static Surface* create_surface(u32 bp, u32 bw, Layout lay, int h) {
    Surface* s = new Surface;
    s->bp = bp;
    s->bw = std::max<u32>(bw, 1);
    s->lay = lay;
    s->w = (int)s->bw * 64;
    s->h = std::min(std::max(h, 32), 2048);
    build_cells(s);
    if (!create_tex(s)) {
        delete s;
        return nullptr;
    }
    s->dirty.assign(s->cell_block.size(), 1);
    s->ndirty = (int)s->dirty.size();
    int id = -1;
    for (int i = 0; i < (int)g_surf.size(); i++)
        if (!g_surf[i]) { id = i; break; }
    if (id < 0) { id = (int)g_surf.size(); g_surf.push_back(nullptr); }
    s->id = id;
    g_surf[id] = s;
    st_surfaces++;
    log_write(LOG_GS, "gpu: surface %d %05x/%u layout %d %dx%d (x%d)", id, bp, s->bw, (int)lay, s->w, s->h, S);
    return s;
}

static void grow_surface(Surface* s, int h) {
    h = std::min(h, 2048);
    if (h <= s->h) return;
    ID3D11Texture2D* old = s->tex;
    ID3D11UnorderedAccessView* olduav = s->uav;
    ID3D11ShaderResourceView* oldsrv = s->srv;
    int oldh = s->h;
    std::vector<u8> olddirty = s->dirty;
    s->tex = nullptr; s->uav = nullptr; s->srv = nullptr;
    s->h = h;
    build_cells(s);
    create_tex(s);
    unbind_draw();
    D3D11_BOX box{0, 0, 0, (UINT)(s->w * S), (UINT)(oldh * S), 1};
    ctx->CopySubresourceRegion(s->tex, 0, 0, 0, 0, old, 0, &box);
    s->dirty.assign(s->cell_block.size(), 1);
    for (size_t i = 0; i < olddirty.size() && i < s->dirty.size(); i++) s->dirty[i] = olddirty[i];
    s->ndirty = 0;
    for (u8 d : s->dirty) s->ndirty += d;
    release(old); release(olduav); release(oldsrv);
}

// ---------------------------------------------------------------------------
// Pipeline objects
// ---------------------------------------------------------------------------
static ID3D11VertexShader* g_vs;
static ID3D11PixelShader* g_ps;
static ID3D11InputLayout* g_il;
static ID3D11ComputeShader* g_cs_up;
static ID3D11ComputeShader* g_cs_down;
static ID3D11VertexShader* g_vs_full;
static ID3D11PixelShader* g_ps_merge;
static ID3D11Buffer* g_cb;       // draw constants
static ID3D11Buffer* g_cbu;      // util constants
static ID3D11Buffer* g_cbp;      // present constants
static ID3D11Buffer* g_vb;
static const UINT VB_BYTES = 16 << 20;
static ID3D11RasterizerState* g_rs;
static ID3D11RasterizerState* g_rs_noscissor;
static ID3D11Buffer* g_clut_buf;
static ID3D11SamplerState* g_hd_samp[4];     // HD textures: u wrap/clamp x v wrap/clamp, anisotropic
static ID3D11ShaderResourceView* g_clut_srv;
static ID3D11Texture2D* g_native;           // native-resolution scratch (refresh source / readback target)
static ID3D11ShaderResourceView* g_native_srv;
static ID3D11UnorderedAccessView* g_native_uav;
static ID3D11Texture2D* g_staging;          // CPU readback of g_native
static ID3D11Texture2D* g_dummy_tex;        // bound when a slot is unused
static ID3D11UnorderedAccessView* g_dummy_uav;
static ID3D11ShaderResourceView* g_dummy_srv;
static ID3D11Texture2D* g_out;              // display composition
static ID3D11RenderTargetView* g_out_rtv;
static ID3D11ShaderResourceView* g_out_srv;
static int g_out_w = 0, g_out_h = 0, g_out_mips = 1;
static ID3D11Texture2D* g_out_staging;
static ID3D11Texture2D* g_snap_tex;         // copy of a surface sampled while drawn to
static ID3D11ShaderResourceView* g_snap_srv;
static int g_snap_w = 0, g_snap_h = 0;
// GR3_MENU_HQ_V02 BEGIN capture state
static ID3D11Texture2D* mhq_tex = nullptr;
static ID3D11ShaderResourceView* mhq_srv = nullptr;
static int mhq_scale = 0, mhq_phase = 0;
static u32 mhq_base = ~0u;
static u64 mhq_frame = 0, mhq_upload_frame = ~0ull;
static bool mhq_verified = false;
static u32 mhq_rgb[64 * 56]{};
static unsigned mhq_logs = 0;
static void mhq_reset() {
    mhq_phase = 0; mhq_verified = false; mhq_upload_frame = ~0ull;
}
static void mhq_release() {
    release(mhq_srv); release(mhq_tex); mhq_scale = 0; mhq_reset();
}
// GR3_MENU_HQ_V02 END capture state

// Compiled shaders are cached next to the executable (shadercache/), keyed by source and entry point.
static bool compile(const char* src, const char* entry, const char* target, ID3DBlob** out) {
    u64 h = 1469598103934665603ull;
    for (const char* p : {src, entry, target})
        for (; *p; p++) h = (h ^ (u8)*p) * 1099511628211ull;
    std::string dir = exe_dir() + "/shadercache";
    char name[64];
    snprintf(name, sizeof(name), "/%016llx.bin", (unsigned long long)h);
    std::string path = dir + name;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        bool ok = false;
        if (n > 0 && SUCCEEDED(D3DCreateBlob((SIZE_T)n, out))) ok = fread((*out)->GetBufferPointer(), 1, (size_t)n, f) == (size_t)n;
        fclose(f);
        if (ok) return true;
        release(*out);
    }
    ID3DBlob* err = nullptr;
    HRESULT hr = D3DCompile(src, strlen(src), entry, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out, &err);
    if (FAILED(hr)) {
        log_write(LOG_GS, "gpu: shader %s failed: %s", entry, err ? (const char*)err->GetBufferPointer() : "?");
        release(err);
        return false;
    }
    release(err);
    CreateDirectoryA(dir.c_str(), nullptr);
    if (FILE* f = fopen(path.c_str(), "wb")) {
        fwrite((*out)->GetBufferPointer(), 1, (*out)->GetBufferSize(), f);
        fclose(f);
    }
    return true;
}

static void make_tex2d(int w, int h, DXGI_FORMAT f, UINT bind, D3D11_USAGE usage, UINT cpu, ID3D11Texture2D** t, int mips = 1,
                       UINT misc = 0) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = mips;
    td.ArraySize = 1;
    td.Format = f;
    td.SampleDesc.Count = 1;
    td.Usage = usage;
    td.BindFlags = bind;
    td.CPUAccessFlags = cpu;
    td.MiscFlags = misc;
    dev->CreateTexture2D(&td, nullptr, t);
}

static ID3D11Buffer* make_cb(UINT bytes) {
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = (bytes + 15) & ~15u;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer* b = nullptr;
    dev->CreateBuffer(&bd, nullptr, &b);
    return b;
}
static void write_cb(ID3D11Buffer* b, const void* data, size_t n) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, data, n);
        ctx->Unmap(b, 0);
    }
}

bool init(int scale) {
    dev = platform::d3d_device();
    ctx = platform::d3d_context();
    if (!dev || !ctx) return false;
    D3D11_FEATURE_DATA_D3D11_OPTIONS2 o2{};
    if (FAILED(dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &o2, sizeof(o2))) || !o2.ROVsSupported) {
        log_write(LOG_GS, "gpu: rasterizer ordered views not supported, using the software renderer");
        return false;
    }
    init_uav_overlap();
    if (scale <= 0) {
        // automatic: native height 448 times S should cover the window height
        int wh = platform::config().window_height;
        if (GetSystemMetrics(SM_CYSCREEN) > 0) wh = std::max(wh, (int)GetSystemMetrics(SM_CYSCREEN));
        // One internal line per screen line or more. No supersampling: the rasterizer-ordered views
        // make every extra pixel expensive (x7 for a 1440p screen dropped the flight scene and battles
        // to 42-55 fps even on an RTX 5070, x4 holds 60).
        int target = wh;
        scale = std::max(1, std::min(8, (target + 447) / 448));
        // integrated graphics (little dedicated memory): at most x2
        IDXGIDevice* dd = nullptr;
        IDXGIAdapter* ad = nullptr;
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dd)) && SUCCEEDED(dd->GetAdapter(&ad)) &&
            SUCCEEDED(ad->GetDesc(&desc)) && desc.DedicatedVideoMemory < ((size_t)1 << 30))
            scale = std::min(scale, 2);
        if (ad) ad->Release();
        if (dd) dd->Release();
        // Steam Deck: its graphics chip held 13-30 fps at x3 (a player's log), x2 fills its 800 lines
        if (platform::is_steam_deck()) scale = std::min(scale, 2);
    }
    mhq_release(); // GR3_MENU_HQ_V02
    S = std::max(1, std::min(8, scale));
    ID3DBlob *vsb = nullptr, *psb = nullptr, *cs1 = nullptr, *cs2 = nullptr, *vsf = nullptr, *psm = nullptr;
    if (!compile(DRAW_HLSL, "vs_main", "vs_5_0", &vsb) || !compile(DRAW_HLSL, "ps_main", "ps_5_0", &psb) ||
        !compile(UTIL_HLSL, "cs_upscale", "cs_5_0", &cs1) || !compile(UTIL_HLSL, "cs_downsample", "cs_5_0", &cs2) ||
        !compile(PRESENT_HLSL, "vs_full", "vs_5_0", &vsf) || !compile(PRESENT_HLSL, "ps_merge", "ps_5_0", &psm))
        return false;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g_vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g_ps);
    dev->CreateComputeShader(cs1->GetBufferPointer(), cs1->GetBufferSize(), nullptr, &g_cs_up);
    dev->CreateComputeShader(cs2->GetBufferPointer(), cs2->GetBufferSize(), nullptr, &g_cs_down);
    dev->CreateVertexShader(vsf->GetBufferPointer(), vsf->GetBufferSize(), nullptr, &g_vs_full);
    dev->CreatePixelShader(psm->GetBufferPointer(), psm->GetBufferSize(), nullptr, &g_ps_merge);
    D3D11_INPUT_ELEMENT_DESC il[] = {
        {"POS", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"ZV", 0, DXGI_FORMAT_R32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COL", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"STQ", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"FOG", 0, DXGI_FORMAT_R32_FLOAT, 0, 40, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"FCOL", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 44, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"STATE", 0, DXGI_FORMAT_R32G32_UINT, 0, 60, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(dev->CreateInputLayout(il, 7, vsb->GetBufferPointer(), vsb->GetBufferSize(), &g_il))) return false;
    release(vsb); release(psb); release(cs1); release(cs2); release(vsf); release(psm);

    g_cb = make_cb(512);
    g_cbu = make_cb(32);
    g_cbp = make_cb(64);
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = VB_BYTES;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    dev->CreateBuffer(&bd, nullptr, &g_vb);
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;
    rd.ScissorEnable = TRUE;
    dev->CreateRasterizerState(&rd, &g_rs);
    rd.ScissorEnable = FALSE;
    dev->CreateRasterizerState(&rd, &g_rs_noscissor);
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = 512 * 4;
    cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    dev->CreateBuffer(&cb, nullptr, &g_clut_buf);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R32_UINT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0;
    sd.Buffer.NumElements = 512;
    dev->CreateShaderResourceView(g_clut_buf, &sd, &g_clut_srv);
    for (int i = 0; i < 4; i++) {
        D3D11_SAMPLER_DESC smp{};
        smp.Filter = D3D11_FILTER_ANISOTROPIC;
        smp.MaxAnisotropy = 16;
        smp.AddressU = (i & 2) ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_WRAP;
        smp.AddressV = (i & 1) ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_WRAP;
        smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        smp.MipLODBias = platform::config().hd_lod_bias;
        smp.MaxLOD = D3D11_FLOAT32_MAX;
        smp.ComparisonFunc = D3D11_COMPARISON_NEVER;
        dev->CreateSamplerState(&smp, &g_hd_samp[i]);
    }
    make_tex2d(2048, 2048, DXGI_FORMAT_R32_UINT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 0, &g_native);
    dev->CreateShaderResourceView(g_native, nullptr, &g_native_srv);
    dev->CreateUnorderedAccessView(g_native, nullptr, &g_native_uav);
    make_tex2d(2048, 2048, DXGI_FORMAT_R32_UINT, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, &g_staging);
    make_tex2d(1, 1, DXGI_FORMAT_R32_UINT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 0, &g_dummy_tex);
    dev->CreateUnorderedAccessView(g_dummy_tex, nullptr, &g_dummy_uav);
    dev->CreateShaderResourceView(g_dummy_tex, nullptr, &g_dummy_srv);
    shadow = new u32[1024 * 1024]();
    {
        static const u32 zero[512] = {};
        ctx->UpdateSubresource(g_clut_buf, 0, nullptr, zero, 0, 0);
    }
    for (int i = 0; i < 16384; i++) { g_owner[i] = -1; g_shadow_ok[i] = 1; }
    texrep::init(platform::config().texture_dump);
    {
        // a third of the dedicated video memory, 1-4 GB
        IDXGIDevice* dd = nullptr;
        IDXGIAdapter* ad = nullptr;
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dd)) && SUCCEEDED(dd->GetAdapter(&ad)) && SUCCEEDED(ad->GetDesc(&desc))) {
            size_t b = desc.DedicatedVideoMemory / 3;
            REP_BUDGET = std::max((size_t)1 << 30, std::min(b, (size_t)4 << 30));
        }
        if (ad) ad->Release();
        if (dd) dd->Release();
        log_write(LOG_GS, "gpu: HD texture budget %zu MB", REP_BUDGET >> 20);
    }
    g_texrep_on = texrep::dumping() || texrep::have_pack();
    g_enabled = true;
    log_write(LOG_GS, "gpu: renderer active, internal resolution x%d", S);
    return true;
}

bool enabled() { return g_enabled; }
int scale() { return S; }

// ---------------------------------------------------------------------------
// Bound draw state (avoids redundant device context calls between batches)
// ---------------------------------------------------------------------------
static struct Bound {
    bool pipeline = false;
    ID3D11UnorderedAccessView* uav[2] = {nullptr, nullptr};
    ID3D11ShaderResourceView* srv[2] = {nullptr, nullptr};
    ID3D11ShaderResourceView* hd = nullptr;
    float vpw = 0, vph = 0;
    D3D11_RECT sc{-1, -1, -1, -1};
} g_bound;
static UINT g_vb_pos = 0;

// NVIDIA: D3D11 drivers wait for every draw that writes a UAV before starting the next one that
// uses it. The draws only reach the surfaces through rasterizer ordered views, which keep the
// order of overlapping pixels by themselves, so that wait is switched off (NvAPI UAV overlap,
// entry points looked up in the driver's nvapi64.dll) for runs of plain draws. Copies, compute
// passes, presentation and draws that sample a surface switch it back on (unbind_draw / flush).
using NvUavFn = int(__cdecl*)(IUnknown*);
static NvUavFn g_nv_begin = nullptr, g_nv_end = nullptr;
static bool g_overlap = false;
bool g_no_uav_overlap = true;  // default off (no measurable gain); --uav-overlap enables it
static void init_uav_overlap() {
    if (g_no_uav_overlap) return;
    HMODULE m = LoadLibraryW(L"nvapi64.dll");
    if (!m) return;
    using QI = void*(__cdecl*)(unsigned int);
    QI qi = (QI)(void*)GetProcAddress(m, "nvapi_QueryInterface");
    if (!qi) return;
    auto init = (int(__cdecl*)())qi(0x0150E828u);  // NvAPI_Initialize
    auto begin = (NvUavFn)qi(0x65B93CA8u);         // NvAPI_D3D11_BeginUAVOverlap
    auto end = (NvUavFn)qi(0x2216A357u);           // NvAPI_D3D11_EndUAVOverlap
    if (!init || !begin || !end || init() != 0) return;
    g_nv_begin = begin;
    g_nv_end = end;
    log_write(LOG_GS, "gpu: NVIDIA UAV overlap available");
}
static void uav_overlap(bool on) {
    if (on == g_overlap || !g_nv_begin) return;
    if ((on ? g_nv_begin : g_nv_end)(ctx) != 0) {
        g_nv_begin = g_nv_end = nullptr;  // not supported: stay synchronized
        log_write(LOG_GS, "gpu: UAV overlap failed, disabled");
        return;
    }
    g_overlap = on;
}

// release surfaces from the draw bindings before other uses (copies, compute, presentation)
static void unbind_draw() {
    uav_overlap(false);
    if (g_bound.uav[0] || g_bound.uav[1]) {
        ID3D11UnorderedAccessView* nuav[2] = {nullptr, nullptr};
        ctx->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 2, nuav, nullptr);
        g_bound.uav[0] = g_bound.uav[1] = nullptr;
    }
    if (g_bound.srv[0] || g_bound.srv[1]) {
        ID3D11ShaderResourceView* nsrv[2] = {nullptr, nullptr};
        ctx->PSSetShaderResources(0, 2, nsrv);
        g_bound.srv[0] = g_bound.srv[1] = nullptr;
    }
}
// something else changed the pipeline state
static void forget_bound() {
    unbind_draw();
    g_bound.pipeline = false;
    g_bound.vpw = g_bound.vph = 0;
    g_bound.sc = D3D11_RECT{-1, -1, -1, -1};
}

// ---------------------------------------------------------------------------
// Refresh / readback
// ---------------------------------------------------------------------------
static void dispatch_util(ID3D11ComputeShader* cs, ID3D11ShaderResourceView* src, ID3D11UnorderedAccessView* dst, int x0, int y0, int x1,
                          int y1) {
    if (x1 <= x0 || y1 <= y0) return;
    unbind_draw();
    int cbd[8] = {x0, y0, x1, y1, S, 0, 0, 0};
    write_cb(g_cbu, cbd, sizeof(cbd));
    ctx->CSSetShader(cs, nullptr, 0);
    ctx->CSSetConstantBuffers(0, 1, &g_cbu);
    ctx->CSSetShaderResources(0, 1, &src);
    ctx->CSSetUnorderedAccessViews(0, 1, &dst, nullptr);
    ctx->Dispatch((UINT)(x1 - x0 + 7) / 8, (UINT)(y1 - y0 + 7) / 8, 1);
    ID3D11ShaderResourceView* nsrv = nullptr;
    ID3D11UnorderedAccessView* nuav = nullptr;
    ctx->CSSetShaderResources(0, 1, &nsrv);
    ctx->CSSetUnorderedAccessViews(0, 1, &nuav, nullptr);
}

// Copy the given cells of surface o into the shadow copy (native resolution, top-left samples).
static void readback_cells(Surface* o, const std::vector<int>& cells) {
    if (cells.empty()) return;
    unbind_draw();
    int x0 = 1 << 30, y0 = 1 << 30, x1 = 0, y1 = 0;
    for (int ci : cells) {
        int cx = ci % o->cw, cy = ci / o->cw;
        x0 = std::min(x0, cx * o->cbw); y0 = std::min(y0, cy * o->cbh);
        x1 = std::max(x1, (cx + 1) * o->cbw); y1 = std::max(y1, (cy + 1) * o->cbh);
    }
    dispatch_util(g_cs_down, o->srv, g_native_uav, x0, y0, x1, y1);
    D3D11_BOX box{(UINT)x0, (UINT)y0, 0, (UINT)x1, (UINT)y1, 1};
    ctx->CopySubresourceRegion(g_staging, 0, x0, y0, 0, g_native, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(g_staging, 0, D3D11_MAP_READ, 0, &m))) return;
    const u8* base = (const u8*)m.pData;
    for (int ci : cells) {
        int cx = ci % o->cw, cy = ci / o->cw;
        for (int y = cy * o->cbh; y < (cy + 1) * o->cbh; y++) {
            const u32* row = (const u32*)(base + (size_t)y * m.RowPitch);
            for (int x = cx * o->cbw; x < (cx + 1) * o->cbw; x++) shadow_write_raw(o->lay, x, y, o->bp, o->bw, row[x]);
        }
        u32 b = o->cell_block[ci];
        set_shadow_ok(b, true);
    }
    ctx->Unmap(g_staging, 0);
    st_readbacks++;
    st_readback_cells += cells.size();
}

// Make the shadow copy current for these blocks (reading back the owning surfaces).
static const char* g_why = "";
// Blocks among these that were last drawn in the same pixel size as psm (only those keep data a
// partial CPU write or a CLUT load may depend on; memory drawn in another size is being reused).
static std::vector<u32> same_family(const std::vector<u32>& blocks, u32 psm);
static u32 g_display_fbp[2] = {~0u, ~0u};  // the two most recently displayed frame buffers
static void make_shadow_current(const std::vector<u32>& blocks) {
    std::unordered_map<int, std::vector<int>> by_owner;
    for (u32 b : blocks) {
        if (g_shadow_ok[b]) continue;
        Surface* o = surf_by_id(g_owner[b]);
        if (!o || o->block_cell[b] < 0) { set_shadow_ok(b, true); continue; }
        by_owner[o->id].push_back(o->block_cell[b]);
    }
    for (auto& [id, cells] : by_owner) {
        static int nlog = 0;
        if (nlog++ < 60)
            log_write(LOG_GS, "gpu readback (%s): surface %d %05x/%u lay %d, %zu cells, first block %x", g_why, id, g_surf[id]->bp,
                      g_surf[id]->bw, (int)g_surf[id]->lay, cells.size(), g_surf[id]->cell_block[cells[0]]);
        std::sort(cells.begin(), cells.end());
        cells.erase(std::unique(cells.begin(), cells.end()), cells.end());
        readback_cells(g_surf[id], cells);
    }
}

// Bring the stale cells of s inside the native rectangle up to date. skip: cells about to be
// completely overwritten (not refreshed, considered current).
static u64 st_gpu_copy_cells = 0, st_skip_cells = 0;
struct PixRect { int x0, y0, x1, y1; };
// skip: rectangles the caller will overwrite completely; stale cells inside one are not refreshed
static void refresh(Surface* s, int x0, int y0, int x1, int y1, const std::vector<PixRect>* skip = nullptr) {
    if (!s || s->ndirty == 0) return;
    int cx0 = std::max(0, x0 / s->cbw), cx1 = std::min(s->cw, (x1 + s->cbw - 1) / s->cbw);
    int cy0 = std::max(0, y0 / s->cbh), cy1 = std::min(s->ch, (y1 + s->cbh - 1) / s->cbh);
    if (cx1 <= cx0 || cy1 <= cy0) return;
    if (skip && !skip->empty()) {
        for (int cy = cy0; cy < cy1; cy++)
            for (int cx = cx0; cx < cx1; cx++) {
                int ci = cy * s->cw + cx;
                if (!s->dirty[ci]) continue;
                int px = cx * s->cbw, py = cy * s->cbh;
                for (const PixRect& r : *skip)
                    if (px >= r.x0 && py >= r.y0 && px + s->cbw <= r.x1 && py + s->cbh <= r.y1) {
                        s->dirty[ci] = 0;
                        s->ndirty--;
                        st_skip_cells++;
                        break;
                    }
            }
    }
    // Cells whose newest data is in another surface of the same pixel size: blocks keep their
    // internal pixel arrangement in every layout of that size, so the S x S cells are copied on
    // the GPU (runs of consecutive cells merged).
    unbind_draw();
    std::vector<u32> need;
    for (int cy = cy0; cy < cy1; cy++) {
        Surface* ro = nullptr;
        int rsx = 0, rsy = 0, rdx = 0, rn = 0;
        auto emit = [&]() {
            if (!rn) return;
            D3D11_BOX box{(UINT)(rsx * S), (UINT)(rsy * S), 0, (UINT)((rsx + rn * s->cbw) * S), (UINT)((rsy + s->cbh) * S), 1};
            ctx->CopySubresourceRegion(s->tex, 0, rdx * S, cy * s->cbh * S, 0, ro->tex, 0, &box);
            rn = 0;
        };
        for (int cx = cx0; cx < cx1; cx++) {
            int ci = cy * s->cw + cx;
            if (!s->dirty[ci]) { emit(); continue; }
            u32 b = s->cell_block[ci];
            if (g_shadow_ok[b]) { emit(); continue; }
            Surface* o = surf_by_id(g_owner[b]);
            int oc = o ? o->block_cell[b] : -1;
            if (!o || o == s || oc < 0 || is16(o->lay) != is16(s->lay)) {
                emit();
                need.push_back(b);
                continue;
            }
            int sx = (oc % o->cw) * o->cbw, sy = (oc / o->cw) * o->cbh;
            if (rn && ro == o && sy == rsy && sx == rsx + rn * s->cbw) rn++;
            else {
                emit();
                ro = o; rsx = sx; rsy = sy; rdx = cx * s->cbw; rn = 1;
            }
            s->dirty[ci] = 0;
            s->ndirty--;
            st_gpu_copy_cells++;
        }
        emit();
    }
    if (!need.empty()) {
        static char why[96];
        snprintf(why, sizeof(why), "refresh %05x/%u lay %d", s->bp, s->bw, (int)s->lay);
        g_why = why;
        make_shadow_current(need);
    }
    // upload the stale cells row by row (runs of consecutive cells) and upscale them
    static std::vector<u32> buf;
    for (int cy = cy0; cy < cy1; cy++) {
        int cx = cx0;
        while (cx < cx1) {
            if (!s->dirty[cy * s->cw + cx]) { cx++; continue; }
            int run0 = cx;
            while (cx < cx1 && s->dirty[cy * s->cw + cx]) cx++;
            int px0 = run0 * s->cbw, px1 = cx * s->cbw, py0 = cy * s->cbh, py1 = py0 + s->cbh;
            int rw = px1 - px0;
            buf.resize((size_t)rw * s->cbh);
            for (int y = py0; y < py1; y++)
                for (int x = px0; x < px1; x++) buf[(size_t)(y - py0) * rw + (x - px0)] = shadow_read_raw(s->lay, x, y, s->bp, s->bw);
            D3D11_BOX box{(UINT)px0, (UINT)py0, 0, (UINT)px1, (UINT)py1, 1};
            ctx->UpdateSubresource(g_native, 0, &box, buf.data(), rw * 4, 0);
            dispatch_util(g_cs_up, g_native_srv, s->uav, px0 * S, py0 * S, px1 * S, py1 * S);
            for (int c = run0; c < cx; c++) {
                s->dirty[cy * s->cw + c] = 0;
                s->ndirty--;
                st_refresh_cells++;
            }
        }
    }
}

// Ownership after the GPU wrote cells of s.
static void mark_written(Surface* s, const std::vector<u8>& written, int cx0, int cy0, int cx1, int cy1) {
    for (int cy = cy0; cy < cy1; cy++)
        for (int cx = cx0; cx < cx1; cx++) {
            int ci = cy * s->cw + cx;
            if (!written[ci]) continue;
            u32 b = s->cell_block[ci];
            stamp_block(b);
            if (s->dirty[ci]) { s->dirty[ci] = 0; s->ndirty--; }
            if (g_owner[b] == s->id && !g_shadow_ok[b]) continue;  // nobody refreshed from it since
            g_owner[b] = (s16)s->id;
            set_shadow_ok(b, false);
            for (Surface* t : g_surf) {
                if (!t || t == s) continue;
                int tc = t->block_cell[b];
                if (tc >= 0 && !t->dirty[tc]) { t->dirty[tc] = 1; t->ndirty++; }
            }
        }
}

// The CPU (shadow copy) wrote these blocks.
static void mark_cpu_written(u32 b) {
    stamp_block(b);
    g_owner[b] = -1;
    set_shadow_ok(b, true);
    for (Surface* t : g_surf) {
        if (!t) continue;
        int tc = t->block_cell[b];
        if (tc >= 0 && !t->dirty[tc]) { t->dirty[tc] = 1; t->ndirty++; }
    }
}

static std::vector<u32> same_family(const std::vector<u32>& blocks, u32 psm) {
    std::vector<u32> r;
    int fam = psm_family(psm);
    for (u32 b : blocks) {
        if (g_shadow_ok[b]) continue;
        Surface* o = surf_by_id(g_owner[b]);
        if (o && (is16(o->lay) ? 16 : 32) == fam) r.push_back(b);
    }
    return r;
}

static Surface* find_surface(u32 bp, u32 bw, Layout lay) {
    bw = std::max<u32>(bw, 1);
    for (Surface* s : g_surf)
        if (s && s->bp == bp && s->bw == bw && s->lay == lay) return s;
    return nullptr;
}
static Surface* get_surface(u32 bp, u32 bw, Layout lay, int h) {
    Surface* s = find_surface(bp, bw, lay);
    if (!s) s = create_surface(bp, bw, lay, h);
    else if (h > s->h) grow_surface(s, h);
    if (s) s->last_use = g_frame;
    return s;
}

// ---------------------------------------------------------------------------
// Decoded textures (from the shadow copy)
// ---------------------------------------------------------------------------
struct TexEntry {
    u32 tbp, tbw, tpsm, tw, th;
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    std::vector<u16> blocks;   // sorted, unique
    std::vector<u16> pages;    // pages of those blocks
    u64 stamp = 0;
    u64 hash = 0;              // raw memory content when decoded
    bool decoded = false;
    u64 last_use = 0;
    // HD textures (only kept while dumping or with a texture pack)
    std::vector<u8> data;      // decoded texels (indices or colors)
    u64 data_hash = 0;
    u64 rep_inputs = ~0ull;    // palette/texture state the key below was computed for
    u64 rep_key = 0;
    u64 novel_frame = 0;       // last frame its content was new (movies: new every frame)
    int novel_run = 0;
};
static u64 st_tex_rehash = 0, st_tex_replaced = 0, st_tex_dumped = 0, st_rep_created = 0;

// content of the blocks in the shadow copy (detects re-uploads of identical data)
static u64 blocks_hash(const std::vector<u16>& blocks) {
    u64 h = 0x9E3779B97F4A7C15ull;
    for (u16 b : blocks) {
        const u64* p = (const u64*)(shadow + (size_t)b * 64);
        for (int i = 0; i < 32; i++) h = (h ^ p[i]) * 0x100000001B3ull + (h >> 29);
    }
    return h;
}

// Texture decode block by block (one address computation per block, column tables inside).
static void decode_blocks(u32 tpsm, u32 tbp, u32 tbw, u32 tw, u32 th, u8* out, int bpp) {
    int cw, ch;
    psm_block_dims(tpsm, cw, ch);
    const u8* m8 = (const u8*)shadow;
    const u16* m16 = (const u16*)shadow;
    for (u32 by = 0; by < th; by += ch)
        for (u32 bx = 0; bx < tw; bx += cw) {
            u32 blk = psm_block(tpsm, (int)bx, (int)by, tbp, tbw);
            u32 yn = std::min<u32>(ch, th - by), xn = std::min<u32>(cw, tw - bx);
            for (u32 yy = 0; yy < yn; yy++) {
                size_t row = (size_t)(by + yy) * tw + bx;
                switch (tpsm) {
                case PSMT8: {
                    const u8* src = m8 + ((size_t)blk << 8);
                    for (u32 xx = 0; xx < xn; xx++) out[row + xx] = src[columnTable8[yy][xx]];
                    break;
                }
                case PSMT4: {
                    u32 base = blk << 9;
                    for (u32 xx = 0; xx < xn; xx++) {
                        u32 a = base + columnTable4[yy][xx];
                        out[row + xx] = (m8[a >> 1] >> ((a & 1) * 4)) & 0xF;
                    }
                    break;
                }
                case PSMCT32: case PSMCT24: case PSMZ32: case PSMZ24: {
                    const u32* src = shadow + ((size_t)blk << 6);
                    for (u32 xx = 0; xx < xn; xx++) ((u32*)out)[row + xx] = src[columnTable32[yy][xx]];
                    break;
                }
                case PSMT8H: case PSMT4HL: case PSMT4HH: {
                    const u32* src = shadow + ((size_t)blk << 6);
                    int sh = tpsm == PSMT4HH ? 28 : 24;
                    u32 mask = tpsm == PSMT8H ? 0xFF : 0xF;
                    for (u32 xx = 0; xx < xn; xx++) out[row + xx] = (u8)((src[columnTable32[yy][xx]] >> sh) & mask);
                    break;
                }
                default: {  // 16-bit formats
                    const u16* src = m16 + ((size_t)blk << 7);
                    for (u32 xx = 0; xx < xn; xx++) ((u16*)out)[row + xx] = src[columnTable16[yy][xx]];
                    break;
                }
                }
            }
        }
}
static std::unordered_map<u64, TexEntry> g_tex;

static u64 tex_key(u32 tbp, u32 tbw, u32 tpsm, u32 tw, u32 th) {
    return (u64)tbp | ((u64)tbw << 14) | ((u64)tpsm << 20) | ((u64)tw << 26) | ((u64)th << 38);
}

static TexEntry* decoded_texture(u32 tbp, u32 tbw, u32 tpsm, u32 tw, u32 th) {
    u64 key = tex_key(tbp, tbw, tpsm, tw, th);
    TexEntry& e = g_tex[key];
    if (e.blocks.empty()) {
        e.tbp = tbp; e.tbw = tbw; e.tpsm = tpsm; e.tw = tw; e.th = th;
        for_rect_blocks(tpsm, tbp, tbw, 0, 0, (int)tw, (int)th, [&](u32 b, bool) { e.blocks.push_back((u16)b); });
        std::sort(e.blocks.begin(), e.blocks.end());
        e.blocks.erase(std::unique(e.blocks.begin(), e.blocks.end()), e.blocks.end());
        for (u16 b : e.blocks)
            if (e.pages.empty() || e.pages.back() != (b >> 5)) e.pages.push_back(b >> 5);
    }
    e.last_use = g_frame;
    if (e.decoded) {
        // nothing written to its pages since the decode?
        bool ok = true;
        for (u16 p : e.pages)
            if (g_page_stamp[p] > e.stamp) { ok = false; break; }
        if (!ok) {
            ok = true;
            for (u16 b : e.blocks)
                if (g_stamp[b] > e.stamp) { ok = false; break; }
        }
        bool all_ok = true;
        if (!ok)
            for (u16 p : e.pages)
                if (g_page_stale[p]) { all_ok = false; break; }
        if (!ok && all_ok && blocks_hash(e.blocks) == e.hash) {
            // rewritten with the same data (the game re-uploads textures every frame)
            ok = true;
            st_tex_rehash++;
        }
        if (ok) {
            e.stamp = g_stamp_next - 1;
            st_tex_hits++;
            return &e;
        }
    }
    for (u16 b : e.blocks)
        if (!g_shadow_ok[b]) st_stale_texels++;
    DXGI_FORMAT f;
    int bpp;
    switch (tpsm) {
    case PSMT8: case PSMT4: case PSMT8H: case PSMT4HL: case PSMT4HH: f = DXGI_FORMAT_R8_UINT; bpp = 1; break;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: f = DXGI_FORMAT_R16_UINT; bpp = 2; break;
    default: f = DXGI_FORMAT_R32_UINT; bpp = 4; break;
    }
    if (!e.tex) {
        make_tex2d((int)tw, (int)th, f, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, &e.tex);
        dev->CreateShaderResourceView(e.tex, nullptr, &e.srv);
    }
    static std::vector<u8> buf;
    buf.resize((size_t)tw * th * bpp);
    decode_blocks(tpsm, tbp, tbw, tw, th, buf.data(), bpp);
    ctx->UpdateSubresource(e.tex, 0, nullptr, buf.data(), tw * bpp, 0);
    if (g_texrep_on) {
        e.data = buf;
        e.data_hash = texrep::hash(buf.data(), buf.size(), tpsm | tw << 8 | (u64)th << 24);
        e.rep_inputs = ~0ull;
    }
    e.stamp = g_stamp_next - 1;
    e.hash = blocks_hash(e.blocks);
    e.decoded = true;
    st_tex_decodes++;
    return &e;
}

static void evict_textures() {
    if (g_tex.size() < 768) return;
    std::vector<std::pair<u64, u64>> v;
    for (auto& [k, e] : g_tex) v.push_back({e.last_use, k});
    std::sort(v.begin(), v.end());
    for (size_t i = 0; i < v.size() / 4; i++) {
        TexEntry& e = g_tex[v[i].second];
        release(e.srv);
        release(e.tex);
        g_tex.erase(v[i].second);
    }
}

// ---------------------------------------------------------------------------
// Batches
// ---------------------------------------------------------------------------
struct GV {
    float x, y, z;
    float r, g, b, a;
    float s, t, q;
    float fog;
    float fr, fg, fb, fa;
    u32 st0, st1;  // state of the primitive that may change within a batch (prim_state)
};
static_assert(sizeof(GV) == 68, "vertex layout");

static std::vector<GV> g_verts;
static DrawState g_bds;           // state of the current batch
static u32 g_bid = ~0u;           // its state id
static bool g_bvalid = false;
static int g_bx0, g_by0, g_bx1, g_by1;    // destination bounds (native pixels, clipped)
static float g_bu0, g_bv0, g_bu1, g_bv1;  // texture coordinate bounds (texels)
static bool g_bself = false;      // one primitive per batch (texture overlaps the target)
static bool g_bself_tex = false;  // the batch's texture state samples its own target (when a primitive textures)
static bool g_btme = false;       // a primitive of the batch is textured
static bool g_bover = true;       // every primitive overwrites its pixels without reading them (no test, no blending)
static u32 g_ps0 = 0, g_ps1 = 0;  // per-primitive state of the current draw state (prim_state)
bool g_no_batch_join = false;     // --no-batch-join: a batch per draw state (A/B test of joining)
bool g_frame_hashes = false;      // --frame-hashes: hash of every presented picture in the log (A/B tests)
static bool g_cfg_mips = true;    // use the game's mip levels
static int g_bhud = 0;            // batch of widescreen-corrected 2D elements (hud_transform's result)
static bool g_ball_sprites = true;            // batch consists of sprites only
static std::vector<PixRect> g_bsprites;       // their exact pixel rectangles
static int g_bprims = 0;
static double g_barea = 0;        // --gpu-profile: summed area of the batch's primitives (native pixels)
// batch break diagnostics (stats line): 0 self, 1 hud, 2 state changes joining the batch, 3.. changed field
// groups, 14 clut, 15 all flushes
static u64 st_why[16];
static DrawState g_prev_raw;
static u32 g_clut[512];
static bool g_clut_valid = false;

static int tex_format_code(u32 tpsm, bool decoded) {
    switch (tpsm) {
    case PSMCT32: case PSMZ32: return 0;
    case PSMCT24: return 1;
    case PSMZ24: return 8;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 2;
    case PSMT8: return 3;
    case PSMT4: return 4;
    case PSMT8H: return decoded ? 3 : 5;
    case PSMT4HL: return decoded ? 4 : 6;
    case PSMT4HH: return decoded ? 4 : 7;
    }
    return 0;
}

struct DrawCB {
    float vp[4];
    u32 f0[4], f1[4], f2[4], f3[4], f4[4], f5[4], f6[4], f7[4], f8[4], f9[4], f10[4];
    float f11[4];
    u32 f12[4];
    s32 f13[4];
    u32 f14[4];
    float f15[4];
    s32 dimx[16];
};

static void flush();

// --gpu-profile: GPU time of every draw (a timestamp after each one; meaningful while the GPU is the
// bottleneck, e.g. at a high internal scale), summed per kind of draw (target, texture source) and logged
// every 3 seconds: where the GPU time of a scene goes
bool g_gpu_profile = false;
struct ProfRec { u64 key; u32 prims, area; };
struct ProfFrame {
    static const int Q = 4096;
    ID3D11Query* dis = nullptr;
    ID3D11Query* ts[Q + 2] = {};
    ProfRec rec[Q + 1];
    int n = 0;
    bool open = false;
};
struct ProfSum { double ms = 0; u64 draws = 0, prims = 0, area = 0; };
static ProfFrame* g_pf = nullptr;
static int g_pf_cur = -1;
static void prof_draw(u64 key, u32 prims, u32 area) {
    if (g_pf_cur < 0) return;
    ProfFrame& f = g_pf[g_pf_cur];
    if (f.n >= ProfFrame::Q) return;
    ctx->End(f.ts[f.n + 1]);
    f.rec[f.n++] = {key, prims, area};
}
static void prof_frame() {
    static const int N = 4;
    static std::map<u64, ProfSum> sums;
    static double last_log = 0, frame_ms = 0;
    static int frames = 0;
    if (!g_pf) {
        g_pf = new ProfFrame[N];
        for (int i = 0; i < N; i++) {
            D3D11_QUERY_DESC d{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            dev->CreateQuery(&d, &g_pf[i].dis);
            d.Query = D3D11_QUERY_TIMESTAMP;
            for (auto& q : g_pf[i].ts) dev->CreateQuery(&d, &q);
        }
    }
    if (g_pf_cur >= 0) {
        // the composition and display of this frame as the last entry
        ProfFrame& f = g_pf[g_pf_cur];
        ctx->End(f.ts[f.n + 1]);
        f.rec[f.n++] = {~0ull, 0, 0};
        ctx->End(f.dis);
        f.open = true;
    }
    for (int i = 0; i < N; i++) {
        ProfFrame& f = g_pf[i];
        if (!f.open) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
        if (ctx->GetData(f.dis, &dj, sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        std::vector<u64> t(f.n + 1);
        bool ok = !dj.Disjoint;
        for (int k = 0; k <= f.n && ok; k++)
            ok = ctx->GetData(f.ts[k], &t[k], sizeof(u64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        f.open = false;
        if (!ok) continue;
        double tick = 1000.0 / (double)dj.Frequency;
        for (int k = 0; k < f.n; k++) {
            ProfSum& s = sums[f.rec[k].key];
            s.ms += (double)(t[k + 1] - t[k]) * tick;
            s.draws++;
            s.prims += f.rec[k].prims;
            s.area += f.rec[k].area;
        }
        frame_ms += (double)(t[f.n] - t[0]) * tick;
        frames++;
    }
    // next frame: the first slot not waiting for results
    g_pf_cur = -1;
    for (int i = 0; i < N; i++)
        if (!g_pf[i].open) { g_pf_cur = i; break; }
    if (g_pf_cur >= 0) {
        ProfFrame& f = g_pf[g_pf_cur];
        f.n = 0;
        ctx->Begin(f.dis);
        ctx->End(f.ts[0]);
    }
    double now = host_time_sec();
    if (now - last_log >= 3.0 && frames > 0) {
        std::vector<std::pair<double, u64>> v;
        for (auto& [k, s] : sums) v.push_back({s.ms, k});
        std::sort(v.rbegin(), v.rend());
        log_write(LOG_GS, "gpu profile: %.2f ms per frame over %d frames, %zu kinds", frame_ms / frames, frames, sums.size());
        for (size_t i = 0; i < v.size() && i < 12; i++) {
            const ProfSum& s = sums[v[i].second];
            u64 k = v[i].second;
            static const char* kind[4] = {"none", "decoded", "surface", "hd"};
            if (k == ~0ull) {
                log_write(LOG_GS, "  %6.2f ms  present", s.ms / frames);
                continue;
            }
            log_write(LOG_GS, "  %6.2f ms  fb %05x/%u psm %02x  tex %s %05x psm %02x  %.1f draws %.0f prims %.0f kpx (primitive area) per frame",
                      s.ms / frames, (u32)(k & 0x3FFF), (u32)(k >> 14) & 63, (u32)(k >> 20) & 63, kind[(k >> 26) & 3],
                      (u32)(k >> 28) & 0x3FFF, (u32)(k >> 42) & 63, (double)s.draws / frames, (double)s.prims / frames,
                      (double)s.area / frames / 1000.0);
        }
        sums.clear();
        frames = 0;
        frame_ms = 0;
        last_log = now;
    }
}

// GS memory blocks [lo, hi) of the page rows holding rows y0..y1 of a buffer (hi may pass the end of
// memory, which wraps)
static void row_blocks(u32 bp, u32 bw, u32 psm, int y0, int y1, u32& lo, u32& hi) {
    int ph = 32, pw = 64;
    switch (psm) {
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: ph = 64; break;
    case PSMT8: case PSMT8H: ph = 64; pw = 128; break;
    case PSMT4: case PSMT4HL: case PSMT4HH: ph = 128; pw = 128; break;
    }
    if (psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH) { ph = 32; pw = 64; }  // stored in 32-bit pixels
    u32 ppr = std::max<u32>(1, (bw * 64 + pw - 1) / pw);
    y0 = std::max(y0, 0);
    y1 = std::max(y1, y0 + 1);
    lo = bp + (u32)(y0 / ph) * ppr * 32;
    hi = bp + (u32)((y1 + ph - 1) / ph) * ppr * 32;
}
// Does a primitive of this state sample memory that its own batch can write (color or depth inside
// the scissor rows)? Only then must the primitives be drawn one at a time. The check is by memory, so
// a texture stored next to a buffer (e.g. right after a z buffer whose surface was made taller) is no
// feedback.
static bool samples_own_writes(const DrawState& ds) {
    int th = 1 << ds.th, t0 = 0, t1 = th;
    if (ds.wmt == 2) { t0 = std::min<int>(ds.minv, th - 1); t1 = std::min<int>(ds.maxv + 1, th); }
    u32 tl, thi;
    row_blocks(ds.tbp, ds.tbw, ds.tpsm, t0, std::max(t1, t0 + 1), tl, thi);
    auto hit = [&](u32 bp, u32 psm) {
        u32 l, h;
        row_blocks(bp, ds.fbw, psm, ds.scay0, ds.scay1 + 1, l, h);
        // compare in both orders of the 16384-block wrap
        for (int k = -1; k <= 1; k++) {
            s64 o = (s64)k * 16384;
            if ((s64)tl < (s64)h + o && (s64)l + o < (s64)thi) return true;
        }
        return false;
    };
    if (ds.fbmsk != 0xFFFFFFFFu && hit(ds.fbp, ds.fpsm)) return true;
    return ds.zte && !ds.zmsk && ds.ztst != 0 && hit(ds.zbp, ds.zpsm);
}

// HD replacement of a decoded texture: 32-bit texels at k times the size, own mip levels
struct Rep {
    ID3D11Texture2D* tex = nullptr;          // RGBA8 with a full mip chain
    ID3D11ShaderResourceView* srv = nullptr;
    int k = 0;
    bool none = false;   // no usable replacement for the key
    u64 last_use = 0;
    size_t bytes = 0;
};
static std::unordered_map<u64, Rep> g_rep;
static size_t g_rep_bytes = 0;

// least recently used HD textures leave video memory when over budget (reloaded when needed)
static void evict_reps() {
    if (g_rep_bytes <= REP_BUDGET) return;
    std::vector<std::pair<u64, u64>> v;
    for (auto& [k, r] : g_rep)
        if (!r.none && r.last_use + 2 < g_frame) v.push_back({r.last_use, k});
    std::sort(v.begin(), v.end());
    for (auto& [lu, k] : v) {
        if (g_rep_bytes <= REP_BUDGET * 3 / 4) break;
        Rep& r = g_rep[k];
        release(r.srv);
        release(r.tex);
        g_rep_bytes -= r.bytes;
        g_rep.erase(k);
    }
}
static u64 g_clut_version = 1;

// Texture source of the batch: a surface drawn in the same layout, or a decoded copy.
struct TexBind {
    ID3D11ShaderResourceView* srv = nullptr;
    float tscale = 1;
    int ox = 0, oy = 0;
    int tfmt = 0;
    Surface* surf = nullptr;
    Rep* rep = nullptr;
};

static inline u32 cpu_expand16(u32 c, const DrawState& ds) {
    u32 a = (c & 0x8000) ? ds.ta1 : ((ds.aem && (c & 0x7FFF) == 0) ? 0 : ds.ta0);
    return ((c & 0x1F) << 3) | (((c >> 5) & 0x1F) << 11) | (((c >> 10) & 0x1F) << 19) | (a << 24);
}

// texels of a decoded texture as 32-bit colors (the shader's texel())
static void cpu_colors(const DrawState& ds, const TexEntry* e, int tfmt, std::vector<u32>& out) {
    size_t n = (size_t)e->tw * e->th;
    out.resize(n);
    bool c16 = ds.cpsm == PSMCT16 || ds.cpsm == PSMCT16S;
    const u8* d8 = e->data.data();
    const u16* d16 = (const u16*)e->data.data();
    const u32* d32 = (const u32*)e->data.data();
    for (size_t i = 0; i < n; i++) {
        u32 c;
        switch (tfmt) {
        case 0: c = d32[i]; break;
        case 1: { u32 v = d32[i] & 0xFFFFFF; c = v | ((ds.aem && v == 0) ? 0 : ds.ta0) << 24; break; }
        case 2: c = cpu_expand16(d16[i], ds); break;
        case 3: c = c16 ? cpu_expand16(g_clut[(d8[i] + ds.csa * 16) & 511] & 0xFFFF, ds) : g_clut[d8[i]]; break;
        case 4: c = c16 ? cpu_expand16(g_clut[((d8[i] & 15) + ds.csa * 16) & 511] & 0xFFFF, ds) : g_clut[((d8[i] & 15) + (ds.csa & 15) * 16) & 255]; break;
        default: c = (d32[i] & 0xFFFFFF) | ds.ta0 << 24; break;
        }
        out[i] = c;
    }
}

// key of texel data + the palette entries / alpha expansion it is shown with
static u64 rep_key(const DrawState& ds, const TexEntry* e, int tfmt) {
    bool c16 = ds.cpsm == PSMCT16 || ds.cpsm == PSMCT16S;
    bool pal = tfmt == 3 || tfmt == 4;
    u64 k = e->data_hash;
    if (pal) {
        u32 n = tfmt == 3 ? 256 : 16, ent[256];
        for (u32 i = 0; i < n; i++)
            ent[i] = c16 ? (g_clut[(i + ds.csa * 16) & 511] & 0xFFFF) : (tfmt == 4 ? g_clut[(i + (ds.csa & 15) * 16) & 255] : g_clut[i]);
        k = texrep::hash(ent, n * 4, k ^ (c16 ? 0x16 : 0x32));
    }
    if ((pal && c16) || tfmt == 1 || tfmt == 2 || tfmt == 8) {
        u32 t[3] = {ds.ta0, ds.ta1, (u32)ds.aem};
        k = texrep::hash(t, sizeof t, k);
    }
    return k;
}

static void create_rep(Rep& r, const texrep::Image& img, u32 tw, u32 th, u64 key) {
    int k = img.w / (int)tw;
    if (k < 1 || k > 8 || img.w != k * (int)tw || img.h != k * (int)th) {
        log_write(LOG_GS, "HD texture %016llx: %dx%d is no integer multiple of %ux%u, ignored", (unsigned long long)key, img.w, img.h, tw, th);
        r.none = true;
        return;
    }
    // GS texel layout R | G << 8 | B << 16 | A << 24 is RGBA8 in memory; mips by the GPU
    D3D11_TEXTURE2D_DESC td{};
    td.Width = (UINT)img.w;
    td.Height = (UINT)img.h;
    td.MipLevels = 0;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &r.tex)) || FAILED(dev->CreateShaderResourceView(r.tex, nullptr, &r.srv))) {
        release(r.tex);
        r.none = true;
        return;
    }
    ctx->UpdateSubresource(r.tex, 0, nullptr, img.px.data(), img.w * 4, 0);
    ctx->GenerateMips(r.srv);
    st_rep_created++;
    r.k = k;
    r.bytes = (size_t)img.w * img.h * 4 * 4 / 3;
    g_rep_bytes += r.bytes;
}

// dump / replace a decoded texture (not for memory the GPU has drawn: render targets change)
static void apply_texrep(const DrawState& ds, TexEntry* e, TexBind& tb) {
    bool pal = tb.tfmt == 3 || tb.tfmt == 4;
    u64 in = e->data_hash * 0x9E3779B97F4A7C15ull ^ (pal ? g_clut_version : 0) * 0xC2B2AE3D27D4EB4Full ^
             ((u64)ds.csa | (u64)ds.cpsm << 8 | (u64)ds.ta0 << 16 | (u64)ds.ta1 << 24 | (u64)ds.aem << 32);
    if (in != e->rep_inputs) {
        e->rep_inputs = in;
        e->rep_key = rep_key(ds, e, tb.tfmt);
        if (texrep::dumping()) {
            if (!texrep::dumped(e->rep_key)) {
                // movies and other per-frame content: new texels every frame, not worth dumping
                if (e->novel_frame != g_frame) {
                    e->novel_run = (g_frame - e->novel_frame <= 2) ? e->novel_run + 1 : 1;
                    e->novel_frame = g_frame;
                }
                if (e->novel_run < 8) {
                    std::vector<u32> px;
                    cpu_colors(ds, e, tb.tfmt, px);
                    char info[160];
                    snprintf(info, sizeof info, "psm=%02x tbp=%04x tbw=%u cpsm=%02x csa=%u frame=%llu", ds.tpsm, ds.tbp, ds.tbw, ds.cpsm, ds.csa,
                             (unsigned long long)g_frame);
                    // raw texels + the 256 palette entries as the shader indexes them (CSA applied)
                    std::vector<u8> raw(e->data);
                    if (tb.tfmt == 3 || tb.tfmt == 4) {
                        bool c16 = ds.cpsm == PSMCT16 || ds.cpsm == PSMCT16S;
                        u32 ent[256];
                        for (u32 i = 0; i < 256; i++)
                            ent[i] = c16 ? (g_clut[(i + ds.csa * 16) & 511] & 0xFFFF) : (tb.tfmt == 4 ? g_clut[((i & 15) + (ds.csa & 15) * 16) & 255] : g_clut[i]);
                        raw.insert(raw.end(), (u8*)ent, (u8*)ent + sizeof ent);
                    }
                    texrep::dump(e->rep_key, (int)e->tw, (int)e->th, std::move(px), info, std::move(raw));
                    st_tex_dumped++;
                }
            } else e->novel_run = 0;
        }
    }
    if (!texrep::have_pack() || (!platform::config().hd_textures && !texrep::translated(e->rep_key))) return;
    auto it = g_rep.find(e->rep_key);
    if (it == g_rep.end()) {
        const texrep::Image* img = nullptr;
        texrep::State st = texrep::lookup(e->rep_key, &img);
        if (st == texrep::LOADING) return;
        Rep& r = g_rep[e->rep_key];
        if (st == texrep::NONE) r.none = true;
        else {
            create_rep(r, *img, e->tw, e->th, e->rep_key);
            texrep::release(e->rep_key);
        }
        it = g_rep.find(e->rep_key);
    }
    Rep& r = it->second;
    if (r.none) return;
    r.last_use = g_frame;
    tb.srv = r.srv;
    tb.tscale = (float)r.k;
    tb.tfmt = 0;
    tb.rep = &r;
    st_tex_replaced++;
}

static TexBind resolve_texture(const DrawState& ds, Surface* fs, Surface* zs) {
    TexBind tb;
    int tw = 1 << ds.tw, th = 1 << ds.th;
    // texel rows/columns this batch can touch
    int u0 = 0, u1 = tw, v0 = 0, v1 = th;
    if (ds.wms != 0 && g_bu0 > -1e6f && g_bu1 < 1e6f) { u0 = std::max(0, (int)floorf(g_bu0) - 1); u1 = std::min(tw, (int)ceilf(g_bu1) + 2); }
    if (ds.wmt != 0 && g_bv0 > -1e6f && g_bv1 < 1e6f) { v0 = std::max(0, (int)floorf(g_bv0) - 1); v1 = std::min(th, (int)ceilf(g_bv1) + 2); }
    if (ds.wms == 2) { u0 = std::max(u0, (int)ds.minu); u1 = std::min(u1, (int)ds.maxu + 1); }
    if (ds.wmt == 2) { v0 = std::max(v0, (int)ds.minv); v1 = std::min(v1, (int)ds.maxv + 1); }
    if (u1 <= u0) { u0 = 0; u1 = tw; }
    if (v1 <= v0) { v0 = 0; v1 = th; }
    // memory drawn by the GPU only matters if a page of the texture has such blocks
    TexEntry* geo = nullptr;
    {
        u64 key = tex_key(ds.tbp, ds.tbw, ds.tpsm, (u32)tw, (u32)th);
        auto it = g_tex.find(key);
        if (it != g_tex.end() && !it->second.pages.empty()) geo = &it->second;
    }
    bool maybe_gpu = true;
    if (geo) {
        maybe_gpu = false;
        for (u16 p : geo->pages)
            if (g_page_stale[p]) { maybe_gpu = true; break; }
    }
    std::vector<u32> blocks;
    if (maybe_gpu) for_rect_blocks(ds.tpsm, ds.tbp, ds.tbw, u0, v0, u1, v1, [&](u32 b, bool) { blocks.push_back(b); });
    // drawn memory in a compatible layout: sample the surface
    Layout tl = layout_of(ds.tpsm);
    bool gpu_owned = false;
    for (u32 b : blocks)
        if (!g_shadow_ok[b]) { gpu_owned = true; break; }
    if (tl != L_NONE && gpu_owned) {
        Surface* best = nullptr;
        int ox = 0, oy = 0;
        for (Surface* s : g_surf) {
            if (!s || s->lay != tl || s->bw != std::max<u32>(ds.tbw, 1)) continue;
            if (ds.tbp < s->bp) continue;
            u32 d = ds.tbp - s->bp;
            if (d % 32) continue;  // page aligned offsets only
            u32 page = d / 32;
            int ph = is16(tl) ? 64 : 32;
            int px = (int)(page % s->bw) * 64, py = (int)(page / s->bw) * ph;
            if (py >= s->h) continue;
            // prefer the surface that owns the first sampled block
            if (!best || g_owner[blocks[0]] == s->id) { best = s; ox = px; oy = py; }
        }
        if (best) {
            refresh(best, ox + u0, oy + v0, ox + u1, oy + v1);
            tb.srv = best->srv;
            tb.tscale = (float)S;
            tb.ox = ox;
            tb.oy = oy;
            tb.tfmt = tex_format_code(ds.tpsm, false);
            tb.surf = best;
            return tb;
        }
    }
    if (gpu_owned) { g_why = "texture decode"; make_shadow_current(blocks); }
    TexEntry* e = decoded_texture(ds.tbp, ds.tbw, ds.tpsm, (u32)tw, (u32)th);
    tb.srv = e->srv;
    tb.tscale = 1;
    tb.tfmt = tex_format_code(ds.tpsm, true);
    if (g_texrep_on && !gpu_owned && !e->data.empty()) apply_texrep(ds, e, tb);
    return tb;
}

static void bind_snapshot(Surface* s, TexBind& tb) {
    if (!g_snap_tex || g_snap_w < s->w * S || g_snap_h < s->h * S) {
        release(g_snap_srv);
        release(g_snap_tex);
        g_snap_w = std::max(g_snap_w, s->w * S);
        g_snap_h = std::max(g_snap_h, s->h * S);
        make_tex2d(g_snap_w, g_snap_h, DXGI_FORMAT_R32_UINT, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, &g_snap_tex);
        dev->CreateShaderResourceView(g_snap_tex, nullptr, &g_snap_srv);
    }
    unbind_draw();
    D3D11_BOX box{0, 0, 0, (UINT)(s->w * S), (UINT)(s->h * S), 1};
    ctx->CopySubresourceRegion(g_snap_tex, 0, 0, 0, 0, s->tex, 0, &box);
    tb.srv = g_snap_srv;
    st_self++;
}

static void flush() {
    if (!g_bvalid || g_verts.empty()) {
        g_verts.clear();
        g_bprims = 0;
        return;
    }
    st_why[15]++;
    const DrawState& ds = g_bds;
    Layout fl = layout_of(ds.fpsm);
    if (fl == L_NONE || fl == L_Z32 || fl == L_Z16 || fl == L_Z16S) {
        // drawing into a z format as color: same layouts as z buffers
    }
    if (fl == L_NONE) { g_verts.clear(); g_bprims = 0; return; }
    int need_h = std::min(2048, std::max(ds.scay1 + 1, g_by1));
    Surface* fs = get_surface(ds.fbp, ds.fbw, fl, need_h);
    Surface* zs = nullptr;
    bool zuse = ds.zte && (ds.ztst != 1 || !ds.zmsk);
    if (zuse) {
        zs = get_surface(ds.zbp, ds.fbw, layout_of(ds.zpsm), fs->h);
        if (zs && zs->h < fs->h) grow_surface(zs, fs->h);
    }
    if (!fs) { g_verts.clear(); g_bprims = 0; return; }
    if (zs && zs->h < fs->h) zs = nullptr;
    TexBind tb;
    if (g_btme) tb = resolve_texture(ds, fs, zs);
    // target content inside the batch bounds must be current, except where sprites overwrite
    // everything without reading it (clears, full-screen copies)
    bool color_overwrites = g_ball_sprites && ds.fbmsk == 0 && ds.fpsm != PSMCT24 && g_bover;
    bool z_overwrites = g_ball_sprites && ds.zte && ds.ztst == 1 && !ds.zmsk;
    refresh(fs, g_bx0, g_by0, g_bx1, g_by1, color_overwrites ? &g_bsprites : nullptr);
    if (zs) refresh(zs, g_bx0, g_by0, g_bx1, g_by1, z_overwrites ? &g_bsprites : nullptr);
    if (g_btme && tb.surf && (tb.surf == fs || tb.surf == zs)) bind_snapshot(tb.surf, tb);
    int nmips = 0;
    ID3D11ShaderResourceView* mip_srv[6] = {};
    if (g_btme && ds.mxl > 0 && ds.mmin >= 2 && ds.mmin <= 5 && !ds.mtba && !tb.surf && !tb.rep && g_cfg_mips) {
        nmips = std::min<int>(ds.mxl, 6);
        for (int l = 1; l <= nmips; l++) {
            u64 m = l <= 3 ? ds.miptbp1 : ds.miptbp2;
            int k = (l - 1) % 3;
            u32 tbp = bits(m, k * 20, 14), tbw = bits(m, k * 20 + 14, 6);
            u32 w = std::max(1u, (1u << ds.tw) >> l), h = std::max(1u, (1u << ds.th) >> l);
            TexEntry* e = decoded_texture(tbp, tbw, ds.tpsm, w, h);
            mip_srv[l - 1] = e->srv;
        }
    }

    // constants
    DrawCB c{};
    if (tb.rep) { c.f15[0] = 1.0f; c.f15[1] = (float)tb.rep->k; }
    // text: 4 bit glyph caches with a palette of one color and an alpha ramp get sharp contours
    if (g_btme && S > 1 && tb.tfmt == 4 && !tb.surf && !tb.rep && platform::config().sharp_text &&
        ds.cpsm != PSMCT16 && ds.cpsm != PSMCT16S) {
        const u32* pal = &g_clut[(ds.csa & 15) * 16];
        u32 amin = 255, amax = 0;
        bool one_color = true;
        for (int i = 0; i < 16; i++) {
            if ((pal[i] & 0xFFFFFF) != (pal[0] & 0xFFFFFF)) one_color = false;
            amin = std::min(amin, pal[i] >> 24);
            amax = std::max(amax, pal[i] >> 24);
        }
        if (one_color && amin == 0 && amax >= 0x40) { c.f15[2] = 1.0f; c.f15[3] = (float)amax; }
    }
    c.vp[0] = (float)fs->w; c.vp[1] = (float)fs->h; c.vp[2] = (float)S;
    u32 fpk = (ds.fpsm == PSMCT24 || ds.fpsm == PSMZ24) ? 1 : (is16(fl) ? 2 : 0);
    // (tests, blending, fog, shading and texturing on/off come with each vertex: prim_state)
    c.f0[0] = fpk; c.f0[1] = ds.fbmsk;
    c.f1[0] = ds.dthe;
    c.f2[3] = zs ? 1 : 0;
    u32 zf = ds.zpsm == PSMZ32 ? 0 : ds.zpsm == PSMZ24 ? 1 : 2;
    c.f3[0] = ds.ztst; c.f3[1] = ds.zmsk; c.f3[2] = zf;
    c.f6[1] = ds.tfx; c.f6[2] = ds.tcc; c.f6[3] = (u32)tb.tfmt;
    c.f7[0] = 1u << ds.tw; c.f7[1] = 1u << ds.th; c.f7[2] = ds.wms; c.f7[3] = ds.wmt;
    c.f8[0] = ds.minu; c.f8[1] = ds.maxu; c.f8[2] = ds.minv; c.f8[3] = ds.maxv;
    c.f9[0] = (ds.cpsm == PSMCT16 || ds.cpsm == PSMCT16S) ? 1 : 0; c.f9[1] = ds.csa; c.f9[2] = ds.ta0; c.f9[3] = ds.ta1;
    // (for FST primitives, Q = 1, this gives the filter of K like the fixed LOD)
    bool need_lod = g_btme && !ds.lcm && ds.mag_linear != ds.min_linear;
    c.f10[0] = ds.aem; c.f10[1] = ds.mag_linear; c.f10[2] = ds.min_linear; c.f10[3] = need_lod;
    // the game picks texture detail for 512x448: at S times the resolution the same texel density
    // is reached log2(S) levels finer (sharper mip levels, magnification filter where it was minified)
    float lodk = ds.lodk - (platform::config().lod_scale ? log2f((float)S) : 0.0f);
    c.f11[0] = lodk; c.f11[1] = need_lod ? exp2f(lodk / (float)(1 << ds.lodl)) : 0.0f; c.f11[2] = tb.tscale;
    ID3D11ShaderResourceView* mhq_native_alpha = nullptr; // GR3_MENU_HQ_V02
    c.f13[0] = tb.ox; c.f13[1] = tb.oy;
    // GR3_EDGE_MENU_FIX_V03 BEGIN
    // The menu redraws a 512x448 picture stored in a 512x512 texture.
    // Native texel centers are offset by 0.5. At S>1 the last subpixels
    // of the unshifted quad can sample row 448 (outside the picture).
    // Match the five-quad menu blur pass observed in ET02, not arbitrary
    // textures or screen effects. Use existing GS region clamp on V only.
    if (S > 1 && g_btme && !tb.surf && !tb.rep && tb.tscale == 1.0f && tb.tfmt == 0 &&
        ds.fbw == 8 && ds.tw == 9 && ds.th == 9 && !ds.fst && ds.tfx == 0 &&
        ds.abe && ds.ba == 0 && ds.bb == 1 && ds.bc == 2 && ds.bd == 1 && ds.bfix == 128 &&
        !ds.mag_linear && !ds.min_linear && ds.wms == 1 && ds.wmt == 1 &&
        ds.scax0 == 0 && ds.scay0 == 0 && ds.scax1 == 511 && ds.scay1 == 447 &&
        g_bx0 == 0 && g_by0 == 0 && g_bx1 == 512 && g_by1 == 448 && g_verts.size() == 30) {
        constexpr float offsets[5][2] = {{0,0},{-3.25f,0},{0,-3.25f},{0,3.1875f},{3.1875f,0}};
        constexpr int corners[6][2] = {{0,0},{1,0},{0,1},{1,0},{1,1},{0,1}};
        // GR3_MENU_HQ_BLUR_V03 BEGIN recognition
        // The anti-blur EE patch changes quad translations, not their UVs.
        // Keep the original strict signature at 100%; allow reduced, coherent
        // translations only for the verified native menu texture at 0..99%.
        const int blur = platform::config().blur_intensity;
        const bool reduced = ds.tbp == 0x2a20 && blur >= 0 && blur < 100;
        float actual[5][2]{};
        bool menu = true;
        for (int q = 0; q < 5; ++q) {
            for (int axis = 0; axis < 2; ++axis) {
                const float original = offsets[q][axis];
                const float shift = axis == 0 ? g_verts[q * 6].x : g_verts[q * 6].y;
                actual[q][axis] = reduced ? shift : original;
                if (reduced) {
                    // 12.4 fixed-point positions can round by one subpixel.
                    // Check direction, maximum displacement and the expected
                    // scaled offset (with tolerance for EE rounding).
                    const float expected = original * (float)blur / 100.0f;
                    if (!std::isfinite(shift) || fabsf(shift - expected) > 0.1875f ||
                        (original == 0.0f && fabsf(shift) > 0.0625f)) menu = false;
                }
            }
        }
        for (int j = 0; j < 30 && menu; ++j) {
            const GV& v = g_verts[j];
            const int q = j / 6, i = j % 6;
            const float x = 512.0f * corners[i][0], y = 448.0f * corners[i][1];
            const float color = q == 0 ? 128.0f : 48.0f;
            menu = fabsf(v.x - (x + actual[q][0])) < 0.01f &&
                   fabsf(v.y - (y + actual[q][1])) < 0.01f &&
        // GR3_MENU_HQ_BLUR_V03 END recognition
                   fabsf(v.s * 512.0f - (x + 0.5f)) < 0.01f &&
                   fabsf(v.t * 512.0f - (y + 0.5f)) < 0.01f &&
                   fabsf(v.q - 1.0f) < 0.0001f &&
                   v.r == color && v.g == color && v.b == color && v.a == color;
        }
        // GR3_MENU_HQ_BLUR_V03 BEGIN status
        if (reduced) {
            static int mh03_status_blur = -1, mh03_status = -1;
            const int status = menu ? ((mhq_verified && mhq_upload_frame == g_frame && mhq_srv && mhq_scale == S && nmips == 0 && tb.srv) ? 2 : 1) : 0;
            if (blur != mh03_status_blur || status != mh03_status) {
                mh03_status_blur = blur; mh03_status = status;
                log_write(LOG_GS,"MH03 menu recognition: blur=%d scale=%d status=%d offsets=%.4f,%.4f,%.4f,%.4f",
                          blur,S,status,actual[1][0],actual[2][1],actual[3][1],actual[4][0]);
            }
        }
        // GR3_MENU_HQ_BLUR_V03 END status
        if (menu) {
            c.f7[3] = 2;  // GS region clamp, vertical axis only
            c.f8[2] = 0;
            c.f8[3] = 447; // inclusive last valid native source row
            // GR3_MENU_HQ_V02 BEGIN menu binding
            if (ds.tbp==0x2a20 && nmips==0 && tb.srv && mhq_srv && mhq_scale==S &&
                mhq_verified && mhq_upload_frame==g_frame) {
                mhq_native_alpha=tb.srv;
                tb.srv=mhq_srv;
                c.f11[2]=(float)S;
                c.f13[2]=1;
                // GR3_MENU_HQ_BLUR_V03 BEGIN log
                static int mh03_last_blur = -1;
                if (mh03_last_blur != blur) {
                    mh03_last_blur = blur;
                    log_write(LOG_GS,"MH03 HQ active: blur=%d scale=%d RGB=%dx%d offsets=%.4f,%.4f,%.4f,%.4f",
                              blur,S,512*S,448*S,actual[1][0],actual[2][1],actual[3][1],actual[4][0]);
                }
                // GR3_MENU_HQ_BLUR_V03 END log
                if (mhq_logs++<12) log_write(LOG_GS,"MH02 HQ menu: source=%x scale=%d RGB=%dx%d; native alpha preserved",mhq_base,S,512*S,448*S);
            }
            // GR3_MENU_HQ_V02 END menu binding
            static unsigned ef_logged = 0;
            if (ef_logged < 8) {
                ++ef_logged;
                log_write(LOG_GS, "EF03 menu source: tbp=%x scale=%d V clamp=0..447", ds.tbp, S);
            }
        }
    }
    // GR3_EDGE_MENU_FIX_V03 END
    c.f14[0] = (u32)nmips; c.f14[1] = ds.mmin; c.f14[2] = ds.lcm; c.f14[3] = ds.lodl;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++) c.dimx[y * 4 + x] = ds.dimx[y][x];
    write_cb(g_cb, &c, sizeof(c));

    // vertices: appended to a ring buffer, discarded only when it wraps
    size_t bytes = g_verts.size() * sizeof(GV);
    if (bytes > VB_BYTES) bytes = VB_BYTES / sizeof(GV) / 3 * 3 * sizeof(GV);
    D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;
    if (g_vb_pos + bytes > VB_BYTES) {
        mode = D3D11_MAP_WRITE_DISCARD;
        g_vb_pos = 0;
    }
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(g_vb, 0, mode, 0, &m))) { g_verts.clear(); return; }
    memcpy((u8*)m.pData + g_vb_pos, g_verts.data(), bytes);
    ctx->Unmap(g_vb, 0);
    UINT first = g_vb_pos / sizeof(GV);
    g_vb_pos += (UINT)bytes;

    if (!g_bound.pipeline) {
        UINT stride = sizeof(GV), offset = 0;
        ctx->IASetVertexBuffers(0, 1, &g_vb, &stride, &offset);
        ctx->IASetInputLayout(g_il);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(g_vs, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &g_cb);
        ctx->PSSetShader(g_ps, nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, &g_cb);
        ctx->RSSetState(g_rs);
        ctx->PSSetSamplers(0, 4, g_hd_samp);
        g_bound.pipeline = true;
        g_bound.hd = nullptr;
    }
    ID3D11UnorderedAccessView* uavs[2] = {fs->uav, zs ? zs->uav : g_dummy_uav};
    if (uavs[0] != g_bound.uav[0] || uavs[1] != g_bound.uav[1]) {
        ctx->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 2, uavs, nullptr);
        g_bound.uav[0] = uavs[0];
        g_bound.uav[1] = uavs[1];
    }
    ID3D11ShaderResourceView* srvs[2] = {tb.srv ? tb.srv : g_dummy_srv, g_clut_srv};
    if (srvs[0] != g_bound.srv[0] || srvs[1] != g_bound.srv[1]) {
        ctx->PSSetShaderResources(0, 2, srvs);
        g_bound.srv[0] = srvs[0];
        g_bound.srv[1] = srvs[1];
    }
    if (tb.rep && tb.rep->srv != g_bound.hd) {
        ctx->PSSetShaderResources(8, 1, &tb.rep->srv);
        g_bound.hd = tb.rep->srv;
    }
    if (nmips) {
        ID3D11ShaderResourceView* ms[6];
        for (int l = 0; l < 6; l++) ms[l] = l < nmips ? mip_srv[l] : g_dummy_srv;
        ctx->PSSetShaderResources(2, 6, ms);
    }
    float vpw = (float)(fs->w * S), vph = (float)(fs->h * S);
    if (vpw != g_bound.vpw || vph != g_bound.vph) {
        D3D11_VIEWPORT vp{0, 0, vpw, vph, 0, 1};
        ctx->RSSetViewports(1, &vp);
        g_bound.vpw = vpw;
        g_bound.vph = vph;
    }
    D3D11_RECT sc{ds.scax0 * S, ds.scay0 * S, (ds.scax1 + 1) * S, (ds.scay1 + 1) * S};
    if (memcmp(&sc, &g_bound.sc, sizeof(sc)) != 0) {
        ctx->RSSetScissorRects(1, &sc);
        g_bound.sc = sc;
    }
    if (mhq_native_alpha) ctx->PSSetShaderResources(2,1,&mhq_native_alpha); // GR3_MENU_HQ_V02
    uav_overlap(!tb.surf);  // a surface sampled as a texture must be complete
    if (!platform::skip_active()) ctx->Draw((UINT)(bytes / sizeof(GV)), first);  // skipping a cutscene: nothing to see
    if (mhq_native_alpha) { ID3D11ShaderResourceView* none=nullptr; ctx->PSSetShaderResources(2,1,&none); } // GR3_MENU_HQ_V02
    st_batches++;
    if (g_gpu_profile) {
        u64 tk = !g_btme ? 0 : tb.rep ? 3 : tb.surf ? 2 : 1;
        u64 key = (u64)(ds.fbp & 0x3FFF) | (u64)(ds.fbw & 63) << 14 | (u64)(ds.fpsm & 63) << 20 | tk << 26 |
                  (u64)(g_btme ? ds.tbp & 0x3FFF : 0) << 28 | (u64)(g_btme ? ds.tpsm & 63 : 0) << 42;
        prof_draw(key, (u32)g_bprims, (u32)std::min(g_barea, 4e9));
    }

    // ownership of what was drawn (bounds of the batch, in cells)
    bool color_write = ds.fbmsk != 0xFFFFFFFFu;
    auto mark = [&](Surface* s) {
        int cx0 = std::max(0, g_bx0 / s->cbw), cx1 = std::min(s->cw, (g_bx1 + s->cbw - 1) / s->cbw);
        int cy0 = std::max(0, g_by0 / s->cbh), cy1 = std::min(s->ch, (g_by1 + s->cbh - 1) / s->cbh);
        if (cx1 <= cx0 || cy1 <= cy0) return;
        static std::vector<u8> w;
        w.assign(s->cell_block.size(), 0);
        for (int cy = cy0; cy < cy1; cy++)
            for (int cx = cx0; cx < cx1; cx++) w[cy * s->cw + cx] = 1;
        mark_written(s, w, cx0, cy0, cx1, cy1);
    };
    if (color_write) mark(fs);
    if (zs && ds.zte && !ds.zmsk && ds.ztst != 0) mark(zs);
    g_verts.clear();
    g_bprims = 0;
    g_barea = 0;
}

static inline void bounds_add(const DrawState& ds, int x0, int y0, int x1, int y1) {
    // pixel bounds [x0, x1) x [y0, y1), clipped to the scissor
    x0 = std::max(x0, ds.scax0); y0 = std::max(y0, ds.scay0);
    x1 = std::min(x1, ds.scax1 + 1); y1 = std::min(y1, ds.scay1 + 1);
    if (x1 <= x0 || y1 <= y0) return;
    g_bx0 = std::min(g_bx0, x0); g_by0 = std::min(g_by0, y0);
    g_bx1 = std::max(g_bx1, x1); g_by1 = std::max(g_by1, y1);
}

static inline void uv_add(const DrawState& ds, const Vertex& v) {
    float u, t;
    if (ds.fst) { u = v.u / 16.0f; t = v.v / 16.0f; }
    else {
        float q = v.q != 0.0f ? v.q : 1e-10f;
        u = v.s / q * (float)(1 << ds.tw);
        t = v.t / q * (float)(1 << ds.th);
    }
    if (!(u > -1e7f && u < 1e7f)) u = u > 0 ? 1e7f : -1e7f;
    if (!(t > -1e7f && t < 1e7f)) t = t > 0 ? 1e7f : -1e7f;
    g_bu0 = std::min(g_bu0, u); g_bu1 = std::max(g_bu1, u);
    g_bv0 = std::min(g_bv0, t); g_bv1 = std::max(g_bv1, t);
}

static inline GV mkv(const DrawState& ds, const Vertex& v, const Vertex& flat) {
    GV o;
    o.st0 = g_ps0;
    o.st1 = g_ps1;
    o.x = v.x / 16.0f;
    o.y = v.y / 16.0f;
    o.z = (float)v.z;
    o.r = v.r; o.g = v.g; o.b = v.b; o.a = v.a;
    if (ds.fst) { o.s = v.u / 16.0f; o.t = v.v / 16.0f; o.q = 1.0f; }
    else { o.s = v.s; o.t = v.t; o.q = v.q; }
    o.fog = v.f;
    o.fr = flat.r; o.fg = flat.g; o.fb = flat.b; o.fa = flat.a;
    return o;
}

// Widescreen HUD correction: 2D elements (all vertices at z = 0 without perspective, no depth test)
// drawn into a displayed frame buffer are narrowed to their 4:3 proportions around the screen center.
// Full-width layers (backgrounds, fades, screen filters) keep the full width.
static u64 st_hud = 0;
struct HudSpan { int x0 = 1 << 30, x1 = -(1 << 30), width = 0, y0 = 1 << 30, y1 = -(1 << 30), n = 0; };
static std::unordered_map<u32, HudSpan> g_hud_span;  // this frame: x range of the 2D pieces per texture
static std::unordered_set<u32> g_hud_fullwidth;       // textures whose pieces spanned the width last frame
static void hud_frame_end() {
    static int log_frames = 0;
    if (g_hud_log_at > 0 && host_time_sec() >= g_hud_log_at) { g_hud_log_at = host_time_sec() + 3.0; log_frames = 1; }
    if (log_frames > 0) {
        log_frames--;
        log_write(LOG_GS, "hud frame %llu: %zu textures", (unsigned long long)g_frame, g_hud_span.size());
        for (auto& [k, s] : g_hud_span)
            log_write(LOG_GS, "hud key %06x tbp %04x tw %u th %u%s n %d x %d..%d y %d..%d", k, k & 0x3FFF, (k >> 14) & 15, (k >> 18) & 15,
                      (k >> 22) & 1 ? " black" : "", s.n, s.x0 >> 4, s.x1 >> 4, s.y0 >> 4, s.y1 >> 4);
    }
    g_hud_fullwidth.clear();
    for (auto& [k, s] : g_hud_span)
        if (s.width > 0 && s.x0 <= 4 * 16 && s.x1 >= (s.width - 4) * 16) g_hud_fullwidth.insert(k);
    g_hud_span.clear();
}
// returns 0 = not narrowed, 1 = narrowed, 2 = narrowed with the edges pinned to the frame edges
static int hud_transform(const DrawState& ds, int prim, const Vertex* v, Vertex* out) {
    const platform::Config& cfg = platform::config();
    if (!cfg.widescreen_hack || !cfg.hud_fix) return false;
    if (ds.fbp != g_display_fbp[0] && ds.fbp != g_display_fbp[1]) return false;
    // screen effects (blur, depth of field, dimming in battles) sample the rendered picture, often in
    // column strips: they keep the full width; menus and text use uploaded textures
    if (ds.tme && !g_shadow_ok[ds.tbp & 16383]) return false;
    int n = prim == 3 ? 3 : prim == 0 ? 1 : 2;
    if (ds.zte && ds.ztst != 1) return false;
    int minx = v[0].x, maxx = v[0].x, miny = v[0].y, maxy = v[0].y;
    for (int i = 0; i < n; i++) {
        if (v[i].z != 0) return false;
        if (ds.tme && !ds.fst && fabsf(v[i].q - 1.0f) > 1e-3f) return false;
        minx = std::min(minx, v[i].x);
        maxx = std::max(maxx, v[i].x);
        miny = std::min(miny, v[i].y);
        maxy = std::max(maxy, v[i].y);
    }
    int width = (int)ds.fbw * 64;
    if (maxx - minx >= (width - 24) * 16) return false;  // full-width layer
    // full-height strips: clears and backgrounds drawn in columns
    if (maxy - miny >= 400 * 16) return false;
    // layers made of many small pieces that together span the whole width (the battle tutorial's
    // dimming mask with a spotlight hole around the HUD): learned per texture from the previous frame.
    // They are narrowed like the HUD (the hole follows it) but their outer edges stay at the frame
    // edges, so the layer still covers the whole picture. (key: texture, its size, and whether the
    // pieces are black - the mask shares an atlas with coloured glows of the HUD)
    bool black = v[0].r == 0 && v[0].g == 0 && v[0].b == 0;
    u32 key = (ds.tme ? (ds.tbp & 16383) : 0x3FFFu) | (ds.tw & 15) << 14 | (ds.th & 15) << 18 | (black ? 1u << 22 : 0);
    HudSpan& sp = g_hud_span[key];
    sp.x0 = std::min(sp.x0, minx);
    sp.x1 = std::max(sp.x1, maxx);
    sp.y0 = std::min(sp.y0, miny);
    sp.y1 = std::max(sp.y1, maxy);
    sp.n++;
    sp.width = width;
    bool pin_edges = g_hud_fullwidth.count(key) != 0;
    // GR3_HUD_EDGE_TEST_V03_GATE_BEGIN
    // A prior-frame texture span is not sufficient: two sliding menu panels
    // can span the screen together. A clipped/offscreen sprite is not an edge tile.
    const bool he2_inside = minx >= 0 && maxx <= width * 16;
    const bool he2_full_scissor = ds.scax0 == 0 && ds.scax1 >= width - 1;
    const bool he2_touches_edge = minx <= 16 || maxx >= (width - 1) * 16;
    // Experimental guard: avoid anchoring short glyphs, arrows and small effects.
    const bool he2_wide_enough = maxx - minx >= 32 * 16;
    const bool he2_eligible = black && he2_inside && he2_full_scissor && he2_touches_edge && he2_wide_enough;
    if (!he2_eligible) pin_edges = false;
    // GR3_HUD_EDGE_TEST_V03_GATE_END
    int cx = width * 8;  // center in 12.4 fixed point
    float hf = platform::hud_factor();
    for (int i = 0; i < n; i++) {
        out[i] = v[i];
        if (pin_edges && (v[i].x <= 4 * 16 || v[i].x >= (width - 4) * 16)) continue;
        out[i].x = cx + (int)lrintf((v[i].x - cx) * hf);
    }
    st_hud++;
    return pin_edges ? 2 : 1;
}

// State the shader reads per primitive (vertex STATE, PST in the shader): primitives that differ only in
// it share a batch. The rasterizer ordered views keep the primitive order at each pixel within a draw.
static void prim_state(const DrawState& ds, u32& s0, u32& s1) {
    s0 = (ds.ate ? 1u : 0u) | (ds.atst & 7) << 1 | (ds.afail & 3) << 4 | (ds.date ? 1u : 0u) << 6 | (ds.datm ? 1u : 0u) << 7 |
         (ds.aref & 0xFF) << 8 | (ds.abe ? 1u : 0u) << 16 | (ds.ba & 3) << 17 | (ds.bb & 3) << 19 | (ds.bc & 3) << 21 |
         (ds.bd & 3) << 23 | (ds.pabe ? 1u : 0u) << 25 | (ds.fba ? 1u : 0u) << 26 | (ds.colclamp ? 1u : 0u) << 27 |
         (ds.fge ? 1u : 0u) << 28 | (ds.iip ? 1u : 0u) << 29 | (ds.fst ? 1u : 0u) << 30 | (ds.tme ? 1u : 0u) << 31;
    s1 = (ds.bfix & 0xFF) | (ds.fogcol & 0xFFFFFF) << 8;
}
static bool same_batch_state(const DrawState& a, const DrawState& b) {
    DrawState x = b;
    x.ate = a.ate; x.atst = a.atst; x.aref = a.aref; x.afail = a.afail; x.date = a.date; x.datm = a.datm;
    x.abe = a.abe; x.ba = a.ba; x.bb = a.bb; x.bc = a.bc; x.bd = a.bd; x.bfix = a.bfix; x.pabe = a.pabe; x.fba = a.fba;
    x.colclamp = a.colclamp; x.fge = a.fge; x.fogcol = a.fogcol; x.iip = a.iip; x.fst = a.fst; x.tme = a.tme;
    return same_draw_state(a, x);
}
// the primitive writes its pixels without reading the target (refresh may skip what sprites cover)
static bool prim_overwrites(const DrawState& ds) {
    bool blend_reads_dst = ds.abe && (ds.ba == 1 || ds.bb == 1 || ds.bd == 1 || ds.bc == 1) &&
                           !(ds.ba == 0 && ds.bb == 1 && ds.bc == 2 && ds.bfix == 0x80 && ds.bd == 1);
    return !ds.date && (!ds.ate || ds.atst == 1) && !blend_reads_dst;
}

// GR3_TITLE_ADAPTIVE_FIX_V03_HELPER_BEGIN
struct TS06Point { int x,y; u32 z; };
static constexpr TS06Point ts06_ref0[] = {
    {-155,3717,26340}, {17,3838,25272}, {527,3838,25272},
    {527,3838,25272}, {377,3717,26340}, {-155,3717,26340},
    {-341,3585,27502}, {-155,3717,26340}, {377,3717,26340},
    {377,3717,26340}, {527,3838,25272}, {1036,3838,25272},
    {377,3717,26340}, {214,3585,27502}, {-341,3585,27502},
    {214,3585,27502}, {377,3717,26340}, {908,3717,26340},
    {1036,3838,25272}, {908,3717,26340}, {377,3717,26340},
    {-544,3442,28771}, {-341,3585,27502}, {214,3585,27502},
    {908,3717,26340}, {768,3585,27502}, {214,3585,27502},
    {214,3585,27502}, {36,3442,28771}, {-544,3442,28771},
    {36,3442,28771}, {214,3585,27502}, {768,3585,27502},
    {908,3717,26340}, {1036,3838,25272}, {1546,3838,25272},
    {768,3585,27502}, {908,3717,26340}, {1439,3717,26340},
    {768,3585,27502}, {616,3442,28771}, {36,3442,28771},
    {-767,3284,30161}, {-544,3442,28771}, {36,3442,28771},
    {1546,3838,25272}, {1439,3717,26340}, {908,3717,26340},
    {-159,3284,30161}, {36,3442,28771}, {616,3442,28771},
    {36,3442,28771}, {-159,3284,30161}, {-767,3284,30161},
    {616,3442,28771}, {768,3585,27502}, {1323,3585,27502},
    {1439,3717,26340}, {1323,3585,27502}, {768,3585,27502},
    {616,3442,28771}, {448,3284,30161}, {-159,3284,30161},
    {1323,3585,27502}, {1196,3442,28771}, {616,3442,28771},
    {-1013,3111,31693}, {-767,3284,30161}, {-159,3284,30161},
    {448,3284,30161}, {616,3442,28771}, {1196,3442,28771},
    {1439,3717,26340}, {1546,3838,25272}, {2056,3838,25272},
    {-374,3111,31693}, {-159,3284,30161}, {448,3284,30161},
    {1323,3585,27502}, {1439,3717,26340}, {1971,3717,26340},
    {-159,3284,30161}, {-374,3111,31693}, {-1013,3111,31693},
    {1196,3442,28771}, {1323,3585,27502}, {1878,3585,27502},
    {2056,3838,25272}, {1971,3717,26340}, {1439,3717,26340},
    {1196,3442,28771}, {1056,3284,30161}, {448,3284,30161},
    {448,3284,30161}, {264,3111,31693}, {-374,3111,31693},
    {1971,3717,26340}, {1878,3585,27502}, {1323,3585,27502},
    {264,3111,31693}, {448,3284,30161}, {1056,3284,30161},
    {-1284,2919,33386}, {-1013,3111,31693}, {-374,3111,31693},
    {1056,3284,30161}, {1196,3442,28771}, {1776,3442,28771},
    {1878,3585,27502}, {1776,3442,28771}, {1196,3442,28771},
    {-612,2919,33386}, {-374,3111,31693}, {264,3111,31693},
    {-374,3111,31693}, {-612,2919,33386}, {-1284,2919,33386},
    {1056,3284,30161}, {903,3111,31693}, {264,3111,31693},
    {1971,3717,26340}, {2056,3838,25272}, {2566,3838,25272},
    {1878,3585,27502}, {1971,3717,26340}, {2502,3717,26340},
    {264,3111,31693}, {61,2919,33386}, {-612,2919,33386},
    {1776,3442,28771}, {1664,3284,30161}, {1056,3284,30161},
    {61,2919,33386}, {264,3111,31693}, {903,3111,31693},
    {903,3111,31693}, {1056,3284,30161}, {1664,3284,30161},
    {1776,3442,28771}, {1878,3585,27502}, {2432,3585,27502},
    {2566,3838,25272}, {2502,3717,26340}, {1971,3717,26340},
    {-1587,2706,35270}, {-1284,2919,33386}, {-612,2919,33386},
    {2502,3717,26340}, {2432,3585,27502}, {1878,3585,27502},
    {-876,2706,35270}, {-612,2919,33386}, {61,2919,33386},
    {903,3111,31693}, {733,2919,33386}, {61,2919,33386},
    {1664,3284,30161}, {1776,3442,28771}, {2356,3442,28771},
    {1664,3284,30161}, {1542,3111,31693}, {903,3111,31693},
    {-612,2919,33386}, {-876,2706,35270}, {-1587,2706,35270},
    {2432,3585,27502}, {2356,3442,28771}, {1776,3442,28771},
    {733,2919,33386}, {903,3111,31693}, {1542,3111,31693},
    {61,2919,33386}, {-166,2706,35270}, {-876,2706,35270},
    {-166,2706,35270}, {61,2919,33386}, {733,2919,33386},
    {1542,3111,31693}, {1664,3284,30161}, {2272,3284,30161},
    {2356,3442,28771}, {2272,3284,30161}, {1664,3284,30161},
    {2502,3717,26340}, {2566,3838,25272}, {3076,3838,25272},
    {2432,3585,27502}, {2502,3717,26340}, {3033,3717,26340},
    {-1925,2468,37378}, {-1587,2706,35270}, {-876,2706,35270},
    {1542,3111,31693}, {1406,2919,33386}, {733,2919,33386},
    {733,2919,33386}, {544,2706,35270}, {-166,2706,35270},
    {-1172,2468,37378}, {-876,2706,35270}, {-166,2706,35270},
    {2356,3442,28771}, {2432,3585,27502}, {2987,3585,27502},
    {544,2706,35270}, {733,2919,33386}, {1406,2919,33386},
    {-876,2706,35270}, {-1172,2468,37378}, {-1925,2468,37378},
    {3076,3838,25272}, {3033,3717,26340}, {2502,3717,26340},
    {2272,3284,30161}, {2180,3111,31693}, {1542,3111,31693},
    {1406,2919,33386}, {1542,3111,31693}, {2180,3111,31693},
    {3033,3717,26340}, {2987,3585,27502}, {2432,3585,27502},
    {2272,3284,30161}, {2356,3442,28771}, {2936,3442,28771},
    {-419,2468,37378}, {-166,2706,35270}, {544,2706,35270},
    {-166,2706,35270}, {-419,2468,37378}, {-1172,2468,37378},
    {2987,3585,27502}, {2936,3442,28771}, {2356,3442,28771},
    {1406,2919,33386}, {1255,2706,35270}, {544,2706,35270},
    {2180,3111,31693}, {2272,3284,30161}, {2880,3284,30161},
    {-2305,2199,39753}, {-1925,2468,37378}, {-1172,2468,37378},
    {2180,3111,31693}, {2078,2919,33386}, {1406,2919,33386},
    {544,2706,35270}, {333,2468,37378}, {-419,2468,37378},
    {2936,3442,28771}, {2880,3284,30161}, {2272,3284,30161},
    {-1505,2199,39753}, {-1172,2468,37378}, {-419,2468,37378},
    {333,2468,37378}, {544,2706,35270}, {1255,2706,35270},
    {1255,2706,35270}, {1406,2919,33386}, {2078,2919,33386},
    {3033,3717,26340}, {3076,3838,25272}, {3586,3838,25272},
    {2987,3585,27502}, {3033,3717,26340}, {3565,3717,26340},
    {-1172,2468,37378}, {-1505,2199,39753}, {-2305,2199,39753},
    {-705,2199,39753}, {-419,2468,37378}, {333,2468,37378},
    {2936,3442,28771}, {2987,3585,27502}, {3541,3585,27502},
    {2078,2919,33386}, {2180,3111,31693}, {2819,3111,31693},
    {2880,3284,30161}, {2819,3111,31693}, {2180,3111,31693},
    {-419,2468,37378}, {-705,2199,39753}, {-1505,2199,39753},
    {1255,2706,35270}, {1086,2468,37378}, {333,2468,37378},
    {3565,3717,26340}, {3586,3838,25272}, {4096,3838,25272},
    {4096,3838,25272}, {4096,3717,26340}, {3565,3717,26340},
    {3586,3838,25272}, {3565,3717,26340}, {3033,3717,26340},
    {3541,3585,27502}, {3565,3717,26340}, {4096,3717,26340},
    {4096,3717,26340}, {4096,3838,25272}, {4606,3838,25272},
    {4096,3717,26340}, {4096,3585,27502}, {3541,3585,27502},
    {3565,3717,26340}, {3541,3585,27502}, {2987,3585,27502},
    {4096,3585,27502}, {4096,3717,26340}, {4627,3717,26340},
    {4606,3838,25272}, {4627,3717,26340}, {4096,3717,26340},
    {3516,3442,28771}, {3541,3585,27502}, {4096,3585,27502},
    {4627,3717,26340}, {4651,3585,27502}, {4096,3585,27502},
    {4096,3585,27502}, {4096,3442,28771}, {3516,3442,28771},
    {4096,3442,28771}, {4096,3585,27502}, {4651,3585,27502},
    {3541,3585,27502}, {3516,3442,28771}, {2936,3442,28771},
    {4627,3717,26340}, {4606,3838,25272}, {5116,3838,25272},
    {4651,3585,27502}, {4627,3717,26340}, {5159,3717,26340},
    {4651,3585,27502}, {4676,3442,28771}, {4096,3442,28771},
    {3488,3284,30161}, {3516,3442,28771}, {4096,3442,28771},
    {5116,3838,25272}, {5159,3717,26340}, {4627,3717,26340},
    {2880,3284,30161}, {2936,3442,28771}, {3516,3442,28771},
    {4096,3284,30161}, {4096,3442,28771}, {4676,3442,28771},
    {4096,3442,28771}, {4096,3284,30161}, {3488,3284,30161},
    {4676,3442,28771}, {4651,3585,27502}, {5205,3585,27502},
    {3516,3442,28771}, {3488,3284,30161}, {2880,3284,30161},
    {5159,3717,26340}, {5205,3585,27502}, {4651,3585,27502},
    {4676,3442,28771}, {4704,3284,30161}, {4096,3284,30161},
    {5205,3585,27502}, {5256,3442,28771}, {4676,3442,28771},
    {3457,3111,31693}, {3488,3284,30161}, {4096,3284,30161},
    {4704,3284,30161}, {4676,3442,28771}, {5256,3442,28771},
    {5159,3717,26340}, {5116,3838,25272}, {5626,3838,25272},
    {2819,3111,31693}, {2880,3284,30161}, {3488,3284,30161},
    {4096,3111,31693}, {4096,3284,30161}, {4704,3284,30161},
    {5205,3585,27502}, {5159,3717,26340}, {5690,3717,26340},
    {4096,3284,30161}, {4096,3111,31693}, {3457,3111,31693},
    {3488,3284,30161}, {3457,3111,31693}, {2819,3111,31693},
    {5256,3442,28771}, {5205,3585,27502}, {5760,3585,27502},
    {5626,3838,25272}, {5690,3717,26340}, {5159,3717,26340},
    {5256,3442,28771}, {5312,3284,30161}, {4704,3284,30161},
    {4704,3284,30161}, {4735,3111,31693}, {4096,3111,31693},
    {5690,3717,26340}, {5760,3585,27502}, {5205,3585,27502},
    {4735,3111,31693}, {4704,3284,30161}, {5312,3284,30161},
    {3423,2919,33386}, {3457,3111,31693}, {4096,3111,31693},
    {5312,3284,30161}, {5256,3442,28771}, {5836,3442,28771},
    {5760,3585,27502}, {5836,3442,28771}, {5256,3442,28771},
    {2751,2919,33386}, {2819,3111,31693}, {3457,3111,31693},
    {4096,2919,33386}, {4096,3111,31693}, {4735,3111,31693},
    {4096,3111,31693}, {4096,2919,33386}, {3423,2919,33386},
    {5312,3284,30161}, {5373,3111,31693}, {4735,3111,31693},
    {3457,3111,31693}, {3423,2919,33386}, {2751,2919,33386},
    {5690,3717,26340}, {5626,3838,25272}, {6136,3838,25272},
    {5760,3585,27502}, {5690,3717,26340}, {6221,3717,26340},
    {4735,3111,31693}, {4769,2919,33386}, {4096,2919,33386},
    {5836,3442,28771}, {5920,3284,30161}, {5312,3284,30161},
    {4769,2919,33386}, {4735,3111,31693}, {5373,3111,31693},
    {5373,3111,31693}, {5312,3284,30161}, {5920,3284,30161},
    {2819,3111,31693}, {2751,2919,33386}, {2078,2919,33386},
    {5836,3442,28771}, {5760,3585,27502}, {6315,3585,27502},
    {6136,3838,25272}, {6221,3717,26340}, {5690,3717,26340},
    {3386,2706,35270}, {3423,2919,33386}, {4096,2919,33386},
    {6221,3717,26340}, {6315,3585,27502}, {5760,3585,27502},
    {2675,2706,35270}, {2751,2919,33386}, {3423,2919,33386},
    {4096,2706,35270}, {4096,2919,33386}, {4769,2919,33386},
    {5373,3111,31693}, {5441,2919,33386}, {4769,2919,33386},
    {5920,3284,30161}, {5836,3442,28771}, {6416,3442,28771},
    {5920,3284,30161}, {6012,3111,31693}, {5373,3111,31693},
    {4096,2919,33386}, {4096,2706,35270}, {3386,2706,35270},
    {3423,2919,33386}, {3386,2706,35270}, {2675,2706,35270},
    {6315,3585,27502}, {6416,3442,28771}, {5836,3442,28771},
    {5441,2919,33386}, {5373,3111,31693}, {6012,3111,31693},
    {4769,2919,33386}, {4806,2706,35270}, {4096,2706,35270},
    {4806,2706,35270}, {4769,2919,33386}, {5441,2919,33386},
    {1965,2706,35270}, {2078,2919,33386}, {2751,2919,33386},
    {2751,2919,33386}, {2675,2706,35270}, {1965,2706,35270},
    {6012,3111,31693}, {5920,3284,30161}, {6528,3284,30161},
    {6416,3442,28771}, {6528,3284,30161}, {5920,3284,30161},
    {6221,3717,26340}, {6136,3838,25272}, {6646,3838,25272},
    {6315,3585,27502}, {6221,3717,26340}, {6753,3717,26340},
    {3343,2468,37378}, {3386,2706,35270}, {4096,2706,35270},
    {6012,3111,31693}, {6114,2919,33386}, {5441,2919,33386},
    {5441,2919,33386}, {5517,2706,35270}, {4806,2706,35270},
    {2591,2468,37378}, {2675,2706,35270}, {3386,2706,35270},
    {4096,2468,37378}, {4096,2706,35270}, {4806,2706,35270},
    {6416,3442,28771}, {6315,3585,27502}, {6869,3585,27502},
    {5517,2706,35270}, {5441,2919,33386}, {6114,2919,33386},
    {2078,2919,33386}, {1965,2706,35270}, {1255,2706,35270},
    {4096,2706,35270}, {4096,2468,37378}, {3343,2468,37378},
    {6646,3838,25272}, {6753,3717,26340}, {6221,3717,26340},
    {6528,3284,30161}, {6650,3111,31693}, {6012,3111,31693},
    {3386,2706,35270}, {3343,2468,37378}, {2591,2468,37378},
    {6114,2919,33386}, {6012,3111,31693}, {6650,3111,31693},
    {6753,3717,26340}, {6869,3585,27502}, {6315,3585,27502},
    {6528,3284,30161}, {6416,3442,28771}, {6996,3442,28771},
    {1838,2468,37378}, {1965,2706,35270}, {2675,2706,35270},
    {4849,2468,37378}, {4806,2706,35270}, {5517,2706,35270},
    {4806,2706,35270}, {4849,2468,37378}, {4096,2468,37378},
    {2675,2706,35270}, {2591,2468,37378}, {1838,2468,37378},
    {6869,3585,27502}, {6996,3442,28771}, {6416,3442,28771},
    {6753,3717,26340}, {6646,3838,25272}, {7156,3838,25272},
    {7156,3838,25272}, {7284,3717,26340}, {6753,3717,26340},
    {6869,3585,27502}, {6753,3717,26340}, {7284,3717,26340},
    {7284,3717,26340}, {7156,3838,25272}, {7665,3838,25272},
    {7284,3717,26340}, {7424,3585,27502}, {6869,3585,27502},
    {7424,3585,27502}, {7284,3717,26340}, {7815,3717,26340},
    {7665,3838,25272}, {7815,3717,26340}, {7284,3717,26340},
    {6996,3442,28771}, {6869,3585,27502}, {7424,3585,27502},
    {7815,3717,26340}, {7978,3585,27502}, {7424,3585,27502},
    {7424,3585,27502}, {7576,3442,28771}, {6996,3442,28771},
    {7576,3442,28771}, {7424,3585,27502}, {7978,3585,27502},
    {7815,3717,26340}, {7665,3838,25272}, {8175,3838,25272},
    {7978,3585,27502}, {7815,3717,26340}, {8347,3717,26340},
    {7978,3585,27502}, {8156,3442,28771}, {7576,3442,28771},
    {7136,3284,30161}, {6996,3442,28771}, {7576,3442,28771},
    {8175,3838,25272}, {8347,3717,26340}, {7815,3717,26340},
    {7744,3284,30161}, {7576,3442,28771}, {8156,3442,28771},
    {7576,3442,28771}, {7744,3284,30161}, {7136,3284,30161},
    {8156,3442,28771}, {7978,3585,27502}, {8533,3585,27502},
    {6996,3442,28771}, {7136,3284,30161}, {6528,3284,30161},
    {8347,3717,26340}, {8533,3585,27502}, {7978,3585,27502},
    {8156,3442,28771}, {8351,3284,30161}, {7744,3284,30161},
    {8533,3585,27502}, {8736,3442,28771}, {8156,3442,28771},
    {7289,3111,31693}, {7136,3284,30161}, {7744,3284,30161},
    {8351,3284,30161}, {8156,3442,28771}, {8736,3442,28771},
    {6650,3111,31693}, {6528,3284,30161}, {7136,3284,30161},
    {7928,3111,31693}, {7744,3284,30161}, {8351,3284,30161},
    {7744,3284,30161}, {7928,3111,31693}, {7289,3111,31693},
    {7136,3284,30161}, {7289,3111,31693}, {6650,3111,31693},
    {8736,3442,28771}, {8959,3284,30161}, {8351,3284,30161},
    {8351,3284,30161}, {8566,3111,31693}, {7928,3111,31693},
    {8566,3111,31693}, {8351,3284,30161}, {8959,3284,30161},
    {7459,2919,33386}, {7289,3111,31693}, {7928,3111,31693},
    {6786,2919,33386}, {6650,3111,31693}, {7289,3111,31693},
    {8131,2919,33386}, {7928,3111,31693}, {8566,3111,31693},
    {7928,3111,31693}, {8131,2919,33386}, {7459,2919,33386},
    {8959,3284,30161}, {9205,3111,31693}, {8566,3111,31693},
    {7289,3111,31693}, {7459,2919,33386}, {6786,2919,33386},
    {8566,3111,31693}, {8804,2919,33386}, {8131,2919,33386},
    {8804,2919,33386}, {8566,3111,31693}, {9205,3111,31693},
    {6650,3111,31693}, {6786,2919,33386}, {6114,2919,33386},
    {7648,2706,35270}, {7459,2919,33386}, {8131,2919,33386},
    {6937,2706,35270}, {6786,2919,33386}, {7459,2919,33386},
    {8358,2706,35270}, {8131,2919,33386}, {8804,2919,33386},
    {9205,3111,31693}, {9476,2919,33386}, {8804,2919,33386},
    {8131,2919,33386}, {8358,2706,35270}, {7648,2706,35270},
    {7459,2919,33386}, {7648,2706,35270}, {6937,2706,35270},
    {8804,2919,33386}, {9068,2706,35270}, {8358,2706,35270},
    {6227,2706,35270}, {6114,2919,33386}, {6786,2919,33386},
    {9068,2706,35270}, {8804,2919,33386}, {9476,2919,33386},
    {6786,2919,33386}, {6937,2706,35270}, {6227,2706,35270},
    {7859,2468,37378}, {7648,2706,35270}, {8358,2706,35270},
    {9476,2919,33386}, {9779,2706,35270}, {9068,2706,35270},
    {7106,2468,37378}, {6937,2706,35270}, {7648,2706,35270},
    {8611,2468,37378}, {8358,2706,35270}, {9068,2706,35270},
    {6114,2919,33386}, {6227,2706,35270}, {5517,2706,35270},
    {8358,2706,35270}, {8611,2468,37378}, {7859,2468,37378},
    {7648,2706,35270}, {7859,2468,37378}, {7106,2468,37378},
    {6354,2468,37378}, {6227,2706,35270}, {6937,2706,35270},
    {9364,2468,37378}, {9068,2706,35270}, {9779,2706,35270},
    {9068,2706,35270}, {9364,2468,37378}, {8611,2468,37378},
    {6937,2706,35270}, {7106,2468,37378}, {6354,2468,37378},
    {8097,2199,39753}, {7859,2468,37378}, {8611,2468,37378},
    {9779,2706,35270}, {10117,2468,37378}, {9364,2468,37378},
    {7297,2199,39753}, {7106,2468,37378}, {7859,2468,37378},
    {8897,2199,39753}, {8611,2468,37378}, {9364,2468,37378},
    {5601,2468,37378}, {5517,2706,35270}, {6227,2706,35270},
    {6227,2706,35270}, {6354,2468,37378}, {5601,2468,37378},
    {8611,2468,37378}, {8897,2199,39753}, {8097,2199,39753},
    {7859,2468,37378}, {8097,2199,39753}, {7297,2199,39753},
    {6496,2199,39753}, {6354,2468,37378}, {7106,2468,37378},
    {9697,2199,39753}, {9364,2468,37378}, {10117,2468,37378},
    {9364,2468,37378}, {9697,2199,39753}, {8897,2199,39753},
    {7106,2468,37378}, {7297,2199,39753}, {6496,2199,39753},
    {5517,2706,35270}, {5601,2468,37378}, {4849,2468,37378},
    {10117,2468,37378}, {10497,2199,39753}, {9697,2199,39753},
    {8367,1894,42448}, {8097,2199,39753}, {8897,2199,39753},
    {5696,2199,39753}, {5601,2468,37378}, {6354,2468,37378},
    {7513,1894,42448}, {7297,2199,39753}, {8097,2199,39753},
    {9221,1894,42448}, {8897,2199,39753}, {9697,2199,39753},
    {6354,2468,37378}, {6496,2199,39753}, {5696,2199,39753},
    {8897,2199,39753}, {9221,1894,42448}, {8367,1894,42448},
    {8097,2199,39753}, {8367,1894,42448}, {7513,1894,42448},
    {6659,1894,42448}, {6496,2199,39753}, {7297,2199,39753},
    {10075,1894,42448}, {9697,2199,39753}, {10497,2199,39753},
    {9697,2199,39753}, {10075,1894,42448}, {9221,1894,42448},
    {7297,2199,39753}, {7513,1894,42448}, {6659,1894,42448},
    {4896,2199,39753}, {4849,2468,37378}, {5601,2468,37378},
    {5601,2468,37378}, {5696,2199,39753}, {4896,2199,39753},
    {10497,2199,39753}, {10929,1894,42448}, {10075,1894,42448},
    {5804,1894,42448}, {5696,2199,39753}, {6496,2199,39753},
    {8676,1545,45534}, {8367,1894,42448}, {9221,1894,42448},
    {6496,2199,39753}, {6659,1894,42448}, {5804,1894,42448},
    {7760,1545,45534}, {7513,1894,42448}, {8367,1894,42448},
    {1086,2468,37378}, {1255,2706,35270}, {1965,2706,35270},
    {1965,2706,35270}, {1838,2468,37378}, {1086,2468,37378},
    {895,2199,39753}, {1086,2468,37378}, {1838,2468,37378},
    {1838,2468,37378}, {1696,2199,39753}, {895,2199,39753},
    {1086,2468,37378}, {895,2199,39753}, {95,2199,39753},
    {95,2199,39753}, {333,2468,37378}, {1086,2468,37378},
    {1696,2199,39753}, {1838,2468,37378}, {2591,2468,37378},
    {679,1894,42448}, {895,2199,39753}, {1696,2199,39753},
    {2591,2468,37378}, {2496,2199,39753}, {1696,2199,39753},
    {1696,2199,39753}, {1533,1894,42448}, {679,1894,42448},
    {-175,1894,42448}, {95,2199,39753}, {895,2199,39753},
    {1533,1894,42448}, {1696,2199,39753}, {2496,2199,39753},
    {895,2199,39753}, {679,1894,42448}, {-175,1894,42448},
    {333,2468,37378}, {95,2199,39753}, {-705,2199,39753},
    {2496,2199,39753}, {2591,2468,37378}, {3343,2468,37378},
    {2496,2199,39753}, {2388,1894,42448}, {1533,1894,42448},
    {432,1545,45534}, {679,1894,42448}, {1533,1894,42448},
    {95,2199,39753}, {-175,1894,42448}, {-1029,1894,42448},
    {-484,1545,45534}, {-175,1894,42448}, {679,1894,42448},
    {1348,1545,45534}, {1533,1894,42448}, {2388,1894,42448},
    {1533,1894,42448}, {1348,1545,45534}, {432,1545,45534},
    {2388,1894,42448}, {2496,2199,39753}, {3296,2199,39753},
    {-1029,1894,42448}, {-705,2199,39753}, {95,2199,39753},
    {679,1894,42448}, {432,1545,45534}, {-484,1545,45534},
    {3343,2468,37378}, {3296,2199,39753}, {2496,2199,39753},
    {2388,1894,42448}, {2264,1545,45534}, {1348,1545,45534},
    {3296,2199,39753}, {3242,1894,42448}, {2388,1894,42448},
    {146,1141,49101}, {432,1545,45534}, {1348,1545,45534},
    {-175,1894,42448}, {-484,1545,45534}, {-1400,1545,45534},
    {2264,1545,45534}, {2388,1894,42448}, {3242,1894,42448},
    {-1400,1545,45534}, {-1029,1894,42448}, {-175,1894,42448},
    {-842,1141,49101}, {-484,1545,45534}, {432,1545,45534},
    {1133,1141,49101}, {1348,1545,45534}, {2264,1545,45534},
    {3296,2199,39753}, {3343,2468,37378}, {4096,2468,37378},
    {-705,2199,39753}, {-1029,1894,42448}, {-1883,1894,42448},
    {1348,1545,45534}, {1133,1141,49101}, {146,1141,49101},
    {432,1545,45534}, {146,1141,49101}, {-842,1141,49101},
    {3242,1894,42448}, {3296,2199,39753}, {4096,2199,39753},
    {-1883,1894,42448}, {-1505,2199,39753}, {-705,2199,39753},
    {3242,1894,42448}, {3180,1545,45534}, {2264,1545,45534},
    {2264,1545,45534}, {2121,1141,49101}, {1133,1141,49101},
    {4096,2468,37378}, {4096,2199,39753}, {3296,2199,39753},
    {2121,1141,49101}, {2264,1545,45534}, {3180,1545,45534},
    {-1829,1141,49101}, {-1400,1545,45534}, {-484,1545,45534},
    {-484,1545,45534}, {-842,1141,49101}, {-1829,1141,49101},
    {-1029,1894,42448}, {-1400,1545,45534}, {-2316,1545,45534},
    {3180,1545,45534}, {3242,1894,42448}, {4096,1894,42448},
    {-2316,1545,45534}, {-1883,1894,42448}, {-1029,1894,42448},
    {4096,2199,39753}, {4096,2468,37378}, {4849,2468,37378},
    {4849,2468,37378}, {4896,2199,39753}, {4096,2199,39753},
    {4096,1894,42448}, {4096,2199,39753}, {4896,2199,39753},
    {4896,2199,39753}, {4950,1894,42448}, {4096,1894,42448},
    {4096,2199,39753}, {4096,1894,42448}, {3242,1894,42448},
    {4950,1894,42448}, {4896,2199,39753}, {5696,2199,39753},
    {4096,1545,45534}, {4096,1894,42448}, {4950,1894,42448},
    {5696,2199,39753}, {5804,1894,42448}, {4950,1894,42448},
    {4950,1894,42448}, {5012,1545,45534}, {4096,1545,45534},
    {5012,1545,45534}, {4950,1894,42448}, {5804,1894,42448},
    {4096,1894,42448}, {4096,1545,45534}, {3180,1545,45534},
    {5804,1894,42448}, {5928,1545,45534}, {5012,1545,45534},
    {4096,1141,49101}, {4096,1545,45534}, {5012,1545,45534},
    {3108,1141,49101}, {3180,1545,45534}, {4096,1545,45534},
    {5084,1141,49101}, {5012,1545,45534}, {5928,1545,45534},
    {5012,1545,45534}, {5084,1141,49101}, {4096,1141,49101},
    {5928,1545,45534}, {5804,1894,42448}, {6659,1894,42448},
    {4096,1545,45534}, {4096,1141,49101}, {3108,1141,49101},
    {5928,1545,45534}, {6071,1141,49101}, {5084,1141,49101},
    {6659,1894,42448}, {6844,1545,45534}, {5928,1545,45534},
    {3180,1545,45534}, {3108,1141,49101}, {2121,1141,49101},
    {6071,1141,49101}, {5928,1545,45534}, {6844,1545,45534},
    {6844,1545,45534}, {6659,1894,42448}, {7513,1894,42448},
    {6844,1545,45534}, {7059,1141,49101}, {6071,1141,49101},
    {7059,1141,49101}, {6844,1545,45534}, {7760,1545,45534},
    {7513,1894,42448}, {7760,1545,45534}, {6844,1545,45534},
    {7760,1545,45534}, {8046,1141,49101}, {7059,1141,49101},
    {8046,1141,49101}, {7760,1545,45534}, {8676,1545,45534},
    {8367,1894,42448}, {8676,1545,45534}, {7760,1545,45534},
    {8676,1545,45534}, {9034,1141,49101}, {8046,1141,49101},
    {9034,1141,49101}, {8676,1545,45534}, {9592,1545,45534},
    {9221,1894,42448}, {9592,1545,45534}, {8676,1545,45534},
    {9592,1545,45534}, {10021,1141,49101}, {9034,1141,49101},
    {9592,1545,45534}, {9221,1894,42448}, {10075,1894,42448},
    {10021,1141,49101}, {9592,1545,45534}, {10508,1545,45534},
    {10075,1894,42448}, {10508,1545,45534}, {9592,1545,45534},
    {10508,1545,45534}, {11009,1141,49101}, {10021,1141,49101},
    {-1400,1545,45534}, {-1829,1141,49101}, {-2817,1141,49101},
    {10508,1545,45534}, {10075,1894,42448}, {10929,1894,42448},
    {-2817,1141,49101}, {-2316,1545,45534}, {-1400,1545,45534},
    {11009,1141,49101}, {10508,1545,45534}, {11424,1545,45534},
    {10929,1894,42448}, {11424,1545,45534}, {10508,1545,45534},
    {11424,1545,45534}, {11996,1141,49101}, {11009,1141,49101},
    {-1505,2199,39753}, {-1883,1894,42448}, {-2737,1894,42448},
    {-1883,1894,42448}, {-2316,1545,45534}, {-3232,1545,45534},
    {-2737,1894,42448}, {-2305,2199,39753}, {-1505,2199,39753},
    {-2316,1545,45534}, {-2817,1141,49101}, {-3804,1141,49101},
    {-3232,1545,45534}, {-2737,1894,42448}, {-1883,1894,42448},
    {-3804,1141,49101}, {-3232,1545,45534}, {-2316,1545,45534},
};
static constexpr TS06Point ts06_ref1[] = {
    {-691,1282,66527}, {-576,1760,64936}, {-292,1282,66527},
    {-187,1760,64936}, {-292,1282,66527}, {-576,1760,64936},
    {-292,1282,66527}, {-187,1760,64936}, {107,1282,66527},
    {-576,1760,64936}, {-468,2216,63419}, {-187,1760,64936},
    {202,1760,64936}, {107,1282,66527}, {-187,1760,64936},
    {-187,1760,64936}, {-87,2216,63419}, {202,1760,64936},
    {-87,2216,63419}, {-187,1760,64936}, {-468,2216,63419},
    {293,2216,63419}, {202,1760,64936}, {-87,2216,63419},
    {107,1282,66527}, {202,1760,64936}, {506,1282,66527},
    {-468,2216,63419}, {-364,2651,61971}, {-87,2216,63419},
    {202,1760,64936}, {293,2216,63419}, {592,1760,64936},
    {592,1760,64936}, {506,1282,66527}, {202,1760,64936},
    {-87,2216,63419}, {8,2651,61971}, {293,2216,63419},
    {8,2651,61971}, {-87,2216,63419}, {-364,2651,61971},
    {673,2216,63419}, {592,1760,64936}, {293,2216,63419},
    {380,2651,61971}, {293,2216,63419}, {8,2651,61971},
    {293,2216,63419}, {380,2651,61971}, {673,2216,63419},
    {506,1282,66527}, {592,1760,64936}, {905,1282,66527},
    {592,1760,64936}, {673,2216,63419}, {981,1760,64936},
    {-364,2651,61971}, {-264,3067,60586}, {8,2651,61971},
    {981,1760,64936}, {905,1282,66527}, {592,1760,64936},
    {8,2651,61971}, {99,3067,60586}, {380,2651,61971},
    {751,2651,61971}, {673,2216,63419}, {380,2651,61971},
    {99,3067,60586}, {8,2651,61971}, {-264,3067,60586},
    {1054,2216,63419}, {981,1760,64936}, {673,2216,63419},
    {673,2216,63419}, {751,2651,61971}, {1054,2216,63419},
    {380,2651,61971}, {462,3067,60586}, {751,2651,61971},
    {462,3067,60586}, {380,2651,61971}, {99,3067,60586},
    {905,1282,66527}, {981,1760,64936}, {1304,1282,66527},
    {981,1760,64936}, {1054,2216,63419}, {1370,1760,64936},
    {1123,2651,61971}, {1054,2216,63419}, {751,2651,61971},
    {826,3067,60586}, {751,2651,61971}, {462,3067,60586},
    {-264,3067,60586}, {-169,3465,59263}, {99,3067,60586},
    {1370,1760,64936}, {1304,1282,66527}, {981,1760,64936},
    {751,2651,61971}, {826,3067,60586}, {1123,2651,61971},
    {99,3067,60586}, {186,3465,59263}, {462,3067,60586},
    {1054,2216,63419}, {1123,2651,61971}, {1434,2216,63419},
    {1434,2216,63419}, {1370,1760,64936}, {1054,2216,63419},
    {186,3465,59263}, {99,3067,60586}, {-169,3465,59263},
    {462,3067,60586}, {542,3465,59263}, {826,3067,60586},
    {542,3465,59263}, {462,3067,60586}, {186,3465,59263},
    {1189,3067,60586}, {1123,2651,61971}, {826,3067,60586},
    {1304,1282,66527}, {1370,1760,64936}, {1703,1282,66527},
    {1495,2651,61971}, {1434,2216,63419}, {1123,2651,61971},
    {1370,1760,64936}, {1434,2216,63419}, {1760,1760,64936},
    {1123,2651,61971}, {1189,3067,60586}, {1495,2651,61971},
    {897,3465,59263}, {826,3067,60586}, {542,3465,59263},
    {826,3067,60586}, {897,3465,59263}, {1189,3067,60586},
    {1760,1760,64936}, {1703,1282,66527}, {1370,1760,64936},
    {-169,3465,59263}, {-78,3846,57997}, {186,3465,59263},
    {1434,2216,63419}, {1495,2651,61971}, {1814,2216,63419},
    {186,3465,59263}, {269,3846,57997}, {542,3465,59263},
    {1814,2216,63419}, {1760,1760,64936}, {1434,2216,63419},
    {1552,3067,60586}, {1495,2651,61971}, {1189,3067,60586},
    {1252,3465,59263}, {1189,3067,60586}, {897,3465,59263},
    {542,3465,59263}, {617,3846,57997}, {897,3465,59263},
    {269,3846,57997}, {186,3465,59263}, {-78,3846,57997},
    {1189,3067,60586}, {1252,3465,59263}, {1552,3067,60586},
    {617,3846,57997}, {542,3465,59263}, {269,3846,57997},
    {1866,2651,61971}, {1814,2216,63419}, {1495,2651,61971},
    {1495,2651,61971}, {1552,3067,60586}, {1866,2651,61971},
    {1703,1282,66527}, {1760,1760,64936}, {2102,1282,66527},
    {1760,1760,64936}, {1814,2216,63419}, {2149,1760,64936},
    {897,3465,59263}, {965,3846,57997}, {1252,3465,59263},
    {965,3846,57997}, {897,3465,59263}, {617,3846,57997},
    {2149,1760,64936}, {2102,1282,66527}, {1760,1760,64936},
    {1608,3465,59263}, {1552,3067,60586}, {1252,3465,59263},
    {1814,2216,63419}, {1866,2651,61971}, {2195,2216,63419},
    {1916,3067,60586}, {1866,2651,61971}, {1552,3067,60586},
    {2195,2216,63419}, {2149,1760,64936}, {1814,2216,63419},
    {1552,3067,60586}, {1608,3465,59263}, {1916,3067,60586},
    {1313,3846,57997}, {1252,3465,59263}, {965,3846,57997},
    {1252,3465,59263}, {1313,3846,57997}, {1608,3465,59263},
    {2238,2651,61971}, {2195,2216,63419}, {1866,2651,61971},
    {1866,2651,61971}, {1916,3067,60586}, {2238,2651,61971},
    {2102,1282,66527}, {2149,1760,64936}, {2500,1282,66527},
    {2149,1760,64936}, {2195,2216,63419}, {2539,1760,64936},
    {1963,3465,59263}, {1916,3067,60586}, {1608,3465,59263},
    {1661,3846,57997}, {1608,3465,59263}, {1313,3846,57997},
    {2279,3067,60586}, {2238,2651,61971}, {1916,3067,60586},
    {2195,2216,63419}, {2238,2651,61971}, {2575,2216,63419},
    {2539,1760,64936}, {2500,1282,66527}, {2149,1760,64936},
    {1608,3465,59263}, {1661,3846,57997}, {1963,3465,59263},
    {1916,3067,60586}, {1963,3465,59263}, {2279,3067,60586},
    {2575,2216,63419}, {2539,1760,64936}, {2195,2216,63419},
    {2238,2651,61971}, {2279,3067,60586}, {2609,2651,61971},
    {2609,2651,61971}, {2575,2216,63419}, {2238,2651,61971},
    {2009,3846,57997}, {1963,3465,59263}, {1661,3846,57997},
    {2319,3465,59263}, {2279,3067,60586}, {1963,3465,59263},
    {2500,1282,66527}, {2539,1760,64936}, {2899,1282,66527},
    {1963,3465,59263}, {2009,3846,57997}, {2319,3465,59263},
    {2539,1760,64936}, {2575,2216,63419}, {2928,1760,64936},
    {2643,3067,60586}, {2609,2651,61971}, {2279,3067,60586},
    {2279,3067,60586}, {2319,3465,59263}, {2643,3067,60586},
    {2575,2216,63419}, {2609,2651,61971}, {2955,2216,63419},
    {2928,1760,64936}, {2899,1282,66527}, {2539,1760,64936},
    {2955,2216,63419}, {2928,1760,64936}, {2575,2216,63419},
    {2357,3846,57997}, {2319,3465,59263}, {2009,3846,57997},
    {2899,1282,66527}, {2928,1760,64936}, {3298,1282,66527},
    {3317,1760,64936}, {3298,1282,66527}, {2928,1760,64936},
    {3298,1282,66527}, {3317,1760,64936}, {3697,1282,66527},
    {2928,1760,64936}, {2955,2216,63419}, {3317,1760,64936},
    {3707,1760,64936}, {3697,1282,66527}, {3317,1760,64936},
    {3317,1760,64936}, {3335,2216,63419}, {3707,1760,64936},
    {3335,2216,63419}, {3317,1760,64936}, {2955,2216,63419},
    {3716,2216,63419}, {3707,1760,64936}, {3335,2216,63419},
    {3697,1282,66527}, {3707,1760,64936}, {4096,1282,66527},
    {2955,2216,63419}, {2981,2651,61971}, {3335,2216,63419},
    {3707,1760,64936}, {3716,2216,63419}, {4096,1760,64936},
    {4096,1760,64936}, {4096,1282,66527}, {3707,1760,64936},
    {3335,2216,63419}, {3353,2651,61971}, {3716,2216,63419},
    {3353,2651,61971}, {3335,2216,63419}, {2981,2651,61971},
    {2981,2651,61971}, {2955,2216,63419}, {2609,2651,61971},
    {4096,2216,63419}, {4096,1760,64936}, {3716,2216,63419},
    {3724,2651,61971}, {3716,2216,63419}, {3353,2651,61971},
    {3716,2216,63419}, {3724,2651,61971}, {4096,2216,63419},
    {4096,1282,66527}, {4096,1760,64936}, {4495,1282,66527},
    {4096,1760,64936}, {4096,2216,63419}, {4485,1760,64936},
    {2981,2651,61971}, {3006,3067,60586}, {3353,2651,61971},
    {4485,1760,64936}, {4495,1282,66527}, {4096,1760,64936},
    {2609,2651,61971}, {2643,3067,60586}, {2981,2651,61971},
    {3353,2651,61971}, {3369,3067,60586}, {3724,2651,61971},
    {4096,2651,61971}, {4096,2216,63419}, {3724,2651,61971},
    {3369,3067,60586}, {3353,2651,61971}, {3006,3067,60586},
    {4476,2216,63419}, {4485,1760,64936}, {4096,2216,63419},
    {3006,3067,60586}, {2981,2651,61971}, {2643,3067,60586},
    {4096,2216,63419}, {4096,2651,61971}, {4476,2216,63419},
    {3724,2651,61971}, {3733,3067,60586}, {4096,2651,61971},
    {3733,3067,60586}, {3724,2651,61971}, {3369,3067,60586},
    {4495,1282,66527}, {4485,1760,64936}, {4894,1282,66527},
    {4485,1760,64936}, {4476,2216,63419}, {4875,1760,64936},
    {4468,2651,61971}, {4476,2216,63419}, {4096,2651,61971},
    {4096,3067,60586}, {4096,2651,61971}, {3733,3067,60586},
    {3006,3067,60586}, {3030,3465,59263}, {3369,3067,60586},
    {4875,1760,64936}, {4894,1282,66527}, {4485,1760,64936},
    {4096,2651,61971}, {4096,3067,60586}, {4468,2651,61971},
    {2643,3067,60586}, {2674,3465,59263}, {3006,3067,60586},
    {3369,3067,60586}, {3385,3465,59263}, {3733,3067,60586},
    {4476,2216,63419}, {4468,2651,61971}, {4857,2216,63419},
    {4857,2216,63419}, {4875,1760,64936}, {4476,2216,63419},
    {3385,3465,59263}, {3369,3067,60586}, {3030,3465,59263},
    {3030,3465,59263}, {3006,3067,60586}, {2674,3465,59263},
    {3733,3067,60586}, {3741,3465,59263}, {4096,3067,60586},
    {3741,3465,59263}, {3733,3067,60586}, {3385,3465,59263},
    {4459,3067,60586}, {4468,2651,61971}, {4096,3067,60586},
    {2674,3465,59263}, {2643,3067,60586}, {2319,3465,59263},
    {4894,1282,66527}, {4875,1760,64936}, {5293,1282,66527},
    {4839,2651,61971}, {4857,2216,63419}, {4468,2651,61971},
    {4875,1760,64936}, {4857,2216,63419}, {5264,1760,64936},
    {4468,2651,61971}, {4459,3067,60586}, {4839,2651,61971},
    {4096,3465,59263}, {4096,3067,60586}, {3741,3465,59263},
    {4096,3067,60586}, {4096,3465,59263}, {4459,3067,60586},
    {5264,1760,64936}, {5293,1282,66527}, {4875,1760,64936},
    {3030,3465,59263}, {3052,3846,57997}, {3385,3465,59263},
    {4857,2216,63419}, {4839,2651,61971}, {5237,2216,63419},
    {2674,3465,59263}, {2705,3846,57997}, {3030,3465,59263},
    {3385,3465,59263}, {3400,3846,57997}, {3741,3465,59263},
    {5237,2216,63419}, {5264,1760,64936}, {4857,2216,63419},
    {4823,3067,60586}, {4839,2651,61971}, {4459,3067,60586},
    {4451,3465,59263}, {4459,3067,60586}, {4096,3465,59263},
    {2319,3465,59263}, {2357,3846,57997}, {2674,3465,59263},
    {3741,3465,59263}, {3748,3846,57997}, {4096,3465,59263},
    {3400,3846,57997}, {3385,3465,59263}, {3052,3846,57997},
    {3052,3846,57997}, {3030,3465,59263}, {2705,3846,57997},
    {4459,3067,60586}, {4451,3465,59263}, {4823,3067,60586},
    {3748,3846,57997}, {3741,3465,59263}, {3400,3846,57997},
    {5211,2651,61971}, {5237,2216,63419}, {4839,2651,61971},
    {4839,2651,61971}, {4823,3067,60586}, {5211,2651,61971},
    {2705,3846,57997}, {2674,3465,59263}, {2357,3846,57997},
    {5293,1282,66527}, {5264,1760,64936}, {5692,1282,66527},
    {5264,1760,64936}, {5237,2216,63419}, {5653,1760,64936},
    {4096,3465,59263}, {4096,3846,57997}, {4451,3465,59263},
    {4096,3846,57997}, {4096,3465,59263}, {3748,3846,57997},
    {5653,1760,64936}, {5692,1282,66527}, {5264,1760,64936},
    {4807,3465,59263}, {4823,3067,60586}, {4451,3465,59263},
    {5237,2216,63419}, {5211,2651,61971}, {5617,2216,63419},
    {5186,3067,60586}, {5211,2651,61971}, {4823,3067,60586},
    {5617,2216,63419}, {5653,1760,64936}, {5237,2216,63419},
    {4823,3067,60586}, {4807,3465,59263}, {5186,3067,60586},
    {4444,3846,57997}, {4451,3465,59263}, {4096,3846,57997},
    {4451,3465,59263}, {4444,3846,57997}, {4807,3465,59263},
    {5583,2651,61971}, {5617,2216,63419}, {5211,2651,61971},
    {5211,2651,61971}, {5186,3067,60586}, {5583,2651,61971},
    {5692,1282,66527}, {5653,1760,64936}, {6090,1282,66527},
    {5653,1760,64936}, {5617,2216,63419}, {6043,1760,64936},
    {5162,3465,59263}, {5186,3067,60586}, {4807,3465,59263},
    {4792,3846,57997}, {4807,3465,59263}, {4444,3846,57997},
    {5549,3067,60586}, {5583,2651,61971}, {5186,3067,60586},
    {5617,2216,63419}, {5583,2651,61971}, {5997,2216,63419},
    {6043,1760,64936}, {6090,1282,66527}, {5653,1760,64936},
    {4807,3465,59263}, {4792,3846,57997}, {5162,3465,59263},
    {5186,3067,60586}, {5162,3465,59263}, {5549,3067,60586},
    {5997,2216,63419}, {6043,1760,64936}, {5617,2216,63419},
    {5583,2651,61971}, {5549,3067,60586}, {5954,2651,61971},
    {5954,2651,61971}, {5997,2216,63419}, {5583,2651,61971},
    {5140,3846,57997}, {5162,3465,59263}, {4792,3846,57997},
    {6090,1282,66527}, {6043,1760,64936}, {6489,1282,66527},
    {6432,1760,64936}, {6489,1282,66527}, {6043,1760,64936},
    {6489,1282,66527}, {6432,1760,64936}, {6888,1282,66527},
    {6043,1760,64936}, {5997,2216,63419}, {6432,1760,64936},
    {6822,1760,64936}, {6888,1282,66527}, {6432,1760,64936},
    {6432,1760,64936}, {6378,2216,63419}, {6822,1760,64936},
    {6378,2216,63419}, {6432,1760,64936}, {5997,2216,63419},
    {6758,2216,63419}, {6822,1760,64936}, {6378,2216,63419},
    {6888,1282,66527}, {6822,1760,64936}, {7287,1282,66527},
    {5997,2216,63419}, {5954,2651,61971}, {6378,2216,63419},
    {6822,1760,64936}, {6758,2216,63419}, {7211,1760,64936},
    {7211,1760,64936}, {7287,1282,66527}, {6822,1760,64936},
    {6378,2216,63419}, {6326,2651,61971}, {6758,2216,63419},
    {6326,2651,61971}, {6378,2216,63419}, {5954,2651,61971},
    {7138,2216,63419}, {7211,1760,64936}, {6758,2216,63419},
    {6697,2651,61971}, {6758,2216,63419}, {6326,2651,61971},
    {6758,2216,63419}, {6697,2651,61971}, {7138,2216,63419},
    {7287,1282,66527}, {7211,1760,64936}, {7686,1282,66527},
    {7211,1760,64936}, {7138,2216,63419}, {7600,1760,64936},
    {5954,2651,61971}, {5913,3067,60586}, {6326,2651,61971},
    {7600,1760,64936}, {7686,1282,66527}, {7211,1760,64936},
    {6326,2651,61971}, {6276,3067,60586}, {6697,2651,61971},
    {7069,2651,61971}, {7138,2216,63419}, {6697,2651,61971},
    {6276,3067,60586}, {6326,2651,61971}, {5913,3067,60586},
    {7519,2216,63419}, {7600,1760,64936}, {7138,2216,63419},
    {5913,3067,60586}, {5954,2651,61971}, {5549,3067,60586},
    {7138,2216,63419}, {7069,2651,61971}, {7519,2216,63419},
    {6697,2651,61971}, {6640,3067,60586}, {7069,2651,61971},
    {6640,3067,60586}, {6697,2651,61971}, {6276,3067,60586},
    {7686,1282,66527}, {7600,1760,64936}, {8085,1282,66527},
    {7600,1760,64936}, {7519,2216,63419}, {7990,1760,64936},
    {7441,2651,61971}, {7519,2216,63419}, {7069,2651,61971},
    {7003,3067,60586}, {7069,2651,61971}, {6640,3067,60586},
    {5913,3067,60586}, {5873,3465,59263}, {6276,3067,60586},
    {7990,1760,64936}, {8085,1282,66527}, {7600,1760,64936},
    {7069,2651,61971}, {7003,3067,60586}, {7441,2651,61971},
    {6276,3067,60586}, {6229,3465,59263}, {6640,3067,60586},
    {5549,3067,60586}, {5518,3465,59263}, {5913,3067,60586},
    {7519,2216,63419}, {7441,2651,61971}, {7899,2216,63419},
    {7899,2216,63419}, {7990,1760,64936}, {7519,2216,63419},
    {6229,3465,59263}, {6276,3067,60586}, {5873,3465,59263},
    {5873,3465,59263}, {5913,3067,60586}, {5518,3465,59263},
    {6640,3067,60586}, {6584,3465,59263}, {7003,3067,60586},
    {6584,3465,59263}, {6640,3067,60586}, {6229,3465,59263},
    {7366,3067,60586}, {7441,2651,61971}, {7003,3067,60586},
    {5518,3465,59263}, {5549,3067,60586}, {5162,3465,59263},
    {8085,1282,66527}, {7990,1760,64936}, {8484,1282,66527},
    {8379,1760,64936}, {8484,1282,66527}, {7990,1760,64936},
    {8484,1282,66527}, {8379,1760,64936}, {8883,1282,66527},
    {7990,1760,64936}, {7899,2216,63419}, {8379,1760,64936},
    {8768,1760,64936}, {8883,1282,66527}, {8379,1760,64936},
    {8379,1760,64936}, {8279,2216,63419}, {8768,1760,64936},
    {8279,2216,63419}, {8379,1760,64936}, {7899,2216,63419},
    {8660,2216,63419}, {8768,1760,64936}, {8279,2216,63419},
    {7899,2216,63419}, {7812,2651,61971}, {8279,2216,63419},
    {8279,2216,63419}, {8184,2651,61971}, {8660,2216,63419},
    {8184,2651,61971}, {8279,2216,63419}, {7812,2651,61971},
    {7812,2651,61971}, {7899,2216,63419}, {7441,2651,61971},
    {8556,2651,61971}, {8660,2216,63419}, {8184,2651,61971},
    {7812,2651,61971}, {7730,3067,60586}, {8184,2651,61971},
    {7441,2651,61971}, {7366,3067,60586}, {7812,2651,61971},
    {8184,2651,61971}, {8093,3067,60586}, {8556,2651,61971},
    {8093,3067,60586}, {8184,2651,61971}, {7730,3067,60586},
    {7730,3067,60586}, {7812,2651,61971}, {7366,3067,60586},
    {8456,3067,60586}, {8556,2651,61971}, {8093,3067,60586},
    {7730,3067,60586}, {7650,3465,59263}, {8093,3067,60586},
    {7366,3067,60586}, {7295,3465,59263}, {7730,3067,60586},
    {8093,3067,60586}, {8006,3465,59263}, {8456,3067,60586},
    {8006,3465,59263}, {8093,3067,60586}, {7650,3465,59263},
    {7650,3465,59263}, {7730,3067,60586}, {7295,3465,59263},
    {7003,3067,60586}, {6940,3465,59263}, {7366,3067,60586},
    {8361,3465,59263}, {8456,3067,60586}, {8006,3465,59263},
    {7295,3465,59263}, {7366,3067,60586}, {6940,3465,59263},
    {6940,3465,59263}, {7003,3067,60586}, {6584,3465,59263},
    {7650,3465,59263}, {7575,3846,57997}, {8006,3465,59263},
    {7295,3465,59263}, {7227,3846,57997}, {7650,3465,59263},
    {8006,3465,59263}, {7923,3846,57997}, {8361,3465,59263},
    {6940,3465,59263}, {6879,3846,57997}, {7295,3465,59263},
    {7923,3846,57997}, {8006,3465,59263}, {7575,3846,57997},
    {7575,3846,57997}, {7650,3465,59263}, {7227,3846,57997},
    {8270,3846,57997}, {8361,3465,59263}, {7923,3846,57997},
    {7227,3846,57997}, {7295,3465,59263}, {6879,3846,57997},
    {6584,3465,59263}, {6531,3846,57997}, {6940,3465,59263},
    {6879,3846,57997}, {6940,3465,59263}, {6531,3846,57997},
    {6229,3465,59263}, {6183,3846,57997}, {6584,3465,59263},
    {6531,3846,57997}, {6584,3465,59263}, {6183,3846,57997},
    {5873,3465,59263}, {5835,3846,57997}, {6229,3465,59263},
    {6183,3846,57997}, {6229,3465,59263}, {5835,3846,57997},
    {5518,3465,59263}, {5487,3846,57997}, {5873,3465,59263},
    {5835,3846,57997}, {5873,3465,59263}, {5487,3846,57997},
    {5487,3846,57997}, {5518,3465,59263}, {5140,3846,57997},
    {5162,3465,59263}, {5140,3846,57997}, {5518,3465,59263},
    {-211,1239,77840}, {-178,1697,77248}, {148,1239,77840},
    {178,1697,77248}, {148,1239,77840}, {-178,1697,77248},
    {148,1239,77840}, {178,1697,77248}, {507,1239,77840},
    {-178,1697,77248}, {-146,2149,76666}, {178,1697,77248},
    {534,1697,77248}, {507,1239,77840}, {178,1697,77248},
    {178,1697,77248}, {207,2149,76666}, {534,1697,77248},
    {207,2149,76666}, {178,1697,77248}, {-146,2149,76666},
    {561,2149,76666}, {534,1697,77248}, {207,2149,76666},
    {507,1239,77840}, {534,1697,77248}, {866,1239,77840},
    {-146,2149,76666}, {-114,2593,76093}, {207,2149,76666},
    {534,1697,77248}, {561,2149,76666}, {890,1697,77248},
    {890,1697,77248}, {866,1239,77840}, {534,1697,77248},
    {207,2149,76666}, {236,2593,76093}, {561,2149,76666},
    {236,2593,76093}, {207,2149,76666}, {-114,2593,76093},
    {914,2149,76666}, {890,1697,77248}, {561,2149,76666},
    {587,2593,76093}, {561,2149,76666}, {236,2593,76093},
    {561,2149,76666}, {587,2593,76093}, {914,2149,76666},
    {866,1239,77840}, {890,1697,77248}, {1225,1239,77840},
    {890,1697,77248}, {914,2149,76666}, {1247,1697,77248},
    {-114,2593,76093}, {-83,3031,75527}, {236,2593,76093},
    {1247,1697,77248}, {1225,1239,77840}, {890,1697,77248},
    {236,2593,76093}, {265,3031,75527}, {587,2593,76093},
    {938,2593,76093}, {914,2149,76666}, {587,2593,76093},
    {265,3031,75527}, {236,2593,76093}, {-83,3031,75527},
    {1268,2149,76666}, {1247,1697,77248}, {914,2149,76666},
    {914,2149,76666}, {938,2593,76093}, {1268,2149,76666},
    {587,2593,76093}, {613,3031,75527}, {938,2593,76093},
    {613,3031,75527}, {587,2593,76093}, {265,3031,75527},
    {1225,1239,77840}, {1247,1697,77248}, {1584,1239,77840},
    {1247,1697,77248}, {1268,2149,76666}, {1603,1697,77248},
    {1289,2593,76093}, {1268,2149,76666}, {938,2593,76093},
    {962,3031,75527}, {938,2593,76093}, {613,3031,75527},
    {-83,3031,75527}, {-52,3463,74970}, {265,3031,75527},
    {1603,1697,77248}, {1584,1239,77840}, {1247,1697,77248},
    {938,2593,76093}, {962,3031,75527}, {1289,2593,76093},
    {265,3031,75527}, {293,3463,74970}, {613,3031,75527},
    {1268,2149,76666}, {1289,2593,76093}, {1621,2149,76666},
    {1621,2149,76666}, {1603,1697,77248}, {1268,2149,76666},
    {293,3463,74970}, {265,3031,75527}, {-52,3463,74970},
    {613,3031,75527}, {639,3463,74970}, {962,3031,75527},
    {639,3463,74970}, {613,3031,75527}, {293,3463,74970},
    {1310,3031,75527}, {1289,2593,76093}, {962,3031,75527},
    {1584,1239,77840}, {1603,1697,77248}, {1943,1239,77840},
    {1640,2593,76093}, {1621,2149,76666}, {1289,2593,76093},
    {1603,1697,77248}, {1621,2149,76666}, {1959,1697,77248},
    {1289,2593,76093}, {1310,3031,75527}, {1640,2593,76093},
    {985,3463,74970}, {962,3031,75527}, {639,3463,74970},
    {962,3031,75527}, {985,3463,74970}, {1310,3031,75527},
    {1959,1697,77248}, {1943,1239,77840}, {1603,1697,77248},
    {-52,3463,74970}, {-22,3888,74421}, {293,3463,74970},
    {1621,2149,76666}, {1640,2593,76093}, {1975,2149,76666},
    {293,3463,74970}, {321,3888,74421}, {639,3463,74970},
    {1975,2149,76666}, {1959,1697,77248}, {1621,2149,76666},
    {1658,3031,75527}, {1640,2593,76093}, {1310,3031,75527},
    {1330,3463,74970}, {1310,3031,75527}, {985,3463,74970},
    {639,3463,74970}, {664,3888,74421}, {985,3463,74970},
    {321,3888,74421}, {293,3463,74970}, {-22,3888,74421},
    {1310,3031,75527}, {1330,3463,74970}, {1658,3031,75527},
    {664,3888,74421}, {639,3463,74970}, {321,3888,74421},
    {1991,2593,76093}, {1975,2149,76666}, {1640,2593,76093},
    {1640,2593,76093}, {1658,3031,75527}, {1991,2593,76093},
    {1943,1239,77840}, {1959,1697,77248}, {2301,1239,77840},
    {1959,1697,77248}, {1975,2149,76666}, {2315,1697,77248},
    {985,3463,74970}, {1007,3888,74421}, {1330,3463,74970},
    {1007,3888,74421}, {985,3463,74970}, {664,3888,74421},
    {2315,1697,77248}, {2301,1239,77840}, {1959,1697,77248},
    {1676,3463,74970}, {1658,3031,75527}, {1330,3463,74970},
    {1975,2149,76666}, {1991,2593,76093}, {2328,2149,76666},
    {2006,3031,75527}, {1991,2593,76093}, {1658,3031,75527},
    {2328,2149,76666}, {2315,1697,77248}, {1975,2149,76666},
    {1658,3031,75527}, {1676,3463,74970}, {2006,3031,75527},
    {1351,3888,74421}, {1330,3463,74970}, {1007,3888,74421},
    {1330,3463,74970}, {1351,3888,74421}, {1676,3463,74970},
    {2342,2593,76093}, {2328,2149,76666}, {1991,2593,76093},
    {1991,2593,76093}, {2006,3031,75527}, {2342,2593,76093},
    {2301,1239,77840}, {2315,1697,77248}, {2660,1239,77840},
    {2315,1697,77248}, {2328,2149,76666}, {2671,1697,77248},
    {2022,3463,74970}, {2006,3031,75527}, {1676,3463,74970},
    {1694,3888,74421}, {1676,3463,74970}, {1351,3888,74421},
    {2355,3031,75527}, {2342,2593,76093}, {2006,3031,75527},
    {2328,2149,76666}, {2342,2593,76093}, {2682,2149,76666},
    {2671,1697,77248}, {2660,1239,77840}, {2315,1697,77248},
    {1676,3463,74970}, {1694,3888,74421}, {2022,3463,74970},
    {2006,3031,75527}, {2022,3463,74970}, {2355,3031,75527},
    {2682,2149,76666}, {2671,1697,77248}, {2328,2149,76666},
    {2342,2593,76093}, {2355,3031,75527}, {2693,2593,76093},
    {2693,2593,76093}, {2682,2149,76666}, {2342,2593,76093},
    {2037,3888,74421}, {2022,3463,74970}, {1694,3888,74421},
    {2367,3463,74970}, {2355,3031,75527}, {2022,3463,74970},
    {2660,1239,77840}, {2671,1697,77248}, {3019,1239,77840},
    {2022,3463,74970}, {2037,3888,74421}, {2367,3463,74970},
    {2671,1697,77248}, {2682,2149,76666}, {3027,1697,77248},
    {2703,3031,75527}, {2693,2593,76093}, {2355,3031,75527},
    {2355,3031,75527}, {2367,3463,74970}, {2703,3031,75527},
    {2682,2149,76666}, {2693,2593,76093}, {3035,2149,76666},
    {3027,1697,77248}, {3019,1239,77840}, {2671,1697,77248},
    {3035,2149,76666}, {3027,1697,77248}, {2682,2149,76666},
    {2380,3888,74421}, {2367,3463,74970}, {2037,3888,74421},
    {3019,1239,77840}, {3027,1697,77248}, {3378,1239,77840},
    {3384,1697,77248}, {3378,1239,77840}, {3027,1697,77248},
    {3378,1239,77840}, {3384,1697,77248}, {3737,1239,77840},
    {3027,1697,77248}, {3035,2149,76666}, {3384,1697,77248},
    {3740,1697,77248}, {3737,1239,77840}, {3384,1697,77248},
    {3384,1697,77248}, {3389,2149,76666}, {3740,1697,77248},
    {3389,2149,76666}, {3384,1697,77248}, {3035,2149,76666},
    {3742,2149,76666}, {3740,1697,77248}, {3389,2149,76666},
    {3737,1239,77840}, {3740,1697,77248}, {4096,1239,77840},
    {3035,2149,76666}, {3043,2593,76093}, {3389,2149,76666},
    {3740,1697,77248}, {3742,2149,76666}, {4096,1697,77248},
    {4096,1697,77248}, {4096,1239,77840}, {3740,1697,77248},
    {3389,2149,76666}, {3394,2593,76093}, {3742,2149,76666},
    {3394,2593,76093}, {3389,2149,76666}, {3043,2593,76093},
    {3043,2593,76093}, {3035,2149,76666}, {2693,2593,76093},
    {4096,2149,76666}, {4096,1697,77248}, {3742,2149,76666},
    {3745,2593,76093}, {3742,2149,76666}, {3394,2593,76093},
    {3742,2149,76666}, {3745,2593,76093}, {4096,2149,76666},
    {4096,1239,77840}, {4096,1697,77248}, {4455,1239,77840},
    {4096,1697,77248}, {4096,2149,76666}, {4452,1697,77248},
    {3043,2593,76093}, {3051,3031,75527}, {3394,2593,76093},
    {4452,1697,77248}, {4455,1239,77840}, {4096,1697,77248},
    {2693,2593,76093}, {2703,3031,75527}, {3043,2593,76093},
    {3394,2593,76093}, {3399,3031,75527}, {3745,2593,76093},
    {4096,2593,76093}, {4096,2149,76666}, {3745,2593,76093},
    {3399,3031,75527}, {3394,2593,76093}, {3051,3031,75527},
    {4450,2149,76666}, {4452,1697,77248}, {4096,2149,76666},
    {3051,3031,75527}, {3043,2593,76093}, {2703,3031,75527},
    {4096,2149,76666}, {4096,2593,76093}, {4450,2149,76666},
    {3745,2593,76093}, {3748,3031,75527}, {4096,2593,76093},
    {3748,3031,75527}, {3745,2593,76093}, {3399,3031,75527},
    {4455,1239,77840}, {4452,1697,77248}, {4814,1239,77840},
    {4452,1697,77248}, {4450,2149,76666}, {4808,1697,77248},
    {4447,2593,76093}, {4450,2149,76666}, {4096,2593,76093},
    {4096,3031,75527}, {4096,2593,76093}, {3748,3031,75527},
    {3051,3031,75527}, {3059,3463,74970}, {3399,3031,75527},
    {4808,1697,77248}, {4814,1239,77840}, {4452,1697,77248},
    {4096,2593,76093}, {4096,3031,75527}, {4447,2593,76093},
    {2703,3031,75527}, {2713,3463,74970}, {3051,3031,75527},
    {3399,3031,75527}, {3405,3463,74970}, {3748,3031,75527},
    {4450,2149,76666}, {4447,2593,76093}, {4803,2149,76666},
    {4803,2149,76666}, {4808,1697,77248}, {4450,2149,76666},
    {3405,3463,74970}, {3399,3031,75527}, {3059,3463,74970},
    {3059,3463,74970}, {3051,3031,75527}, {2713,3463,74970},
    {3748,3031,75527}, {3750,3463,74970}, {4096,3031,75527},
    {3750,3463,74970}, {3748,3031,75527}, {3405,3463,74970},
    {4444,3031,75527}, {4447,2593,76093}, {4096,3031,75527},
    {2713,3463,74970}, {2703,3031,75527}, {2367,3463,74970},
    {4814,1239,77840}, {4808,1697,77248}, {5173,1239,77840},
    {4798,2593,76093}, {4803,2149,76666}, {4447,2593,76093},
    {4808,1697,77248}, {4803,2149,76666}, {5165,1697,77248},
    {4447,2593,76093}, {4444,3031,75527}, {4798,2593,76093},
    {4096,3463,74970}, {4096,3031,75527}, {3750,3463,74970},
    {4096,3031,75527}, {4096,3463,74970}, {4444,3031,75527},
    {5165,1697,77248}, {5173,1239,77840}, {4808,1697,77248},
    {3059,3463,74970}, {3066,3888,74421}, {3405,3463,74970},
    {4803,2149,76666}, {4798,2593,76093}, {5157,2149,76666},
    {2713,3463,74970}, {2723,3888,74421}, {3059,3463,74970},
    {3405,3463,74970}, {3410,3888,74421}, {3750,3463,74970},
    {5157,2149,76666}, {5165,1697,77248}, {4803,2149,76666},
    {4793,3031,75527}, {4798,2593,76093}, {4444,3031,75527},
    {4442,3463,74970}, {4444,3031,75527}, {4096,3463,74970},
    {2367,3463,74970}, {2380,3888,74421}, {2713,3463,74970},
    {3750,3463,74970}, {3753,3888,74421}, {4096,3463,74970},
    {3410,3888,74421}, {3405,3463,74970}, {3066,3888,74421},
    {3066,3888,74421}, {3059,3463,74970}, {2723,3888,74421},
    {4444,3031,75527}, {4442,3463,74970}, {4793,3031,75527},
    {3753,3888,74421}, {3750,3463,74970}, {3410,3888,74421},
    {5149,2593,76093}, {5157,2149,76666}, {4798,2593,76093},
    {4798,2593,76093}, {4793,3031,75527}, {5149,2593,76093},
    {2723,3888,74421}, {2713,3463,74970}, {2380,3888,74421},
    {5173,1239,77840}, {5165,1697,77248}, {5532,1239,77840},
    {5165,1697,77248}, {5157,2149,76666}, {5521,1697,77248},
    {4096,3463,74970}, {4096,3888,74421}, {4442,3463,74970},
    {4096,3888,74421}, {4096,3463,74970}, {3753,3888,74421},
    {5521,1697,77248}, {5532,1239,77840}, {5165,1697,77248},
    {4787,3463,74970}, {4793,3031,75527}, {4442,3463,74970},
    {5157,2149,76666}, {5149,2593,76093}, {5510,2149,76666},
    {5141,3031,75527}, {5149,2593,76093}, {4793,3031,75527},
    {5510,2149,76666}, {5521,1697,77248}, {5157,2149,76666},
    {4793,3031,75527}, {4787,3463,74970}, {5141,3031,75527},
    {4439,3888,74421}, {4442,3463,74970}, {4096,3888,74421},
    {4442,3463,74970}, {4439,3888,74421}, {4787,3463,74970},
    {5499,2593,76093}, {5510,2149,76666}, {5149,2593,76093},
    {5149,2593,76093}, {5141,3031,75527}, {5499,2593,76093},
    {5532,1239,77840}, {5521,1697,77248}, {5891,1239,77840},
    {5521,1697,77248}, {5510,2149,76666}, {5877,1697,77248},
    {5133,3463,74970}, {5141,3031,75527}, {4787,3463,74970},
    {4782,3888,74421}, {4787,3463,74970}, {4439,3888,74421},
    {5489,3031,75527}, {5499,2593,76093}, {5141,3031,75527},
    {5510,2149,76666}, {5499,2593,76093}, {5864,2149,76666},
    {5877,1697,77248}, {5891,1239,77840}, {5521,1697,77248},
    {4787,3463,74970}, {4782,3888,74421}, {5133,3463,74970},
    {5141,3031,75527}, {5133,3463,74970}, {5489,3031,75527},
    {5864,2149,76666}, {5877,1697,77248}, {5510,2149,76666},
    {5499,2593,76093}, {5489,3031,75527}, {5850,2593,76093},
    {5850,2593,76093}, {5864,2149,76666}, {5499,2593,76093},
    {5126,3888,74421}, {5133,3463,74970}, {4782,3888,74421},
    {5891,1239,77840}, {5877,1697,77248}, {6249,1239,77840},
    {6233,1697,77248}, {6249,1239,77840}, {5877,1697,77248},
    {6249,1239,77840}, {6233,1697,77248}, {6608,1239,77840},
    {5877,1697,77248}, {5864,2149,76666}, {6233,1697,77248},
    {6589,1697,77248}, {6608,1239,77840}, {6233,1697,77248},
    {6233,1697,77248}, {6217,2149,76666}, {6589,1697,77248},
    {6217,2149,76666}, {6233,1697,77248}, {5864,2149,76666},
    {6571,2149,76666}, {6589,1697,77248}, {6217,2149,76666},
    {6608,1239,77840}, {6589,1697,77248}, {6967,1239,77840},
    {5864,2149,76666}, {5850,2593,76093}, {6217,2149,76666},
    {6589,1697,77248}, {6571,2149,76666}, {6945,1697,77248},
    {6945,1697,77248}, {6967,1239,77840}, {6589,1697,77248},
    {6217,2149,76666}, {6201,2593,76093}, {6571,2149,76666},
    {6201,2593,76093}, {6217,2149,76666}, {5850,2593,76093},
    {6924,2149,76666}, {6945,1697,77248}, {6571,2149,76666},
    {6552,2593,76093}, {6571,2149,76666}, {6201,2593,76093},
    {6571,2149,76666}, {6552,2593,76093}, {6924,2149,76666},
    {6967,1239,77840}, {6945,1697,77248}, {7326,1239,77840},
    {6945,1697,77248}, {6924,2149,76666}, {7302,1697,77248},
    {5850,2593,76093}, {5837,3031,75527}, {6201,2593,76093},
    {7302,1697,77248}, {7326,1239,77840}, {6945,1697,77248},
    {6201,2593,76093}, {6186,3031,75527}, {6552,2593,76093},
    {6903,2593,76093}, {6924,2149,76666}, {6552,2593,76093},
    {6186,3031,75527}, {6201,2593,76093}, {5837,3031,75527},
    {7278,2149,76666}, {7302,1697,77248}, {6924,2149,76666},
    {5837,3031,75527}, {5850,2593,76093}, {5489,3031,75527},
    {6924,2149,76666}, {6903,2593,76093}, {7278,2149,76666},
    {6552,2593,76093}, {6534,3031,75527}, {6903,2593,76093},
    {6534,3031,75527}, {6552,2593,76093}, {6186,3031,75527},
    {7326,1239,77840}, {7302,1697,77248}, {7685,1239,77840},
    {7302,1697,77248}, {7278,2149,76666}, {7658,1697,77248},
    {7254,2593,76093}, {7278,2149,76666}, {6903,2593,76093},
    {6882,3031,75527}, {6903,2593,76093}, {6534,3031,75527},
    {5837,3031,75527}, {5825,3463,74970}, {6186,3031,75527},
    {7658,1697,77248}, {7685,1239,77840}, {7302,1697,77248},
    {6903,2593,76093}, {6882,3031,75527}, {7254,2593,76093},
    {5489,3031,75527}, {5479,3463,74970}, {5837,3031,75527},
    {6186,3031,75527}, {6170,3463,74970}, {6534,3031,75527},
    {7278,2149,76666}, {7254,2593,76093}, {7631,2149,76666},
    {7631,2149,76666}, {7658,1697,77248}, {7278,2149,76666},
    {6170,3463,74970}, {6186,3031,75527}, {5825,3463,74970},
    {5825,3463,74970}, {5837,3031,75527}, {5479,3463,74970},
    {6534,3031,75527}, {6516,3463,74970}, {6882,3031,75527},
    {6516,3463,74970}, {6534,3031,75527}, {6170,3463,74970},
    {7230,3031,75527}, {7254,2593,76093}, {6882,3031,75527},
    {5479,3463,74970}, {5489,3031,75527}, {5133,3463,74970},
    {7685,1239,77840}, {7658,1697,77248}, {8044,1239,77840},
    {8014,1697,77248}, {8044,1239,77840}, {7658,1697,77248},
    {8044,1239,77840}, {8014,1697,77248}, {8403,1239,77840},
    {7658,1697,77248}, {7631,2149,76666}, {8014,1697,77248},
    {8370,1697,77248}, {8403,1239,77840}, {8014,1697,77248},
    {8014,1697,77248}, {7985,2149,76666}, {8370,1697,77248},
    {7985,2149,76666}, {8014,1697,77248}, {7631,2149,76666},
    {8338,2149,76666}, {8370,1697,77248}, {7985,2149,76666},
    {7631,2149,76666}, {7605,2593,76093}, {7985,2149,76666},
    {7985,2149,76666}, {7956,2593,76093}, {8338,2149,76666},
    {7956,2593,76093}, {7985,2149,76666}, {7605,2593,76093},
    {7605,2593,76093}, {7631,2149,76666}, {7254,2593,76093},
    {8306,2593,76093}, {8338,2149,76666}, {7956,2593,76093},
    {7605,2593,76093}, {7579,3031,75527}, {7956,2593,76093},
    {7254,2593,76093}, {7230,3031,75527}, {7605,2593,76093},
    {7956,2593,76093}, {7927,3031,75527}, {8306,2593,76093},
    {7927,3031,75527}, {7956,2593,76093}, {7579,3031,75527},
    {7579,3031,75527}, {7605,2593,76093}, {7230,3031,75527},
    {8275,3031,75527}, {8306,2593,76093}, {7927,3031,75527},
    {7579,3031,75527}, {7553,3463,74970}, {7927,3031,75527},
    {7230,3031,75527}, {7207,3463,74970}, {7579,3031,75527},
    {7927,3031,75527}, {7899,3463,74970}, {8275,3031,75527},
    {7899,3463,74970}, {7927,3031,75527}, {7553,3463,74970},
    {7553,3463,74970}, {7579,3031,75527}, {7207,3463,74970},
    {6882,3031,75527}, {6862,3463,74970}, {7230,3031,75527},
    {8244,3463,74970}, {8275,3031,75527}, {7899,3463,74970},
    {7207,3463,74970}, {7230,3031,75527}, {6862,3463,74970},
    {6862,3463,74970}, {6882,3031,75527}, {6516,3463,74970},
    {7553,3463,74970}, {7528,3888,74421}, {7899,3463,74970},
    {7207,3463,74970}, {7185,3888,74421}, {7553,3463,74970},
    {7899,3463,74970}, {7871,3888,74421}, {8244,3463,74970},
    {6862,3463,74970}, {6841,3888,74421}, {7207,3463,74970},
    {7871,3888,74421}, {7899,3463,74970}, {7528,3888,74421},
    {7528,3888,74421}, {7553,3463,74970}, {7185,3888,74421},
    {8214,3888,74421}, {8244,3463,74970}, {7871,3888,74421},
    {7185,3888,74421}, {7207,3463,74970}, {6841,3888,74421},
    {6516,3463,74970}, {6498,3888,74421}, {6862,3463,74970},
    {6841,3888,74421}, {6862,3463,74970}, {6498,3888,74421},
    {6170,3463,74970}, {6155,3888,74421}, {6516,3463,74970},
    {6498,3888,74421}, {6516,3463,74970}, {6155,3888,74421},
    {5825,3463,74970}, {5812,3888,74421}, {6170,3463,74970},
    {6155,3888,74421}, {6170,3463,74970}, {5812,3888,74421},
    {5479,3463,74970}, {5469,3888,74421}, {5825,3463,74970},
    {5812,3888,74421}, {5825,3463,74970}, {5469,3888,74421},
    {5469,3888,74421}, {5479,3463,74970}, {5126,3888,74421},
    {5133,3463,74970}, {5126,3888,74421}, {5479,3463,74970},
};
static constexpr TS06Point ts06_ref2[] = {
    {-1141,6120,83718}, {-1141,8565,83718}, {1477,6120,83718},
    {1477,8565,83718}, {1477,6120,83718}, {-1141,8565,83718},
    {1477,6120,83718}, {1477,3829,83718}, {-1141,6120,83718},
    {-1141,3829,83718}, {-1141,6120,83718}, {1477,3829,83718},
    {1477,6120,83718}, {1477,8565,83718}, {4096,6120,83718},
    {1477,3829,83718}, {1477,6120,83718}, {4096,3829,83718},
    {4096,8565,83718}, {4096,6120,83718}, {1477,8565,83718},
    {4096,6120,83718}, {4096,3829,83718}, {1477,6120,83718},
    {4096,6120,83718}, {4096,8565,83718}, {6715,6120,83718},
    {4096,3829,83718}, {4096,6120,83718}, {6715,3829,83718},
    {6715,8565,83718}, {6715,6120,83718}, {4096,8565,83718},
    {6715,6120,83718}, {6715,3829,83718}, {4096,6120,83718},
    {6715,6120,83718}, {6715,8565,83718}, {9333,6120,83718},
    {6715,3829,83718}, {6715,6120,83718}, {9333,3829,83718},
    {9333,8565,83718}, {9333,6120,83718}, {6715,8565,83718},
    {9333,6120,83718}, {9333,3829,83718}, {6715,6120,83718},
    {-1141,6120,83718}, {-1141,8565,83718}, {1477,6120,83718},
    {1477,8565,83718}, {1477,6120,83718}, {-1141,8565,83718},
    {1477,6120,83718}, {1477,3829,83718}, {-1141,6120,83718},
    {-1141,3829,83718}, {-1141,6120,83718}, {1477,3829,83718},
    {1477,6120,83718}, {1477,8565,83718}, {4096,6120,83718},
    {1477,3829,83718}, {1477,6120,83718}, {4096,3829,83718},
    {4096,8565,83718}, {4096,6120,83718}, {1477,8565,83718},
    {4096,6120,83718}, {4096,3829,83718}, {1477,6120,83718},
    {4096,6120,83718}, {4096,8565,83718}, {6715,6120,83718},
    {4096,3829,83718}, {4096,6120,83718}, {6715,3829,83718},
    {6715,8565,83718}, {6715,6120,83718}, {4096,8565,83718},
    {6715,6120,83718}, {6715,3829,83718}, {4096,6120,83718},
    {6715,6120,83718}, {6715,8565,83718}, {9333,6120,83718},
    {6715,3829,83718}, {6715,6120,83718}, {9333,3829,83718},
    {9333,8565,83718}, {9333,6120,83718}, {6715,8565,83718},
    {9333,6120,83718}, {9333,3829,83718}, {6715,6120,83718},
    {-1141,-1002,83718}, {-1141,1289,83718}, {1477,-1002,83718},
    {1477,1289,83718}, {1477,-1002,83718}, {-1141,1289,83718},
    {1477,-1002,83718}, {1477,1289,83718}, {4096,-1002,83718},
    {4096,1289,83718}, {4096,-1002,83718}, {1477,1289,83718},
    {4096,-1002,83718}, {4096,1289,83718}, {6715,-1002,83718},
    {6715,1289,83718}, {6715,-1002,83718}, {4096,1289,83718},
    {6715,-1002,83718}, {6715,1289,83718}, {9333,-1002,83718},
    {9333,1289,83718}, {9333,-1002,83718}, {6715,1289,83718},
    {-1141,-1002,83718}, {-1141,1289,83718}, {1477,-1002,83718},
    {1477,1289,83718}, {1477,-1002,83718}, {-1141,1289,83718},
    {1477,-1002,83718}, {1477,1289,83718}, {4096,-1002,83718},
    {4096,1289,83718}, {4096,-1002,83718}, {1477,1289,83718},
    {4096,-1002,83718}, {4096,1289,83718}, {6715,-1002,83718},
    {6715,1289,83718}, {6715,-1002,83718}, {4096,1289,83718},
    {6715,-1002,83718}, {6715,1289,83718}, {9333,-1002,83718},
    {9333,1289,83718}, {9333,-1002,83718}, {6715,1289,83718},
};
// Adaptive title geometry: use the original mesh, and validate a single centered
// affine projection against every triangle before accepting that triangle.
// This deliberately does not alter the global EE projection or the 2D HUD.
struct TS06Range { double lo=0.15, hi=2.0; };
static bool ts06_axis(TS06Range& r, int src, int dst, int c) {
    const double a = (double)src-c, b = (double)dst-c;
    if (a == 0) return std::fabs(b) <= 1.6;
    double x=(b-1.6)/a, y=(b+1.6)/a;
    if(x>y) std::swap(x,y);
    r.lo=std::max(r.lo,x); r.hi=std::min(r.hi,y);
    return r.lo<=r.hi;
}
static bool ts06_title(const DrawState& ds, int prim, int hud,
                       const Vertex* raw, Vertex* corrected) {
    struct Layer { const TS06Point* ref; unsigned n; u32 tbp,tw,th,psm; };
    static constexpr Layer layers[] = {
        {ts06_ref0,384,0x2a20,9,8,19}, {ts06_ref1,576,0x2c40,9,8,19},
        {ts06_ref2,48,0x30a0,5,5,20}
    };
    static u64 frame=~u64(0);
    static unsigned seen[3]{};
    static TS06Range xr[3],yr[3];
// GR3_TITLE_INTRO_MASK_V01_STATE_BEGIN
    static unsigned ts08_seen=0;
    static int ts10_mode=0;
// GR3_TITLE_INTRO_MASK_V01_STATE_END
    const auto& cfg=platform::config();
    if(frame!=g_frame) {
        frame=g_frame;
// GR3_TITLE_INTRO_MASK_V01_RESET_BEGIN
        ts08_seen=0; ts10_mode=0;
// GR3_TITLE_INTRO_MASK_V01_RESET_END
        for(int i=0;i<3;++i) {seen[i]=0; xr[i]=TS06Range{}; yr[i]=TS06Range{};}
    }
    if(!cfg.widescreen_hack || hud || prim!=3 || ds.fbw!=8 || !ds.tme || ds.fst ||
       !ds.zte || ds.ztst!=2 || !ds.abe || ds.scax0!=0 || ds.scax1!=511 || ds.scay0!=0 || ds.scay1!=447) return false;
    int idx=-1;
    for(int i=0;i<3;++i) if(ds.tbp==layers[i].tbp && ds.tw==layers[i].tw && ds.th==layers[i].th && ds.tpsm==layers[i].psm) idx=i;
    if(idx<0) return false;
    const Layer& l=layers[idx];
// GR3_TITLE_INTRO_MASK_V01_MATCH_BEGIN
    // TS10: recognize the moving title mask independently of its vertical position
    // and draw order (the game culls one row of triangles during the opening).
    if (idx==2 && seen[0]==384 && seen[1]==576 && seen[2]==0 && ts08_seen<64) {
        static constexpr int grid[]={-1141,1477,4096,6715,9333};
        const double sy=(yr[0].lo+yr[0].hi)*0.5;
        int gx[3]{}, ti[3]{};
        bool match=std::isfinite(sy) && sy>0.15 && sy<=2.0;
        TS06Range ix=xr[0];
        for(int j=0;j<3 && match;++j) {
            const Vertex& v=raw[j];
            if(v.z!=83718 || v.r!=12 || v.g!=12 || v.b!=12 || v.a>128 ||
               !std::isfinite(v.q) || std::fabs(v.q-0.0005f)>0.0000005f ||
               !std::isfinite(v.s) || !std::isfinite(v.t)) {match=false;break;}
            const double u=v.s/v.q, t=v.t/v.q;
            const int k=(int)std::lround(u*4.0), row=(int)std::lround(-t*2.0);
            if(k<0 || k>4 || row<0 || row>2 || std::fabs(u-k*0.25)>0.002 ||
               std::fabs(t+row*0.5)>0.002 || !ts06_axis(ix,grid[k],v.x,4096)) {match=false;break;}
            gx[j]=k;ti[j]=row;
        }
        if(match) {
            const int xmin=std::min({gx[0],gx[1],gx[2]}),xmax=std::max({gx[0],gx[1],gx[2]});
            const int tmin=std::min({ti[0],ti[1],ti[2]}),tmax=std::max({ti[0],ti[1],ti[2]});
            const int ymin=std::min({raw[0].y,raw[1].y,raw[2].y}),ymax=std::max({raw[0].y,raw[1].y,raw[2].y});
            const double h=(ymax-ymin)*0.971386/sy;
            match=xmax-xmin==1 && tmax-tmin==1 &&
                  (std::fabs(h-2226.0)<=5.0 || std::fabs(h-2375.0)<=5.0);
            for(int j=0;j<3 && match;++j) for(int k=j+1;k<3;++k) {
                if(gx[j]==gx[k] && ti[j]==ti[k]) match=false;
                if(ti[j]==ti[k] && std::abs(raw[j].y-raw[k].y)>2) match=false;
            }
        }
        if(match && ts10_mode==0) {
            // Preserve the previously validated TS06 exact permanent-mask path.
            // Decide once on the first recognized triangle; never switch mid-frame.
            bool permanent=true;
            TS06Range px=xr[0];
            for(int j=0;j<3;++j) {
                const TS06Point& ref=ts06_ref2[j];
                if(!ts06_axis(px,ref.x,raw[j].x,4096) ||
                   std::fabs(raw[j].y-(3584.0+(ref.y-3584.0)*sy))>4.0) permanent=false;
            }
            ts10_mode=permanent?2:1;
        }
        if(match && ts10_mode==1) {
            for(int j=0;j<3;++j) {
                corrected[j]=raw[j];
                corrected[j].x=grid[gx[j]];
                // Restore the vertical projection too, but keep the actual animated
                // displacement, alpha and UV; no timer or frame-dependent position.
                corrected[j].y=(s32)std::lround(3584.0+(raw[j].y-3584.0)/sy);
            }
            ++ts08_seen;
            return true;
        }
    }
// GR3_TITLE_INTRO_MASK_V01_MATCH_END
    if(seen[idx]>=l.n || (idx==2 && (seen[0]!=384 || seen[1]!=576))) return false;
    // Depth and vertex order are unchanged by the measured widescreen projection.
    // Mask alpha is allowed to animate, but the geometry and dark color must match.
    const TS06Point* ref=l.ref+3*seen[idx];
    TS06Range x=xr[idx], y=yr[idx];
    for(int j=0;j<3;++j) {
        const Vertex& v=raw[j];
        if(v.z!=ref[j].z || !std::isfinite(v.q)) return false;
        if(idx<2) {
            if(v.r!=128 || v.g!=128 || v.b!=128 || v.a!=128 || v.q<0.00014f || v.q>0.00048f) return false;
        } else if(v.r!=12 || v.g!=12 || v.b!=12 || v.a>128 || std::fabs(v.q-0.0005f)>0.0000005f) return false;
        if(!ts06_axis(x,ref[j].x,v.x,4096) || !ts06_axis(y,ref[j].y,v.y,3584)) return false;
    }
    xr[idx]=x; yr[idx]=y;
    for(int j=0;j<3;++j) {corrected[j]=raw[j];corrected[j].x=ref[j].x;corrected[j].y=ref[j].y;}
    ++seen[idx];
    return true;
}

// GR3_TITLE_ADAPTIVE_FIX_V03_HELPER_END
// GR3_TUTORIAL_MASK_FIX_V05_HELPER_BEGIN
// The transport tag is carried by the original draw packet, not by a global
// tutorial flag. This is safe with both GS pipeline stages and double buffering.
static int bs5_role(const Vertex& v) {
    return v.r==0x37 && v.g==0x53 && v.b>=0x61 && v.b<=0x66 ? v.b-0x60 : 0;
}
static int bs5_group(int role) {
    return role==1?1:role==2||role==3?2:role==4||role==5?3:role==6?4:0;
}
static int bs5_transform(const DrawState& ds, int prim, const Vertex* raw,
                         Vertex* clean, Vertex* corrected) {
    if (prim!=3) return 0;
    const int group=bs5_group(bs5_role(raw[0]));
    if (!group || bs5_group(bs5_role(raw[1]))!=group ||
        bs5_group(bs5_role(raw[2]))!=group) return 0;
    for(int i=0;i<3;++i) {
        clean[i]=raw[i];
        clean[i].r=clean[i].g=clean[i].b=0;
        corrected[i]=clean[i];
    }
    // A recognized tag is always removed, even if the mode/state changed.
    if (!platform::config().widescreen_hack || !platform::config().hud_fix ||
        ds.fbw!=8 || !ds.tme || !ds.abe || !ds.zte || ds.ztst!=1 ||
        ds.scax0!=0 || ds.scax1!=511 || ds.scay0!=0 || ds.scay1!=447 ||
        raw[0].z || raw[1].z || raw[2].z ||
        ds.ba!=0 || ds.bb!=1 || ds.bc!=0 || ds.bd!=1) return -1;
    const double hf=std::max(0.0,std::min(1.0,(double)platform::hud_factor()));
    if (hf>=0.99999) return -1;
    const int lo=(int)std::floor(256.0*(1.0-hf))*16;
    const int hi=(int)std::ceil(256.0*(1.0+hf))*16;
    for(int i=0;i<3;++i) {
        const int role=bs5_role(raw[i]);
        const int x=4096+(int)std::lrint((raw[i].x-4096)*hf);
        switch(role) {
        case 1: break; // horizontal tiles already span the entire image
        case 2: corrected[i].x=0; break;
        case 3: case 4: corrected[i].x=std::max(lo,std::min(hi,x)); break;
        case 5: corrected[i].x=8192; break;
        case 6: corrected[i].x=x; break; // preserve the spotlight's proper UV mapping
        }
    }
    // Unique HUD values keep mask and spotlight scissor states in separate batches.
    return group==4 ? 4 : 3;
}
// GR3_TUTORIAL_MASK_FIX_V05_HELPER_END
// Character-menu widescreen clipping and cursor synchronization. The EE
// provides panel travel; the GS only widens the measured clipped primitives
// and moves the independently rendered cursor. Coordinates below are GS
// fixed point (16 units per original pixel), except scissor bounds in pixels.
namespace character_menu_transition {
constexpr int kPanelStride = 528 * 16;
constexpr int kLeftPanel = 6;
constexpr int kRightPanel = 7;

struct HorizontalScissor { int left, right; };

static HorizontalScissor panel_scissor(const DrawState& ds, float factor) {
    // Preserve screen-edge clipping; scale the internal window about x=256.
    return {ds.scax0 <= 0 ? 0 : (int)floorf(256 + (ds.scax0 - 256) * factor),
            ds.scax1 >= 511 ? 511 : (int)ceilf(256 + (ds.scax1 + 1 - 256) * factor) - 1};
}

static bool is_panel(int hud) {
    return hud == kLeftPanel || hud == kRightPanel;
}

static bool can_share_hud_batch(int hud) {
    return hud == 1 || hud == 5 || is_panel(hud);
}

static u64 header_frame = ~0ull;
static int left_offset = 0, right_offset = 0;
static bool transition_active = false;
static bool header_seen = false;
// The original scissor is the moving window intersected with the 4:3 viewport.
// Require the surviving inner edge to match the measured window before widening it.
static bool matches_translated_window(const DrawState& ds, int panel_hud, int offset,
                                      float window_left, float window_right) {
    const float offset_pixels = offset / 16.0f;
    const bool left_clip = panel_hud == kLeftPanel && ds.scax0 == 0 && ds.scax1 < 511 &&
        window_left + offset_pixels < 0.f &&
        std::abs((float)(ds.scax1 + 1) - (window_right + offset_pixels)) <= 2.f;
    const bool right_clip = panel_hud == kRightPanel && ds.scax1 == 511 && ds.scax0 > 0 &&
        window_right + offset_pixels > 512.f &&
        std::abs((float)ds.scax0 - (window_left + offset_pixels)) <= 2.f;
    return left_clip || right_clip;
}

static bool classify_panel(const DrawState& ds, int prim, int& hud, const Vertex* raw) {
    if (header_frame != g_frame) {
        header_frame = g_frame;
        transition_active = false;
        header_seen = false;
    }
    if (hud != 1 || !ds.tme || ds.fbw != 8 || ds.fst || (prim != 3 && prim != 6) ||
        !platform::config().widescreen_hack || !platform::config().hud_fix ||
        platform::hud_factor() >= 1.0f || platform::hud_factor() <= 0.0f) return true;
    const int vertex_count = prim == 3 ? 3 : 2;
    int left = raw[0].x, right = left, top = raw[0].y, bottom = top;
    for (int i = 0; i < vertex_count; ++i) {
        if (raw[i].z || fabsf(raw[i].q - 1.0f) > 0.001f) return true;
        left = std::min(left, raw[i].x);
        right = std::max(right, raw[i].x);
        top = std::min(top, raw[i].y);
        bottom = std::max(bottom, raw[i].y);
    }
    // The 210x7 header-shadow tile has a fixed texture region and vertical position.
    if (ds.tbp == 0x3a20 && ds.tw == 7 && ds.th == 6 && ds.tpsm == 19 && prim == 3 &&
        right - left == 210 * 16 && top == 137 * 16 && bottom == 144 * 16 && ds.scax0 == 0 && ds.scax1 == 511 &&
        ds.scay0 == 0 && ds.scay1 == 447) {
        bool matches_header = true;
        for (int i = 0; i < 3; ++i) {
            const Vertex& v = raw[i];
            matches_header = matches_header && v.r == 0 && v.g == 0 && v.b == 0 && (v.a == 63 || v.a == 64) &&
              (v.s == 73.0f / 128.0f || v.s == 103.0f / 128.0f) &&
              (v.t == 54.0f / 64.0f || v.t == 61.0f / 64.0f);
        }
        if (matches_header) {
            const int header_offset = left - 35 * 16, stride = kPanelStride;
            if (!header_seen) {
                header_seen = true;
                if (header_offset > -stride + 1 && header_offset < stride - 1 && std::abs(header_offset) > 1) {
                    left_offset = header_offset < 0 ? header_offset : header_offset - stride;
                    right_offset = left_offset + stride;
                    transition_active = true;
                }
            } else if (transition_active && std::abs(header_offset - left_offset) > 1 && std::abs(header_offset - right_offset) > 1) {
                // Unexpected animation/geometry: do not extend subsequent draws.
                transition_active = false;
            }
        }
    }
    if (!transition_active || top < 44 * 16 || bottom > 432 * 16) return true;
    const bool panel_atlas = (ds.tbp == 0x3a20 && ds.tw == 7 && ds.th == 6 && ds.tpsm == 19) ||
        (ds.tbp == 0x3a60 && ds.tw == 6 && ds.th == 6 && ds.tpsm == 20) ||
        (ds.tbp == 0x3aa0 && ds.tw == 7 && ds.th == 7 && ds.tpsm == 19) ||
        ((ds.tbp == 0x3b60 || ds.tbp == 0x3ba0) && ds.tw == 6 && ds.th == 6 && ds.tpsm == 19);
    // Character-menu header glyphs with an original full scissor.
    const bool header_font = ds.tw == 8 && ds.th == 8 && ds.tpsm == 20 &&
        (ds.tbp == 0x3ba0 || ds.tbp == 0x3be0 || ds.tbp == 0x3c40 || ds.tbp == 0x3c80) &&
        ds.scax0 == 0 && ds.scax1 == 511 && ds.scay0 == 0 && ds.scay1 == 447 &&
        top >= 44 * 16 && bottom <= 70 * 16;
    // Left help glyphs, after the EE visibility correction.
    const bool left_help_glyph = prim == 3 && ds.tw == 8 && ds.th == 8 && ds.tpsm == 20 &&
        (ds.tbp == 0x3ba0 || ds.tbp == 0x3be0 || ds.tbp == 0x3d40 || ds.tbp == 0x3d80) &&
        ds.scay0 == 354 && ds.scay1 == 421 && ds.scax0 == 0 && ds.scax1 < 511;
    // Right help glyphs with the translated window clamped at 511.
    const bool right_help_glyph = prim == 3 && ds.tw == 8 && ds.th == 8 && ds.tpsm == 20 &&
        (ds.tbp == 0x3ba0 || ds.tbp == 0x3be0 || ds.tbp == 0x3d40 || ds.tbp == 0x3d80) &&
        ds.scay0 == 354 && ds.scay1 == 421 && ds.scax1 == 511 && ds.scax0 > 0 && ds.scax0 < 511;
    // MP digits and separator in the moving portrait window.
    const bool portrait_mp = prim == 3 && ds.tbp == 0x3b00 && ds.tw == 8 && ds.th == 7 && ds.tpsm == 20 &&
        ds.scay0 == 50 && ds.scay1 == 133 &&
        ((top == 69 * 16 && bottom == 83 * 16 && right - left == 17 * 16) ||
         (top == 71 * 16 && bottom == 81 * 16 && right - left == 12 * 16)) &&
        ((ds.scax0 == 0 && ds.scax1 < 511) || (ds.scax0 > 0 && ds.scax1 == 511));
    // First spell row only; preserve the moving list window's inner clip.
    // The fractional shadow bounds (1701, 2042, 341) are measured in 1/16-pixel units.
    const bool spell_glyph = ds.tw == 8 && ds.th == 8 && ds.tpsm == 20 &&
        (ds.tbp == 0x3ba0 || ds.tbp == 0x3be0 || ds.tbp == 0x3c40 || ds.tbp == 0x3c80) &&
        ((top == 108 * 16 && bottom == 124 * 16 && right - left == 16 * 16) ||
         (top == 1701 && bottom == 2042 && right - left == 341));
    const bool spell_cost = ds.tbp == 0x3b00 && ds.tw == 8 && ds.th == 7 && ds.tpsm == 20 &&
        top == 109 * 16 && bottom == 123 * 16 && right - left == 17 * 16;
    const bool spell_icon = (ds.tbp == 0x3ce0 || ds.tbp == 0x3d20) && ds.tw == 7 && ds.th == 7 &&
        ds.tpsm == 19 && top == 103 * 16 && bottom == 124 * 16 && right - left == 21 * 16;
    const bool spell_list = prim == 3 && ds.scay0 == 102 && ds.scay1 == 345 &&
        (spell_glyph || spell_cost || spell_icon) &&
        ((ds.scax0 == 0 && ds.scax1 < 511) || (ds.scax0 > 0 && ds.scax1 == 511));
    if (!panel_atlas && !header_font && !left_help_glyph && !right_help_glyph && !portrait_mp && !spell_list) return true;
    // The EE already moved the panels; extend clipping without shifting vertices.
    // The two groups are separated by 528 px, wider than either panel.
    const int split = left_offset + (256 + 264) * 16;
    const int panel_hud = (left + right) / 2 < split ? kLeftPanel : kRightPanel;
    const int offset = panel_hud == kLeftPanel ? left_offset : right_offset;
    if (left - offset < -16 * 16 || right - offset > 512 * 16) return true;
    if (portrait_mp) {
        // Only the seven measured sprites inside the original [20,252) window.
        const int local_x = left - offset;
        const int digit_x[] = {133, 147, 161, 200, 214, 228};
        bool exact = false;
        if (top == 69 * 16 && bottom == 83 * 16 && right - left == 17 * 16) {
            for (const int x : digit_x) if (std::abs(local_x - x * 16) <= 2) exact = true;
        } else if (top == 71 * 16 && bottom == 81 * 16 && right - left == 12 * 16) {
            exact = std::abs(local_x - 176 * 16) <= 2;
        }
        if (!exact || local_x < 20 * 16 || right - offset > 252 * 16) return true;
        if (!matches_translated_window(ds, panel_hud, offset, 20.f, 252.f)) return true;
    }
    if (spell_list) {
        const int local_x = left - offset;
        if (local_x < 158 * 16 || right - offset > 490 * 16) return true;
        if (spell_glyph && (local_x < 158 * 16 || right - offset > 400 * 16)) return true;
        if (spell_cost && std::abs(local_x - 430 * 16) > 2 && std::abs(local_x - 444 * 16) > 2) return true;
        if (spell_icon && std::abs(local_x - 408 * 16) > 2) return true;
        if (!matches_translated_window(ds, panel_hud, offset, 158.f, 490.f)) return true;
    }
    if (!panel_atlas && !header_font && left_help_glyph) {
        // Original AIDE window is [20,490), translated with the left panel.
        const float offset_pixels = offset / 16.0f;
        if (panel_hud != kLeftPanel || 20.f + offset_pixels >= 0.f ||
            std::abs((float)(ds.scax1 + 1) - (490.f + offset_pixels)) > 2.f ||
            left - offset < 20 * 16 || right - offset > 490 * 16) return true;
    }
    if (!panel_atlas && !header_font && right_help_glyph) {
        // Original AIDE window [20,490), translated with the right panel.
        const float offset_pixels = offset / 16.0f;
        if (panel_hud != kRightPanel || 490.f + offset_pixels <= 512.f ||
            std::abs((float)ds.scax0 - (20.f + offset_pixels)) > 2.f ||
            left - offset < 20 * 16 || right - offset > 490 * 16) return true;
    }
    const auto clip = panel_scissor(ds, platform::hud_factor());
    if (clip.left > 511 || clip.right < 0 || clip.left > clip.right) return false;
    hud = panel_hud; // Cursor HUD mode 5 is unaffected.
    return true;
}
// Carry the spell-list cursor with the incoming panel. Direction comes from
// the same-frame header marker, not controller input.
struct CursorMotion {
    u64 frame = ~0ull;
    int left = 0;
    int side = 0; // -1: incoming from left, +1: incoming from right

    int offset(u64 now, int l, int r) {
        constexpr int stride = kPanelStride;
        if (l >= 0 || r <= 0 || r - l != stride) return 0;
        if (frame != now) {
            if (frame != ~0ull && now == frame + 1) {
                if (l > left) side = -1;
                else if (l < left) side = 1;
            } else {
                // First measured smooth step is about 4.7 px from an endpoint.
                // If we join late, wait for a second sample rather than guess.
                side = r <= 32*16 ? -1 : -l <= 32*16 ? 1 : 0;
            }
            frame = now;
            left = l;
        }
        return side < 0 ? l : side > 0 ? r : 0;
    }
};
static CursorMotion cursor_motion;
static void follow_cursor(const DrawState& ds, int hud, int cursor_id,
                               int x, int y, Vertex* out) {
    // ca04_match already validated the exact 24x19 sprite, texture coordinates,
    // vertex colors and shadow offset against the ORIGINAL vertices.
    if (hud != 5 || cursor_id != 1 || ds.scay0 != 0 || ds.scay1 != 447 ||
        header_frame != g_frame || !transition_active ||
        x < 131*16 || x > 146*16 ||
        y < 106*16 || y > 322*16 || (y-106*16)%(24*16) != 0)
        return;
    const int offset = cursor_motion.offset(g_frame, left_offset, right_offset);
    // The existing HUD and cursor-animation transforms have already run.
    // Add only panel travel, in the same fixed-point HUD coordinate space.
    const int dx = (int)lrintf(offset * platform::hud_factor());
    for (int i=0; i<3; ++i) out[i].x += dx;
}
} // namespace character_menu_transition


// GR3_CURSOR_ANIM_V07 BEGIN
// Renderer-only timing correction for the three observed cursor atlases.
// Native animation is a descending sawtooth, not a ping-pong oscillation.
struct Ca04Track {
    u64 frame = ~0ull;
    int x = 0, y = 0, delta = 0, peak = 0, run = 0;
    bool locked = false;
    double start = 0;
};
static Ca04Track ca04_tracks[3];
static int ca04_match(const DrawState& ds, int prim, const Vertex* v, int& x, int& y) {
    if (prim != 3 || !ds.tme || ds.fst || ds.tw != 7 || ds.th != 7 || ds.tpsm != 19 || ds.csa != 0 ||
        !ds.abe || !ds.zte || ds.ztst != 1 || (ds.fbw != 8 && ds.tbp != 0x2e80) ||
        (ds.fbp != g_display_fbp[0] && ds.fbp != g_display_fbp[1])) return -1;
    int id = ds.tbp == 0x3c80 ? 0 : ds.tbp == 0x3aa0 ? 1 : ds.tbp == 0x2e80 ? 2 : -1;
    if (id < 0) return -1;
    bool shadow = v[0].r == 0 && v[0].g == 0 && v[0].b == 0 && v[0].a == 64;
    bool face = v[0].r == 128 && v[0].g == 128 && v[0].b == 128 && v[0].a == 128;
    if (!shadow && !face) return -1;
    x = std::min({v[0].x,v[1].x,v[2].x});
    y = std::min({v[0].y,v[1].y,v[2].y});
    int x1 = std::max({v[0].x,v[1].x,v[2].x});
    int y1 = std::max({v[0].y,v[1].y,v[2].y});
    if (x1-x != 384 || y1-y != 304) return -1;
    unsigned mask = 0;
    for (int i=0;i<3;++i) {
        const Vertex& a=v[i];
        if (a.z || a.q != 1.0f || a.r != v[0].r || a.g != v[0].g || a.b != v[0].b || a.a != v[0].a) return -1;
        int c=(a.x==x1?1:0)|(a.y==y1?2:0);
        if ((a.x!=x && a.x!=x1)||(a.y!=y && a.y!=y1)) return -1;
        if (a.s != (c&1?25.0f/128.0f:1.0f/128.0f) || a.t != (c&2?86.0f/128.0f:67.0f/128.0f)) return -1;
        mask |= 1u<<c;
    }
    if (mask!=7 && mask!=14) return -1;
    // Shadow is offset by two native pixels in both axes; use the same phase.
    if (shadow) { x-=32; y-=32; }
    return id;
}
// Diagnostic for the sphere: CT02 omitted fbw; report live candidate state.
static void ca04_probe(const DrawState& ds, int prim, const Vertex* v) {
    if (prim != 3 || !ds.tme || ds.fst || ds.tw != 7 || ds.th != 7 || ds.tpsm != 19) return;
    int x0=std::min({v[0].x,v[1].x,v[2].x}), x1=std::max({v[0].x,v[1].x,v[2].x});
    int y0=std::min({v[0].y,v[1].y,v[2].y}), y1=std::max({v[0].y,v[1].y,v[2].y});
    if (x1-x0 != 384 || y1-y0 != 304) return;
    if (v[0].r != 128 || v[0].g != 128 || v[0].b != 128 || v[0].a != 128) return;
    for (int i=0;i<3;++i) {
        if (v[i].s != 1.0f/128.0f && v[i].s != 25.0f/128.0f) return;
        if (v[i].t != 67.0f/128.0f && v[i].t != 86.0f/128.0f) return;
    }
    if (ds.tbp==0x3c80 || ds.tbp==0x3aa0) return;
    static u64 last=~0ull;
    static unsigned count=0;
    if (last==g_frame || (count>=96 && g_frame%120!=0)) return;
    last=g_frame; ++count;
    int x=0,y=0;
    int id=ca04_match(ds,prim,v,x,y);
    log_write(LOG_GS,"CA04 sphere candidate: frame=%llu atlas=%04x fbp=%04x fbw=%u display=%04x/%04x csa=%u abe=%u zte=%u ztst=%u x=%d y=%d z=%u q=%.6f match=%d",
        (unsigned long long)g_frame,(unsigned)ds.tbp,(unsigned)ds.fbp,(unsigned)ds.fbw,
        (unsigned)g_display_fbp[0],(unsigned)g_display_fbp[1],(unsigned)ds.csa,(unsigned)ds.abe,
        (unsigned)ds.zte,(unsigned)ds.ztst,x0,y0,(unsigned)v[0].z,(double)v[0].q,id);
}
static bool ca04_transform(const DrawState& ds,int prim,const Vertex* v,Vertex* out) {
    ca04_probe(ds,prim,v);
    int x=0,y=0;
    int id=ca04_match(ds,prim,v,x,y);
    if (id<0) return false;
    Ca04Track& t=ca04_tracks[id];
    const int step=id==2?32:16;
    const int steps=id==2?8:16;
    const int span=step*(steps-1);
    const double period=id==2?0.35:0.4; // CA07: sphere 350 ms; other menus unchanged
    if (t.frame!=g_frame) {
        double now=host_time_sec();
        bool consecutive=t.frame!=~0ull && g_frame==t.frame+1;
        int dx=consecutive?x-t.x:0;
        // If the selection moves horizontally, do not drag it toward its old location.
        // Require the observed sawtooth sequence before replacing its phase.
        if (!consecutive || y!=t.y) { t.locked=false; t.run=0; }
        else if (dx==-step) { ++t.run; }
        else if (dx==span && t.run>=2) {
            if (!t.locked) {
                t.locked=true; t.peak=x; t.start=now;
                log_write(LOG_GS,"CA07 cursor locked: atlas=%04x period=%.3fms step=%d",(unsigned)ds.tbp,period*1000.0,step);
            }
            t.run=0;
        } else { t.locked=false; t.run=0; }
        if (t.locked && (x>t.peak || x<t.peak-span)) t.locked=false;
        if (id==2) {
            static unsigned nlog=0;
            if (nlog<96 || g_frame%120==0) {
                ++nlog;
                log_write(LOG_GS,"CA04 sphere timing: frame=%llu previous=%llu x=%d y=%d dx=%d run=%d locked=%d",
                    (unsigned long long)g_frame,(unsigned long long)t.frame,x,y,dx,t.run,(int)t.locked);
            }
        }
        t.frame=g_frame; t.x=x; t.y=y; t.delta=0;
        if (t.locked) {
            double elapsed=std::max(0.0,now-t.start);
            double phase=std::fmod(elapsed, period)/period;
            int phase_step=std::min(steps-1,(int)(phase*steps));
            t.delta=t.peak-phase_step*step-x;
        }
    }
    // A different cursor in the same frame is outside our observed signature.
    if (!t.locked || x!=t.x || y!=t.y || !t.delta) return false;
    for (int i=0;i<3;++i) { out[i]=v[i]; out[i].x+=t.delta; }
    return true;
}
// GR3_CURSOR_ANIM_V07 END

// GR3_CURSOR_WS_FIX_V02 BEGIN
// Full-width original menu clips only; never widen a deliberately clipped widget.
static int cw02_shift(int x, int peak, int span, bool locked, int width) {
    // Face is 384 GS units wide; its shadow extends 32 units farther right.
    const int left = locked ? peak-span : x;
    const int right = (locked ? peak : x)+416;
    if (right-left > width) return 0;
    return std::max(-left, std::min(0, width-right));
}
// GR3_CURSOR_WS_FIX_V02 END

void on_draw(const DrawState& ds, u32 state_id, int prim, const Vertex* vin) {
    // GR3_CURSOR_WS_FIX_V02 ENTRY BEGIN
    int cw02_x=0, cw02_y=0;
    const auto& cw02_cfg=platform::config();
    const bool cw02_full=cw02_cfg.widescreen_hack && ds.fbw==8 && ds.scax0==0 && ds.scax1==511;
    const int cw02_id=cw02_full ? ca04_match(ds,prim,vin,cw02_x,cw02_y) : -1;
    const bool cw02_menu=cw02_id==0 || cw02_id==1;
    // GR3_CURSOR_WS_FIX_V02 ENTRY END
    Vertex ca04_vertices[3];
    if (ca04_transform(ds, prim, vin, ca04_vertices)) vin=ca04_vertices; // GR3_CURSOR_ANIM_V07 DRAW
    // GR3_CURSOR_WS_FIX_V02 SHIFT BEGIN
    Vertex cw02_vertices[3];
    if (cw02_menu && !cw02_cfg.hud_fix) {
        const Ca04Track& t=ca04_tracks[cw02_id];
        const bool same=t.locked && t.frame==g_frame && t.x==cw02_x && t.y==cw02_y;
        const int x=std::min({vin[0].x,vin[1].x,vin[2].x})-(vin[0].a==64?32:0);
        const int shift=cw02_shift(x,t.peak,240,same,512*16);
        if (shift) {
            for(int i=0;i<3;++i) { cw02_vertices[i]=vin[i]; cw02_vertices[i].x+=shift; }
            vin=cw02_vertices;
        }
    }
    // GR3_CURSOR_WS_FIX_V02 SHIFT END
    st_draws++;
    Vertex hv[3];
// GR3_TUTORIAL_MASK_FIX_V05_TRANSFORM_BEGIN
    Vertex bs5_clean[3];
    const int bs5_mode=bs5_transform(ds,prim,vin,bs5_clean,hv);
    if(bs5_mode) vin=bs5_clean;
    int hud=bs5_mode>0 ? bs5_mode : hud_transform(ds,prim,vin,hv);
// GR3_TUTORIAL_MASK_FIX_V05_TRANSFORM_END
    // GR3_CURSOR_WS_FIX_V02 SCISSOR BEGIN
    // Separate batch from other HUD draws. Mode 5 keeps the original full scissor,
    // while still using the already transformed vertices (HUD mode 1 geometry).
    if (cw02_menu && hud==1) hud=5;
    // GR3_CURSOR_WS_FIX_V02 SCISSOR END
    if (!character_menu_transition::classify_panel(ds, prim, hud, vin)) return;
    character_menu_transition::follow_cursor(ds, hud, cw02_id, cw02_x, cw02_y, hv);
    const Vertex* v = hud ? hv : vin;
// GR3_TITLE_ADAPTIVE_FIX_V03_DRAW_BEGIN
    Vertex ts06_v[3];
    if (ts06_title(ds, prim, hud, vin, ts06_v)) v = ts06_v;
// GR3_TITLE_ADAPTIVE_FIX_V03_DRAW_END
    // Panel HUD categories can share a batch if effective clipping is identical.
    bool compatible_hud = hud == g_bhud;
    if (!compatible_hud && g_bvalid && !g_verts.empty() &&
        (character_menu_transition::is_panel(hud) || character_menu_transition::is_panel(g_bhud)) &&
        character_menu_transition::can_share_hud_batch(hud) &&
        character_menu_transition::can_share_hud_batch(g_bhud)) {
        const int width = (int)ds.fbw * 64, cx = width / 2;
        int l = ds.scax0, r = ds.scax1;
        const float hf = platform::hud_factor();
        if (character_menu_transition::is_panel(hud)) {
            const auto clip = character_menu_transition::panel_scissor(ds, hf);
            l = std::max(0, clip.left);
            r = std::min(511, clip.right);
        } else if ((hud == 1 && !platform::big_text_active()) || ds.scax0 > 0 || ds.scax1 < width - 1) {
            l = (int)floorf(cx + (ds.scax0 - cx) * hf);
            r = (int)ceilf(cx + (ds.scax1 + 1 - cx) * hf) - 1;
        }
        compatible_hud = width == 512 && g_bds.fbw == ds.fbw &&
            l == g_bds.scax0 && r == g_bds.scax1 &&
            ds.scay0 == g_bds.scay0 && ds.scay1 == g_bds.scay1;
    }
    if (state_id != g_bid && g_bvalid && !g_verts.empty() && !g_bself && compatible_hud && !(ds.tme && g_bself_tex) &&
        !g_no_batch_join && same_batch_state(g_prev_raw, ds)) {
        // only per-primitive state changed: the primitive joins the batch
        st_why[2]++;
        g_prev_raw = ds;
        g_bid = state_id;
        g_btme |= ds.tme;
        g_bover &= prim_overwrites(ds);
        prim_state(ds, g_ps0, g_ps1);
    }
    if (state_id != g_bid || !compatible_hud || g_bself) {
        if (g_bvalid && !g_verts.empty()) {
            const DrawState& p = g_prev_raw;
            if (g_bself) st_why[0]++;
            else if (hud != g_bhud) st_why[1]++;
            else {
                bool d[11] = {
                    p.fbp != ds.fbp || p.fbw != ds.fbw || p.fpsm != ds.fpsm || p.fbmsk != ds.fbmsk,
                    p.zbp != ds.zbp || p.zpsm != ds.zpsm || p.zmsk != ds.zmsk || p.zte != ds.zte || p.ztst != ds.ztst,
                    p.ate != ds.ate || p.atst != ds.atst || p.aref != ds.aref || p.afail != ds.afail || p.date != ds.date || p.datm != ds.datm,
                    p.abe != ds.abe || p.ba != ds.ba || p.bb != ds.bb || p.bc != ds.bc || p.bd != ds.bd || p.bfix != ds.bfix || p.pabe != ds.pabe ||
                        p.fba != ds.fba || p.colclamp != ds.colclamp,
                    p.tbp != ds.tbp || p.tbw != ds.tbw || p.tpsm != ds.tpsm || p.tw != ds.tw || p.th != ds.th,
                    p.tcc != ds.tcc || p.tfx != ds.tfx || p.cpsm != ds.cpsm || p.csa != ds.csa || p.ta0 != ds.ta0 || p.ta1 != ds.ta1 || p.aem != ds.aem,
                    p.wms != ds.wms || p.wmt != ds.wmt || p.minu != ds.minu || p.maxu != ds.maxu || p.minv != ds.minv || p.maxv != ds.maxv,
                    p.mag_linear != ds.mag_linear || p.min_linear != ds.min_linear || p.lcm != ds.lcm || p.mxl != ds.mxl || p.lodl != ds.lodl ||
                        p.mmin != ds.mmin || p.mtba != ds.mtba || p.miptbp1 != ds.miptbp1 || p.miptbp2 != ds.miptbp2 || p.lodk != ds.lodk,
                    p.fge != ds.fge || p.fogcol != ds.fogcol || p.iip != ds.iip || p.fst != ds.fst || p.tme != ds.tme,
                    p.scax0 != ds.scax0 || p.scax1 != ds.scax1 || p.scay0 != ds.scay0 || p.scay1 != ds.scay1,
                    p.dthe != ds.dthe || memcmp(p.dimx, ds.dimx, sizeof p.dimx) != 0};
                bool any = false;
                for (int i = 0; i < 11; i++) if (d[i]) { st_why[3 + i]++; any = true; }
                if (!any) st_why[0]++;  // a textured primitive sampling the batch's target
            }
        }
        g_prev_raw = ds;
        flush();
        g_bds = ds;
        g_bhud = hud;
// GR3_TUTORIAL_MASK_FIX_V05_SCISSOR_BEGIN
        if (hud==4) {
            const double hf=std::max(0.0,std::min(1.0,(double)platform::hud_factor()));
            g_bds.scax0=(int)std::floor(256.0*(1.0-hf));
            g_bds.scax1=(int)std::ceil(256.0*(1.0+hf))-1;
        } else if(hud==3) {
            // Outer tiles keep the original full-width scissor.
        } else
// GR3_TUTORIAL_MASK_FIX_V05_SCISSOR_END
        if (hud) {
            // the scissor of a narrowed element (text boxes clip their contents) narrows with it. A full
            // width scissor too: the 4:3 picture's edges are where the PS2 screen ended, and menus park
            // windows beyond them (the options menu's side window showed at the right edge). Not for
            // layers pinned to the frame edges, which must reach them, and not with the large dialogue
            // windows (msg_window.cpp lets them reach beyond the 4:3 picture).
            int width = (int)ds.fbw * 64, cx = width / 2;
            if ((hud == 1 && !platform::big_text_active()) || ds.scax0 > 0 || ds.scax1 < width - 1) {
                float hf = platform::hud_factor();
                g_bds.scax0 = (int)floorf(cx + (ds.scax0 - cx) * hf);
                g_bds.scax1 = (int)ceilf(cx + (ds.scax1 + 1 - cx) * hf) - 1;
            }
        }
        if (character_menu_transition::is_panel(hud)) {
            const auto clip = character_menu_transition::panel_scissor(ds, platform::hud_factor());
            g_bds.scax0 = std::max(0, clip.left);
            g_bds.scax1 = std::min(511, clip.right);
        }
        g_bid = state_id;
        g_bvalid = true;
        g_bx0 = g_by0 = 1 << 30;
        g_bx1 = g_by1 = -(1 << 30);
        g_bu0 = g_bv0 = 1e30f;
        g_bu1 = g_bv1 = -1e30f;
        g_ball_sprites = true;
        g_bsprites.clear();
        // a texture in memory the batch can write: each primitive must see the previous one's result
        g_bself_tex = samples_own_writes(ds);
        g_bself = ds.tme && g_bself_tex;
        g_btme = ds.tme;
        g_bover = prim_overwrites(ds);
        prim_state(ds, g_ps0, g_ps1);
    }
    const DrawState& b = g_bds;
    if (prim != 6) g_ball_sprites = false;
    switch (prim) {
    case 3: {
        int minx = std::min({v[0].x, v[1].x, v[2].x}), maxx = std::max({v[0].x, v[1].x, v[2].x});
        int miny = std::min({v[0].y, v[1].y, v[2].y}), maxy = std::max({v[0].y, v[1].y, v[2].y});
        bounds_add(b, (minx + 15) >> 4, (miny + 15) >> 4, (maxx + 15) >> 4, (maxy + 15) >> 4);
        for (int i = 0; i < 3; i++) g_verts.push_back(mkv(ds, v[i], v[2]));
        if (ds.tme) for (int i = 0; i < 3; i++) uv_add(ds, v[i]);
        break;
    }
    case 6: {
        const Vertex& a = v[0];
        const Vertex& c = v[1];
        bounds_add(b, (std::min(a.x, c.x) + 15) >> 4, (std::min(a.y, c.y) + 15) >> 4, (std::max(a.x, c.x) + 15) >> 4,
                   (std::max(a.y, c.y) + 15) >> 4);
        if (g_ball_sprites && g_bsprites.size() < 64) {
            PixRect r{std::max((std::min(a.x, c.x) + 15) >> 4, b.scax0), std::max((std::min(a.y, c.y) + 15) >> 4, b.scay0),
                      std::min((std::max(a.x, c.x) + 15) >> 4, b.scax1 + 1), std::min((std::max(a.y, c.y) + 15) >> 4, b.scay1 + 1)};
            if (r.x1 > r.x0 && r.y1 > r.y0) g_bsprites.push_back(r);
        }
        GV p00 = mkv(ds, a, c), p11 = mkv(ds, c, c);
        // corners: position and texture coordinates from the two vertices, everything else from the second
        GV p10 = p11, p01 = p11, q00 = p11;
        q00.x = p00.x; q00.y = p00.y; q00.s = p00.s; q00.t = p00.t;
        p10.x = p11.x; p10.y = p00.y; p10.s = p11.s; p10.t = p00.t;
        p01.x = p00.x; p01.y = p11.y; p01.s = p00.s; p01.t = p11.t;
        g_verts.push_back(q00); g_verts.push_back(p10); g_verts.push_back(p01);
        g_verts.push_back(p10); g_verts.push_back(p11); g_verts.push_back(p01);
        if (ds.tme) { uv_add(ds, a); uv_add(ds, c); }
        break;
    }
    case 1: {
        // line: a quad one native pixel wide across the minor axis
        const Vertex& a = v[0];
        const Vertex& c = v[1];
        GV p0 = mkv(ds, a, c), p1 = mkv(ds, c, c);
        float dx = fabsf(p1.x - p0.x), dy = fabsf(p1.y - p0.y);
        GV p2 = p0, p3 = p1;
        if (dx >= dy) { p2.y += 1; p3.y += 1; } else { p2.x += 1; p3.x += 1; }
        g_verts.push_back(p0); g_verts.push_back(p1); g_verts.push_back(p2);
        g_verts.push_back(p1); g_verts.push_back(p3); g_verts.push_back(p2);
        bounds_add(b, (int)floorf(std::min(p0.x, p1.x)), (int)floorf(std::min(p0.y, p1.y)), (int)ceilf(std::max(p0.x, p1.x)) + 1,
                   (int)ceilf(std::max(p0.y, p1.y)) + 1);
        if (ds.tme) { uv_add(ds, a); uv_add(ds, c); }
        break;
    }
    case 0: {
        const Vertex& a = v[0];
        GV p = mkv(ds, a, a);
        p.x = (float)((a.x + 8) >> 4);
        p.y = (float)((a.y + 8) >> 4);
        GV p10 = p, p01 = p, p11 = p;
        p10.x += 1; p01.y += 1; p11.x += 1; p11.y += 1;
        g_verts.push_back(p); g_verts.push_back(p10); g_verts.push_back(p01);
        g_verts.push_back(p10); g_verts.push_back(p11); g_verts.push_back(p01);
        bounds_add(b, (int)p.x, (int)p.y, (int)p.x + 1, (int)p.y + 1);
        if (ds.tme) uv_add(ds, a);
        break;
    }
    }
    st_prims++;
    g_bprims++;
    if (g_gpu_profile) {
        double a;
        if (prim == 3) a = fabs((double)(v[1].x - v[0].x) * (v[2].y - v[0].y) - (double)(v[2].x - v[0].x) * (v[1].y - v[0].y)) / 512.0;
        else if (prim == 6) a = fabs((double)(v[1].x - v[0].x) * (v[1].y - v[0].y)) / 256.0;
        else a = prim == 1 ? std::max(abs(v[1].x - v[0].x), abs(v[1].y - v[0].y)) / 16.0 : 1.0;
        g_barea += a;
    }
    if (g_verts.size() * sizeof(GV) > VB_BYTES - 1024) flush();
}

// ---------------------------------------------------------------------------
// Other commands
// ---------------------------------------------------------------------------
void on_clut_load(u64 tex0, u64 texclut) {
    // the CLUT source must be current in the shadow copy
    u32 cbp = bits(tex0, 37, 14), cpsm = bits(tex0, 51, 4), csm = bits(tex0, 55, 1);
    std::vector<u32> blocks;
    if (csm == 0) for_rect_blocks(cpsm, cbp, 1, 0, 0, 16, 16, [&](u32 b, bool) { blocks.push_back(b); });
    else for_rect_blocks(cpsm, cbp, bits(texclut, 0, 6), bits(texclut, 6, 6) * 16, bits(texclut, 12, 10), bits(texclut, 6, 6) * 16 + 256,
                         bits(texclut, 12, 10) + 1, [&](u32 b, bool) { blocks.push_back(b); });
    bool stale = false;
    for (u32 b : blocks) stale |= !g_shadow_ok[b];
    if (stale) {
        std::vector<u32> need = same_family(blocks, cpsm);
        for (u32 b : blocks) set_shadow_ok(b, true);  // reused memory: shadow data is what counts
        if (!need.empty()) { flush(); g_why = "clut"; make_shadow_current(need); }
    }
    u32 tmp[512];
    memcpy(tmp, g_clut, sizeof(tmp));
    exec_clut_load_m(shadow, tmp, tex0, texclut);
    if (memcmp(tmp, g_clut, sizeof(tmp)) != 0 || !g_clut_valid) {
        // only a batch drawing with a palette needs the old one (the buffer update is ordered before its draw)
        u32 t = g_bds.tpsm;
        bool uses_clut = g_btme && (t == PSMT8 || t == PSMT4 || t == PSMT8H || t == PSMT4HL || t == PSMT4HH);
        if (!g_verts.empty() && uses_clut) {
            st_why[14]++;
            flush();
        }
        memcpy(g_clut, tmp, sizeof(tmp));
        ctx->UpdateSubresource(g_clut_buf, 0, nullptr, g_clut, 0, 0);
        g_clut_valid = true;
        g_clut_version++;
    }
}

// GR3_MENU_HQ_V02 BEGIN capture helpers
// The menu reads a displayed 512x448 PSMCT32 framebuffer in two 224-line halves.
// Keep those exact GPU pixels before the ordinary GS -> EE readback downsamples them.
static int mhq_read_start(const CopyInfo& r) {
    if (S <= 1 || r.spsm != PSMCT32 || r.sbw != 8 || r.sx != 0 || r.sy != 0 || r.w != 512 || r.h != 224) return -1;
    int half = -1;
    if (mhq_phase == 1 && g_frame == mhq_frame && r.sbp == mhq_base + 0x700u) half = 1;
    else if (r.sbp == g_display_fbp[0] || r.sbp == g_display_fbp[1]) {
        mhq_reset(); mhq_base = r.sbp; mhq_frame = g_frame; half = 0;
    }
    if (half < 0) return -1;
    Surface* source = nullptr;
    for (Surface* s : g_surf) {
        if (s && s->bp == mhq_base && s->bw == 8 && s->lay == L_C32 && s->w == 512 && s->h >= 448 && s->tex) { source = s; break; }
    }
    if (!source) { mhq_reset(); return -1; }
    // Reject a stale/aliased source if most blocks no longer belong to it.
    unsigned owned = 0, total = 0;
    for_rect_blocks(r.spsm,r.sbp,r.sbw,0,0,512,224,[&](u32 b,bool) { ++total; if(g_owner[b]==source->id) ++owned; });
    if (!total || owned * 2 < total) { mhq_reset(); return -1; }
    if (!mhq_tex || !mhq_srv || mhq_scale != S) {
        mhq_release();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = 512 * S; td.Height = 448 * S; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32_UINT; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&td,nullptr,&mhq_tex)) || !mhq_tex ||
            FAILED(dev->CreateShaderResourceView(mhq_tex,nullptr,&mhq_srv)) || !mhq_srv) { mhq_release(); return -1; }
        mhq_scale = S;
        if (half != 0) return -1;
    }
    const int y = half * 224;
    refresh(source,0,y,512,y+224);
    unbind_draw();
    D3D11_BOX box{0,(UINT)(y*S),0,(UINT)(512*S),(UINT)((y+224)*S),1};
    ctx->CopySubresourceRegion(mhq_tex,0,0,y*S,0,source->tex,0,&box);
    return half;
}
static void mhq_read_end(const CopyInfo& r,int half) {
    if (half < 0) return;
    // Validate the later native upload against the exact CPU-visible readback, not g_out.
    for (int y=0;y<224;y+=8) for(int x=0;x<512;x+=8)
        mhq_rgb[(half*28+y/8)*64+x/8] = read_pixel_m(shadow,r.spsm,x,y,r.sbp,r.sbw)&0xFFFFFFu;
    mhq_phase=half+1;
    if (half==1) log_write(LOG_GS,"MH02 snapshot captured: bp=%x scale=%d %dx%d",mhq_base,S,512*S,448*S);
}
static void mhq_check_upload(const UploadInfo& u,const u8* data,size_t len) {
    if (u.dbp!=0x2a20 || u.dbw!=8 || u.dpsm!=PSMCT32 || u.dx!=0 || u.dy!=0 || u.w!=512 || u.h!=512) return;
    mhq_upload_frame=~0ull;
    if (S<=1 || mhq_phase!=2 || !mhq_srv || mhq_scale!=S || !data || len<512u*512u*4u) return;
    if (!mhq_verified && g_frame-mhq_frame>4) return;
    unsigned equal=0;
    for(int y=0;y<448;y+=8) for(int x=0;x<512;x+=8) {
        u32 pixel; memcpy(&pixel,data+((size_t)y*512+x)*4,4);
        if ((pixel&0xFFFFFFu)==mhq_rgb[(y/8)*64+x/8]) ++equal;
    }
    // Conservative identity check: at least 98% of 3584 RGB samples must agree.
    const bool match=equal*100u>=64u*56u*98u;
    if (match) { mhq_verified=true; mhq_upload_frame=g_frame; }
    else { mhq_verified=false; }
    static unsigned rejects=0;
    if (!match && rejects++<12) log_write(LOG_GS,"MH02 fallback: native RGB identity %u/3584",equal);
}
// GR3_MENU_HQ_V02 END capture helpers

void on_upload(const UploadInfo& u, const u8* data, size_t len) {
    flush();
    mhq_check_upload(u,data,len); // GR3_MENU_HQ_V02
    // blocks only partly covered keep data from before: make the shadow copy current for them
    std::vector<u32> partial, all;
    for_rect_blocks(u.dpsm, u.dbp, u.dbw, (int)u.dx, (int)u.dy, (int)(u.dx + u.w), (int)(u.dy + u.h), [&](u32 b, bool full) {
        all.push_back(b);
        if (!full && !g_shadow_ok[b]) partial.push_back(b);
    });
    // keep the rest of a partly written block only where it can be seen: blocks of the displayed
    // frame buffers (elsewhere the game reuses scratch memory, e.g. CLUTs over blur buffers)
    partial = same_family(partial, u.dpsm);
    partial.erase(std::remove_if(partial.begin(), partial.end(), [](u32 b) {
        Surface* o = surf_by_id(g_owner[b]);
        return !o || (o->bp != g_display_fbp[0] && o->bp != g_display_fbp[1]);
    }), partial.end());
    if (!partial.empty()) { g_why = "partial upload"; make_shadow_current(partial); }
    exec_upload_rows_m(shadow, u, data, len, 0, 1);
    for (u32 b : all) mark_cpu_written(b);
}

void on_copy(const CopyInfo& c) {
    flush();
    std::vector<u32> src;
    for_rect_blocks(c.spsm, c.sbp, c.sbw, (int)c.sx, (int)c.sy, (int)(c.sx + c.w), (int)(c.sy + c.h), [&](u32 b, bool) { src.push_back(b); });
    std::vector<u32> partial, all;
    for_rect_blocks(c.dpsm, c.dbp, c.dbw, (int)c.dx, (int)c.dy, (int)(c.dx + c.w), (int)(c.dy + c.h), [&](u32 b, bool full) {
        all.push_back(b);
        if (!full) partial.push_back(b);
    });
    src.insert(src.end(), partial.begin(), partial.end());
    g_why = "copy";
    make_shadow_current(src);
    static std::vector<u32> tmp;
    tmp.resize((size_t)c.w * c.h);
    for (u32 y = 0; y < c.h; y++)
        for (u32 x = 0; x < c.w; x++)
            tmp[(size_t)y * c.w + x] = read_pixel_m(shadow, c.spsm, (int)((c.sx + x) & 2047), (int)((c.sy + y) & 2047), c.sbp, c.sbw);
    for (u32 y = 0; y < c.h; y++)
        for (u32 x = 0; x < c.w; x++)
            write_pixel_m(shadow, c.dpsm, (int)((c.dx + x) & 2047), (int)((c.dy + y) & 2047), c.dbp, c.dbw, tmp[(size_t)y * c.w + x]);
    for (u32 b : all) mark_cpu_written(b);
}

// ---------------------------------------------------------------------------
// Display
// ---------------------------------------------------------------------------
static void ensure_out(int w, int h) {
    if (g_out && g_out_w == w && g_out_h == h) return;
    release(g_out_rtv);
    release(g_out_srv);
    release(g_out);
    release(g_out_staging);
    g_out_w = w;
    g_out_h = h;
    g_out_mips = 1;
    while ((w >> g_out_mips) >= 64 && (h >> g_out_mips) >= 64 && g_out_mips < 4) g_out_mips++;
    make_tex2d(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, &g_out,
               g_out_mips, g_out_mips > 1 ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0);
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rd.Texture2D.MipSlice = 0;
    dev->CreateRenderTargetView(g_out, &rd, &g_out_rtv);
    dev->CreateShaderResourceView(g_out, nullptr, &g_out_srv);
}

static u64 g_cmp_frames = 0, g_cmp_bad_frames = 0;

// GPU time per frame (timestamp queries, read a few frames later): average and maximum per second
bool g_gpu_timing = false;  // --gpu-timing
static void gpu_timing_frame() {
    static const int N = 6;
    static ID3D11Query *dis[N], *t0[N], *t1[N];
    static bool open[N];
    static int cur = -1;
    static double sum = 0, mx = 0, last_log = 0;
    static int cnt = 0;
    if (!dis[0]) {
        for (int i = 0; i < N; i++) {
            D3D11_QUERY_DESC d{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            dev->CreateQuery(&d, &dis[i]);
            d.Query = D3D11_QUERY_TIMESTAMP;
            dev->CreateQuery(&d, &t0[i]);
            dev->CreateQuery(&d, &t1[i]);
        }
    }
    if (cur >= 0) {
        ctx->End(t1[cur]);
        ctx->End(dis[cur]);
        open[cur] = true;
    }
    // collect finished frames
    for (int i = 0; i < N; i++) {
        if (!open[i] || i == cur) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
        UINT64 a, b;
        if (ctx->GetData(dis[i], &dj, sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        if (ctx->GetData(t0[i], &a, sizeof a, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        if (ctx->GetData(t1[i], &b, sizeof b, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        open[i] = false;
        if (dj.Disjoint || !dj.Frequency) continue;
        double ms = (double)(b - a) * 1000.0 / (double)dj.Frequency;
        sum += ms;
        mx = std::max(mx, ms);
        cnt++;
    }
    cur = (cur + 1) % N;
    if (open[cur]) open[cur] = false;  // not read back in time: reuse
    ctx->Begin(dis[cur]);
    ctx->End(t0[cur]);
    double now = host_time_sec();
    if (now - last_log >= 1.0 && cnt) {
        log_write(LOG_MAIN, "gpu frame time avg %.2f ms, max %.2f ms (%d frames, %llu batches)", sum / cnt, mx, cnt,
                  (unsigned long long)st_batches);
        sum = mx = 0;
        cnt = 0;
        last_log = now;
    }
}

void on_present(const PresentParams& p, const u32* sw_frame) {
    flush();
    if (g_gpu_timing) gpu_timing_frame();
    if (g_gpu_profile) prof_frame();
    {
        // double buffering: the last two distinct buffers shown are the frame buffers
        u32 b = ((p.pmode >> 1) & 1) ? bits(p.dispfb[1], 0, 9) * 32 : bits(p.dispfb[0], 0, 9) * 32;
        if (b != g_display_fbp[1]) {
            g_display_fbp[0] = g_display_fbp[1];
            g_display_fbp[1] = b;
        }
    }
    g_frame++;
    hud_frame_end();
    if (g_frame % 600 == 0) evict_textures();
    evict_reps();
    bool en1 = p.pmode & 1, en2 = (p.pmode >> 1) & 1;
    struct PCB { s32 c1[4], c2[4], m[4], bg[4]; } pc{};
    Surface* s1 = nullptr;
    Surface* s2 = nullptr;
    auto setup = [&](int ci, s32* cc, Surface*& surf) {
        u64 fb = p.dispfb[ci];
        u32 fbp = bits(fb, 0, 9) * 32, fbw = bits(fb, 9, 6), psm = bits(fb, 15, 5);
        int dbx = (int)bits(fb, 32, 11), dby = (int)bits(fb, 43, 11);
        Layout l = layout_of(psm);
        if (l != L_C32 && l != L_C16 && l != L_C16S) return;
        int rows = p.field_mode ? (p.out_h + 1) / 2 : p.out_h;
        surf = get_surface(fbp, fbw, l, dby + rows);
        if (!surf) return;
        refresh(surf, dbx, dby, dbx + p.w, dby + rows);
        cc[0] = dbx; cc[1] = dby; cc[2] = psm == PSMCT24 ? 1 : (is16(l) ? 2 : 0); cc[3] = 1;
    };
    if (en1) setup(0, pc.c1, s1);
    if (en2) setup(1, pc.c2, s2);
    pc.m[0] = (s32)bits(p.pmode, 8, 8); pc.m[1] = (s32)bits(p.pmode, 5, 1); pc.m[2] = (s32)bits(p.pmode, 7, 1); pc.m[3] = p.field_mode;
    pc.bg[0] = (s32)(p.bgcolor & 0xFFFFFF); pc.bg[3] = S;
    int ow = p.w * S, oh = p.out_h * S;
    forget_bound();
    ensure_out(ow, oh);
    write_cb(g_cbp, &pc, sizeof(pc));
    ctx->OMSetRenderTargets(1, &g_out_rtv, nullptr);
    D3D11_VIEWPORT vp{0, 0, (float)ow, (float)oh, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(g_rs_noscissor);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetShader(g_vs_full, nullptr, 0);
    ctx->PSSetShader(g_ps_merge, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &g_cbp);
    ID3D11ShaderResourceView* srvs[2] = {s1 ? s1->srv : g_dummy_srv, s2 ? s2->srv : g_dummy_srv};
    ctx->PSSetShaderResources(0, 2, srvs);
    ctx->Draw(4, 0);
    ID3D11ShaderResourceView* nsrv[2] = {nullptr, nullptr};
    ctx->PSSetShaderResources(0, 2, nsrv);
    ID3D11RenderTargetView* nrtv = nullptr;
    ctx->OMSetRenderTargets(1, &nrtv, nullptr);

    bool shot = platform::screenshot_due();
    // --hd-ab: every screenshot is followed by one of the next rendered frame with HD textures toggled
    // (the displayed buffer was drawn a frame earlier: wait for the third frame with new draws)
    static int ab_state = 0, ab_frames = 0;
    static u64 ab_batches = 0;
    bool ab_second = false;
    if (g_hd_ab && ab_state == 1 && st_batches > ab_batches) {
        ab_batches = st_batches;
        if (++ab_frames >= 3) { shot = true; ab_second = true; }
    }
    // --sharpen-ab: the next presented frame without sharpening (post effect: no delay)
    static int sh_state = 0, sh_saved = 0;
    if (g_sharpen_ab && sh_state == 1) {
        platform::request_final_shot();
        sh_state = 3;  // restored after this frame is presented
        shot = false;
    } else if (g_sharpen_ab && shot) {
        platform::request_final_shot();
        sh_saved = platform::config().sharpen;
        sh_state = 2;  // set below, after this frame is presented
        shot = false;
    } else if (shot && platform::g_shots_final && !g_hd_ab) {
        platform::request_final_shot();
        shot = false;
    }
    if (shot || sw_frame || g_frame_hashes) {
        if (!g_out_staging) make_tex2d(ow, oh, DXGI_FORMAT_R8G8B8A8_UNORM, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, &g_out_staging);
        ctx->CopySubresourceRegion(g_out_staging, 0, 0, 0, 0, g_out, 0, nullptr);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->Map(g_out_staging, 0, D3D11_MAP_READ, 0, &m))) {
            if (shot) platform::save_screenshot((const u32*)m.pData, ow, oh, (int)(m.RowPitch / 4));
            if (g_frame_hashes) {
                u64 h = 0xCBF29CE484222325ull;
                for (int y = 0; y < oh; y++) {
                    const u32* row = (const u32*)((const u8*)m.pData + (size_t)y * m.RowPitch);
                    for (int x = 0; x < ow; x++) h = (h ^ (row[x] & 0xFFFFFF)) * 0x100000001B3ull;
                }
                log_write(LOG_GS, "gpu frame %llu hash %016llx", (unsigned long long)g_frame, (unsigned long long)h);
            }
            if (shot && g_hd_ab) {
                platform::config().hd_textures = !platform::config().hd_textures;
                ab_state = ab_second ? 0 : 1;
                ab_batches = st_batches;
                ab_frames = 0;
            }
            if (sw_frame && S == 1) {
                // comparison with the software rasterizer (validation mode)
                u64 bad = 0;
                int maxd = 0;
                for (int y = 0; y < oh; y++) {
                    const u32* g = (const u32*)((const u8*)m.pData + (size_t)y * m.RowPitch);
                    const u32* s = sw_frame + (size_t)y * ow;
                    for (int x = 0; x < ow; x++) {
                        u32 a = g[x] & 0xFFFFFF, b = s[x] & 0xFFFFFF;
                        if (a != b) {
                            bad++;
                            for (int k = 0; k < 3; k++) maxd = std::max(maxd, std::abs((int)((a >> (k * 8)) & 0xFF) - (int)((b >> (k * 8)) & 0xFF)));
                        }
                    }
                }
                g_cmp_frames++;
                if (bad) {
                    g_cmp_bad_frames++;
                    static int logged = 0;
                    if (logged++ < 200 || g_frame % 60 == 0)
                        log_write(LOG_GS, "gpu compare: frame %llu: %llu pixels differ (max channel diff %d)", (unsigned long long)g_frame,
                                  (unsigned long long)bad, maxd);
                    static u64 last_dump = 0;
                    if (bad > 200 && g_frame - last_dump > 300 && platform::shots_enabled()) {
                        last_dump = g_frame;
                        platform::save_screenshot((const u32*)m.pData, ow, oh, (int)(m.RowPitch / 4));
                        platform::save_screenshot(sw_frame, ow, oh, ow);
                    }
                }
            }
            ctx->Unmap(g_out_staging, 0);
        }
    }
    if (g_out_mips > 1) ctx->GenerateMips(g_out_srv);
    g_last_ow = ow;
    g_last_oh = oh;
    platform::present_texture(g_out_srv, ow, oh);
    if (sh_state == 2) { platform::config().sharpen = 0; sh_state = 1; }
    else if (sh_state == 3) { platform::config().sharpen = sh_saved; sh_state = 0; }
    forget_bound();
}

void on_represent() {
    static int logged = 0;
    if (logged++ < 3) log_write(LOG_GS, "gpu: re-present %d x %d (srv %p)", g_last_ow, g_last_oh, (void*)g_out_srv);
    if (!g_out_srv || g_last_ow <= 0) return;
    platform::present_texture(g_out_srv, g_last_ow, g_last_oh);
    forget_bound();
}

void on_readback(const CopyInfo& r) {
    flush();
    const int mhq_half = mhq_read_start(r); // GR3_MENU_HQ_V02
    std::vector<u32> blocks;
    for_rect_blocks(r.spsm, r.sbp, r.sbw, (int)r.sx, (int)r.sy, (int)(r.sx + r.w), (int)(r.sy + r.h), [&](u32 b, bool) { blocks.push_back(b); });
    g_why = "readback to EE";
    make_shadow_current(blocks);
    mhq_read_end(r,mhq_half); // GR3_MENU_HQ_V02
}

const u32* memory() { return shadow; }

std::string stats() {
    static u64 l_gcopy, l_skip, l_rehash, l_created;
    static u64 l_draws, l_batches, l_refresh, l_rbc, l_rb, l_dec, l_hits, l_stale, l_self, l_rep, l_dump;
    char b[1200];
    snprintf(b, sizeof(b), "gpu: %llu prims in %llu batches, refresh %llu cells (gpu copies %llu, skipped %llu), readback %llu cells in %llu, tex decode %llu hit %llu (same data %llu) stale %llu, self %llu, surfaces %d, compare bad %llu/%llu, hd textures %llu (loaded %llu), dumped %llu",
             (unsigned long long)(st_draws - l_draws), (unsigned long long)(st_batches - l_batches), (unsigned long long)(st_refresh_cells - l_refresh),
             (unsigned long long)(st_gpu_copy_cells - l_gcopy), (unsigned long long)(st_skip_cells - l_skip),
             (unsigned long long)(st_readback_cells - l_rbc), (unsigned long long)(st_readbacks - l_rb), (unsigned long long)(st_tex_decodes - l_dec),
             (unsigned long long)(st_tex_hits - l_hits), (unsigned long long)(st_tex_rehash - l_rehash), (unsigned long long)(st_stale_texels - l_stale), (unsigned long long)(st_self - l_self),
             (int)std::count_if(g_surf.begin(), g_surf.end(), [](Surface* s) { return s != nullptr; }), (unsigned long long)g_cmp_bad_frames,
             (unsigned long long)g_cmp_frames, (unsigned long long)(st_tex_replaced - l_rep), (unsigned long long)(st_rep_created - l_created),
             (unsigned long long)(st_tex_dumped - l_dump));
    {
        static u64 l_why[16];
        u64 w[16];
        for (int i = 0; i < 16; i++) { w[i] = st_why[i] - l_why[i]; l_why[i] = st_why[i]; }
        u64 ondraw = w[0] + w[1] + w[2];
        for (int i = 3; i < 14; i++) ondraw += 0;
        char t[400];
        snprintf(t, sizeof t, " | breaks: all %llu self %llu hud %llu joined %llu clut %llu; fields frame %llu z %llu test %llu blend %llu tex %llu texmode %llu clamp %llu filter %llu misc %llu scissor %llu dither %llu",
                 (unsigned long long)w[15], (unsigned long long)w[0], (unsigned long long)w[1], (unsigned long long)w[2], (unsigned long long)w[14],
                 (unsigned long long)w[3], (unsigned long long)w[4], (unsigned long long)w[5], (unsigned long long)w[6], (unsigned long long)w[7],
                 (unsigned long long)w[8], (unsigned long long)w[9], (unsigned long long)w[10], (unsigned long long)w[11], (unsigned long long)w[12],
                 (unsigned long long)w[13]);
        strncat(b, t, sizeof(b) - strlen(b) - 1);
    }
    l_rep = st_tex_replaced;
    l_created = st_rep_created;
    l_dump = st_tex_dumped;
    l_gcopy = st_gpu_copy_cells;
    l_skip = st_skip_cells;
    l_rehash = st_tex_rehash;
    l_draws = st_draws; l_batches = st_batches; l_refresh = st_refresh_cells; l_rbc = st_readback_cells; l_rb = st_readbacks;
    l_dec = st_tex_decodes; l_hits = st_tex_hits; l_stale = st_stale_texels; l_self = st_self;
    return b;
}

// Savestates (renderer thread, in queue order): saving brings the shadow copy fully up to date and
// copies it out; loading replaces it, so every surface and cached texture refreshes from it.
void state_vram(u8* vram, u32* clut, bool load) {
    flush();
    if (load) mhq_reset(); // GR3_MENU_HQ_V02
    if (!load) {
        std::vector<u32> stale;
        for (u32 b = 0; b < 16384; b++)
            if (!g_shadow_ok[b]) stale.push_back(b);
        g_why = "savestate";
        make_shadow_current(stale);
        memcpy(vram, shadow, 4u << 20);
        memcpy(clut, g_clut, sizeof(g_clut));
        return;
    }
    memcpy(shadow, vram, 4u << 20);
    for (u32 b = 0; b < 16384; b++) mark_cpu_written(b);
    memcpy(g_clut, clut, sizeof(g_clut));
    ctx->UpdateSubresource(g_clut_buf, 0, nullptr, g_clut, 0, 0);
    g_clut_valid = true;
    g_clut_version++;
}

}  // namespace gpu
}  // namespace gs
// GR3_VALIDATED_FIXES_CLEANUP_V01
