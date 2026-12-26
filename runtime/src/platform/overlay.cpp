// In-game settings menu: drawn with GDI into a bitmap that the presenter blends over the game
// picture (platform.cpp draw_present). Opened with F1 or Back+Start on the controller; the game is
// paused while it is open. Changes apply at once and are saved when the menu closes.
#define UNICODE
#include "platform.h"
#include "coop_input.h"
#include "coop_battle_assignment.h"
#include "coop_turn_indicator.h"
#include "coop_player_names.h"
#include <array>
#include <utility>
#include "../ee/kernel.h"
#include "../savestate.h"
#include <windows.h>
#include <xinput.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

extern "C" int g_ee_patch[8];
namespace kernel {
extern std::atomic<bool> g_pause_req;
extern std::atomic<bool> g_pause_represent;
extern std::atomic<int> g_preview_vblanks;
}

namespace platform {

void set_fullscreen_public(bool on);
void restart_game();
HWND__* main_hwnd();

namespace {

struct Item {
    const wchar_t* label;   // nullptr: section header given in value()
    std::function<std::wstring()> value;
    std::function<void(int dir)> change;   // dir -1/+1 (left/right), 0 = confirm
    bool header = false;
    int group = 0; // Decorative group column, no extra cursor stops.
};

std::vector<Item> g_items;
std::atomic<bool> g_open{false};
int g_sel = 1;
int g_tab = 0;     // shown tab (= section)
int g_first = 0;   // first row shown when the list scrolls
bool g_disc_confirm = false, g_quit_confirm = false;
std::wstring g_note;
std::mutex g_mu;
// Edited only on the F1 window thread under g_mu.
coop_player_names::Draft g_name_draft;
constexpr const wchar_t* g_name_labels[]={L"Spieler 1: Name",L"Spieler 2: Name",L"Spieler 3: Name",L"Spieler 4: Name"};
int player_name_row(const wchar_t* label) {
    if (label) for (int p=0;p<4;++p) if (std::wcscmp(label,g_name_labels[p])==0) return p;
    return -1;
}

std::vector<u32> g_px;
int g_w = 0, g_h = 0, g_target_h = 0;
std::atomic<int> g_target_w{0};  // the window width (the menu may not be wider)
u64 g_version = 1, g_drawn = 0;

// Use the same seats as gameplay, including reserved ones.
// Only the polling thread writes the packed snapshot. One byte per player.
std::atomic<unsigned> g_pad_strip{0};
unsigned g_drawn_strip = 0;
constexpr unsigned pad_online = 8, pad_identify = 16;
unsigned pad_status(const XINPUT_STATE* raw, const bool* present, const int* assigned,
                    int players, unsigned long long now) {
    static unsigned long long until[coop::source_count]{};
    unsigned result = 0;
    for (int id=0; id<coop::source_count; ++id) {
        if (!present[id]) until[id]=0;
        else if (raw[id].Gamepad.bRightTrigger > 80) until[id]=now+1100;
    }
    for (int seat=0; seat<players && seat<coop::max_players; ++seat) {
        int id=assigned[seat];
        if (id<0 || id>=coop::source_count) continue;
        unsigned state=unsigned(id+1);
        if (present[id]) {
            state |= pad_online;
            if (now<until[id]) state |= pad_identify;
        }
        result |= state << (8*seat);
    }
    return result;
}

void tab_range(int t, int* first, int* end);
int tab_of(int sel);

std::wstring onoff(bool b) { return b ? L"An" : L"Aus"; }

// size factor of the port's panels for a picture height (base: the height at which they have their
// design size). The Steam Deck's small screen gets them about a third larger.
double ui_scale(int target_h, double base) {
    double s = target_h / base;
    if (is_steam_deck()) s *= 1.35;
    return s < 0.6 ? 0.6 : s;
}
int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

void build_items() {
    Config& c = config();
    auto toggle = [](bool& b, std::function<void()> after = nullptr) {
        return [&b, after](int) { b = !b; if (after) after(); };
    };
    // options that change how the scene is drawn: the paused game runs a few frames (without
    // input) so the picture behind the menu shows the change at once
    auto drawn = [toggle](bool& b, std::function<void()> after = nullptr) {
        return toggle(b, [after] {
            if (after) after();
            kernel::g_preview_vblanks = 8;
        });
    };
    auto pct = [](int& v, int step) {
        return [&v, step](int dir) { v = clampi(v + (dir ? dir : 1) * step, 0, 100); };
    };
    g_items.clear();
    g_items.push_back({nullptr, [] { return std::wstring(L"Savestates"); }, nullptr, true});
    g_items.push_back({L"Slot", [&c] {
                           std::string when;
                           std::wstring v = ss::slot_label(c.state_slot);
                           if (ss::slot_exists(c.state_slot, &when)) v += L"  (" + std::wstring(when.begin(), when.end()) + L")";
                           else v += tr(L"  (leer)");
                           return v;
                       },
                       // 0 = Auto (written after map changes), 1..9
                       [&c](int dir) { c.state_slot = (c.state_slot + (dir < 0 ? 9 : 1)) % 10; }});
    g_items.push_back({L"Savestate speichern (F5, Back+R1)", [] { return std::wstring(L"speichern"); }, [&c](int dir) {
                           if (dir != 0) return;
                           overlay_set_open(false);
                           ss::request_save(c.state_slot);
                       }});
    g_items.push_back({L"Savestate laden (F9, Back+L1)", [] { return std::wstring(L"laden"); }, [&c](int dir) {
                           if (dir != 0) return;
                           overlay_set_open(false);
                           ss::request_load(c.state_slot);
                       }});
    g_items.push_back({L"Nach Kartenwechsel automatisch (Slot Auto)", [&c] { return onoff(c.autosave_state); }, toggle(c.autosave_state)});
    g_items.push_back({nullptr, [] { return std::wstring(L"Bild"); }, nullptr, true});
    g_items.push_back({L"Vollbild", [&c] { return onoff(c.fullscreen); },
                       toggle(c.fullscreen, [&c] { set_fullscreen_public(c.fullscreen); })});
    g_items.push_back({L"Seitenverhältnis", [&c] {
                           static const wchar_t* N[5] = {L"4:3", L"16:9", L"Fenster füllen", L"16:10 (Steam Deck)", L"Bildschirm (Ultrawide)"};
                           return std::wstring(N[clampi(c.aspect, 0, 4)]);
                       },
                       [&c](int dir) {
                           c.aspect = (c.aspect + (dir < 0 ? 4 : 1)) % 5;
                           apply_patches();
                           kernel::g_preview_vblanks = 8;
                       }});
    g_items.push_back({L"Widescreen", [&c] { return onoff(c.widescreen_hack); },
                       drawn(c.widescreen_hack, [] { apply_patches(); })});
    g_items.push_back({L"Menüs/Texte im 4:3-Format", [&c] { return onoff(c.hud_fix); }, drawn(c.hud_fix)});
    g_items.push_back({L"Interne Auflösung (ab Neustart)", [&c] {
                           return c.internal_scale ? std::to_wstring(c.internal_scale) + L"x" : std::wstring(tr(L"Automatisch"));
                       },
                       [&c](int dir) { c.internal_scale = (c.internal_scale + (dir < 0 ? 8 : 1)) % 9; }});
    g_items.push_back({L"Bildfilter", [&c] {
                           static const wchar_t* N[3] = {L"Pixel", L"Weich", L"Scharf-weich"};
                           return std::wstring(N[clampi(c.filter, 0, 2)]);
                       },
                       [&c](int dir) { c.filter = (c.filter + (dir < 0 ? 2 : 1)) % 3; }});
    g_items.push_back({L"Nachschärfen", [&c] { return c.sharpen ? std::to_wstring(c.sharpen) : std::wstring(L"Aus"); },
                       [&c](int dir) { c.sharpen = clampi(c.sharpen + (dir ? dir : 1) * 10, 0, 100); }});
    g_items.push_back({L"HD-Texturen", [&c] { return onoff(c.hd_textures); }, drawn(c.hd_textures)});
    g_items.push_back({L"Scharfe Schrift", [&c] { return onoff(c.sharp_text); }, drawn(c.sharp_text)});
    g_items.push_back({L"Kinobalken entfernen (experimentell)", [&c] { return onoff(c.remove_letterbox); },
                       drawn(c.remove_letterbox, [&c] { g_ee_patch[1] = g_ee_patch[2] = c.remove_letterbox; })});
    g_items.push_back({L"60 fps (experimentell)", [&c] { return onoff(c.fps60); },
                       toggle(c.fps60, [&c] { kernel::g_force60 = c.fps60; })});
    g_items.push_back({L"60 fps auch in Kämpfen (experimentell)", [&c] { return onoff(c.fps60_battle); }, toggle(c.fps60_battle)});
    g_items.push_back({L"VSync", [&c] { return onoff(c.vsync); }, toggle(c.vsync)});
    g_items.push_back({L"Bildrate anzeigen", [&c] { return onoff(c.show_fps); }, toggle(c.show_fps)});
    g_items.push_back({nullptr, [] { return std::wstring(L"Spielablauf"); }, nullptr, true});
    g_items.push_back({L"Zwischensequenzen mit START überspringen", [&c] { return onoff(c.cutscene_skip); }, toggle(c.cutscene_skip)});
    g_items.push_back({L"Filme mit START überspringen", [&c] { return onoff(c.movie_skip); },
                       toggle(c.movie_skip, [&c] { g_ee_patch[3] = c.movie_skip; })});
    g_items.push_back({L"Kämpfe bei Gegnerkontakt", [&c] { return onoff(c.contact_battles); }, toggle(c.contact_battles)});
    g_items.push_back({L"EXP aus Kämpfen", [&c] { return L"x" + std::to_wstring(c.exp_mult); },
                       [&c](int dir) { c.exp_mult = (c.exp_mult - 1 + (dir < 0 ? 3 : 1)) % 4 + 1; }});
    g_items.push_back({L"Gold aus Kämpfen", [&c] { return L"x" + std::to_wstring(c.gold_mult); },
                       [&c](int dir) { c.gold_mult = (c.gold_mult - 1 + (dir < 0 ? 3 : 1)) % 4 + 1; }});
    g_items.push_back({nullptr, [] { return std::wstring(L"Sprache und Text"); }, nullptr, true});
    g_items.push_back({L"Sprache (Language)", [&c] { return language_name(c.language); }, [&c](int dir) {
                           std::vector<std::string> l = languages();
                           size_t i = 0;
                           while (i < l.size() && l[i] != c.language) i++;
                           if (i == l.size()) i = 0;
                           c.language = l[(i + (dir < 0 ? l.size() - 1 : 1)) % l.size()];
                           g_note = L"Die Spieltexte wechseln beim nächsten Start.";
                       }});
    g_items.push_back({L"Untertitel in Zwischensequenzen", [&c] { return onoff(c.subtitles); }, toggle(c.subtitles)});
    g_items.push_back({L"Untertitelgröße", [&c] { return std::to_wstring(clampi(c.subtitle_size, 70, 150)) + L" %"; },
                       [&c](int dir) { c.subtitle_size = clampi(c.subtitle_size, 70, 150) + (dir < 0 ? -10 : 10); if (c.subtitle_size > 150) c.subtitle_size = 70; if (c.subtitle_size < 70) c.subtitle_size = 150; }});
    g_items.push_back({L"Undub: japanische Stimmen (ab Neustart)", [&c] { return onoff(c.jp_voices); }, toggle(c.jp_voices)});
    g_items.push_back({L"Große Dialogfenster", [&c] {
                           bool wanted = c.big_text == 1 || (c.big_text < 0 && is_steam_deck());
                           if (wanted && !c.widescreen_hack) return std::wstring(L"braucht Widescreen");
                           if (c.big_text >= 0) return onoff(c.big_text == 1);
                           return std::wstring(wanted ? L"Auto (an: Steam Deck)" : L"Auto (aus)");
                       },
                       [&c](int dir) {
                           // automatic -> on -> off
                           static const int ORDER[3] = {-1, 1, 0};
                           int i = c.big_text < 0 ? 0 : (c.big_text ? 1 : 2);
                           c.big_text = ORDER[(i + (dir < 0 ? 2 : 1)) % 3];
                           kernel::g_preview_vblanks = 8;
                       }});
    g_items.push_back({nullptr, [] { return std::wstring(L"Audio"); }, nullptr, true});
    g_items.push_back({L"Lautstärke gesamt", [&c] { return std::to_wstring(c.volume) + L" %"; }, pct(c.volume, 5)});
    g_items.push_back({L"Musik", [&c] { return std::to_wstring(c.vol_music) + L" %"; }, pct(c.vol_music, 5)});
    g_items.push_back({L"Sprache", [&c] { return std::to_wstring(c.vol_voice) + L" %"; }, pct(c.vol_voice, 5)});
    g_items.push_back({L"Effekte", [&c] { return std::to_wstring(c.vol_sfx) + L" %"; }, pct(c.vol_sfx, 5)});
    g_items.push_back({L"Videos", [&c] { return std::to_wstring(c.vol_movie) + L" %"; }, pct(c.vol_movie, 5)});
    g_items.push_back({nullptr, [] { return std::wstring(L"Steuerung"); }, nullptr, true});
    g_items.push_back({L"Kamera-Drehtempo", [&c] { return std::to_wstring(clampi(c.cam_speed, 100, 300)) + L" %"; },
                       [&c](int dir) { c.cam_speed = clampi(c.cam_speed, 100, 300) + (dir < 0 ? -25 : 25); if (c.cam_speed > 300) c.cam_speed = 100; if (c.cam_speed < 100) c.cam_speed = 300; }});
    g_items.push_back({L"Kamera umkehren (rechter Stick links/rechts)", [&c] { return onoff(c.camera_invert_x); }, toggle(c.camera_invert_x)});
    g_items.push_back({L"Vibration", [&c] { return onoff(c.vibration); }, toggle(c.vibration, [] { set_vibration(0, 0); })});
    g_items.push_back({L"Tasten-/Controllerbelegung …", [] { return std::wstring(L"öffnen"); }, [](int dir) {
                           if (dir != 0) return;
                           overlay_set_open(false);
                           open_settings(main_hwnd());
                       }});
    g_items.push_back({nullptr, [] { return std::wstring(L"Mehrspieler"); }, nullptr, true});
    size_t group_start = g_items.size();
    auto finish_group = [&](int id) {
        while (group_start < g_items.size()) g_items[group_start++].group = id;
    };
    g_items.push_back({L"Lokaler Koop", [] { return onoff(coop_enabled(coop_mode())); },
                       [](int) { const auto m = coop_mode(); set_coop_mode(!coop_enabled(m), coop_players(m)); }});
    // Only the switch stays selectable when co-op is off.
    finish_group(1);
    if (coop_enabled(coop_mode())) {
        g_items.push_back({L"Spieleranzahl", [] { return std::to_wstring(coop_players(coop_mode())); },
                           [](int dir) { const auto m = coop_mode(); int n = coop_players(m) + (dir < 0 ? -1 : 1);
                                         set_coop_mode(coop_enabled(m), n < 2 ? 4 : n > 4 ? 2 : n); }});
        // F1 navigation is unchanged; only game pad routing is filtered.
        g_items.push_back({L"Erkundung", [] { return std::wstring(coop_tr(coop_host_only() ? L"Nur Gastgeber" : L"Alle Spieler")); },
                           [](int) { set_coop_host_only(!coop_host_only()); }});
        finish_group(1);
        // Names follow configured seats, including offline players.
        const int configured_players = coop_players(coop_mode());
        for (int p=0; p<configured_players; ++p) {
            g_items.push_back({g_name_labels[p],[p] {
                if (g_name_draft.seat==p)
                    return L"["+g_name_draft.text+(g_name_draft.all?L"]":L"|]");
                auto name=coop_player_name(p);
                return name.empty()?std::wstring(coop_tr(L"Standardname")):name;
            },[](int) { /* Enter handled by overlay_handle_key, arrows do nothing. */ }});
        }
        finish_group(2);
        // Known characters can be configured outside battle.
        // During battle the observer provides the actual roster, including unknown tags.
        for (const auto& character : coop_battle_assignment::characters) {
            const unsigned tag=character.tag;
            g_items.push_back({character.label, [tag] {
                const int owner=coop_battle_owner(tag);
                std::wstring result=coop_player_label(owner-1);
                const auto party=coop_battle_party();
                if (party && coop_battle_assignment::in_party(party,tag)) result+=L" *";
                return result;
            }, [tag](int dir) {
                const int choices = coop_players(coop_mode()) + 1; // 0 = shared
                const int step = dir < 0 ? choices-1 : 1;
                set_coop_battle_owner(tag, (coop_battle_owner(tag)+step)%choices);
            }});
        }
        const auto party=coop_battle_party();
        for (unsigned i=0; i<4; ++i) {
            const unsigned tag=coop_battle_assignment::party_tag(party,i);
            if (!tag || coop_battle_assignment::index(tag)>=0) continue;
            g_items.push_back({L"Kampf: Unbekannt", [tag] {
                wchar_t code[16]; std::swprintf(code,16,L"%04X",tag);
                return std::wstring(coop_tr(L"Alle Spieler"))+L" ("+code+L")";
            }, nullptr});
        }
        finish_group(3);
        g_items.push_back({L"Zuganzeige", [] { return onoff(coop_turn_indicator_enabled()); },
                           [](int) { set_coop_turn_indicator(!coop_turn_indicator_enabled()); }});
        g_items.push_back({L"Zugvibration", [] { return onoff(coop_turn_vibration()); },
                           [](int) { set_coop_turn_vibration(!coop_turn_vibration()); }});
        g_items.push_back({L"Vibrationsstärke", [] { return std::to_wstring(coop_turn_strength())+L" %"; },
                           [](int dir) { int n=coop_turn_strength()+(dir<0?-10:10); set_coop_turn_strength(n<10?100:n>100?10:n); }});
        g_items.push_back({L"Vibrationsdauer", [] { return std::to_wstring(coop_turn_duration())+coop_tr(L" ms"); },
                           [](int dir) { static constexpr int values[]={100,200,300,500}; int i=0;
                               for (;i<3 && values[i]!=coop_turn_duration();++i) {}
                               set_coop_turn_duration(values[(i+(dir<0?3:1))%4]); }});
        finish_group(4);
    }
    g_items.push_back({nullptr, [] { return std::wstring(L"System"); }, nullptr, true});
    g_items.push_back({L"Beim Start nach Updates suchen", [&c] { return onoff(c.update_check == 1); },
                       [&c](int) { c.update_check = c.update_check == 1 ? 0 : 1; }});
    g_items.push_back({L"PS2-Spielstand importieren …", [] { return std::wstring(L"öffnen"); }, [](int dir) {
                           if (dir != 0) return;
                           std::wstring m = import_ps2_save_dialog(main_hwnd());
                           std::lock_guard<std::mutex> lk(g_mu);
                           if (!m.empty()) g_note = m;
                           g_version++;
                       }});
    g_items.push_back({L"Größe dieses Menüs", [&c] { return std::to_wstring(clampi(c.menu_size, 100, 200)) + L" %"; },
                       [&c](int dir) { c.menu_size = clampi(c.menu_size, 100, 200) + (dir < 0 ? -25 : 25); if (c.menu_size > 200) c.menu_size = 100; if (c.menu_size < 100) c.menu_size = 200; }});
    g_items.push_back({L"Disc wechseln (Neustart)", [&c] {
                           if (g_disc_confirm) return std::wstring(L"Nochmal bestätigen!");
                           return std::wstring(c.disc == 2 ? L"Disc 2 → Disc 1" : L"Disc 1 → Disc 2");
                       },
                       [&c](int dir) {
                           if (dir != 0) return;
                           if (!g_disc_confirm) { g_disc_confirm = true; g_note = L"Nicht gespeicherter Fortschritt geht verloren."; return; }
                           c.disc = c.disc == 2 ? 1 : 2;
                           save_config();
                           restart_game();
                       }});
    g_items.push_back({L"Zurück zum Spiel", [] { return std::wstring(); }, [](int dir) {
                           if (dir == 0) overlay_set_open(false);
                       }});
    g_items.push_back({L"Spiel beenden", [] {
                           return std::wstring(g_quit_confirm ? L"Nochmal bestätigen!" : L"beenden");
                       },
                       [](int dir) {
                           if (dir != 0) return;
                           if (!g_quit_confirm) { g_quit_confirm = true; g_note = L"Nicht gespeicherter Fortschritt geht verloren."; return; }
                           save_config();
                           // the same way out as closing the window
                           PostMessageW((HWND)main_hwnd(), WM_CLOSE, 0, 0);
                       }});
}

// one line of help per item, shown under the list
const wchar_t* item_help(const wchar_t* label) {
    if (player_name_row(label)>=0) return L"Enter/Kreuz: Namen bearbeiten. Tastatur: bis zu 16 Zeichen. Leerer Name = Standard.";
    if (label) {
        for (const auto& c : coop_battle_assignment::characters)
            if (std::wcscmp(label,c.label)==0) return L"Kampfzuweisung nach Charakter-ID. * = im aktuellen Kampfteam. Ist der Spieler getrennt, übernimmt der Gastgeber. Alle Spieler = geteilt.";
        if (std::wcscmp(label,L"Kampf: Unbekannt")==0) return L"Unbekannte Charaktere bleiben geteilt.";
    }
    static const wchar_t* const H[][2] = {
        {L"Zuganzeige", L"Zeigt den aktiven Spieler bei der Befehlsauswahl im Kampf an. Unabhängig von der Vibration."},
        {L"Zugvibration", L"Vibriert beim Beginn der Befehlsauswahl. Benötigt aktivierte globale Vibration."},
        {L"Vibrationsstärke", L"Stärke des kurzen Hinweises: 10 bis 100 Prozent."},
        {L"Vibrationsdauer", L"Dauer des Hinweises: 100, 200, 300 oder 500 Millisekunden."},
        {L"Lokaler Koop", L"Experimenteller lokaler Koop mit XInput und PlayStation-HID. Weise den Spielern Charaktere für den Kampf zu."},
        {L"Spieleranzahl", L"Reserviert 2 bis 4 Spielerplätze nach Verbindungsreihenfolge. Der erste verbundene reservierte Spieler ist Gastgeber."},
        {L"Erkundung", L"Nur der aktive Gastgeber steuert die Erkundung. Menüs und unklare Situationen bleiben geteilt (experimentell)."},
        {L"Slot", L"Wähle einen von 10 Plätzen. „Auto“ wird nach jedem Kartenwechsel von selbst beschrieben."},
        {L"Savestate speichern (F5, Back+R1)", L"Speichert genau diese Stelle im gewählten Slot."},
        {L"Savestate laden (F9, Back+L1)", L"Lädt den gewählten Slot. Nicht gespeicherter Fortschritt geht verloren."},
        {L"Nach Kartenwechsel automatisch (Slot Auto)", L"Legt ein paar Sekunden nach jedem Kartenwechsel einen Savestate im Slot „Auto“ an."},
        {L"Vollbild", L"Wechselt zwischen Fenster und Vollbild (auch F11)."},
        {L"Seitenverhältnis", L"Form des Bildes: 4:3 wie früher, 16:9, 16:10 (Steam Deck) oder die Form des Bildschirms (Ultrawide)."},
        {L"Widescreen", L"Die 3D-Welt wird breiter statt gestreckt. Für echtes 4:3 ausschalten."},
        {L"Menüs/Texte im 4:3-Format", L"Menüs, Textfenster und Anzeigen behalten im Breitbild ihre ursprüngliche Form."},
        {L"Interne Auflösung (ab Neustart)", L"Wie fein das Bild berechnet wird. „Automatisch“ passt zum Bildschirm; höher kostet Grafikleistung."},
        {L"Bildfilter", L"Pixel: hart. Weich: geglättet. Scharf-weich: glatt, aber knackig."},
        {L"Nachschärfen", L"Macht Kanten und Texturen schärfer. Aus = wie berechnet."},
        {L"HD-Texturen", L"Nutzt das HD-Texturpaket im Ordner „textures“, falls vorhanden."},
        {L"Scharfe Schrift", L"Glättet die Schrift der Spieltexte bei hoher Auflösung."},
        {L"Kinobalken entfernen (experimentell)", L"Entfernt die schwarzen Balken in Zwischensequenzen und Kämpfen."},
        {L"60 fps (experimentell)", L"Doppelte Bildrate beim Laufen durch die Welt. Zwischensequenzen bleiben bei 30."},
        {L"60 fps auch in Kämpfen (experimentell)", L"60 fps auch in Kämpfen. Braucht mehr Leistung."},
        {L"VSync", L"Gleicht die Bildausgabe mit dem Monitor ab und verhindert Bildrisse."},
        {L"Bildrate anzeigen", L"Zeigt die Bilder pro Sekunde in der Ecke an."},
        {L"Zwischensequenzen mit START überspringen", L"START spult eine Zwischensequenz unsichtbar bis zu ihrem Ende vor."},
        {L"Filme mit START überspringen", L"Jeder Film lässt sich mit START oder SELECT abbrechen."},
        {L"Kämpfe bei Gegnerkontakt", L"Aus: Monster im Feld starten keinen Kampf. Story- und Bosskämpfe bleiben."},
        {L"EXP aus Kämpfen", L"Vervielfacht die Erfahrungspunkte nach jedem Kampf (x1 = Original)."},
        {L"Gold aus Kämpfen", L"Vervielfacht das Gold nach jedem Kampf (x1 = Original)."},
        {L"Sprache (Language)", L"Sprache der Spieltexte und Menüs. Wirkt beim nächsten Start."},
        {L"Untertitel in Zwischensequenzen", L"Untertitel zu allen gesprochenen Zwischensequenzen und Filmen."},
        {L"Untertitelgröße", L"Schriftgröße der Untertitel (100 % = Standard)."},
        {L"Undub: japanische Stimmen (ab Neustart)", L"Japanische Originalstimmen. Braucht deine japanische Disc 1 als ISO."},
        {L"Große Dialogfenster", L"Größere Textfenster für kleine Bildschirme. „Auto“: nur auf dem Steam Deck."},
        {L"Lautstärke gesamt", L"Lautstärke des ganzen Spiels."},
        {L"Musik", L"Lautstärke der Musik."},
        {L"Sprache", L"Lautstärke der Stimmen in Zwischensequenzen und Kämpfen."},
        {L"Effekte", L"Lautstärke der Geräusche und Effekte."},
        {L"Videos", L"Lautstärke der Filme."},
        {L"Kamera-Drehtempo", L"Wie schnell der rechte Stick die Kamera dreht (100 % = Original)."},
        {L"Kamera umkehren (rechter Stick links/rechts)", L"Dreht die Richtung des rechten Sticks links/rechts um."},
        {L"Vibration", L"Rüttelfunktion des Controllers."},
        {L"Tasten-/Controllerbelegung …", L"Öffnet das Fenster für die Tastatur- und Controllerbelegung."},
        {L"Beim Start nach Updates suchen", L"Fragt beim Start GitHub nach einer neuen Version. Über dich wird nichts gesendet."},
        {L"PS2-Spielstand importieren …", L"Holt deinen Grandia-III-Spielstand (USA) von einer PCSX2-Speicherkarte (.ps2) oder aus einer .psu-/.max-Datei."},
        {L"Größe dieses Menüs", L"Macht dieses Menü größer oder kleiner."},
        {L"Disc wechseln (Neustart)", L"Startet das Spiel mit der anderen Disc neu."},
        {L"Zurück zum Spiel", L"Schließt das Menü (auch Esc, F1 oder Kreis)."},
        {L"Spiel beenden", L"Beendet das Spiel. Vorher speichern!"},
    };
    if (!label) return L"";
    for (auto& h : H) if (wcscmp(h[0], label) == 0) return h[1];
    return L"";
}

// tabs: every section header starts one; its items follow up to the next header
void tab_range(int t, int* first, int* end) {
    int n = (int)g_items.size(), k = -1;
    *first = 0; *end = n;
    for (int i = 0; i < n; i++) {
        if (!g_items[i].header) continue;
        if (++k == t) *first = i + 1;
        else if (k == t + 1) { *end = i; return; }
    }
}
int tab_count() {
    int k = 0;
    for (auto& it : g_items) k += it.header;
    return k;
}
int tab_of(int sel) {
    int k = -1;
    for (int i = 0; i <= sel && i < (int)g_items.size(); i++) k += g_items[i].header;
    return k < 0 ? 0 : k;
}

// ---------------------------------------------------------------------------------------------------
// Drawing in the look of the game's own menus: light brushed panels in an olive-gold frame with
// rivets in the corners, dark blue text with a light glow, captions as small plaques
// ---------------------------------------------------------------------------------------------------
struct Canvas {
    int W = 0, H = 0;
    std::vector<u32> p;  // BGRA, straight alpha
};

inline void over(u32& d, u32 rgb, float a) {
    if (a <= 0) return;
    if (a > 1) a = 1;
    float da = (d >> 24) / 255.0f;
    float oa = a + da * (1 - a);
    if (oa <= 0) return;
    auto ch = [&](int sh) {
        float c = ((rgb >> sh) & 255) * a + ((d >> sh) & 255) * da * (1 - a);
        return (u32)std::min(255.0f, c / oa + 0.5f);
    };
    d = ((u32)(oa * 255 + 0.5f) << 24) | ch(16) << 16 | ch(8) << 8 | ch(0);
}

// coverage of a rounded rectangle at pixel (px, py), anti-aliased
inline float rr_cover(float px, float py, float x, float y, float w, float h, float r) {
    float cx = x + w / 2, cy = y + h / 2, hx = w / 2 - r, hy = h / 2 - r;
    float dx = fabsf(px + 0.5f - cx) - hx, dy = fabsf(py + 0.5f - cy) - hy;
    float ox = std::max(dx, 0.0f), oy = std::max(dy, 0.0f);
    float dist = sqrtf(ox * ox + oy * oy) + std::min(std::max(dx, dy), 0.0f) - r;
    return std::min(1.0f, std::max(0.0f, 0.5f - dist));
}

template <class F>
void rr_fill(Canvas& cv, float x, float y, float w, float h, float r, float alpha, F color) {
    int x0 = std::max(0, (int)x - 1), x1 = std::min(cv.W, (int)(x + w) + 2);
    int y0 = std::max(0, (int)y - 1), y1 = std::min(cv.H, (int)(y + h) + 2);
    for (int py = y0; py < y1; py++)
        for (int px = x0; px < x1; px++) {
            float c = rr_cover((float)px, (float)py, x, y, w, h, r);
            if (c > 0) over(cv.p[(size_t)py * cv.W + px], color(px, py), alpha * c);
        }
}
void rr_solid(Canvas& cv, float x, float y, float w, float h, float r, u32 rgb, float alpha) {
    rr_fill(cv, x, y, w, h, r, alpha, [rgb](int, int) { return rgb; });
}
inline u32 mix(u32 a, u32 b, float t) {
    auto ch = [&](int sh) { return (u32)(((a >> sh) & 255) * (1 - t) + ((b >> sh) & 255) * t + 0.5f); };
    return ch(16) << 16 | ch(8) << 8 | ch(0);
}
inline u32 shade(u32 c, float k) {
    auto ch = [&](int sh) { return (u32)std::min(255.0f, std::max(0.0f, ((c >> sh) & 255) * k)); };
    return ch(16) << 16 | ch(8) << 8 | ch(0);
}
inline float hash1(int a, int b) {
    u32 h = (u32)a * 374761393u + (u32)b * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return ((h ^ (h >> 16)) & 0xFFFF) / 65535.0f;
}

// a panel: olive-gold frame with bevel, brushed light metal inside, a rivet in each corner
void panel(Canvas& cv, float x, float y, float w, float h, float s, float alpha = 0.97f) {
    const u32 OUTLINE = 0x3C3A26, FRAME = 0xB4AE72, FRAME_HI = 0xDCD69C, FRAME_LO = 0x7C7848;
    float r = 13 * s, b = 8 * s;
    rr_solid(cv, x + 3 * s, y + 4 * s, w, h, r, 0x000000, 0.35f * alpha);        // drop shadow
    rr_solid(cv, x, y, w, h, r, OUTLINE, alpha);
    rr_fill(cv, x + 1.5f * s, y + 1.5f * s, w - 3 * s, h - 3 * s, r - 1.5f * s, alpha, [&](int px, int py) {
        float t = ((py - y) / h + (px - x) / w * 0.35f);                         // light from the top left
        return t < 0.5f ? mix(FRAME_HI, FRAME, t * 2) : mix(FRAME, FRAME_LO, (t - 0.5f) / 0.85f);
    });
    rr_solid(cv, x + b, y + b, w - 2 * b, h - 2 * b, r - b * 0.6f, 0x4A4830, alpha);  // inner edge
    float ix = x + b + 1.5f * s, iy = y + b + 1.5f * s, iw = w - 2 * b - 3 * s, ih = h - 2 * b - 3 * s;
    rr_fill(cv, ix, iy, iw, ih, r - b * 0.7f, alpha, [&](int px, int py) {
        float t = (py - iy) / ih;
        float dg = ((px - ix) / iw + t) * 0.5f;  // light top left -> dark bottom right, as in the game
        // colour stops measured on the game's own menu windows ("Magie nutzen", Yuki's status):
        // light beige-grey top left -> dark grey-brown bottom right
        static const u32 STOP[9] = {0xCCBEAE, 0xBEB0A2, 0xAA9E94, 0x8C817E, 0x726A6E, 0x60595A, 0x544E4E, 0x494441, 0x3E3A36};
        float q = std::min(1.0f, std::max(0.0f, dg)) * 8;
        int qi = std::min(7, (int)q);
        u32 base = mix(STOP[qi], STOP[qi + 1], q - qi);
        // brushed streaks: per row noise, smoothed along x
        int row = (int)((py - iy) / std::max(1.0f, s));
        float u = (px - ix) / (60 * s);
        int ui = (int)u;
        float f = u - ui;
        float n = hash1(row, ui) * (1 - f) + hash1(row, ui + 1) * f;
        float n2 = hash1(row / 3, 7);
        return shade(base, 0.96f + 0.06f * n + 0.03f * n2);
    });
    // rivets
    float rr = 4.2f * s, off = b * 0.5f + 0.75f * s;
    for (int k = 0; k < 4; k++) {
        float cx = (k & 1) ? x + w - off - 1.5f * s : x + off + 1.5f * s;
        float cy = (k & 2) ? y + h - off - 1.5f * s : y + off + 1.5f * s;
        rr_solid(cv, cx - rr, cy - rr, 2 * rr, 2 * rr, rr, 0x3C3A26, alpha);
        rr_fill(cv, cx - rr + s, cy - rr + s, 2 * rr - 2 * s, 2 * rr - 2 * s, rr - s, alpha, [&](int px, int py) {
            float t = ((px - cx) + (py - cy)) / (2 * rr) + 0.5f;
            u32 c = mix(0xE6E2BE, 0x8A8660, std::min(1.0f, std::max(0.0f, t)));
            // the slot of the screw, diagonal
            float d = fabsf((px + 0.5f - cx) - (py + 0.5f - cy)) / 1.414f;
            return d < 0.7f * s ? 0x4A4830u : c;
        });
    }
}

// a small plaque for captions (title, tabs): dark with a frame; gold when active
void plaque(Canvas& cv, float x, float y, float w, float h, float s, bool active) {
    float r = h / 2;
    rr_solid(cv, x + 2 * s, y + 3 * s, w, h, r, 0x000000, 0.35f);
    rr_solid(cv, x, y, w, h, r, 0x2E2A1A, 0.97f);
    rr_fill(cv, x + 1.5f * s, y + 1.5f * s, w - 3 * s, h - 3 * s, r - 1.5f * s, 0.97f, [&](int, int py) {
        float t = (py - y) / h;
        return active ? mix(0xE8D890, 0x9C8A48, t) : mix(0xB8B48C, 0x6E6C50, t);
    });
    rr_fill(cv, x + 4.5f * s, y + 4.5f * s, w - 9 * s, h - 9 * s, r - 4.5f * s, 0.97f, [&](int, int py) {
        float t = (py - y) / h;
        return active ? mix(0x4A3A1C, 0x2A1E0C, t) : mix(0x34364A, 0x20222E, t);
    });
}

// text with a soft glow around it (the game's dark text on light panels, light text on dark)
void glow_text(HDC dc, const std::wstring& t, RECT r, UINT fmt, COLORREF fg, COLORREF glow, int rad) {
    SetTextColor(dc, glow);
    for (int dy = -rad; dy <= rad; dy++)
        for (int dx = -rad; dx <= rad; dx++) {
            if (dx * dx + dy * dy > rad * rad + 1 || (dx == 0 && dy == 0)) continue;
            RECT q{r.left + dx, r.top + dy, r.right + dx, r.bottom + dy};
            DrawTextW(dc, t.c_str(), -1, &q, fmt);
        }
    SetTextColor(dc, fg);
    DrawTextW(dc, t.c_str(), -1, &r, fmt);
}

// savestate preview (savestates\slotN.bmp, written by the presenter right after a save), cached by
// slot and file time
struct Thumb {
    int slot = -2;
    u64 mtime = 0;
    int w = 0, h = 0;
    std::vector<u32> px;  // 0xAARRGGBB
};
const Thumb& slot_thumb(int slot) {
    static Thumb t;
    std::string p = ss::slot_path(slot);
    p = p.substr(0, p.size() - 4) + ".bmp";
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    u64 mt = GetFileAttributesExA(p.c_str(), GetFileExInfoStandard, &fa)
                 ? ((u64)fa.ftLastWriteTime.dwHighDateTime << 32 | fa.ftLastWriteTime.dwLowDateTime) : 0;
    if (t.slot == slot && t.mtime == mt) return t;
    t.slot = slot;
    t.mtime = mt;
    t.w = t.h = 0;
    t.px.clear();
    if (!mt) return t;
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) return t;
    u8 hdr[54];
    if (fread(hdr, 1, 54, f) == 54 && hdr[0] == 'B' && hdr[1] == 'M' && hdr[28] == 32) {
        s32 w, h;
        u32 off;
        memcpy(&off, hdr + 10, 4);
        memcpy(&w, hdr + 18, 4);
        memcpy(&h, hdr + 22, 4);
        bool flip = h > 0;
        h = h < 0 ? -h : h;
        if (w > 0 && w <= 2048 && h > 0 && h <= 2048) {
            std::vector<u32> px((size_t)w * h);
            fseek(f, (long)off, SEEK_SET);
            if (fread(px.data(), 4, px.size(), f) == px.size()) {
                t.w = w;
                t.h = h;
                t.px.resize(px.size());
                for (int y = 0; y < h; y++)
                    for (int x = 0; x < w; x++) t.px[(size_t)y * w + x] = px[(size_t)(flip ? h - 1 - y : y) * w + x] | 0xFF000000u;
            }
        }
    }
    fclose(f);
    return t;
}

// GDI rendering of the menu at the requested height (BGRA, straight alpha): a title plaque, a row of
// tab plaques (one per section), a panel with the items of the shown tab, a panel with help for the
// selected item, the key hints
void render_locked() {
    if (g_items.empty()) build_items();
    g_tab = tab_of(g_sel);
    int first, end;
    tab_range(g_tab, &first, &end);
    // Original Video tab capacity. New options scroll without scaling every tab.
    constexpr int most = 14;
    const int BASE_W = 1120, ROW = 42, TOP = 152, BOTTOM = 168;
    int base_h = TOP + most * ROW + BOTTOM;
    // about nine tenths of the picture height, never wider than the window
    double s = g_target_h > 0 ? g_target_h * 0.90 / base_h : 1.0;
    if (g_target_w > 0) s = std::min(s, g_target_w * 0.82 / BASE_W);
    if (s < 0.55) s = 0.55;
    s *= clampi(config().menu_size, 100, 200) / 100.0;           // option "Größe dieses Menüs"
    if (g_target_w > 0) s = std::min(s, (double)g_target_w / BASE_W);
    if (g_target_h > 0) s = std::min(s, (double)g_target_h / (TOP + 4 * ROW + BOTTOM));
    int rows = end - first;
    int vis = most;
    if (g_target_h > 0 && base_h * s > g_target_h) vis = std::max(4, (int)((g_target_h / s - TOP - BOTTOM) / ROW));
    vis = std::min(vis, most);
    int rel = g_sel - first;  // a tab longer than the visible rows scrolls with the selection
    if (rel < g_first) g_first = rel;
    if (rel >= g_first + vis) g_first = rel + 1 - vis;
    g_first = std::max(0, std::min(g_first, std::max(0, rows - vis)));
    base_h = TOP + vis * ROW + BOTTOM;
    int W = (int)(BASE_W * s), H = (int)(base_h * s);
    float fs = (float)s;
    auto S = [s](double v) { return (int)(v * s + 0.5); };

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ oldbm = SelectObject(dc, bm);
    const wchar_t* FACE = L"Bahnschrift";  // close to the game's condensed menu font (Windows 10+)
    HFONT ftitle = CreateFontW(-S(32), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, FACE);
    HFONT ftab = CreateFontW(-S(23), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, FACE);
    HFONT frow = CreateFontW(-S(26), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, FACE);
    HFONT fhelp = CreateFontW(-S(23), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, FACE);
    HFONT fsmall = CreateFontW(-S(18), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, FACE);

    // layout
    const bool multiplayer = rows > 0 && g_items[first].group != 0;
    auto menu_text = [multiplayer](const wchar_t* key) {
        return multiplayer ? coop_tr(key) : platform::tr(key);
    };
    std::wstring title = menu_text(L"Einstellungen");
    SelectObject(dc, ftitle);
    SIZE tsz{};
    GetTextExtentPoint32W(dc, title.c_str(), (int)title.size(), &tsz);
    RECT title_r{S(16), S(6), S(16) + tsz.cx + S(56), S(58)};
    std::vector<std::wstring> names;
    for (auto& it : g_items) if (it.header) {
        const auto key = it.value();
        names.emplace_back(key == L"Mehrspieler" ? coop_tr(key.c_str()) : platform::tr(key.c_str()));
    }
    SelectObject(dc, ftab);
    std::vector<int> wd(names.size());
    int total = 0;
    for (size_t i = 0; i < names.size(); i++) {
        SIZE sz{};
        GetTextExtentPoint32W(dc, names[i].c_str(), (int)names[i].size(), &sz);
        wd[i] = sz.cx + S(34);
        total += wd[i];
    }
    // Keep every tab visible, including the longer localized Multiplayer label.
    if (total + S(4) * (int)(names.size() - 1) > W - S(32)) {
        SelectObject(dc, frow);
        DeleteObject(ftab);
        ftab = CreateFontW(-S(19), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, FACE);
        SelectObject(dc, ftab);
        total = 0;
        for (size_t i = 0; i < names.size(); ++i) {
            SIZE sz{};
            GetTextExtentPoint32W(dc, names[i].c_str(), (int)names[i].size(), &sz);
            wd[i] = sz.cx + S(18);
            total += wd[i];
        }
    }
    // Fit wide fallback fonts without expanding the panel.
    const int budget = W - S(32) - S(4) * ((int)names.size() - 1);
    if (total > budget && budget > 0) {
        int used = 0;
        for (auto& width : wd) {
            width = width * budget / total;
            used += width;
        }
        total = used;
    }
    int tab_gap = names.size() > 1 ? std::max(S(4), std::min(S(14), (W - S(32) - total) / (int)(names.size() - 1))) : 0;
    int tabs_w = total + tab_gap * (int)(names.size() > 0 ? names.size() - 1 : 0);
    int tx = std::max(S(16), (W - tabs_w) / 2), ty0 = S(70), ty1 = S(112);
    int py0 = S(124), py1 = py0 + S(28 + vis * ROW);                // item panel
    int hy0 = py1 + S(12), hy1 = hy0 + S(100);                      // help panel
    int ky0 = hy1 + S(10), ky1 = H - S(4);                          // key hints

    // shapes
    Canvas cv;
    cv.W = W;
    cv.H = H;
    cv.p.assign((size_t)W * H, 0);
    plaque(cv, (float)title_r.left, (float)title_r.top, (float)(title_r.right - title_r.left), (float)(title_r.bottom - title_r.top), fs, true);
    std::vector<RECT> tab_r(names.size());
    for (size_t i = 0; i < names.size(); i++) {
        tab_r[i] = RECT{tx, ty0, tx + wd[i], ty1};
        plaque(cv, (float)tx, (float)ty0, (float)wd[i], (float)(ty1 - ty0), fs, (int)i == g_tab);
        tx += wd[i] + tab_gap;
    }
    panel(cv, (float)S(12), (float)py0, (float)(W - S(24)), (float)(py1 - py0), fs);
    const int begin_row = first + g_first, end_row = std::min(end, begin_row + vis);
    auto group_head = [&](int i) {
        return i == begin_row || g_items[i-1].group != g_items[i].group;
    };
    if (multiplayer) {
        for (int i = begin_row; i < end_row; ++i) {
            if (!group_head(i)) continue;
            const int y = py0 + S(14 + (i - begin_row) * ROW);
            if (i != begin_row)
                rr_solid(cv, S(44), y, W-S(104), std::max(1,S(1.5)), 0, 0x786339, .42f);
        }
    }
    if (rows > vis) {
        const int track = S(vis * ROW), thumb = std::max(S(16), track * vis / rows);
        const int y = py0 + S(14), x = W-S(27);
        rr_solid(cv,x,y,S(6),track,S(3),0x202744,.45f);
        rr_solid(cv,x,y+(track-thumb)*g_first/(rows-vis),S(6),thumb,S(3),0x916315,.98f);
    }
    if (g_sel >= first + g_first && g_sel < first + g_first + vis) {
        int y = py0 + S(14 + (g_sel - first - g_first) * ROW);
        rr_solid(cv, (float)S(30), (float)y + fs, (float)(W - S(60)), (float)S(ROW) - 2 * fs, 8 * fs, 0xB09A58, 0.85f);
        rr_fill(cv, (float)S(31.5), (float)y + 2.5f * fs, (float)(W - S(63)), (float)S(ROW) - 5 * fs, 7 * fs, 0.80f, [&](int, int py) {
            float t = (py - y) / (float)S(ROW);
            return mix(0xE6E6E8, 0xB8B8BE, t);
        });
    }
    // Savestates tab: preview of the chosen slot under its rows
    RECT prev_r{0, 0, 0, 0}, cap_r{0, 0, 0, 0};
    std::wstring prev_caption, prev_missing;
    if (g_tab == 0 && vis - rows >= 4) {
        int top = py0 + S(14 + rows * ROW + 10), bottom = py1 - S(14 + 40);
        int ph = bottom - top, pw = ph * 16 / 9;
        if (pw > W - S(120)) { pw = W - S(120); ph = pw * 9 / 16; }
        int px0 = (W - pw) / 2;
        prev_r = RECT{px0, top, px0 + pw, top + ph};
        cap_r = RECT{S(40), top + ph + S(4), W - S(40), top + ph + S(40)};
        int slot = config().state_slot;
        std::string when;
        bool exists = ss::slot_exists(slot, &when);
        const Thumb& th = slot_thumb(slot);
        prev_caption = L"Slot " + ss::slot_label(slot) + (exists ? L"  ·  " + std::wstring(when.begin(), when.end()) : std::wstring(platform::tr(L"  (leer)")));
        rr_solid(cv, (float)px0 - 4 * fs, (float)top - 4 * fs, (float)pw + 8 * fs, (float)ph + 8 * fs, 6 * fs, 0x3C3A26, 0.95f);
        rr_solid(cv, (float)px0 - 2 * fs, (float)top - 2 * fs, (float)pw + 4 * fs, (float)ph + 4 * fs, 5 * fs, 0xB4AE72, 0.95f);
        if (exists && th.w > 0) {
            // picture fitted into the box (bilinear), letterboxed on dark ground
            float k = std::min((float)pw / th.w, (float)ph / th.h);
            int dw = (int)(th.w * k), dh = (int)(th.h * k), dx = px0 + (pw - dw) / 2, dy = top + (ph - dh) / 2;
            rr_solid(cv, (float)px0, (float)top, (float)pw, (float)ph, 3 * fs, 0x0C1020, 1.0f);
            for (int y = 0; y < dh; y++)
                for (int x = 0; x < dw; x++) {
                    float sx = (x + 0.5f) / k - 0.5f, sy = (y + 0.5f) / k - 0.5f;
                    int ix = std::max(0, std::min(th.w - 2, (int)sx)), iy = std::max(0, std::min(th.h - 2, (int)sy));
                    float fx = std::min(1.0f, std::max(0.0f, sx - ix)), fy = std::min(1.0f, std::max(0.0f, sy - iy));
                    u32 a = th.px[(size_t)iy * th.w + ix], b = th.px[(size_t)iy * th.w + ix + 1];
                    u32 c = th.px[(size_t)(iy + 1) * th.w + ix], d = th.px[(size_t)(iy + 1) * th.w + ix + 1];
                    u32 v = mix(mix(a, b, fx), mix(c, d, fx), fy);
                    int X = dx + x, Y = dy + y;
                    if (X >= 0 && X < W && Y >= 0 && Y < H) cv.p[(size_t)Y * W + X] = 0xFF000000u | v;
                }
        } else {
            rr_solid(cv, (float)px0, (float)top, (float)pw, (float)ph, 3 * fs, 0x2A2C3A, 0.9f);
            prev_missing = exists ? platform::tr(L"Kein Vorschaubild (Savestate von einer älteren Version)") : platform::tr(L"Noch kein Savestate in diesem Slot");
        }
    }
    panel(cv, (float)S(12), (float)hy0, (float)(W - S(24)), (float)(hy1 - hy0), fs);
    rr_solid(cv, (float)S(60), (float)ky0, (float)(W - S(120)), (float)(ky1 - ky0), (ky1 - ky0) / 2.0f, 0x10121C, 0.62f);

    // Fit inside the existing title row, even with four players at 4:3.
    const unsigned mode = coop_mode();
    const int seats = multiplayer && coop_enabled(mode) ? std::min(coop::max_players,coop_players(mode)) : 0;
    const int strip_x = W-S(16)-seats*S(151);
    if (seats) rr_solid(cv,strip_x-S(196),S(12),S(186),S(40),S(10),0x11192D,.93f);
    auto seat_state = [](int seat){ return (g_drawn_strip >> (8*seat)) & 255u; };
    for (int seat=0;seat<seats;++seat) {
        const unsigned state=seat_state(seat);
        const int x=strip_x+seat*S(151);
        const bool active=(state & pad_identify)!=0, online=(state & pad_online)!=0;
        rr_solid(cv,x,S(9),S(144),S(46),S(10),active?0xFFF0AA:online?0x8ABFB6:0x858996,1.f);
        rr_solid(cv,x+S(2),S(11),S(140),S(42),S(8),active?0xFFCE64:online?0x173749:0x252A39,1.f);
        rr_solid(cv,x+S(10),S(26),S(12),S(12),S(6),active?0x744708:online?0x62F1B5:0x9499A7,1.f);
    }
    // text, drawn by GDI over the shapes; GDI clears the alpha of the pixels it touches, so the
    // shapes' alpha is put back afterwards
    u32* px = (u32*)bits;
    memcpy(px, cv.p.data(), cv.p.size() * 4);
    SetBkMode(dc, TRANSPARENT);
    const COLORREF NAVY = RGB(20, 26, 98), GLOW = RGB(206, 208, 214), VALUE = RGB(12, 84, 118);
    SelectObject(dc, ftitle);
    glow_text(dc, title, title_r, DT_CENTER | DT_VCENTER | DT_SINGLELINE, RGB(255, 222, 120), RGB(40, 26, 6), S(2));
    SelectObject(dc, ftab);
    for (size_t i = 0; i < names.size(); i++) {
        bool on = (int)i == g_tab;
        glow_text(dc, names[i], tab_r[i], DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, on ? RGB(255, 226, 130) : RGB(190, 214, 236),
                  RGB(10, 14, 30), S(1.5));
    }
    if (seats) {
        SelectObject(dc, fsmall);
        RECT hint{strip_x-S(192),S(8),strip_x-S(14),S(56)};
        glow_text(dc,coop_tr(L"R2/RT: Erkennen"),hint,
                  DT_CENTER|DT_VCENTER|DT_SINGLELINE|DT_END_ELLIPSIS,RGB(255,244,204),RGB(8,14,30),S(2));
        for (int seat=0;seat<seats;++seat) {
            const unsigned state=seat_state(seat);
            const int id=int(state & 7u)-1, x=strip_x+seat*S(151);
            const bool active=(state & pad_identify)!=0, online=(state & pad_online)!=0;
            const std::wstring player=L"P"+std::to_wstring(seat+1);
            std::wstring source;
            if (!online) source=id<0?L"—":coop_tr(L"Getrennt");
            else if (id==coop::hid_source) source=L"PS HID";
            else source=L"XI "+std::to_wstring(id+1);
            RECT pr{x+S(25),S(10),x+S(66),S(54)}, sr{x+S(66),S(10),x+S(139),S(54)};
            const UINT fmt=DT_SINGLELINE|DT_CENTER|DT_VCENTER|DT_NOPREFIX|DT_END_ELLIPSIS;
            SetTextColor(dc,active?RGB(48,31,9):online?RGB(248,251,255):RGB(178,184,199));
            SelectObject(dc,ftab);
            DrawTextW(dc,player.c_str(),-1,&pr,fmt);
            SelectObject(dc,fsmall);
            DrawTextW(dc,source.c_str(),-1,&sr,fmt);
        }
    }
    static constexpr const wchar_t* categories[] = {L"", L"PARTIE", L"SPIELER", L"KAMPF", L"ZUGHINWEISE"};
    for (int i = begin_row; i < end_row; ++i) {
        const Item& it = g_items[i];
        int y = py0 + S(14 + (i - first - g_first) * ROW);
        bool sel = i == g_sel;
        if (multiplayer && group_head(i)) {
            SelectObject(dc, fsmall);
            RECT gr{S(68), y, S(238), y+S(ROW)};
            glow_text(dc, coop_tr(categories[it.group]), gr, DT_LEFT|DT_VCENTER|DT_SINGLELINE|DT_END_ELLIPSIS,
                      RGB(108,69,12), GLOW, S(1));
        }
        SelectObject(dc, frow);
        if (sel) {
            RECT cr{S(36), y, S(64), y + S(ROW)};
            glow_text(dc, L"►", cr, DT_CENTER | DT_VCENTER | DT_SINGLELINE, RGB(170, 110, 10), GLOW, S(1.5));
        }
        const int split = W - S(multiplayer ? 444 : 360);
        RECT lr{S(multiplayer ? 250 : 66), y, split-S(8), y + S(ROW)};
        std::wstring label = menu_text(it.label);
        if (it.group == 3) {
            auto sep = label.find(L": ");
            if (sep != std::wstring::npos) label.erase(0, sep+2);
        }
        glow_text(dc, label, lr, DT_LEFT|DT_VCENTER|DT_SINGLELINE|DT_END_ELLIPSIS|DT_NOPREFIX, NAVY, GLOW, S(1.2));
        std::wstring v = it.value();
        if (!v.empty()) {
            bool action = v == L"öffnen" || v == L"speichern" || v == L"laden" || v == L"beenden";
            if (it.group != 2) v = menu_text(v.c_str());
            if (sel && it.change && !action && player_name_row(it.label)<0) v = L"‹  " + v + L"  ›";
            RECT vr{split, y, W - S(52), y + S(ROW)};
            glow_text(dc, v, vr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX, sel ? RGB(150, 40, 10) : VALUE, GLOW, S(1.2));
        }
    }
    if (!prev_caption.empty()) {
        SelectObject(dc, fhelp);
        glow_text(dc, prev_caption, cap_r, DT_CENTER | DT_VCENTER | DT_SINGLELINE, NAVY, GLOW, S(1.2));
        if (!prev_missing.empty()) glow_text(dc, prev_missing, prev_r, DT_CENTER | DT_VCENTER | DT_SINGLELINE, RGB(200, 205, 220), RGB(20, 22, 34), S(1));
    }
    SelectObject(dc, fhelp);
    std::wstring help = g_note.empty() ? menu_text(item_help(g_items[g_sel].label)) : menu_text(g_note.c_str());
    RECT hr{S(42), hy0 + S(20), W - S(42), hy1 - S(16)};
    glow_text(dc, help, hr, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_END_ELLIPSIS, g_note.empty() ? NAVY : RGB(150, 40, 10), GLOW, S(1.2));
    SelectObject(dc, fsmall);
    RECT kr{S(70), ky0, W - S(70), ky1};
    SetTextColor(dc, RGB(220, 224, 236));
    DrawTextW(dc, menu_text(L"L1/R1 oder Q/E: Reiter    ↑↓ Auswahl    ←→ ändern    Kreuz/Enter: auswählen    Kreis/Esc/F1: schließen"),
              -1, &kr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    GdiFlush();
    g_px.resize((size_t)W * H);
    for (size_t k = 0; k < g_px.size(); k++) g_px[k] = (px[k] & 0xFFFFFF) | (cv.p[k] & 0xFF000000u);
    g_w = W;
    g_h = H;
    SelectObject(dc, oldbm);
    DeleteObject(bm);
    DeleteDC(dc);
    for (HFONT f : {ftitle, ftab, frow, fhelp, fsmall}) DeleteObject(f);
    g_version++;
}

void clear_confirm() {
    if (g_disc_confirm || g_quit_confirm) { g_disc_confirm = g_quit_confirm = false; g_note.clear(); }
}

void move_sel(int d) {
    int first, end;
    tab_range(tab_of(g_sel), &first, &end);
    if (end <= first) return;
    g_sel = first + ((g_sel - first + d) % (end - first) + (end - first)) % (end - first);
    clear_confirm();
}

void switch_tab(int d) {
    int n = tab_count();
    if (n <= 0) return;
    int t = ((tab_of(g_sel) + d) % n + n) % n;
    int first, end;
    tab_range(t, &first, &end);
    g_sel = first < end ? first : g_sel;
    g_first = 0;
    clear_confirm();
}

void invoke(int dir) {
    Item& it = g_items[g_sel];
    if (!it.change) return;
    it.change(dir);
}

}  // namespace

bool overlay_open() { return g_open.load(std::memory_order_acquire); }

void overlay_set_open(bool on) {
    if (on == g_open.load()) return;
    std::lock_guard<std::mutex> lk(g_mu);
    g_name_draft.cancel();
    if (on) {
        g_pad_strip.store(0,std::memory_order_relaxed);
        build_items();
        if (g_sel <= 0 || g_sel >= (int)g_items.size() || g_items[g_sel].header) g_sel = 1;
        g_disc_confirm = g_quit_confirm = false;
        g_note.clear();
        g_drawn = 0;
        g_open = true;
        kernel::g_pause_represent = true;
        kernel::g_pause_req = true;
    } else {
        g_open = false;
        kernel::g_pause_represent = false;
        kernel::g_pause_req = false;
        save_config();
    }
    g_version++;
}

// TranslateMessage/WM_CHAR supplies layout-aware Unicode.
bool overlay_handle_char(wchar_t ch) {
    if (!overlay_open()) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_name_draft.active() && coop_player_names::allowed(ch)) {
        g_name_draft.append(ch); ++g_version;
    }
    return true; // never send name keystrokes to the game
}

