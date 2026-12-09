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
#include <atomic>
#include <cmath>

extern "C" void field_002A11F0(EEContext* c);
extern "C" void field_002A0400(EEContext* c);
extern "C" void field_0027A270(EEContext* c);
extern "C" void ee_001A65D0(EEContext* c);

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
    if (k == 1.0f) return;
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

extern "C" void hook_battle_msg_draw(EEContext* c) {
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
    g_bm_pending = g_bm_on = false;
}

// the main module's text box draw: in the battle message (after its dimming mask) scaling starts here
extern "C" void hook_textbox_draw(EEContext* c) {
    if (g_bm_pending) g_bm_on = true;
    ee_0019DC90(c);
}


#ifdef _WIN32  // PC GPU renderer only (ee_recomp.h has inline stubs for the other builds)
// Character-menu slides use the original 528-pixel travel in 4:3.
// With widescreen HUD correction, add only the visible side margin so that
// the panels leave the actual viewport without changing their proportions.
namespace menu_transition {
constexpr float kPanelStride = 528.0f;
constexpr float kCenter = 256.0f;
constexpr float kTolerance = 0.02f;
constexpr float kFallbackCoefficient = 0.24f;
constexpr unsigned kDurationUpdates = 15; // 250 ms at 60 panel updates/s
constexpr u64 kSubmissionLeaseUs = 100000u;

// The EE updates the panels; the GS may render on a separate thread.
static std::atomic<u64> active_until{0};

static float visible_margin() {
    const auto& cfg = platform::config();
    if (!cfg.widescreen_hack || !cfg.hud_fix || cfg.renderer != 1) return 0.0f;
    const float h = platform::hud_factor();
    if (!std::isfinite(h) || h >= 1.0f || h < 0.25f) return 0.0f;
    return kCenter / h - kCenter;
}

static float from_bits(u32 bits) {
    float x;
    std::memcpy(&x, &bits, sizeof(x));
    return x;
}

struct Slide {
    u32 caller = 0;
    u64 last = 0;
    float start = 0.0f, target = 0.0f, expected = 0.0f;
    unsigned step = 0;
    bool active = false;
};

// A separate slot for each observed panel-update caller. EE thread only.
static float smooth_step(u32 caller, float current, float target, float margin) {
    const float remaining = target - current;
    const float fallback = remaining * kFallbackCoefficient;
    static Slide slides[32]{};
    const u64 now = host_time_us();
    Slide* slot = nullptr;
    Slide* spare = nullptr;
    for (auto& s : slides) {
        if (s.caller == caller) { slot = &s; break; }
        if (!spare && (!s.active || now - s.last > kSubmissionLeaseUs)) spare = &s;
    }
    if (!slot) {
        if (!spare || !caller) return fallback;
        slot = spare;
        *slot = Slide{};
        slot->caller = caller;
    }
    Slide& s = *slot;
    // Reversals, discontinuities and aspect changes fall back to the
    // validated exponential easing rather than forcing an old trajectory.
    if (s.active && (now - s.last > kSubmissionLeaseUs ||
                     std::fabs(s.target - target) > 0.02f ||
                     std::fabs(s.expected - current) > 0.25f)) {
        s.active = false;
        s.last = now;
        return fallback;
    }
    if (!s.active) {
        // Only start a timed slide for full panel travel.
        const float distance = std::fabs(remaining);
        if (distance < kPanelStride * 0.90f ||
            distance > kPanelStride + margin + 32.0f) return fallback;
        s.start = current;
        s.target = target;
        s.expected = current;
        s.step = 0;
        s.active = true;
    }
    s.last = now;
    const float t = float(++s.step) / float(kDurationUpdates);
    const float progress = t * t * (3.0f - 2.0f * t);
    const float desired = s.step >= kDurationUpdates ? s.target :
        s.start + (s.target - s.start) * progress;
    s.expected = desired;
    if (s.step >= kDurationUpdates) s.active = false;
    return desired - current;
}
} // namespace menu_transition

extern "C" int gr3_menu_transition_active() {
    const u64 until = menu_transition::active_until.load(std::memory_order_relaxed);
    return until && host_time_us() < until && menu_transition::visible_margin() > 0.0f;
}

// field_002C9110: adapt the original X interpolation only. The original
// target and the other VU components are left untouched.
extern "C" float gr3_menu_transition_step(u32 caller, u32 target_bits, u32 current_bits,
                                          float delta, float coefficient, float original) {
    const float margin = menu_transition::visible_margin();
    if (margin <= 0.0f) {
        menu_transition::active_until.store(0, std::memory_order_relaxed);
        return original;
    }
    const float target = menu_transition::from_bits(target_bits);
    const float current = menu_transition::from_bits(current_bits);
    // Validate the input against the original game arithmetic.
    if (!std::isfinite(current) || !std::isfinite(target) || !std::isfinite(delta) ||
        !std::isfinite(original) || !std::isfinite(coefficient) || std::fabs(current) > 2048.0f ||
        std::fabs(coefficient - 0.3f) > 0.0001f ||
        std::fabs((target - current) - delta) > 0.05f ||
        std::fabs(delta * coefficient - original) > 0.05f) return original;
    const bool incoming = std::fabs(target) < menu_transition::kTolerance;
    const bool parked = std::fabs(std::fabs(target) - menu_transition::kPanelStride) < menu_transition::kTolerance;
    if (!incoming && !parked) return original;

    const float adapted = parked ? target + std::copysign(margin, target) : target;
    // Only the incoming panel opens the viewport. The lease covers the
    // submission delay and the end of the animation.
    if (incoming && std::fabs(current - target) > 0.5f)
        menu_transition::active_until.store(host_time_us() + menu_transition::kSubmissionLeaseUs, std::memory_order_relaxed);
    return menu_transition::smooth_step(caller, current, adapted, margin);
}

// ee_0013ADD0: preserve only primitives from the shared 2D list submitter
// that can intersect the extended viewport while the transition is active.
extern "C" int gr3_menu_transition_keep_left(u32 caller, float right) {
    return caller == 0x00175AA4u && gr3_menu_transition_active() &&
           std::isfinite(right) && right < 0.0f && right >= -menu_transition::visible_margin();
}

extern "C" int gr3_menu_transition_keep_right(u32 caller, float left) {
    // The original right-side limit (1024) covers normal widescreen ratios.
    return caller == 0x00175AA4u && gr3_menu_transition_active() &&
           std::isfinite(left) && left > 1024.0f && left <= 512.0f + menu_transition::visible_margin();
}

#endif  // _WIN32

extern "C" void hook_prim_submit(EEContext* c) {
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
    ee_00166780(c);
}
