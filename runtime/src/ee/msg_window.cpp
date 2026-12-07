// Larger message windows (option big_text, widescreen only): the field's conversation windows are
// drawn by two objects of the game's 2D scene graph:
// - FIELD_SCENARIO_WINDOW (render method 0x2A11F0) owns the frame: a node (this+84) whose inner object
//   (+32) carries a uniform scale (+36, set by 0x1A65D0) and the window centre (+112, 512x448 screen
//   space). Children placed relative to the frame (the text origin, the "more" arrow) follow it.
// - FIELD_SCENARIO_MESSAGE_ANALYZE (render method 0x2A0400) adds each typed character to a glyph
//   list as a quad around (x + 8, 20 * line + 1) of 16 x 16 (0x278ED0 -> 0x27A270, also for the glow
//   copy); glyph quads ignore the node scale, so they are scaled where 0x27A270 builds them.
// The window is scaled around its centre and moved back inside the visible area if it would leave it.
#include "../common.h"
#include "../memory.h"
#include "../platform/platform.h"
#include "ee_recomp.h"
#include <cstring>
#include <cstdio> // GR3_MT18_INCLUDE
// GR3_TUTORIAL_MASK_FIX_V05_INCLUDES_BEGIN
#include <cmath>
#include "../gs/gs_state.h"
// GR3_TUTORIAL_MASK_FIX_V05_INCLUDES_END
#include <cmath>

extern "C" void field_002A11F0(EEContext* c);
extern "C" void field_002A0400(EEContext* c);
extern "C" void field_0027A270(EEContext* c);
extern "C" void ee_001A65D0(EEContext* c);

static bool gr3_dl_valid(u32 a, u32 n) { return a >= 0x10000u && a <= 0x2000000u - n; }
static u32 gr3_dl_read(u32 a) { u32 v = 0; if (mem::ram && gr3_dl_valid(a,4)) memcpy(&v,mem::ram+a,4); return v; }

// GR3_DIALOGUE_WAIT_FIX_V04_BEGIN
// The scenario delay timer at secondary+0x460, observed at 001DB1EC.
// Preserve all other stores, modes and values. The existing timer fix gate
// enables this only when the game requests 30 fps but is forced to 60.
extern "C" u32 gr3_dialogue_wait_adjust(u32 addr, u32 value) {
    if (!mem::ram) return value;
    if (addr>=0x2000000u && (addr<0x20000000u || addr>=0x40000000u)) return value;
    const u32 a=addr&0x1fffffffu;
    const u32 s=gr3_dl_read(0x219520)&0x1fffffffu;
    if (!gr3_dl_valid(s,0x464) || a!=s+0x460 || (a&3)) return value;
    const u32 old=gr3_dl_read(a);
    float before, proposed;
    memcpy(&before,&old,4); memcpy(&proposed,&value,4);
    // Only positive, finite, ordinary unit countdowns. A final clamped
    // half-step may be shorter; it is already correct and is left alone.
    if (!(before>0.0f && before<=6000.0f && proposed>=-1.0005f && proposed<before)) return value;
    const float delta=before-proposed;
    if (!(delta>0.0f && delta<=1.0005f)) return value;
    float after=proposed;
    if (gr3_dialogue_timer_fix_active() && delta>=0.9995f) {
        after=before-0.5f;
        if (after<0.0f) after=0.0f;
        memcpy(&value,&after,4);
    }
    return value;
}
// GR3_DIALOGUE_WAIT_FIX_V04_END

static float g_glyph_scale = 1.0f;  // while the message text adds glyphs

static inline float rdf(u32 a) { float f; u32 v = mem::rd32(a); memcpy(&f, &v, 4); return f; }
static inline void wrf(u32 a, float f) { u32 v; memcpy(&v, &f, 4); mem::wr32(a, v); }