bool overlay_handle_key(int vk) {
    if (!overlay_open()) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    // Consume menu navigation while editing.
    if (g_name_draft.active()) {
        if (vk==VK_RETURN) {
            set_coop_player_name(g_name_draft.seat,g_name_draft.text);
            g_name_draft.cancel(); g_note.clear();
        } else if (vk==VK_ESCAPE || vk==VK_F1) {
            g_name_draft.cancel(); g_note.clear();
        } else if (vk==VK_BACK) g_name_draft.backspace();
        else if (vk==VK_DELETE || (vk=='A' && (GetKeyState(VK_CONTROL)&0x8000))) {
            g_name_draft.clear();
        }
        ++g_version;
        return true;
    }
    if (!g_items.empty() && g_sel>=0 && g_sel<int(g_items.size())) {
        const int p=player_name_row(g_items[g_sel].label);
        if (p>=0 && (vk==VK_RETURN || vk==VK_SPACE)) {
            if (vk==VK_RETURN) {
                g_name_draft.begin(p,coop_player_name(p));
                g_note=L"Namen eingeben (max. 16 Zeichen). Enter: speichern. Esc: abbrechen. Entf: löschen.";
                ++g_version;
            }
            return true;
        }
    }
    const unsigned previous_coop_mode = coop_mode();
    switch (vk) {
    case VK_UP: move_sel(-1); break;
    case VK_DOWN: move_sel(1); break;
    case 'Q': case VK_PRIOR: switch_tab(-1); break;
    case 'E': case VK_NEXT: switch_tab(1); break;
    case VK_LEFT: invoke(-1); break;
    case VK_RIGHT: invoke(1); break;
    case VK_RETURN: case VK_SPACE: {
        // actions run without the lock held (they may close the menu or open windows)
        Item it = g_items[g_sel];
        g_mu.unlock();
        if (it.change) it.change(0);
        g_mu.lock();
        break;
    }
    case VK_ESCAPE: case VK_F1: case VK_BACK:
        g_mu.unlock();
        overlay_set_open(false);
        g_mu.lock();
        return true;
    default: return true;
    }
    // Rebuild after the callback returns, with the menu lock held.
    // The switch and player count both precede the rows they control.
    if (previous_coop_mode != coop_mode()) {
        g_first = 0;
        build_items();
    }
    g_version++;
    return true;
}

// controller: Back+Start opens; D-pad/stick, A (cross) and B (circle) operate the menu
void overlay_poll_controller() {
    static WORD prev = 0;
    static double next_repeat = 0;
    static unsigned old_mode = 0;
    static std::array<bool, coop::source_count> previous_chord{};
    const unsigned mode = coop_mode();
    const bool shared = coop_enabled(mode);
    const bool mode_changed = old_mode != 0 && mode != old_mode;
    if (mode != old_mode) { previous_chord.fill(false); old_mode = mode; }
    auto menu_buttons = [](const XINPUT_GAMEPAD& p) -> WORD {
        WORD b = p.wButtons;
        if (p.sThumbLY > 16000) b |= XINPUT_GAMEPAD_DPAD_UP;
        if (p.sThumbLY < -16000) b |= XINPUT_GAMEPAD_DPAD_DOWN;
        if (p.sThumbLX < -16000) b |= XINPUT_GAMEPAD_DPAD_LEFT;
        if (p.sThumbLX > 16000) b |= XINPUT_GAMEPAD_DPAD_RIGHT;
        return b;
    };
    WORD b = 0;
    bool physical_combo = false;
    if (shared) {
        XINPUT_STATE raw[coop::source_count]{};
        bool present[coop::source_count]{};
        int assigned[coop::max_players]{};
        coop_snapshot(raw, present, assigned);
        if (overlay_open())
            g_pad_strip.store(pad_status(raw,present,assigned,coop_players(mode),GetTickCount64()),
                              std::memory_order_relaxed);
        // Track the chord by physical source, not by a possibly changing player index.
        for (int id = 0; id < coop::source_count; ++id) {
            bool selected = false;
            for (int p = 0; p < coop_players(mode); ++p) if (assigned[p] == id) selected = true;
            const bool chord = selected && present[id] && coop::overlay_chord({true, raw[id].Gamepad.wButtons});
            physical_combo |= chord && !previous_chord[id];
            previous_chord[id] = chord;
            if (selected && present[id]) b |= menu_buttons(raw[id].Gamepad);
        }
        b = coop::clean_directions(b);
    } else {
        if (overlay_open()) g_pad_strip.store(0,std::memory_order_relaxed);
        XINPUT_STATE xs{};
        if (!pad_state(&xs)) { prev = 0; return; }
        b = menu_buttons(xs.Gamepad);
    }
    // A held confirm button must not toggle the new mode back on the next poll.
    if (mode_changed) { prev = b; next_repeat = host_time_sec() + 0.35; return; }
    WORD fresh = b & ~prev;
    double t = host_time_sec();
    const WORD dirs = XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_DOWN | XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_DPAD_RIGHT;
    if (fresh & dirs) next_repeat = t + 0.35;
    else if ((b & dirs) && t >= next_repeat) { fresh |= b & dirs; next_repeat = t + 0.09; }
    prev = b;
    bool combo = shared ? physical_combo :
                 (((b & XINPUT_GAMEPAD_BACK) && (b & XINPUT_GAMEPAD_START) && (fresh & (XINPUT_GAMEPAD_BACK | XINPUT_GAMEPAD_START))) ||
                  (fresh & PAD_GUIDE));  // PS button
    if (!overlay_open()) {
        if (combo) overlay_set_open(true);
        return;
    }
    if (combo) { overlay_set_open(false); return; }
    if (fresh & XINPUT_GAMEPAD_B) { overlay_handle_key(VK_ESCAPE); return; }
    if (fresh & XINPUT_GAMEPAD_DPAD_UP) overlay_handle_key(VK_UP);
    if (fresh & XINPUT_GAMEPAD_DPAD_DOWN) overlay_handle_key(VK_DOWN);
    if (fresh & XINPUT_GAMEPAD_DPAD_LEFT) overlay_handle_key(VK_LEFT);
    if (fresh & XINPUT_GAMEPAD_DPAD_RIGHT) overlay_handle_key(VK_RIGHT);
    if (fresh & XINPUT_GAMEPAD_A) overlay_handle_key(VK_RETURN);
    if (fresh & XINPUT_GAMEPAD_LEFT_SHOULDER) overlay_handle_key('Q');
    if (fresh & XINPUT_GAMEPAD_RIGHT_SHOULDER) overlay_handle_key('E');
}