extern "C" void hook_msg_window(EEContext* c) {
    u32 self = c->r[4].uw[0];
    field_002A11F0(c);
    u32 node = mem::rd32(self + 84);
    u32 inner = node ? mem::rd32(node + 32) : 0;
    if (!inner || inner >= 0x2000000) return;
    float k = platform::text_scale();
    if (rdf(inner + 36) != k) {
        u64 a0 = c->r[4].ud[0];
        u32 f12 = c->fpr[12].u;
        c->r[4].ud[0] = inner;
        c->fpr[12].f = k;
        ee_001A65D0(c);  // scale (rebuilds the node matrix)
        c->r[4].ud[0] = a0;
        c->fpr[12].u = f12;
    }
    // GR3_DIALOGUE_BOUNDS_FIX_V03: normal-sized field dialogue windows.
    // The width at W+12 is the text width, not the complete decorated frame.
    // DB02 observed an extra 70 native pixels on the portrait side and
    // 29 on the opposite side. Reserve 74/32, with a 4-pixel edge margin.
    if (k == 1.0f) {
        const auto& cfg = platform::config();
        if (!cfg.widescreen_hack || cfg.renderer != 1) return;
        if (self < 0x10000 || self > 0x2000000 - 112 ||
            inner < 0x10000 || inner > 0x2000000 - 120) return;
        u32 W = mem::rd32(0x219510);
        if (W < 0x10000 || W > 0x2000000 - 16) return;
        int w = (s16)mem::rd16(W + 12), h = (s16)mem::rd16(W + 14);
        unsigned side = mem::rd16(self + 52);
        float cx = rdf(inner + 112), cy = rdf(inner + 116);
        if (w <= 0 || w > 512 || h <= 0 || h > 448 || side > 1 ||
            !(cy >= 4.0f && cy <= 444.0f) || !(cx >= -512.0f && cx <= 1024.0f)) return;
        float left = w * 0.5f + (side == 0 ? 74.0f : 32.0f);
        float right = w * 0.5f + (side == 1 ? 74.0f : 32.0f);
        float lo = 4.0f + left, hi = 508.0f - right;
        if (lo > hi) return; // Cannot fit by translation alone.
        float nx = cx < lo ? lo : cx > hi ? hi : cx;
        if (nx != cx) {
            wrf(inner + 112, nx);
            u64 a0 = c->r[4].ud[0];
            u32 f12 = c->fpr[12].u;
            c->r[4].ud[0] = inner;
            c->fpr[12].f = k;
            ee_001A65D0(c);
            c->r[4].ud[0] = a0;
            c->fpr[12].u = f12;
        }
        return;
    }
    // keep the enlarged window inside the visible area: the frame spans the window size (message
    // object 0x219510: +12 width, +14 height) around the centre, plus room for the name plate
    u32 W = mem::rd32(0x219510);
    if (!W || W >= 0x2000000) return;
    float hw = (s16)mem::rd16(W + 12) * k * 0.5f + 12.0f, hh = (s16)mem::rd16(W + 14) * k * 0.5f + 20.0f;
    // widescreen with 4:3 menus: 2D x is narrowed to 3/4 around the centre, so the visible range is wider
    const platform::Config& cfg = platform::config();
    float x0 = 4.0f, x1 = 508.0f;
    if (cfg.widescreen_hack && cfg.hud_fix) {
        float hf = platform::hud_factor();
        x0 = 256.0f - 256.0f / hf + 4.0f;
        x1 = 256.0f + 256.0f / hf - 4.0f;
    }
    float cx = rdf(inner + 112), cy = rdf(inner + 116), nx = cx, ny = cy;
    if (nx - hw < x0) nx = x0 + hw;
    if (nx + hw > x1) nx = x1 - hw;
    if (ny - hh < 4.0f) ny = 4.0f + hh;
    if (ny + hh > 444.0f) ny = 444.0f - hh;
    if (nx != cx || ny != cy) {
        wrf(inner + 112, nx);
        wrf(inner + 116, ny);
        u64 a0 = c->r[4].ud[0];
        u32 f12 = c->fpr[12].u;
        c->r[4].ud[0] = inner;
        c->fpr[12].f = k;
        ee_001A65D0(c);  // the matrix takes the position from +112
        c->r[4].ud[0] = a0;
        c->fpr[12].u = f12;
    }
}

extern "C" void hook_msg_text(EEContext* c) {
    g_glyph_scale = platform::text_scale();
    field_002A0400(c);
    g_glyph_scale = 1.0f;
}