// note shown while a cutscene is skipped (GDI, BGRA)
static bool skip_banner(int target_h, std::vector<u32>& out, int& w, int& h, u64& version) {
    static std::vector<u32> px;
    static int bw = 0, bh = 0, for_h = 0;
    if (for_h != target_h || px.empty()) {
        double s = ui_scale(target_h, 860.0);
        int W = (int)(560 * s), H = (int)(110 * s);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = W;
        bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ oldbm = SelectObject(dc, bm);
        RECT all{0, 0, W, H};
        HBRUSH bg = CreateSolidBrush(RGB(18, 22, 34));
        FillRect(dc, &all, bg);
        DeleteObject(bg);
        SetBkMode(dc, TRANSPARENT);
        HFONT f1 = CreateFontW(-(int)(30 * s), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HFONT f2 = CreateFontW(-(int)(18 * s), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        SelectObject(dc, f1);
        SetTextColor(dc, RGB(235, 215, 150));
        RECT r1{0, (int)(14 * s), W, (int)(62 * s)};
        DrawTextW(dc, platform::tr(L"Zwischensequenz wird übersprungen …"), -1, &r1, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, f2);
        SetTextColor(dc, RGB(160, 165, 180));
        RECT r2{0, (int)(62 * s), W, (int)(96 * s)};
        DrawTextW(dc, platform::tr(L"START: abbrechen"), -1, &r2, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        GdiFlush();
        px.resize((size_t)W * H);
        const u32* src = (const u32*)bits;
        for (size_t k = 0; k < px.size(); k++) px[k] = (src[k] & 0xFFFFFF) | 0xFF000000u;
        SelectObject(dc, oldbm);
        DeleteObject(bm);
        DeleteDC(dc);
        DeleteObject(f1);
        DeleteObject(f2);
        bw = W;
        bh = H;
        for_h = target_h;
    }
    const u64 BANNER_VERSION = 0x5C1900000000ull + (u64)for_h;
    if (version != BANNER_VERSION || out.size() != px.size()) out = px;
    w = bw;
    h = bh;
    version = BANNER_VERSION;
    return true;
}

// short note at the top of the picture (savestates)
static std::mutex g_nmu;
static std::wstring g_n1, g_n2;
static double g_nuntil = 0;
static u64 g_nver = 1;
void show_notice(const std::wstring& line1, const std::wstring& line2, double seconds) {
    std::lock_guard<std::mutex> lk(g_nmu);
    g_n1 = line1;
    g_n2 = line2;
    // the Steam Deck: a little longer, a glance at the small screen is easily missed
    g_nuntil = host_time_sec() + seconds + (is_steam_deck() ? 1.5 : 0.0);
    g_nver++;
}
bool notice_active() { return host_time_sec() < g_nuntil; }

static bool notice_banner(int target_h, std::vector<u32>& out, int& w, int& h, u64& version) {
    static std::vector<u32> px;
    static int bw = 0, bh = 0, for_h = 0;
    static u64 for_ver = 0;
    std::wstring l1, l2;
    u64 ver;
    {
        std::lock_guard<std::mutex> lk(g_nmu);
        l1 = g_n1;
        l2 = g_n2;
        ver = g_nver;
    }
    if (for_h != target_h || for_ver != ver || px.empty()) {
        double s = ui_scale(target_h, 860.0);
        int W = (int)(520 * s), H = (int)((l2.empty() ? 60 : 96) * s);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = W;
        bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ oldbm = SelectObject(dc, bm);
        RECT all{0, 0, W, H};
        HBRUSH bg = CreateSolidBrush(RGB(18, 22, 34));
        FillRect(dc, &all, bg);
        DeleteObject(bg);
        SetBkMode(dc, TRANSPARENT);
        HFONT f1 = CreateFontW(-(int)(26 * s), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HFONT f2 = CreateFontW(-(int)(18 * s), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        SelectObject(dc, f1);
        SetTextColor(dc, RGB(235, 215, 150));
        RECT r1{0, (int)(10 * s), W, (int)(50 * s)};
        DrawTextW(dc, l1.c_str(), -1, &r1, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (!l2.empty()) {
            SelectObject(dc, f2);
            SetTextColor(dc, RGB(170, 175, 190));
            RECT r2{0, (int)(50 * s), W, (int)(84 * s)};
            DrawTextW(dc, l2.c_str(), -1, &r2, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
        GdiFlush();
        px.resize((size_t)W * H);
        const u32* src = (const u32*)bits;
        for (size_t k = 0; k < px.size(); k++) px[k] = (src[k] & 0xFFFFFF) | 0xE8000000u;
        SelectObject(dc, oldbm);
        DeleteObject(bm);
        DeleteDC(dc);
        DeleteObject(f1);
        DeleteObject(f2);
        bw = W;
        bh = H;
        for_h = target_h;
        for_ver = ver;
    }
    const u64 V = 0x707100000000ull + (for_ver << 16) + (u64)for_h;
    if (version != V || out.size() != px.size()) out = px;
    w = bw;
    h = bh;
    version = V;
    return true;
}

// frame rate label (option show_fps), drawn again when the number changes
bool fps_pixels(int target_h, int fps, std::vector<u32>& out, int& w, int& h, u64& version) {
    static std::vector<u32> px;
    static int bw = 0, bh = 0, for_h = 0, for_fps = -1;
    if (for_h != target_h || for_fps != fps || px.empty()) {
        double s = ui_scale(target_h, 860.0);
        int W = (int)(118 * s), H = (int)(40 * s);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = W;
        bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ oldbm = SelectObject(dc, bm);
        RECT all{0, 0, W, H};
        HBRUSH bg = CreateSolidBrush(RGB(18, 22, 34));
        FillRect(dc, &all, bg);
        DeleteObject(bg);
        SetBkMode(dc, TRANSPARENT);
        HFONT f = CreateFontW(-(int)(24 * s), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        SelectObject(dc, f);
        // green at the target rate, yellow a bit below, red when clearly slower; fps < 0: fast forward
        SetTextColor(dc, fps < 0 ? RGB(120, 200, 255) : fps >= 57 || (fps >= 28 && fps <= 31) ? RGB(130, 230, 140) : fps >= 45 ? RGB(240, 210, 110) : RGB(240, 120, 110));
        wchar_t t[32];
        if (fps < 0) swprintf(t, 32, L"»» 4x");
        else swprintf(t, 32, L"%d FPS", fps);
        RECT r{0, 0, W, H};
        DrawTextW(dc, t, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        GdiFlush();
        px.resize((size_t)W * H);
        const u32* src = (const u32*)bits;
        for (size_t k = 0; k < px.size(); k++) px[k] = (src[k] & 0xFFFFFF) | 0xC0000000u;
        SelectObject(dc, oldbm);
        DeleteObject(bm);
        DeleteDC(dc);
        DeleteObject(f);
        bw = W;
        bh = H;
        for_h = target_h;
        for_fps = fps;
    }
    const u64 V = 0xF95000000000ull + ((u64)(u32)for_fps << 16) + (u64)for_h;
    if (version != V || out.size() != px.size()) out = px;
    w = bw;
    h = bh;
    version = V;
    return true;
}


// Render a cached small BGRA plaque. Called only
// from the presenter (same thread as fps_pixels); no game input or HID calls.
bool coop_turn_pixels(int target_h, unsigned tag, int selected, bool fallback,
                      std::vector<u32>& out, int& w, int& h, u64& version) {
    if (!tag || selected < -2 || selected > 3 || target_h < 1) return false;
    static int for_h=0, for_player=-3, bw=0, bh=0;
    static unsigned for_tag=0;
    static bool for_fallback=false;
    static u64 cached_version=0;
    static std::vector<u32> px;
    static unsigned for_names=0;
    static std::string for_language;
    const unsigned names_revision=coop_player_name_revision();
    if (target_h!=for_h || tag!=for_tag || selected!=for_player || fallback!=for_fallback || names_revision!=for_names || for_language!=config().language || px.empty()) {
        const double s=std::min(5.0,ui_scale(target_h,860.0));
        const int W=std::max(1,int(250*s)), H=std::max(1,int(62*s));
        BITMAPINFO bi{};
        bi.bmiHeader.biSize=sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth=W; bi.bmiHeader.biHeight=-H;
        bi.bmiHeader.biPlanes=1; bi.bmiHeader.biBitCount=32;
        bi.bmiHeader.biCompression=BI_RGB;
        HDC dc=CreateCompatibleDC(nullptr);
        if (!dc) return false;
        void* bits=nullptr;
        HBITMAP bm=CreateDIBSection(dc,&bi,DIB_RGB_COLORS,&bits,nullptr,0);
        if (!bm || !bits) { if (bm) DeleteObject(bm); DeleteDC(dc); return false; }
        HGDIOBJ oldbm=SelectObject(dc,bm);
        if (!oldbm || oldbm==HGDI_ERROR) { DeleteObject(bm); DeleteDC(dc); return false; }
        HFONT f1=CreateFontW(-std::max(1,int(23*s)),0,0,0,FW_SEMIBOLD,0,0,0,DEFAULT_CHARSET,0,0,ANTIALIASED_QUALITY,0,L"Segoe UI");
        HFONT f2=CreateFontW(-std::max(1,int(18*s)),0,0,0,FW_NORMAL,0,0,0,DEFAULT_CHARSET,0,0,ANTIALIASED_QUALITY,0,L"Segoe UI");
        static const COLORREF colors[]={RGB(115,183,255),RGB(112,229,166),RGB(255,201,101),RGB(207,163,255)};
        const COLORREF accent=selected>=0?colors[selected]:RGB(217,222,235);
        RECT all{0,0,W,H};
        HBRUSH bg=CreateSolidBrush(RGB(18,22,34));
        HBRUSH bar=CreateSolidBrush(accent);
        if (!bg || !bar || !f1 || !f2) {
            if (bg) DeleteObject(bg); if (bar) DeleteObject(bar);
            if (f1) DeleteObject(f1); if (f2) DeleteObject(f2);
            SelectObject(dc,oldbm); DeleteObject(bm); DeleteDC(dc); return false;
        }
        FillRect(dc,&all,bg); DeleteObject(bg);
        RECT stripe{0,0,std::max(2,int(5*s)),H};
        FillRect(dc,&stripe,bar); DeleteObject(bar);
        SetBkMode(dc,TRANSPARENT);
        HGDIOBJ oldfont=SelectObject(dc,f1);
        SetTextColor(dc,accent);
        std::wstring line=selected>=0?coop_player_label(selected):std::wstring(coop_tr(selected==-1?L"Alle Spieler":L"Tastatur"));
        if (fallback) { line+=L" ("; line+=coop_tr(L"Gastgeber"); line+=L")"; }
        RECT r1{int(14*s),int(3*s),W-int(8*s),int(33*s)};
        DrawTextW(dc,line.c_str(),-1,&r1,DT_LEFT|DT_VCENTER|DT_SINGLELINE|DT_END_ELLIPSIS|DT_NOPREFIX);
        SelectObject(dc,f2); SetTextColor(dc,RGB(233,236,243));
        const auto* name=coop_turn_indicator::name(tag);
        std::wstring character=coop_tr(name ? name : L"Unbekannt");
        RECT r2{int(14*s),int(33*s),W-int(8*s),H-int(3*s)};
        DrawTextW(dc,character.c_str(),-1,&r2,DT_LEFT|DT_VCENTER|DT_SINGLELINE|DT_END_ELLIPSIS|DT_NOPREFIX);
        GdiFlush();
        px.resize(size_t(W)*H);
        const auto* src=static_cast<const u32*>(bits);
        for (size_t i=0;i<px.size();++i) px[i]=(src[i]&0xFFFFFFu)|0xE8000000u;
        if (oldfont && oldfont!=HGDI_ERROR) SelectObject(dc,oldfont);
        SelectObject(dc,oldbm); DeleteObject(bm); DeleteDC(dc); DeleteObject(f1); DeleteObject(f2);
        bw=W; bh=H; for_h=target_h; for_tag=tag; for_player=selected; for_fallback=fallback; for_names=names_revision;
        for_language=config().language;
        ++cached_version;
    }
    if (version!=cached_version || out.size()!=px.size()) out=px;
    w=bw; h=bh; version=cached_version;
    return true;
}

void overlay_set_target_w(int w) { g_target_w = w; }

bool overlay_pixels(int target_h, std::vector<u32>& out, int& w, int& h, u64& version) {
    if (!overlay_open()) {
        if (skip_active()) return skip_banner(target_h, out, w, h, version);
        return notice_active() && notice_banner(target_h, out, w, h, version);
    }
    std::lock_guard<std::mutex> lk(g_mu);
    static int drawn_w = 0;
    if (g_sel >= 0 && g_sel < (int)g_items.size() && g_items[g_sel].group) {
        const unsigned status = g_pad_strip.load(std::memory_order_relaxed);
        if (status != g_drawn_strip) {
            g_drawn_strip = status;
            ++g_version;
        }
    }
    if (target_h != g_target_h || g_drawn != g_version || g_target_w != drawn_w) {
        g_target_h = target_h;
        drawn_w = g_target_w;
        render_locked();
        g_drawn = g_version;
    }
    if (version != g_version || out.size() != g_px.size()) out = g_px;  // the caller passes its last version
    w = g_w;
    h = g_h;
    version = g_version;
    return true;
}

}  // namespace platform