// glyph quad: centre a1 (x, y, z floats), size f12 x f13
extern "C" void hook_glyph_quad(EEContext* c) {
    float k = g_glyph_scale;
    if (k == 1.0f) {
        field_0027A270(c);
        return;
    }
    u32 p = c->r[5].uw[0];
    float x = rdf(p), y = rdf(p + 4);
    wrf(p, x * k);
    wrf(p + 4, y * k);
    c->fpr[12].f *= k;
    c->fpr[13].f *= k;
    field_0027A270(c);
    wrf(p, x);  // the caller places the glow copy from the same centre
    wrf(p + 4, y);
}

// ---------------------------------------------------------------------------------------------
// Battle conversation window (battle module, draw method 0x32B900): object +32 -> message state S;
// S+40/+44 = top-left of the box (512x448), S+676 = the main module's text box (content size +212,
// +216, 6 px border around it, name plate above). It draws in immediate mode: all its primitives go
// out through 0x166780 (type, vertex count, vertices of 24 bytes: float x, y, z, colour, float u, v),
// so they are scaled there around the box corner nearest to the screen edges - only from the text box
// draw (0x19DC90) on: the tutorial's dimming mask with its spotlight is drawn before it.
extern "C" void battle_0032B900(EEContext* c);
extern "C" void ee_00166780(EEContext* c);
extern "C" void ee_0019DC90(EEContext* c);
static bool g_bm_pending = false;  // inside the battle message draw, before its text box
static bool g_bm_on = false;       // from the text box on (its last glyphs go out in the final flush)
static float g_bm_k = 1.0f, g_bm_ax = 0, g_bm_ay = 0;
static float g_bm_x0, g_bm_y0, g_bm_x1, g_bm_y1;  // the box with its name plate (unscaled)

// GR3_TUTORIAL_MASK_FIX_V05_EE_BEGIN
// Only the five measured call sites in the battle message renderer are tagged.
static bool bs5_scope = false;
struct BS05Saved {
    u32 p = 0, color[6]{}, x[6]{};
};
static BS05Saved bs5_tag(EEContext* c) {
    BS05Saved save{};
    const auto& cfg = platform::config();
    if (!bs5_scope || !cfg.widescreen_hack || !cfg.hud_fix ||
        cfg.renderer != 1 || gs::raster_sw_active() || platform::hud_factor() >= 0.99999f) return save;
    const u32 ra = c->r[31].uw[0], p = c->r[6].uw[0];
    int kind = ra == 0x0032bb7c || ra == 0x0032bbac ? 1 :
               ra == 0x0032bbe0 ? 2 : ra == 0x0032bc08 ? 3 :
               ra == 0x0032bc80 ? 4 : 0;
    if (!kind || c->r[4].uw[0] != 3 || c->r[5].uw[0] != 6 ||
        !p || p > 0x2000000u - 144u) return save;
    static constexpr int side[6] = {0,1,0,0,1,1};
    static constexpr int vv[6] = {0,0,1,1,0,1};
    const u32 color = mem::rd32(p+12);
    if ((color & 0xFFFFFFu) != 0) return save;
    const float x0 = rdf(p), x1 = rdf(p+24);
    for (int i=0;i<6;++i) {
        const u32 a = p+24*i;
        const float x = rdf(a), y = rdf(a+4);
        if (!std::isfinite(x) || !std::isfinite(y) || std::fabs(x)>2048.f ||
            std::fabs(y)>2048.f || rdf(a+8)!=0.f || mem::rd32(a+12)!=color ||
            std::fabs(x-(side[i]?x1:x0))>0.001f ||
            rdf(a+16)!=(kind==4 ? (float)side[i] : 0.f) ||
            rdf(a+20)!=(kind==4 ? (float)vv[i] : 0.f)) return BS05Saved{};
        if ((kind==1 && x!=(side[i]?512.f:0.f)) ||
            (kind==2 && !side[i] && x!=0.f) ||
            (kind==3 && side[i] && x!=512.f)) return BS05Saved{};
    }
    save.p = p;
    for (int i=0;i<6;++i) {
        const u32 a=p+24*i;
        save.color[i]=mem::rd32(a+12); save.x[i]=mem::rd32(a);
        // Temporary RGB transport tag. The GPU removes it BEFORE shading.
        // Each side vertex records whether it is the outer or inner edge.
        unsigned role = kind==1 ? 1 : kind==2 ? (side[i]?3:2) :
                        kind==3 ? (side[i]?5:4) : 6;
        mem::wr32(a+12,(color&0xFF000000u) | ((0x60u+role)<<16) | 0x005337u);
        // A degenerate side tile needs a nonzero submitted width so it reaches the GS.
        if (x0==x1 && kind==2 && role==2) wrf(a,-1.f);
        if (x0==x1 && kind==3 && role==5) wrf(a,513.f);
    }
    return save;
}
static void bs5_restore(const BS05Saved& save) {
    if (!save.p) return;
    for (int i=0;i<6;++i) {
        mem::wr32(save.p+24*i+12,save.color[i]);
        mem::wr32(save.p+24*i,save.x[i]);
    }
}
// GR3_TUTORIAL_MASK_FIX_V05_EE_END
extern "C" void hook_battle_msg_draw(EEContext* c) {
// GR3_TUTORIAL_MASK_FIX_V05_BEGIN_BEGIN
    bs5_scope=true;
// GR3_TUTORIAL_MASK_FIX_V05_BEGIN_END
    float k = platform::text_scale();
    u32 S = mem::rd32(c->r[4].uw[0] + 32);
    if (k != 1.0f && S && S < 0x2000000 - 1024) {
        float x0 = rdf(S + 40), y0 = rdf(S + 44);
        float x1 = x0 + rdf(S + 676 + 212) + 12.0f, y1 = y0 + rdf(S + 676 + 216) + 12.0f;
        if (x1 > x0 && y1 > y0 && x1 - x0 < 1024 && y1 - y0 < 1024) {
            g_bm_k = k;
            g_bm_ax = (x0 + x1) * 0.5f < 256.0f ? x0 : x1;
            g_bm_ay = (y0 + y1) * 0.5f > 224.0f ? y1 : y0;
            g_bm_x0 = x0 - 12.0f;
            g_bm_y0 = y0 - 40.0f;
            g_bm_x1 = x1 + 12.0f;
            g_bm_y1 = y1 + 12.0f;
            g_bm_pending = true;
        }
    }
    battle_0032B900(c);
// GR3_TUTORIAL_MASK_FIX_V05_END_BEGIN
    bs5_scope=false;
// GR3_TUTORIAL_MASK_FIX_V05_END_END
    g_bm_pending = g_bm_on = false;
}

// the main module's text box draw: in the battle message (after its dimming mask) scaling starts here
extern "C" void hook_textbox_draw(EEContext* c) {
// GR3_TUTORIAL_MASK_FIX_V05_TEXT_BEGIN
    bs5_scope=false;
// GR3_TUTORIAL_MASK_FIX_V05_TEXT_END
    if (g_bm_pending) g_bm_on = true;
    ee_0019DC90(c);
}

// GR3_MT18_EE_TRACE_BEGIN
// Read-only: record 24-byte type-4 entries before the original EE submit.
static FILE* mt18_file=nullptr;
static unsigned mt18_frame=0,mt18_rows=0,mt18_lost=0;
static double mt18_start=0;
static char mt18_buffer[1024*1024];
extern "C" void gr3_mt18_tick() {
    if (mt18_file) {
        fprintf(mt18_file,"F\t%u\t%.6f\t%u\t%u\n",mt18_frame,host_time_sec()-mt18_start,mt18_rows,mt18_lost);
        mt18_rows=mt18_lost=0;
        if (++mt18_frame>=360) {
            fclose(mt18_file); mt18_file=nullptr;
            log_write(LOG_KERNEL,"MT18 EE capture done: 360 vblanks");
        }
        return;
    }
    const std::string req=exe_dir()+"/menu_transition_ee_submit.request";
    FILE* f=fopen(req.c_str(),"rb");
    if (!f) return;
    fclose(f);
    if (std::remove(req.c_str())!=0) return;
    mt18_file=fopen((exe_dir()+"/menu_transition_ee_submit.tsv").c_str(),"wb");
    if (!mt18_file) { log_write(LOG_KERNEL,"MT18 cannot open output"); return; }
    setvbuf(mt18_file,mt18_buffer,_IOFBF,sizeof(mt18_buffer));
    mt18_frame=mt18_rows=mt18_lost=0; mt18_start=host_time_sec();
    fprintf(mt18_file,"# MT18 EE type-4 submit before ee_00166780. Source entries: x,y,z (float), three raw words. Scissor is original EE request x,y,w,h.\n");
    fprintf(mt18_file,"# G\tframe\tseconds\tcaller\tptr\tcount\tclip_flag\tclip_x\tclip_y\tclip_w\tclip_h\tentries\n# F\tframe\tseconds\trows\tdropped\n");
    log_write(LOG_KERNEL,"MT18 EE capture armed");
}
static void mt18_submit(EEContext* c) {
    if (!mt18_file) return;
    const u32 caller=c->r[31].uw[0], type=c->r[4].uw[0], n=c->r[5].uw[0], p=c->r[6].uw[0];
    // Known field glyph renderer at 00279A60; 1..4 entries per call.
    if (caller!=0x00279A68u || type!=4 || n<1 || n>4) return;
    if (p<0x70000000u || p>0x70004000u-n*24u || !mem::ee_ptr(p) || !mem::ee_ptr(p+n*24u-1)) return;
    if (mt18_rows>=4000) { ++mt18_lost; return; }
    const u32 sc=0x21771Cu;
    fprintf(mt18_file,"G\t%u\t%.6f\t%08x\t%08x\t%u\t%u\t%d\t%d\t%u\t%u",mt18_frame,host_time_sec()-mt18_start,
        caller,p,n,(unsigned)mem::rd8(sc),(int)(s16)mem::rd16(sc+2),(int)(s16)mem::rd16(sc+4),
        (unsigned)mem::rd16(sc+6),(unsigned)mem::rd16(sc+8));
    for (u32 i=0;i<n;++i) {
        const u32 a=p+i*24u;
        fprintf(mt18_file,"\t%.8g,%.8g,%.8g,%08x,%08x,%08x",(double)rdf(a),(double)rdf(a+4),(double)rdf(a+8),
            (unsigned)mem::rd32(a+12),(unsigned)mem::rd32(a+16),(unsigned)mem::rd32(a+20));
    }
    fputc('\n',mt18_file); ++mt18_rows;
}
// GR3_MT18_EE_TRACE_END
extern "C" void hook_prim_submit(EEContext* c) {
    mt18_submit(c); // GR3_MT18_SUBMIT
    if (g_bm_on) {
        // triangles of the box (centre inside it); the tutorial's dimming tiles around it stay
        u32 n = c->r[5].uw[0], p = c->r[6].uw[0];
        if (n < 65536 && n % 3 == 0 && p && p < 0x2000000 - n * 24)
            for (u32 t = 0; t < n; t += 3, p += 72) {
                float cx = (rdf(p) + rdf(p + 24) + rdf(p + 48)) / 3.0f, cy = (rdf(p + 4) + rdf(p + 28) + rdf(p + 52)) / 3.0f;
                if (cx < g_bm_x0 || cx > g_bm_x1 || cy < g_bm_y0 || cy > g_bm_y1) continue;
                for (u32 q = p; q < p + 72; q += 24) {
                    wrf(q, g_bm_ax + (rdf(q) - g_bm_ax) * g_bm_k);
                    wrf(q + 4, g_bm_ay + (rdf(q + 4) - g_bm_ay) * g_bm_k);
                }
            }
    }
// GR3_TUTORIAL_MASK_FIX_V05_SUBMIT_BEGIN
    const BS05Saved bs5_saved=bs5_tag(c);
// GR3_TUTORIAL_MASK_FIX_V05_SUBMIT_END
    ee_00166780(c);
// GR3_TUTORIAL_MASK_FIX_V05_RESTORE_BEGIN
    bs5_restore(bs5_saved);
// GR3_TUTORIAL_MASK_FIX_V05_RESTORE_END
}
// GR3_DIALOGUE60_CLEAN
// GR3_VALIDATED_FIXES_CLEANUP_V01
