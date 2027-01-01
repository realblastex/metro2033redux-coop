// The in-game co-op menu, drawn with Dear ImGui on the game's own swap chain.
//
// Drawing: the engine's present function is hooked and everything is drawn right before a frame is shown (render
// thread). ImGui only draws text and shapes; the menu itself is below and handles one input event per frame.
// Input: the engine sends every key, mouse move and stick to the receiver on top of a stack. While the menu is open our
// receiver is on top, so the game gets nothing, from any device. That runs on the game's input thread; g_mtx guards
// what both threads use.
#include "ui.h"

#include <windows.h>
#include <d3d11.h>
#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "MinHook.h"
#include "display.h"
#include "engine.h"
#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_internal.h"  // font loader and user texture interfaces
#include "lan.h"
#include "lang.h"
#include "logger.h"
#include "presence.h"
#include "status.h"
#include "steam.h"

namespace metro_coop {

// RVAs in metro.exe (FINDINGS 10)
constexpr uintptr_t kPresent = 0x825910;      // uint64 (renderer): shows the finished frame
constexpr uintptr_t kNoPresent = 0xFBD89C;    // int, > 0 while the renderer shows no frames
constexpr uintptr_t kContextLock = 0xFD7D70;  // CRITICAL_SECTION around the immediate context
constexpr uintptr_t kInputUpdate = 0x948CB0;  // uint64 (input, bool* idle): polls all devices, once per frame
constexpr uintptr_t kKeyDown = 0x94AAD0;      // void (input, key, extra): gives a pressed key to the receiver on top
constexpr uintptr_t kKeyEvent = 0x94B1E0;     // void (input, key, down, extra): one key change from a device
constexpr uintptr_t kKeyTable = 0x4AC;        // input + this: one byte per key, 1 = held
constexpr uintptr_t kPadUsed = 0x5E6;         // input + this: byte, 1 = the last input came from a gamepad
constexpr uintptr_t kLevel = 0xFBD820;        // the loaded level, null = none
constexpr uintptr_t kState = 0xFBDFC0;        // int, 1 = a level loads (loading screen), 2 = loaded, "press any key"
constexpr uintptr_t kPauseMenu = 0xB236F0;    // "mainmenu default_mp": what opens the pause menu in a session
constexpr uintptr_t kChangeMap = 0x54130, kGameload = 0x53DA0, kQuit = 0x51C10, kVideo = 0x8290E0;  // console commands: uint64 (command, arguments)
constexpr uintptr_t kDifficulty = 0xFD51EB, kSurvival = 0xFD51EC;                                  // bytes, see kDifficulties
constexpr uintptr_t kVideoPlays = 0xFBD7B9;                                                        // byte

template <class T> static T& at(void* base, uintptr_t offset) { return *(T*)((uint8_t*)base + offset); }
static uint8_t* g_exe = nullptr;
static uint8_t* g_input = nullptr;  // the engine's input object
static std::string g_ini;

// Story levels in order, with the titles the game shows while it loads them. chapter: the level opens this chapter.
static const struct { const char *id, *name, *name_ru; int chapter; } kLevels[] = {
    {"l00_intro", "PROLOGUE", "ПРОЛОГ"},
    {"l01_hunter", "8 DAYS EARLIER", "ЗА 8 ДНЕЙ ДО ЭТОГО"},
    {"l02_exhibition", "LET THE JOURNEY BEGIN", "НАЧАЛО ПУТИ", 1},
    {"l03_chase", "CHASE", "ПОГОНЯ"},
    {"l04_riga", "BOURBON", "БУРБОН", 2},
    {"l05_lost_tunnel", "LOST TUNNELS", "ЗАБРОШЕННЫЕ ТУННЕЛИ"},
    {"l08_market", "MARKET", "БАЗАР"},
    {"l09_dead_city_1", "DEAD CITY", "МЁРТВЫЙ ГОРОД"},
    {"l11_dry", "KHAN", "ХАН", 3},
    {"l12_ghosts", "GHOSTS", "ПРИЗРАКИ"},
    {"l14_cursed", "CURSED", "ПРОКЛЯТАЯ"},
    {"l15_armory", "ARMORY", "КУЗНЕЦКИЙ МОСТ"},
    {"l16_frontline", "WAR", "ВОЙНА", 4},
    {"l17_trolley_combat", "TROLLEY COMBAT", "БОЙ НА ДРЕЗИНЕ"},
    {"l18_depot", "DEPOT", "ДЕПО"},
    {"l19_defence", "DEFENSE", "ОБОРОНА"},
    {"l21_nazi_outpost", "OUTPOST", "ФОРПОСТ"},
    {"l22_black", "BLACK STATION", "ЧЁРНАЯ"},
    {"l23_polis", "HOPE", "НАДЕЖДА", 5},
    {"l24_alley", "ALLEY", "АЛЛЕЯ"},
    {"l26_depository", "DEPOSITORY", "КНИГОХРАНИЛИЩЕ"},
    {"l27_archives", "ARCHIVES", "АРХИВЫ"},
    {"l28_driving", "DRIVING TO SPARTA", "НА СПАРТУ"},
    {"l30_darkstar", "D6", "Д6", 6},
    {"l32_cave", "DUNGEON", "ПОДЗЕМЕЛЬЕ"},
    {"l33_d6", "D6", "Д6"},
    {"l36_ostankino", "TOWER", "БАШНЯ", 7},
};
static const char* level_title(int i) { return is_ru() ? kLevels[i].name_ru : kLevels[i].name; }
static std::string chapter_name(int chapter) { return chapter ? std::string(tr("CHAPTER ", "ГЛАВА ")) + std::to_string(chapter) : ""; }
static std::string level_name(const std::string& id) {
    for (auto& l : kLevels) if (id == l.id) return is_ru() ? l.name_ru : l.name;
    return id;
}

// ---- input (the game's input thread) ------------------------------------------------------------------------------

enum Key : uint32_t {  // the engine's key codes: DirectInput scan codes, then mouse buttons and the gamepad
    K_ESC = 0x01, K_ERASE = 0x0E, K_ENTER = 0x1C, K_V = 0x2F, K_ALT = 0x38, K_ALT_GR = 0xB8, K_F1 = 0x3B, K_F11 = 0x57, K_F12 = 0x58, K_NUM_ENTER = 0x9C,
    K_UP = 0xC8, K_LEFT = 0xCB, K_RIGHT = 0xCD, K_DOWN = 0xD0, K_MOUSE_L = 0xF0, K_MOUSE_R = 0xF1,
    K_PAD_UP = 0x101, K_PAD_DOWN, K_PAD_LEFT, K_PAD_RIGHT, K_PAD_START, K_PAD_BACK, K_PAD_A = 0x10B, K_PAD_B,
};
enum Event : uint32_t { EV_NONE, EV_UP, EV_DOWN, EV_LEFT, EV_RIGHT, EV_ERASE, EV_OK, EV_BACK, EV_CLICK };  // >= 0x20: a typed character
enum Device { KEYBOARD, MOUSE, PAD };

static std::mutex g_mtx;
static std::deque<uint32_t> g_events;
static Device g_device = KEYBOARD;  // used last: decides which key names and whether a cursor is shown
static float g_mx = 0, g_my = 0;    // cursor, in pixels
static float g_view_w = 1280, g_view_h = 720;
static bool g_mouse_moved = false;
static std::atomic<bool> g_open{false};
static bool g_hosting = false, g_joining = false;  // the player picked it here and it has not happened yet
static bool g_lobby_joins = false;                 // the lobby's host plays: our game joins by itself, see dllmain.cpp
static uint32_t g_menu_key = K_F1 + 6;
static std::string g_menu_key_name = "F7";
static std::atomic<bool> g_typing{false};          // the chat is open: our receiver is on top, the keys go to it

// The character a key types in the player's own keyboard layout, 0 = none (yet).
static uint32_t typed_character(uint32_t key, uint32_t mods) {
    if (key >= 0x47 && key <= 0x53) return "789-456+1230."[key - 0x47];  // number pad
    const bool gr = g_input && at<uint8_t>(g_input, kKeyTable + K_ALT_GR);
    if (mods & 6 && !gr) return 0;  // Alt, Ctrl
    struct Stroke { UINT vk = 0, scan = 0; BYTE state[256] = {}; } now;
    HKL layout = GetKeyboardLayout(GetWindowThreadProcessId(GetForegroundWindow(), nullptr));  // every thread has its own, and this one is not the window's
    now.scan = (key & 0x7F) | (key & 0x80 ? 0xE000 : 0), now.vk = MapVirtualKeyExW(now.scan, MAPVK_VSC_TO_VK_EX, layout);
    if (mods & 1) now.state[VK_SHIFT] = 0x80;
    if (gr) now.state[VK_CONTROL] = now.state[VK_MENU] = 0x80;
    now.state[VK_CAPITAL] = caps_lock();
    WCHAR out[8] = {};
    const auto types = [&](const Stroke& s, UINT flags) { return s.vk ? ToUnicodeEx(s.vk, s.scan, s.state, out, 8, flags, layout) : 0; };
    static Stroke accent;  // a dead key waits for its letter
    int n = types(now, 4);  // 4: keep Windows' own keyboard state
    if (n < 0) return accent = now, 0;
    if (n > 0 && accent.vk) types(accent, 0), n = types(now, 0), accent = {};
    for (int i = 0; i < n - 1; ++i) g_events.push_back(out[i]);  // an accent that does not fit on the letter comes before it
    return n > 0 ? out[n - 1] : 0;
}

static void paste() {
    if (!OpenClipboard(nullptr)) return;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (const wchar_t* s = h ? (const wchar_t*)GlobalLock(h) : nullptr) {
        for (size_t i = 0, n = wcsnlen(s, (std::min)(GlobalSize(h) / 2, (SIZE_T)kChatLetters)); i < n; ++i)
            if (s[i] == L'\n' || s[i] == L'\t') g_events.push_back(L' ');
            else if (s[i] >= 0x20 && s[i] != 0x7F) g_events.push_back(s[i]);
        GlobalUnlock(h);
    }
    CloseClipboard();
}

static uint32_t event_for(uint32_t key, uint32_t mods) {
    switch (key) {
        case K_UP: case K_PAD_UP: return EV_UP;
        case K_DOWN: case K_PAD_DOWN: return EV_DOWN;
        case K_LEFT: case K_PAD_LEFT: return EV_LEFT;
        case K_RIGHT: case K_PAD_RIGHT: return EV_RIGHT;
        case K_ENTER: case K_NUM_ENTER: case K_PAD_A: return EV_OK;
        case K_MOUSE_R: if (g_typing) return EV_NONE;  // else a click would throw the line away
        case K_ESC: case K_PAD_B: return EV_BACK;
        case K_ERASE: return EV_ERASE;
        case K_MOUSE_L: return EV_CLICK;
    }
    return key < K_MOUSE_L ? typed_character(key, mods) : EV_NONE;
}

// The engine's interface for whoever receives input: exactly these eight virtual functions, in this order.
static struct MenuInput {
    uint64_t repeat_at = 0, stick_at = 0;
    uint32_t last = 0;  // the key that went down last, and here: a key that was held when the chat opened types nothing

    virtual void key_down(uint32_t /*action*/, uint32_t key, uint32_t mods, uint32_t) {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_device = key >= K_PAD_UP ? PAD : key >= K_MOUSE_L ? MOUSE : KEYBOARD;
        repeat_at = GetTickCount64() + 400;
        last = key;
        if (key == K_V && (mods & 6) == 4) paste();  // not with Alt: AltGr types something, and Windows adds a Ctrl to it
        else if (uint32_t ev = event_for(key, mods)) g_events.push_back(ev);
    }
    virtual void key_up(uint32_t, uint32_t, uint32_t, uint32_t) {}
    virtual void key_hold(uint32_t, uint32_t key, uint32_t mods) {  // every frame while a key is held
        const uint64_t now = GetTickCount64();
        std::lock_guard<std::mutex> lk(g_mtx);
        uint32_t ev = key == last && now >= repeat_at ? event_for(key, mods) : EV_NONE;
        if (!ev || (ev >= EV_OK && ev <= EV_CLICK)) return;
        repeat_at = now + 70;
        g_events.push_back(ev);
    }
    virtual void mouse_move(float dx, float dy, int wheel, uint32_t) {  // raw mouse counts
        std::lock_guard<std::mutex> lk(g_mtx);
        const float speed = (std::max)(1.f, g_view_h / 1080);
        g_mx = std::clamp(g_mx + dx * speed, 0.f, g_view_w - 1);
        g_my = std::clamp(g_my + dy * speed, 0.f, g_view_h - 1);
        g_device = MOUSE;
        if (wheel) g_events.push_back(wheel > 0 ? EV_UP : EV_DOWN);
        else g_mouse_moved = true;
    }
    virtual void sticks(float /*lx*/, float ly, float, float, float, float) {
        const uint64_t now = GetTickCount64();
        if (fabsf(ly) < 0.5f) { stick_at = 0; return; }
        if (now < stick_at) return;
        stick_at = now + (stick_at ? 130 : 400);
        std::lock_guard<std::mutex> lk(g_mtx);
        g_device = PAD;
        g_events.push_back(ly > 0 ? EV_UP : EV_DOWN);
    }
    virtual void activate() {}
    virtual void deactivate() {}
    virtual uint32_t wants_repeat(uint32_t, uint32_t) { return 0; }
} g_receiver;

struct Press { uint32_t key, ms; uint64_t from, until; };  // until: 0 = not pressed yet
static std::vector<Press> g_presses;
void ui_press_key(uint32_t key, uint32_t ms, uint32_t delay_ms) {
    if (key >= 0x120) return;  // size of the key table
    std::lock_guard<std::mutex> lk(g_mtx);
    g_presses.push_back({key, ms, GetTickCount64() + delay_ms, 0});
}
void ui_move_mouse(float x, float y) { g_receiver.mouse_move((x - g_mx) / (std::max)(1.f, g_view_h / 1080), (y - g_my) / (std::max)(1.f, g_view_h / 1080), 0, 0); }


using key_down_t = void(__fastcall*)(uint8_t*, uint32_t, uint32_t);
static key_down_t g_key_down_orig = nullptr;
static bool g_start = false;  // START went down in this update. BACK is reported after it, so only the end of the update tells if they came together
static void __fastcall key_down_hook(uint8_t* input, uint32_t key, uint32_t extra) {
    const uint8_t* held = input + kKeyTable;
    if (key == K_PAD_START && !held[K_PAD_BACK]) { g_start = true; return; }
    if (key == g_menu_key || key == K_PAD_START || (key == K_PAD_BACK && held[K_PAD_START])) {
        g_start = false;
        g_device = key == g_menu_key ? KEYBOARD : PAD;
        g_typing = false;
        g_open = !g_open;
        return;  // the game never sees it
    }
    if (key == K_ENTER && (held[K_ALT] || held[K_ALT_GR])) return;  // the window's, see wndproc_hook
    // The chat, in play, in scenes and while the partner waits at the loading screen, not over a menu, a shop or a note: those have a receiver of their own on top. "chat" is
    // left from the engine's multiplayer mode, no key has it until the player writes "bind chat kU" into user.cfg. Enter does nothing here (0x33: menu_enter, 0x5B: nothing).
    const uint32_t action = at<uint32_t>(input, 0x2C + 4 * key);
    const uint8_t* top = at<uint8_t*>(at<uint8_t*>(input, 0x5D0), 16 * (at<uint16_t>(input, 0x5DA) - 1));
    const bool waits = engine_level_following() && at<int>(g_exe, kState) != 8;
    if (!g_open && !g_typing && (action == 0x39 || (key == K_ENTER && (action == 0x33 || action == 0x5B))) && (*(uint8_t* const*)top == g_exe + 0xB22F10 || waits))
        if (coop_status().players > 1) {
            g_typing = true;
            return;
        }
    if (key == K_F1 + 7 && !g_open && coop_status().phase == CoopPhase::Playing) {  // F8
        LOG_INFO("hotkey F8: to the partner");
        engine_exec("@tohost");
        return;
    }
    g_key_down_orig(input, key, extra);
}

using update_t = uint64_t(__fastcall*)(uint8_t*, uint8_t*);
static update_t g_update_orig = nullptr;
static uint64_t __fastcall update_hook(uint8_t* input, uint8_t* idle) {
    const uint64_t result = g_update_orig(input, idle);
    g_input = input;
    if (std::exchange(g_start, false)) g_key_down_orig(input, K_PAD_START, 0);
    std::vector<std::pair<uint32_t, uint32_t>> changes;  // ui_press_key: key, down
    bool menu;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        const uint64_t now = GetTickCount64();
        for (auto& p : g_presses) {
            if (now < p.from) continue;
            if (!p.until) { p.until = now + p.ms; changes.push_back({p.key, 0x80}); }
            else if (now >= p.until) { changes.push_back({p.key, 0}); p.key = 0; }
        }
        std::erase_if(g_presses, [](const Press& p) { return !p.key; });
        menu = (g_open || g_typing) && !coop_passing_title();
    }
    for (auto [key, down] : changes) ((void(__fastcall*)(uint8_t*, uint32_t, uint32_t, uint32_t))(g_exe + kKeyEvent))(input, key, down, 0);

    static bool on_top = false;
    void** vtable = at<void**>(input, 0);
    if (menu && !on_top) {
        on_top = true;
        g_receiver.last = 0;
        ((void(__fastcall*)(void*, void*, uint32_t))vtable[0x40 / 8])(input, &g_receiver, 1000);  // the game uses 0, 1 and 100
    } else if (!menu && on_top) {
        // the button that closed the menu has to be released first, or the game would react to it
        for (uint32_t key : {(uint32_t)K_ESC, (uint32_t)K_ENTER, (uint32_t)K_NUM_ENTER, g_menu_key, (uint32_t)K_MOUSE_L, (uint32_t)K_MOUSE_R,
                             (uint32_t)K_PAD_A, (uint32_t)K_PAD_B, (uint32_t)K_PAD_START, (uint32_t)K_PAD_BACK})
            if (input[kKeyTable + key]) return result;
        on_top = false;
        ((void(__fastcall*)(void*, void*))vtable[0x48 / 8])(input, &g_receiver);
    }
    return result;
}

// ---- drawing (render thread) --------------------------------------------------------------------------------------
// Sizes and positions are in units of a 768 pixel high screen, like the game's menus were measured, and scale with it.

constexpr uint32_t kPaper = 0xE3E9F1, kInk = 0x15181C, kBar = 0x343D45, kBlack = 0x060504, kRed = 0xD04020, kOrange = 0xFA6400,
                   kWhite = 0xFFFFFF, kText = 0xDDDFE6, kGrey = 0x8B949C;
static ImDrawList* g_dl = nullptr;
static ImFont *g_medium = nullptr, *g_bold = nullptr;
static ImTextureData g_dirt;
static float g_scale = 1, g_wide = 1366;  // pixels per unit; screen width in units
static float g_alpha = 1;

static ImVec2 px(float x, float y) { return ImVec2(roundf(x * g_scale), roundf(y * g_scale)); }
static ImU32 color(uint32_t rgb, float a = 1) { return IM_COL32(rgb >> 16, rgb >> 8 & 255, rgb & 255, (int)(a * g_alpha * 255)); }
static void box(float x, float y, float w, float h, ImU32 c, float round = 0, ImDrawFlags flags = 0) {
    g_dl->AddRectFilled(px(x, y), px(x + w, y + h), c, round * g_scale, flags);
}
static float text_width(float size, const std::string& t, ImFont* font = g_medium) {
    return font->CalcTextSizeA(roundf(size * g_scale), FLT_MAX, 0, t.c_str()).x / g_scale;
}
// Returns the height it took.
static float text(float x, float y, float size, ImU32 c, const std::string& t, ImFont* font = g_medium, float wrap = 0) {
    const float s = roundf(size * g_scale), w = wrap * g_scale;
    g_dl->AddText(font, s, px(x, y), c, t.c_str(), nullptr, w);
    return font->CalcTextSizeA(s, FLT_MAX, w, t.c_str()).y / g_scale;
}
// Names come from other people: one line, cut where it gets too wide.
static std::string fit(std::string t, float size, float width) {
    for (char& c : t) if ((uint8_t)c < 0x20) c = ' ';
    if (!g_medium || text_width(size, t) <= width) return t;
    const char* end = t.c_str();
    g_medium->CalcTextSizeA(roundf(size * g_scale), (width - text_width(size, "...")) * g_scale, 0, t.c_str(), nullptr, &end);
    t.resize(end - t.c_str());
    return t + "...";
}
static bool mouse_in(float x, float y, float w, float h) {
    const ImVec2 a = px(x, y), b = px(x + w, y + h);
    return g_device == MOUSE && g_mx >= a.x && g_mx < b.x && g_my >= a.y && g_my < b.y;
}

// The game uses a condensed grotesque in two weights. Two fonts every Windows has look the same when they are squeezed:
// Franklin Gothic Medium at 86% width and Arial Bold at 78%.
static ImFont* load_font(const char* file, const char* fallback, float size_scale) {
    static ImFontLoader narrow = *ImFontAtlasGetFontLoaderForStbTruetype();
    static const auto load_glyph = ImFontAtlasGetFontLoaderForStbTruetype()->FontBakedLoadGlyph;
    narrow.Name = "narrow";
    narrow.FontBakedLoadGlyph = [](ImFontAtlas* atlas, ImFontConfig* src, ImFontBaked* baked, void* data, int glyph, ImFontGlyph* out, float* advance) {
        const float width = src->DstFont == g_medium ? .86f : .78f;
        if (!load_glyph(atlas, src, baked, data, glyph, out, advance)) return false;
        if (out) { out->X0 *= width; out->X1 *= width; out->AdvanceX *= width; }
        if (advance) *advance *= width;
        return true;
    };
    ImFontConfig config;
    config.FontLoader = &narrow;
    config.ExtraSizeScale = size_scale;
    config.Flags |= ImFontFlags_NoLoadError;
    char dir[MAX_PATH] = {};
    GetWindowsDirectoryA(dir, MAX_PATH);
    const auto add = [&](const char* f) { return ImGui::GetIO().Fonts->AddFontFromFileTTF((std::string(dir) + "\\Fonts\\" + f).c_str(), 0, &config); };
    ImFont* font = add(file);
    if (!font && !(font = add(fallback))) font = ImGui::GetIO().Fonts->AddFontDefault();
    config.MergeMode = true;  // Steam names: Chinese and Japanese, Korean, symbols
    for (const char* f : {"msyh.ttc", "malgun.ttf", "seguisym.ttf"}) add(f);
    return font;
}

constexpr float kCardW = 417, kCardH = 595, kTop = 86, kRowH = 45, kList = kTop + 84;
constexpr int kVisible = 9;

// The scratches, ink specks and worn edges of a card, computed once instead of shipping a picture: white, the pattern is
// in the alpha. It covers one whole card; everything on the card uses the part of it that lies there.
static void make_dirt() {
    constexpr int W = 512, H = 730;
    uint32_t seed = 2033;
    auto rnd = [&] { seed = seed * 1664525 + 1013904223; return (seed >> 8) / 16777216.f; };
    float lattice[64][64];
    for (auto& row : lattice) for (float& v : row) v = rnd();
    auto noise = [&](float x, float y) {  // smooth value noise
        const int ix = (int)floorf(x), iy = (int)floorf(y);
        float fx = x - ix, fy = y - iy;
        fx = fx * fx * (3 - 2 * fx); fy = fy * fy * (3 - 2 * fy);
        auto v = [&](int i, int j) { return lattice[j & 63][i & 63]; };
        return (v(ix, iy) * (1 - fx) + v(ix + 1, iy) * fx) * (1 - fy) + (v(ix, iy + 1) * (1 - fx) + v(ix + 1, iy + 1) * fx) * fy;
    };
    std::vector<float> a(W * H);
    auto mark = [&](int x, int y, float strength) {
        if (x >= 0 && y >= 0 && x < W && y < H) a[y * W + x] = (std::max)(a[y * W + x], strength);
    };
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {  // darker towards the edges, with dry brush strokes in a few places there
            const float edge = (std::max)(0.f, 1 - (std::min)({x, y, W - x, H - y}) / 110.f), u = x * .8f + y * .6f, v = y * .8f - x * .6f;
            const float stroke = noise(u / 130, v / 1.7f) * .3f + noise(u / 45, v / 4) * .3f + noise(x / 75.f, y / 75.f + 20) * .9f;
            a[y * W + x] = .26f * edge * edge + .1f * noise(x / 90.f + 7, y / 90.f) + .6f * std::clamp((stroke + edge * .35f - 1.22f) * 4, 0.f, 1.f);
        }
    for (int i = 0; i < 34; ++i) {  // specks in clusters
        const float cx = rnd() * W, cy = rnd() * H, spread = 14 + rnd() * 70;
        for (int n = (int)(20 + rnd() * 90); n > 0; --n) {
            const float x = cx + (rnd() + rnd() - 1) * spread, y = cy + (rnd() + rnd() - 1) * spread, t = rnd(), r = .4f + t * t * t * t * 1.8f, strength = .25f + rnd() * .55f;
            for (int py = (int)(y - r); py <= y + r + 1; ++py)
                for (int px = (int)(x - r); px <= x + r + 1; ++px) mark(px, py, strength * std::clamp(r + .5f - hypotf(px - x, py - y), 0.f, 1.f));
        }
    }
    for (int i = 0; i < 26; ++i) {  // scratches: a fine line, the long ones with a soft shadow on one side
        const bool is_long = i < 9;
        const float x0 = rnd() * W, y0 = rnd() * H, angle = rnd() < .75f ? .55f + rnd() * .6f : 1.9f + rnd() * .5f, length = is_long ? 250 + rnd() * 450 : 20 + rnd() * 120;
        const float strength = is_long ? .3f + rnd() * .3f : .2f + rnd() * .25f, dx = cosf(angle), dy = sinf(angle), shadow = is_long ? 8 + rnd() * 18 : 1;
        for (float t = -length / 2; t < length / 2; t += .5f)
            for (float k = 0; k < shadow; k += .5f)
                mark((int)(x0 + dx * t + dy * k), (int)(y0 + dy * t - dx * k), strength * cosf(3.14f * t / length) * (k < 1 ? 1 : .55f * (1 - k / shadow)));
    }
    g_dirt.Create(ImTextureFormat_RGBA32, W, H);
    for (int i = 0; i < W * H; ++i) ((uint32_t*)g_dirt.GetPixels())[i] = IM_COL32(255, 255, 255, (int)((std::min)(1.f, a[i]) * 255));
    ImGui::RegisterUserTexture(&g_dirt);
}
static float g_card = 0;       // left edge of the card being drawn
static bool g_flip = false;    // the second card uses the pattern upside down
static void dirt(float x, float y, float w, float h, ImU32 c, float round = 0, ImDrawFlags flags = 0) {
    ImVec2 a((x - g_card) / kCardW, (y - kTop) / kCardH), b((x + w - g_card) / kCardW, (y + h - kTop) / kCardH);
    if (g_flip) { a = ImVec2(1 - a.x, 1 - a.y); b = ImVec2(1 - b.x, 1 - b.y); }
    g_dl->AddImageRounded(g_dirt.GetTexRef(), px(x, y), px(x + w, y + h), a, b, c, round * g_scale, round ? flags : ImDrawFlags_RoundNone);
}

// A gamepad button in the game's style, a black name on white. Returns its width.
static float pad_button(float x, float middle, float radius, const std::string& name) {
    const float size = radius * 1.5f, tw = text_width(size, name, g_bold), w = (std::max)(2 * radius, tw + radius * 1.1f);
    box(x, middle - radius, w, 2 * radius, color(kWhite), radius);
    text(x + (w - tw) / 2, middle - size * .49f, size, color(kBlack), name, g_bold);
    return w;
}
// "(Enter) SELECT" or the gamepad button instead of the key. Returns its width.
static float prompt(float x, float middle, const char* key, const char* button, const std::string& action) {
    const float x0 = x;
    if (g_device == PAD) x += pad_button(x, middle, 11, button) + 5;
    else { text(x, middle - 11.5f, 23, color(kText), key); x += text_width(23, key) + 3; }
    text(x, middle - 11.5f, 23, color(kRed), action, g_bold);
    return x + text_width(23, action, g_bold) - x0;
}

// ---- pages --------------------------------------------------------------------------------------------------------

enum Page { P_MAIN, P_LAN, P_HOST, P_RULES, P_JOIN, P_CONNECT, P_FAILED, P_LEAVE, P_INVITE, P_SETTINGS };  // P_MAIN: start, lobby or session
static Page g_page = P_MAIN;
static uint32_t g_ev = EV_NONE;                          // this frame's input event
static int g_sel = 0, g_row = 0, g_rows = 1, g_first = 0;  // selected row, next row to draw, rows of the page, first visible row
static float g_x = 0, g_detail_y = 0;                    // left edge of the list card; next line of the detail card
static std::string g_address;                            // the address field
static std::string g_join_address, g_join_name;          // address and shown name of the host picked last
static bool g_answered = false;                          // joining: the host answered, its level loads or is loaded
static bool g_pick_level = false;                        // hosting: the player starts the level in the game's own menu
static uint64_t g_started = 0;                           // when that began
static bool g_session = false;                           // in a co-op session, also while a level loads
static SteamLobby g_lobby;                               // as of this frame
static uint64_t g_notes = 0, g_new_notes = 0;            // rows that are only text, one bit each: last frame's, this frame's
static uint64_t g_person = 0;                            // the friend on the selected row
static bool g_fresh = true;                              // the page was just opened

static void go(Page page) { g_page = page; g_sel = g_first = 0; g_person = 0; g_fresh = true; }
static bool has_lobby() { return g_lobby.state != SteamLobby::None; }
// The other player in the lobby, the first of them if there are more. Null while nobody else is in.
static const SteamPlayer* partner() {
    for (auto& p : g_lobby.players) if (!p.me) return &p;
    return nullptr;
}
static bool all_ready() { return std::all_of(g_lobby.players.begin(), g_lobby.players.end(), [](auto& p) { return p.me || p.ready; }); }  // for the host to start
static bool lobby_full() { return (int)g_lobby.players.size() >= g_lobby.places; }
static std::string dots() { return std::string(1 + GetTickCount64() / 400 % 3, '.'); }

// One card in the look of the game's "slides" (its Chapters and New Game menus).
static void slide(float x, bool dark) {
    g_card = x;
    g_flip = dark;
    box(x, kTop, kCardW, kCardH, color(kPaper, .97f), 12);
    dirt(x, kTop, kCardW, kCardH, color(0x1C2935, .9f), 12);
    box(x + 22, kTop, 90, 19, color(0x101316));
    const ImVec2 arrow = px(x + 34, kTop + 9.5f);
    const float s = g_scale;
    g_dl->AddTriangleFilled(ImVec2(arrow.x, arrow.y), ImVec2(arrow.x + 10 * s, arrow.y - 4 * s), ImVec2(arrow.x + 10 * s, arrow.y + 4 * s), color(kText));
    text(x + 60, kTop + 3, 13, color(kText), tr("CO-OP", "КООП"));
    text(x + 122, kTop + 3, 13, color(0x434C54), dark ? tr("SLIDE 002.B", "СЛАЙД 002.Б") : tr("SLIDE 002.A", "СЛАЙД 002.А"));
    if (!dark) return;
    box(x + 18, kTop + 27, kCardW - 36, kCardH - 47, color(kBlack, .98f));
    dirt(x + 18, kTop + 27, kCardW - 36, kCardH - 47, color(0xA9B7C4, .3f));
}

static void begin_page(const std::string& title) {
    slide(g_x, false);
    text(g_x + 51, kTop + 42, 25, color(kInk), title, g_bold);
    box(g_x + 30, kList, 6, kVisible * kRowH, color(0x6C7780));
    if (g_fresh) { g_rows = 1; g_notes = 0; g_fresh = false; }
    auto is_note = [](int i) { return i < 64 && (g_notes >> i & 1); };
    const int step = g_ev == EV_UP ? g_rows - 1 : g_ev == EV_DOWN ? 1 : 0;
    g_sel = (std::clamp(g_sel, 0, g_rows - 1) + step) % g_rows;
    for (int i = 0; i < g_rows && is_note(g_sel); ++i) g_sel = (g_sel + (step ? step : 1)) % g_rows;
    int top = g_sel, bottom = g_sel;
    while (top > 0 && is_note(top - 1)) --top;  // the heading above the first entry stays in view, and the text below the last
    while (bottom < g_rows - 1 && is_note(bottom + 1)) ++bottom;
    g_first = std::clamp(g_first, (std::max)(0, bottom - kVisible + 1), top);
    g_row = 0;
    g_new_notes = 0;
}

// Text between the rows. It can't be selected and takes as many rows as it needs.
static void note(const std::string& t, bool heading = false) {
    constexpr float w = 312;
    const float size = heading ? 17.f : 19.f;
    const float h = (heading ? g_bold : g_medium)->CalcTextSizeA(roundf(size * g_scale), FLT_MAX, w * g_scale, t.c_str()).y / g_scale;
    const int i = g_row, rows = 1 + (int)((h - 1) / kRowH);
    for (; g_row < i + rows; ++g_row) if (g_row < 64) g_new_notes |= 1ull << g_row;
    if (i < g_first || g_row > g_first + kVisible) return;
    const float y = kList + (i - g_first) * kRowH;
    text(g_x + 53, y + (heading ? kRowH - h - 4 : (std::max)(-3.f, (rows * kRowH - h) / 2 - 4)), size, color(0x46515B), t, heading ? g_bold : g_medium, w);
}

// Draws the next row and tells whether the player picked it (*clicked: with the mouse).
static bool row(const std::string& label, const std::string& right = "", bool enabled = true, bool* clicked = nullptr) {
    const int i = g_row++;
    if (i < g_first || i >= g_first + kVisible) return false;
    const float x = g_x + 43, y = kList + (i - g_first) * kRowH, w = 346;
    const bool over = mouse_in(x, y, w, kRowH), click = over && g_ev == EV_CLICK;
    if (over && (g_mouse_moved || click)) g_sel = i;
    if (clicked) *clicked = click;
    const bool selected = i == g_sel;
    if (selected) {
        box(x, y + 1, w, kRowH - 2, color(kBar, .96f));
        dirt(x, y + 1, w, kRowH - 2, color(kWhite, .28f));
    }
    const ImU32 ink = !enabled ? color(selected ? 0xA9B2BA : 0x7C868E) : color(selected ? kWhite : kInk);
    const float rw = right.empty() ? 0 : text_width(19, right) + 14;
    text(x + 10, y + 10, 25, ink, fit(label, 25, w - 20 - rw));
    if (rw) text(x + w + 4 - rw, y + 13.5f, 19, ink, right);
    return enabled && (click || (selected && g_ev == EV_OK));
}

// Footer with the key names. Returns true when the player wants to go back.
static bool end_page(const char* ok, const char* back) {
    g_rows = (std::max)(1, g_row);
    g_notes = g_new_notes;
    const float mid = g_x + 208, s = g_scale;
    auto more = [&](float y, float dir) {  // the list goes on in this direction
        const ImVec2 p = px(mid, y);
        g_dl->AddTriangleFilled(ImVec2(p.x, p.y + 7 * dir * s), ImVec2(p.x - 9 * s, p.y), ImVec2(p.x + 9 * s, p.y), color(kInk));
    };
    if (g_first > 0) more(kList - 5, -1);
    if (g_first + kVisible < g_rows) more(kList + kVisible * kRowH + 5, 1);
    const float y = kTop + kCardH - 82, middle = y + 42;
    box(g_x, y, kCardW, 82, color(kBlack), 12, ImDrawFlags_RoundBottom);
    dirt(g_x, y, kCardW, 82, color(0xB4531C, .45f), 12, ImDrawFlags_RoundBottom);
    prompt(g_x + 62, middle, "(Enter)", "A", ok);
    const float left = g_x + 246, w = prompt(left, middle, "(Esc)", "B", back);
    return g_ev == EV_BACK || (g_ev == EV_CLICK && mouse_in(left - 10, y, w + 20, 82));
}

static void detail(const std::string& title) {
    const float x = g_x + kCardW + 22;
    slide(x, true);
    text(x + 38, kTop + 44, 25, color(kWhite), fit(title, 25, kCardW - 76), g_bold);
    box(x + 38, kTop + 78, kCardW - 76, 1.5f, color(kWhite, .35f));
    g_detail_y = kTop + 96;
}
static void para(const std::string& t) {
    g_detail_y += text(g_x + kCardW + 60, g_detail_y, 21.5f, color(kText), t, g_medium, kCardW - 80) + 14;
}
static void fact(const std::string& name, const std::string& value) {
    text(g_x + kCardW + 60, g_detail_y, 21.5f, color(kGrey), name);
    text(g_x + kCardW + 194, g_detail_y, 21.5f, color(kWhite), fit(value, 21.5f, 205));
    g_detail_y += 29;
}

// The story as a metro line with one stop per level, on a map like the ones on the game's chapter cards.
static void metro_line(int level, float h = 170) {
    constexpr int n = (int)std::size(kLevels);
    const float x = g_x + kCardW + 60, w = kCardW - 76, y = g_detail_y;
    const ImU32 grid = color(kWhite, .09f);
    for (int i = 1; i < 4; ++i) g_dl->AddLineV(px(x + w * i / 4, 0).x, px(0, y).y, px(0, y + h).y, grid, g_scale);
    for (int i = 1; i < 3; ++i) g_dl->AddLineH(px(x, 0).x, px(x + w, 0).x, px(0, y + h * i / 3).y, grid, g_scale);
    g_dl->AddRect(px(x, y), px(x + w, y + h), color(kWhite, .35f), 0, 1.3f * g_scale);
    auto stop = [&](int i) { const float t = i / (n - 1.f); return px(x + 20 + t * (w - 40), y + h * (.62f - .3f * sinf(t * 7 - 1) * (1.1f - t) - .22f * t)); };
    for (int i = 1; i < n; ++i) g_dl->AddLine(stop(i - 1), stop(i), color(kWhite, i <= level ? .95f : .2f), 3.5f * g_scale);
    for (int i = 0; i < n; ++i) g_dl->AddCircleFilled(stop(i), 3 * g_scale, color(i <= level ? kWhite : 0x4A4E52));
    const ImVec2 p = stop(level);
    for (auto [r, c] : {std::pair(11.f, kWhite), std::pair(7.5f, kBlack), std::pair(4.5f, kWhite)}) {
        const float d = r * g_scale;
        g_dl->AddQuadFilled(ImVec2(p.x, p.y - d), ImVec2(p.x + d, p.y), ImVec2(p.x, p.y + d), ImVec2(p.x - d, p.y), color(c));
    }
    g_detail_y += h + 18;
}

// The save folder, asked through Steam as the game does it.
template <class F> static F steam_function(const char* name) {
    HMODULE steam = GetModuleHandleA("steam_api64.dll");
    return steam ? (F)GetProcAddress(steam, name) : nullptr;
}
static void* steam_storage() {
    for (const char* version : {"SteamAPI_SteamRemoteStorage_v016", "SteamAPI_SteamRemoteStorage_v014"})
        if (auto get = steam_function<void* (*)()>(version))
            if (void* storage = get()) return storage;
    return nullptr;
}
// Without Steam (the versions of Epic Games and GOG) the saves are files, in a folder whose path the game writes to this address at its start.
static bool saves_are_files() { return !GetModuleHandleA("steam_api64.dll"); }
static std::wstring save_file(const std::string& name) { return &at<wchar_t>(g_exe, 0xF41DC0) + (L"2033_" + std::wstring(name.begin(), name.end())); }
static int64_t save_time(const std::string& name) {  // 0: there is none
    if (struct _stat64 file; saves_are_files()) return _wstat64(save_file(name).c_str(), &file) ? 0 : file.st_mtime;
    void* storage = steam_storage();
    auto time_of = steam_function<int64_t (*)(void*, const char*)>("SteamAPI_ISteamRemoteStorage_GetFileTimestamp");
    return storage && time_of ? time_of(storage, ("2033_" + name).c_str()) : 0;
}

// How hard the story is: the choices of the game's own NEW GAME menu, with its numbers.
struct Rules { int difficulty = 1; bool survival = false; };
static const struct { int value; const char *name, *name_ru, *about, *about_ru; } kDifficulties[] = {
    {1, "NORMAL", "НОРМАЛЬНО", "A fight that forgives a mistake or two.", "Бой, который прощает пару ошибок."},
    {2, "HARDCORE", "ХАРДКОР", "Every shot at you is meant, and supplies run short.", "Каждый выстрел в вас опасен, припасов не хватает."},
    {4, "RANGER", "РЕЙНДЖЕР", "No crosshair and hardly any display. A few hits kill you, and your enemies too.", "Без прицела и почти без интерфейса. Пара попаданий убивает и вас, и врагов."},
    {5, "RANGER HARDCORE", "РЕЙНДЖЕР ХАРДКОР", "As RANGER, with even less to find and no help on the screen at all.", "Как РЕЙНДЖЕР, но припасов ещё меньше и на экране вообще нет подсказок."}};
static std::string difficulty_name(int value) {
    for (auto& d : kDifficulties) if (d.value == value) return is_ru() ? d.name_ru : d.name;
    return !value ? tr("EASY", "ЛЁГКАЯ") : value == 3 ? tr("RANGER EASY", "РЕЙНДЖЕР ЛЁГКАЯ") : "";  // the game has these two, but offers them nowhere
}
static const char* style_name(bool survival) { return survival ? tr("SURVIVAL", "ВЫЖИВАНИЕ") : tr("SPARTAN", "СПАРТАНЕЦ"); }
static std::string rules_name(int difficulty, bool survival) {  // "HARDCORE, SURVIVAL"; "" for a save from before we wrote it down
    const std::string name = difficulty_name(difficulty);
    return name.empty() ? "" : name + ", " + style_name(survival);
}
static Rules g_rules;  // picked last; the ini keeps it

struct Save { std::string name; int64_t time = 0; std::string level; int difficulty = -1; bool survival = false; };
// The co-op game goes on from here: the last checkpoint, or the state saved when hosting began. The single-player saves are left alone.
static Save newest_save(const Save& known = {}) {
    Save best{"coop_session"};
    for (const char* name : {"coop_auto_save", "coop_session"})
        if (int64_t t = save_time(name); t > best.time) best = {name, t};
    if (!best.time) return best;
    // a save begins with its level's path, "2033\l04_riga", readable also in a packed one
    char head[160] = {};
    if (!known.level.empty() && best.name == known.name && best.time == known.time) best.level = known.level;  // read each once: the game cannot write a file that we have open
    else if (saves_are_files()) std::ifstream(save_file(best.name), std::ios::binary).read(head, sizeof(head));
    else if (auto read = steam_function<int32_t (*)(void*, const char*, void*, int32_t)>("SteamAPI_ISteamRemoteStorage_FileRead"))
        read(steam_storage(), ("2033_" + best.name).c_str(), head, sizeof(head));
    for (auto& l : kLevels) {
        const std::string path = std::string("2033\\") + l.id;
        if (std::search(head, std::end(head), path.c_str(), path.c_str() + path.size() + 1) != std::end(head)) best.level = l.id;
    }
    char rules[16] = {};
    GetPrivateProfileStringA("saves", best.name.c_str(), "", rules, sizeof(rules), g_ini.c_str());
    if (int difficulty, survival; sscanf_s(rules, "%d %d", &difficulty, &survival) == 2) best.difficulty = difficulty, best.survival = survival != 0;
    return best;
}
// The game's saves hold the play style only: to the game the difficulty is a setting like the volume. A co-op game goes on with its own.
void ui_rules_of_save(const char* name) {
    const std::string rules = std::to_string(at<uint8_t>(g_exe, kDifficulty)) + " " + std::to_string(at<uint8_t>(g_exe, kSurvival));
    WritePrivateProfileStringA("saves", name, rules.c_str(), g_ini.c_str());
}
bool ui_save_there(const std::string& name) {
    if (saves_are_files()) return save_time(name);
    auto exists = steam_function<bool (*)(void*, const char*)>("SteamAPI_ISteamRemoteStorage_FileExists");
    void* storage = steam_storage();
    return storage && exists && exists(storage, ("2033_" + name).c_str());
}
// The same, looked up every two seconds.
static const Save& checkpoint() {
    static Save save;
    static uint64_t next = 0;
    if (GetTickCount64() >= next) { save = newest_save(save); next = GetTickCount64() + 2000; }
    return save;
}

std::string ui_newest_save() { return newest_save().name; }
std::string ui_level_name(const std::string& id) { return level_name(id); }
bool ui_level_known(const std::string& id) { return std::any_of(std::begin(kLevels), std::end(kLevels), [&](auto& l) { return id == l.id; }); }

// The levels a host can start: those the story has reached, looked up every two seconds. When a level ends, the game writes the
// player's belongings to "2033_<next level>.player" (a co-op game: "2033_coop_<next level>.player"), and its own CHAPTERS menu goes by
// these files. Without them the player starts with nothing and suffocates on the surface. The first two levels need none, and the very first is NEW GAME.
static const std::vector<int>& reached_levels() {
    static std::vector<int> levels;
    static uint64_t next = 0;
    if (GetTickCount64() < next) return levels;
    next = GetTickCount64() + 2000;
    levels.clear();
    const bool unknown = !saves_are_files() && !steam_storage();
    for (int i = 1; i < (int)std::size(kLevels); ++i)
        if (const std::string file = kLevels[i].id + std::string(".player"); i < 2 || unknown || ui_save_there(file) || ui_save_there("coop_" + file)) levels.push_back(i);
    return levels;
}

static void host(const std::string& commands) {
    g_hosting = true;
    g_pick_level = commands == "@host_next";
    g_started = GetTickCount64();
    coop_run("@pass_title;" + commands);
    g_open = false;
}

// What a host can play. In a lobby it is picked first and started later.
struct Pick {
    enum { Here, Checkpoint, GameMenu, Level } kind = Here;
    int level = 0;
    Rules rules{};  // Level
};
static Pick g_pick, g_begin;  // g_begin: the level whose rules the player is choosing
static bool g_alone = false;  // started without a partner

// The lobby's pick, or the next best thing when it is not there (any more).
static Pick lobby_pick(const CoopStatus& st) {
    Pick p = g_pick;
    if (p.kind == Pick::Here && st.phase != CoopPhase::Level) p.kind = Pick::Checkpoint;
    if (p.kind == Pick::Checkpoint && !checkpoint().time) p = {Pick::Level, 0, g_rules};
    return p;
}
static std::string pick_rules(const Pick& p, const CoopStatus& st) {
    return p.kind == Pick::Here ? rules_name(st.difficulty, st.survival) : p.kind == Pick::Checkpoint ? rules_name(checkpoint().difficulty, checkpoint().survival) : p.kind == Pick::Level ? rules_name(p.rules.difficulty, p.rules.survival) : "";
}
static std::string pick_name(const Pick& p, const CoopStatus& st) {
    switch (p.kind) {
        case Pick::Here: return level_name(st.level);
        case Pick::Checkpoint: return std::string(tr("LAST CHECKPOINT", "ПОСЛЕДНЯЯ ТОЧКА")) + (checkpoint().level.empty() ? "" : ": " + level_name(checkpoint().level));
        case Pick::GameMenu: return tr("FROM THE GAME'S MENU", "ИЗ МЕНЮ ИГРЫ");
        default: return (p.level ? "" : tr("NEW GAME: ", "НОВАЯ ИГРА: ")) + std::string(level_title(p.level));
    }
}
// wait: the level stands still at its start until the partner is in.
static void host(const Pick& p, bool wait) {
    g_alone = !wait;
    const std::string begin = wait ? "@lobby -1 " + std::to_string((std::max)((int)g_lobby.players.size() - 1, 1)) + ";" : "";
    switch (p.kind) {
        case Pick::Here: return host("@host");
        case Pick::Checkpoint: return host(begin + "@own_saves;" + (checkpoint().difficulty < 0 ? "" : "g_game_difficulty " + std::to_string(checkpoint().difficulty) + ";") + "gameload " + checkpoint().name + ";@wait_log mapstate_loaded_and_waiting 60;@wait 1;@finish_load;@wait 1;@unpause_all;@host_next");
        case Pick::GameMenu: return host("@host_next");
        default: {  // the rules twice: for the load, and after it, as the player has brought along what they had
            const std::string rules = "g_game_difficulty " + std::to_string(p.rules.difficulty) + ";@survival " + std::to_string(p.rules.survival) + ";";
            return host(begin + "disconnect;@own_saves;" + rules + "server;map 2033\\" + kLevels[p.level].id + ";@wait_log mapstate_loaded_and_waiting 90;@wait 1;" + rules +
                        "@finish_load;@wait 1;@unpause_all;@host_next");
        }
    }
}

static void join(const std::string& address, const std::string& name) {
    g_join_address = address;
    g_join_name = name;
    g_joining = true;
    g_answered = false;
    g_started = GetTickCount64();
    coop_run("@pass_title;@join " + address);
    go(P_CONNECT);
}

static void leave() {
    g_joining = g_hosting = false;
    coop_run("@leave");
}

// Hosting, and the level stands still at its start until the partner is in ("@lobby").
static bool in_lobby(const CoopStatus& st) { return st.phase == CoopPhase::Waiting && st.players < (std::max)((int)g_lobby.players.size(), 2) && (st.host || g_hosting); }

static const char* phase_text(const CoopStatus& st) {
    switch (st.phase) {
        case CoopPhase::Connecting: return tr("CONNECTING", "ПОДКЛЮЧЕНИЕ");
        case CoopPhase::Loading: return tr("LOADING", "ЗАГРУЗКА");
        case CoopPhase::Waiting: return in_lobby(st) ? tr("WAITING FOR A PARTNER", "ОЖИДАНИЕ НАПАРНИКА") : st.partner_paused ? tr("PARTNER PAUSED", "НАПАРНИК НА ПАУЗЕ") : tr("PARTNER IS LOADING", "НАПАРНИК ЗАГРУЖАЕТСЯ");
        case CoopPhase::Hosting: return tr("WAITING FOR A PARTNER", "ОЖИДАНИЕ НАПАРНИКА");
        case CoopPhase::Playing: return tr("IN GAME", "В ИГРЕ");
        default: return tr("STARTS WITH YOUR LEVEL", "НАЧНЁТСЯ С ВАШЕГО УРОВНЯ");
    }
}

// The game's window and mouse, and what friends see. The ini keeps it, and the game's user.cfg the window.
static void page_settings() {
    begin_page(tr("SETTINGS", "НАСТРОЙКИ"));
    const bool epic = GetModuleHandleA("EOSSDK-Win64-Shipping.dll");
    int about = 0;  // which row is selected, for the detail card
    const auto here = [&](int id) { if (g_row == g_sel) about = id; };
    const auto toggle = [](const char* label, const char* key, std::atomic<bool>& on) {
        if (!row(label, on ? tr("ON", "ВКЛ") : tr("OFF", "ВЫКЛ"))) return;
        on = !on;
        WritePrivateProfileStringA("coop", key, on ? "true" : "false", g_ini.c_str());
    };
    note(tr("SCREEN AND MOUSE", "ЭКРАН И МЫШЬ"), true);
    const Display display = display_mode();
    here(0);
    if (row(tr("DISPLAY", "ЭКРАН"), display == Display::Fullscreen ? tr("FULL SCREEN", "ПОЛНЫЙ ЭКРАН") : display == Display::Borderless ? tr("BORDERLESS", "БЕЗ РАМКИ") : tr("WINDOW", "ОКНО"))) display_set((Display)(((int)display + 1) % 3));
    here(1);
    if (row(tr("FIELD OF VIEW", "ПОЛЕ ЗРЕНИЯ"), std::to_string(fov()))) fov_set(fov() >= 110 ? 80 : (fov() / 10 + 1) * 10);
    here(2);
    if (row(tr("RAW MOUSE", "RAW ВВОД"), raw_mouse() ? tr("ON", "ВКЛ") : tr("OFF", "ВЫКЛ"))) raw_mouse_set(!raw_mouse());
    here(5);
    if (row(tr("LANGUAGE", "ЯЗЫК"), lang_name(current_lang()))) lang_set(is_ru() ? Lang::En : Lang::Ru, g_ini);
    note(tr("SHOW FRIENDS WHAT YOU PLAY", "ПОКАЗЫВАТЬ ДРУЗЬЯМ, ВО ЧТО ИГРАЕТЕ"), true);
    here(3);
    toggle("DISCORD", "discord_status", g_show_discord);
    here(4);
    if (epic) toggle("EPIC GAMES", "epic_status", g_show_epic);
    else if (!saves_are_files()) toggle("STEAM", "steam_status", g_show_steam);  // GOG's version has neither
    if (end_page(tr("CHANGE", "ИЗМЕНИТЬ"), tr("BACK", "НАЗАД"))) go(P_MAIN);

    if (about == 5) {
        detail(tr("LANGUAGE", "ЯЗЫК"));
        para(tr("Language of the co-op menu, notices and friend status. Changes apply immediately and are saved in metro_coop.ini.",
                "Язык кооп-меню, уведомлений и статуса для друзей. Меняется сразу и сохраняется в metro_coop.ini."));
        return;
    }
    if (about < 3) {
        detail(about == 0 ? tr("DISPLAY", "ЭКРАН") : about == 1 ? tr("FIELD OF VIEW", "ПОЛЕ ЗРЕНИЯ") : tr("RAW MOUSE", "RAW ВВОД"));
        para(about == 1 ? tr("How much you see from side to side, in degrees on a 16:9 screen; a wider screen shows more. The game's own is 80. Above it you see where the sleeve ends when you aim a revolver.",
                             "Угол обзора по горизонтали на экране 16:9; на более широком экране видно больше. Стандарт игры — 80. Выше видно край рукава при прицеливании из револьвера.")
             : about == 2 ? tr("On: the view turns exactly as far as you move the mouse. Off: as the game does it, with a little smoothing, and with acceleration once the sensitivity is above the middle.",
                               "Вкл: камера поворачивается ровно на движение мыши. Выкл: как в самой игре, со сглаживанием и ускорением выше средней чувствительности.")
             : display == Display::Fullscreen ? tr("The game has the screen for itself. Switching to other programs takes a moment.",
                                                   "Игра занимает весь экран. Переключение в другие программы занимает момент.")
             : display == Display::Borderless ? tr("Looks like full screen, in the size of your screen, and you switch to other programs at once.",
                                                   "Выглядит как полный экран, но позволяет мгновенно переключаться в другие программы.")
                                              : tr("A window with a frame. Its size is the resolution in the game's own options.",
                                                   "Окно с рамкой. Размер задаётся разрешением в настройках самой игры."));
        if (!about) para(tr("Alt+Enter switches to a window and back.", "Alt+Enter переключает окно и полный экран."));
        return;
    }
    const bool store = about == 4;
    detail(!store ? "DISCORD" : epic ? "EPIC GAMES" : "STEAM");
    para(!store ? tr("Your profile shows your level, co-op or single player, how many players are in, and how long you have been playing.",
                     "В профиле показываются уровень, режим (кооп или соло), число игроков и время в игре.")
         : epic ? tr("Your friends on Epic Games see your level, co-op or single player, and how many players are in.",
                     "Друзья в Epic Games видят ваш уровень, режим и число игроков.")
                : tr("A friend who right-clicks your name and picks \"View game info\" sees your level, co-op or single player, and how many players are in. The friends list itself only "
                     "says which game you play: Steam takes such texts from a game's publisher alone.",
                     "Друг может нажать правой кнопкой на ваш ник и выбрать «О игре», чтобы увидеть уровень, режим и число игроков. В общем списке друзей видно только название игры — ограничение Steam."));
    if (!(!store ? g_show_discord : epic ? g_show_epic : g_show_steam))
        para(store ? tr("Off: friends only see which game you play.", "Выкл: друзья видят только название игры.")
                   : tr("Off: the mod tells Discord nothing. Discord may still show the game by itself.", "Выкл: мод ничего не передаёт в Discord."));
    else if (const std::string now = presence_text(); !now.empty()) para(std::string(tr("Now: ", "Сейчас: ")) + now);
}
static const char* about_settings() {
    return tr("Full screen, borderless or a window, field of view, raw mouse, language, and whether your friends see what you play.",
              "Режим экрана, поле зрения, RAW ввод, язык и статус для друзей.");
}

// What happens when a player dies is the host's choice. The ini keeps it.
static const char* rule_name(bool revive) { return revive ? tr("REVIVE", "ОЖИВЛЕНИЕ") : tr("CHECKPOINT", "КОНТРОЛЬНАЯ ТОЧКА"); }
static bool rule_row() {  // true: it is selected
    const bool selected = g_row == g_sel, on = !engine_revive();
    if (row(tr("IF ONE DIES", "ПРИ СМЕРТИ"), rule_name(!on))) {
        engine_set_revive(on);
        WritePrivateProfileStringA("coop", "revive", on ? "true" : "false", g_ini.c_str());
    }
    return selected;
}
static std::string about_rule() {
    return engine_revive() ? std::string(tr("Who is shot goes down instead of dying, and there are ", "Поверженный игрок падает, но не погибает: есть ")) + std::to_string(kDownSeconds) +
                                 tr(" seconds to help them up. If nobody comes, all of you go back to the last checkpoint.", " сек., чтобы поднять его. Если никто не успеет, все вернутся к контрольной точке.")
                           : tr("As in the story: when one of you dies, all of you go back to the last checkpoint.", "Как в сюжете: если один погибает, все возвращаются к последней контрольной точке.");
}

static void page_session(const CoopStatus& st) {
    begin_page(st.host || g_hosting ? tr("YOU ARE HOSTING", "ВЫ — ХОСТ") : tr("YOU JOINED A GAME", "ВЫ В ИГРЕ"));
    const bool lobby = in_lobby(st);
    const bool invite = st.host && st.players < st.places && (has_lobby() ? !lobby_full() : steam_problem().empty());
    int about = 0;  // which row is selected, for the detail card
    auto item = [&](int id, const std::string& label, bool enabled = true) { if (g_row == g_sel) about = id; return row(label, "", enabled); };
    // first, so that a key pressed too often on the loading screen starts nothing
    if (lobby) item(5, std::string(tr("WAITING", "ОЖИДАНИЕ")) + dots(), false);
    else if (item(0, tr("RESUME", "ПРОДОЛЖИТЬ"))) g_open = false;
    if (st.phase == CoopPhase::Waiting && item(1, lobby ? tr("START WITHOUT PARTNER", "НАЧАТЬ БЕЗ НАПАРНИКА") : tr("GO ON WITHOUT WAITING", "НЕ ЖДАТЬ"))) { coop_run("@nowait"); g_open = false; }
    if (st.phase == CoopPhase::Playing && item(2, tr("GO TO MY PARTNER", "К НАПАРНИКУ"))) { coop_run("@tohost"); g_open = false; }
    if (invite && item(3, tr("INVITE FRIENDS", "ПРИГЛАСИТЬ ДРУЗЕЙ"))) {
        if (!has_lobby()) steam_create_lobby();  // hosted over LAN / DIRECT IP so far
        go(P_INVITE);
    }
    if (st.host && rule_row()) about = 7;
    if (item(6, tr("SETTINGS", "НАСТРОЙКИ"))) go(P_SETTINGS);
    if (item(4, tr("LEAVE THE SESSION", "ПОКИНУТЬ СЕССИЮ"))) go(P_LEAVE);
    if (end_page(tr("SELECT", "ВЫБРАТЬ"), tr("CLOSE", "ЗАКРЫТЬ"))) g_open = false;

    detail(tr("SESSION", "СЕССИЯ"));
    fact(tr("STATUS", "СТАТУС"), phase_text(st));
    if (!st.level.empty()) fact(tr("LEVEL", "УРОВЕНЬ"), level_name(st.level));
    fact(tr("PLAYERS", "ИГРОКИ"), std::to_string(st.players) + tr(" OF ", " ИЗ ") + std::to_string(st.places));
    if (st.players > 1 && st.ping_ms >= 0) fact(st.players > 2 ? tr("HIGHEST PING", "МАКС. ПИНГ") : tr("PARTNER PING", "ПИНГ НАПАРНИКА"), std::to_string(st.ping_ms) + tr(" MS", " МС"));
    if (st.players > 1) fact(tr("CHAT", "ЧАТ"), "ENTER");
    if (st.difficulty >= 0) fact(tr("DIFFICULTY", "СЛОЖНОСТЬ"), difficulty_name(st.difficulty)), fact(tr("PLAY STYLE", "СТИЛЬ ИГРЫ"), style_name(st.survival));
    if (st.host || st.players > 1) fact(tr("IF ONE DIES", "ПРИ СМЕРТИ"), rule_name(st.revive));
    static std::string own;
    static uint64_t next = 0;
    if (GetTickCount64() >= next) { own = lan_own_address(); next = GetTickCount64() + 5000; }
    if (st.host && (!has_lobby() || st.places > 2) && !own.empty()) fact(tr("ADDRESS", "АДРЕС"), own);
    g_detail_y += 12;
    if (about == 5) para(tr("Waiting for your partner. The level starts when they are in.", "Ожидание напарника. Уровень начнётся, когда он зайдёт."));
    if (about == 1) para(lobby ? tr("The level starts now. Your partner can still join later.", "Уровень начнётся сейчас. Напарник сможет зайти позже.")
                               : tr("Your partner is still loading or has paused. The game goes on without them.", "Напарник ещё загружается или на паузе. Игра пойдёт дальше."));
    else if (about == 2) para(tr("Moves you next to your partner. Use it when you are stuck or left behind.", "Переносит вас к напарнику, если вы застряли или отстали."));
    else if (about == 4) para(tr("Ends the co-op session and goes back to the main menu.", "Завершает кооп-сессию и возвращает в главное меню."));
    else if (about == 3) para(tr("There is a free place. A friend who accepts your invite gets right into this level.", "Есть свободное место. Приглашённый друг сразу попадёт на этот уровень."));
    else if (about == 6) para(about_settings());
    else if (about == 7) para(about_rule());
    else if (st.host && st.players < 2 && partner()) para(partner()->name + tr(" is on the way into your level.", " подключается к вашему уровню."));
    else if (has_lobby()) return;
    else if (!st.host && g_hosting) para(tr("Your partner can join as soon as your level runs.", "Напарник сможет подключиться, как только уровень загрузится."));
    else if (st.host && st.players < 2)
        para(tr("Your partner opens this menu and picks LAN / DIRECT IP, JOIN A GAME. On the same network your game is in the list. Over the "
                "internet they need your public address, and your router must forward UDP port 1000 to this PC.",
                "Напарник открывает это меню: «СЕТЬ / ПО IP» → «ПОДКЛЮЧИТЬСЯ». В локальной сети игра появится в списке. Через интернет нужен ваш внешний IP и проброшенный UDP порт 1000."));
}

// A list of friends changes by itself: the cursor stays on the same person, or on the same entry below the list. first: the row of
// the first friend, after: how many entries are below the list, up to the page's last one.
static void follow_person(const std::vector<SteamFriend>& friends, int first, int after) {
    const int from_end = g_fresh ? after : g_rows - 1 - g_sel;
    g_rows = first + (std::max)(1, (int)friends.size()) + after;  // 1: "nobody"
    if (from_end < after) g_sel = g_rows - 1 - from_end;
    for (int i = 0; g_person && i < (int)friends.size(); ++i)
        if (friends[i].id == g_person) { g_sel = first + i; return; }
}
static const SteamFriend* selected_person(const std::vector<SteamFriend>& friends, int first) {
    const int i = g_sel - first;
    const SteamFriend* f = i >= 0 && i < (int)friends.size() ? &friends[i] : nullptr;
    g_person = f ? f->id : 0;
    return f;
}

static void page_start(const CoopStatus& st) {
    const std::string problem = steam_problem();
    const bool level = st.phase == CoopPhase::Level, loading = st.phase == CoopPhase::Loading;
    std::vector<SteamFriend> friends;
    if (problem.empty()) friends = steam_friends();
    std::erase_if(friends, [](const SteamFriend& f) { return !f.lobby; });
    const int create = level, first = create + 2;  // rows above the friends: RESUME, CREATE LOBBY and the heading
    if (problem.empty()) follow_person(friends, first, 2);
    begin_page(tr("PLAY WITH A PARTNER", "ИГРАТЬ С НАПАРНИКОМ"));
    if (level && row(tr("RESUME", "ПРОДОЛЖИТЬ"))) g_open = false;
    if (row(tr("CREATE LOBBY", "СОЗДАТЬ ЛОББИ"), "", problem.empty() && !loading)) steam_create_lobby();
    if (!problem.empty()) note(problem);
    else {
        note(tr("FRIENDS PLAYING CO-OP", "ДРУЗЬЯ В КООПЕ"), true);
        for (auto& f : friends) if (row(f.name, tr("JOIN", "ВОЙТИ"), !loading)) steam_join_lobby(f.lobby);
        if (friends.empty()) note(tr("Nobody right now", "Сейчас никого"));
    }
    const bool on_lan = g_row == g_sel;
    if (row(tr("LAN / DIRECT IP", "СЕТЬ / ПО IP"))) go(P_LAN);
    const bool on_settings = g_row == g_sel;
    if (row(tr("SETTINGS", "НАСТРОЙКИ"))) go(P_SETTINGS);
    if (end_page(tr("SELECT", "ВЫБРАТЬ"), tr("CLOSE", "ЗАКРЫТЬ"))) g_open = false;

    if (const SteamFriend* f = selected_person(friends, first)) {
        detail(f->name);
        para(tr("Has a lobby with a free place. Join it, press ready, and the host starts the game.",
                "Есть свободное место в лобби. Подключайтесь, нажмите «Готов», и хост запустит игру."));
    } else if (on_lan) {
        detail(tr("WITHOUT STEAM", "БЕЗ STEAM"));
        para(tr("For two PCs on the same network. It works over the internet too, with the host's address and an open port.",
                "Для локальной сети. Работает и через интернет по IP хоста с открытым портом."));
    } else if (on_settings) {
        detail(tr("SETTINGS", "НАСТРОЙКИ"));
        para(about_settings());
    } else if (g_sel == create) {
        detail(tr("CREATE LOBBY", "СОЗДАТЬ ЛОББИ"));
        if (!problem.empty()) para(tr("Without Steam you can still play together over LAN / DIRECT IP.",
                                      "Без Steam всё равно можно играть через «СЕТЬ / ПО IP»."));
        else {
            para(tr("A lobby for you and one or two friends. You choose what to play and invite them. When everybody is ready, you start the game.",
                    "Лобби для вас и 1–2 друзей. Выбирайте уровень, приглашайте и запускайте игру, когда все будут готовы."));
            para(tr("It runs over Steam. Nobody needs an address or an open port.",
                    "Работает через Steam. IP и проброс портов не нужны."));
        }
    } else {
        detail(tr("CO-OP", "КООП"));
        para(tr("Go on with your game.", "Продолжить игру."));
    }
}

// Without Steam: host here, or join a game on the network or by its address.
static void page_lan(const CoopStatus& st) {
    const bool level = st.phase == CoopPhase::Level, loading = st.phase == CoopPhase::Loading;
    begin_page(tr("LAN / DIRECT IP", "СЕТЬ / ПО IP"));
    if (level && row(tr("HOST THIS LEVEL", "СОЗДАТЬ НА ЭТОМ УРОВНЕ"))) host("@host");
    if (row(level ? tr("HOST ANOTHER LEVEL", "ДРУГОЙ УРОВЕНЬ") : tr("HOST A GAME", "СОЗДАТЬ ИГРУ"), "", !loading)) go(P_HOST);
    if (row(tr("JOIN A GAME", "ПОДКЛЮЧИТЬСЯ"), "", !loading)) go(P_JOIN);
    const bool on_rule = rule_row();
    if (end_page(tr("SELECT", "ВЫБРАТЬ"), tr("BACK", "НАЗАД"))) go(P_MAIN);

    detail(tr("WITHOUT STEAM", "БЕЗ STEAM"));
    if (on_rule) para(std::string(tr("Only when you host. ", "Только когда вы хост. ")) + about_rule());
    else if (level && g_sel == 0) para(tr("Your partner can join you right here, in the level you are playing now.",
                                          "Напарник сможет подключиться прямо на этот уровень."));
    else if (g_sel == (int)level) para(tr("You play your story and your partner joins it. Go on from your last checkpoint or start a level you have reached.",
                                          "Вы ведёте сюжет, а напарник подключается к вам. Можно продолжить с точки или выбрать открытый уровень."));
    else para(tr("Join your partner's story. Their game appears in a list if you are on the same network, or you type in their address.",
                 "Подключение к сюжету напарника. В одной сети игра появится в списке, иначе введите его IP."));
}

static void choose(const Pick& p) {
    if (!has_lobby()) return host(p, true);
    g_pick = p;
    go(P_MAIN);
}

static void page_host(const CoopStatus& st) {
    const bool lobby = has_lobby(), here = lobby && st.phase == CoopPhase::Level;
    const Save save = checkpoint();
    auto begin = [&](int level) { g_begin = {Pick::Level, level, g_rules}; go(P_RULES); };
    begin_page(lobby ? tr("WHAT TO PLAY", "ЧТО ЗАПУСТИТЬ") : tr("HOST A GAME", "СОЗДАТЬ ИГРУ"));
    if (here && row(tr("THIS LEVEL", "ЭТОТ УРОВЕНЬ"))) choose({Pick::Here});
    if (row(tr("LAST CHECKPOINT", "ПОСЛЕДНЯЯ ТОЧКА"), "", save.time != 0)) choose({Pick::Checkpoint});
    if (row(tr("NEW GAME", "НОВАЯ ИГРА"))) begin(0);
    if (row(tr("USE THE GAME'S MENU", "ИЗ МЕНЮ ИГРЫ"))) choose({Pick::GameMenu});
    const std::vector<int>& levels = reached_levels();
    for (int i : levels) if (row(level_title(i), chapter_name(kLevels[i].chapter))) begin(i);
    if (levels.size() < std::size(kLevels) - 1) note(tr("More levels appear once you reach them", "Остальные уровни появятся по мере прохождения"));
    if (end_page(lobby ? tr("SELECT", "ВЫБРАТЬ") : tr("START", "НАЧАТЬ"), tr("BACK", "НАЗАД"))) go(lobby ? P_MAIN : P_LAN);

    const int sel = g_sel - here;
    if (sel < 0) {
        detail(tr("THIS LEVEL", "ЭТОТ УРОВЕНЬ"));
        fact(tr("LEVEL", "УРОВЕНЬ"), level_name(st.level));
        g_detail_y += 8;
        para(tr("Your partner joins you right here, in the level you are playing now.",
                "Напарник подключится прямо сюда, на текущий уровень."));
    } else if (sel == 0) {
        detail(tr("LAST CHECKPOINT", "ПОСЛЕДНЯЯ ТОЧКА"));
        if (!save.time) { para(tr("There is no saved checkpoint yet.", "Сохранённых контрольных точек пока нет.")); return; }
        char when[32] = {};
        tm t = {};
        const time_t time = (time_t)save.time;
        if (!localtime_s(&t, &time)) strftime(when, sizeof(when), "%d.%m.%Y %H:%M", &t);
        if (!save.level.empty()) fact(tr("LEVEL", "УРОВЕНЬ"), level_name(save.level));
        fact(tr("SAVED", "СОХРАНЕНО"), when);
        if (save.difficulty >= 0) fact(tr("DIFFICULTY", "СЛОЖНОСТЬ"), difficulty_name(save.difficulty)), fact(tr("PLAY STYLE", "СТИЛЬ ИГРЫ"), style_name(save.survival));
        g_detail_y += 8;
        para(tr("Go on with your co-op story where you stopped, as soon as your partner is in.",
                "Продолжите совместное прохождение с места остановки, как только напарник зайдёт."));
    } else if (sel == 1) {
        detail(tr("NEW GAME", "НОВАЯ ИГРА"));
        para(tr("The story from its beginning, for all of you. You choose the difficulty next.",
                "Сюжет с самого начала для всех. Далее выберите сложность."));
        para(tr("Co-op has its own checkpoints. Your single-player game stays as it is.",
                "У коопа свои контрольные точки. Одиночное прохождение не затронется."));
    } else if (sel == 2) {
        detail(tr("YOUR SINGLE-PLAYER GAME", "ОДИНОЧНАЯ ИГРА"));
        para(tr("Load it in the game's own menu, with CONTINUE or CHAPTERS. Your partner joins you there.",
                "Загрузите её через меню самой игры («ПРОДОЛЖИТЬ» или «ГЛАВЫ»). Напарник подключится туда."));
        para(tr("From then on co-op has checkpoints of its own, and your single-player game stays where it was.",
                "Далее у коопа будут свои контрольные точки, а одиночное сохранение останется на месте."));
    } else {
        const int level = levels[(std::min)(sel - 3, (int)levels.size() - 1)];
        const std::string chapter = chapter_name(kLevels[level].chapter);
        detail((chapter.empty() ? "" : chapter + ": ") + level_title(level));
        metro_line(level);
        fact(tr("LEVEL", "УРОВЕНЬ"), std::to_string(level + 1) + tr(" OF ", " ИЗ ") + std::to_string(std::size(kLevels)));
        g_detail_y += 8;
        para(tr("This level from its beginning. You choose the difficulty next.",
                "Этот уровень с самого начала. Далее выберите сложность."));
    }
}

// A new game or a level from its beginning: how hard, as in the game's own menu.
static void page_rules() {
    Rules& r = g_begin.rules;
    if (std::exchange(g_fresh, false)) {  // the cursor starts on the last choice
        g_rows = (int)std::size(kDifficulties) + 2, g_notes = 2;
        for (int i = 0; i < (int)std::size(kDifficulties); ++i) if (kDifficulties[i].value == r.difficulty) g_sel = i + 2;
    }
    begin_page(g_begin.level ? level_title(g_begin.level) : tr("NEW GAME", "НОВАЯ ИГРА"));
    if (row(tr("PLAY STYLE", "СТИЛЬ ИГРЫ"), style_name(r.survival))) r.survival = !r.survival;
    note(tr("DIFFICULTY", "СЛОЖНОСТЬ"), true);
    bool chosen = false;
    for (auto& d : kDifficulties) if (row(is_ru() ? d.name_ru : d.name)) r.difficulty = d.value, chosen = true;
    if (end_page(!g_sel ? tr("CHANGE", "ИЗМЕНИТЬ") : has_lobby() ? tr("SELECT", "ВЫБРАТЬ") : tr("START", "НАЧАТЬ"), tr("BACK", "НАЗАД"))) return go(P_HOST);
    if (chosen) {
        g_rules = r;
        WritePrivateProfileStringA("coop", "difficulty", std::to_string(r.difficulty).c_str(), g_ini.c_str());
        WritePrivateProfileStringA("coop", "survival", r.survival ? "true" : "false", g_ini.c_str());
        return choose(g_begin);
    }
    const auto& d = kDifficulties[(std::max)(g_sel - 2, 0)];
    detail(g_sel ? (is_ru() ? d.name_ru : d.name) : style_name(r.survival));
    if (g_sel) para(is_ru() ? d.about_ru : d.about);
    else para(r.survival ? tr("As in the first Metro 2033: two guns instead of three, little ammunition and slow reloads. Stay in the dark.",
                              "Как в оригинальном Metro 2033: мало патронов, медленная перезарядка и стелс.")
                         : tr("As in Metro Last Light: three guns, quick reloads and enough ammunition to take on a room full of enemies.",
                              "Как в Metro: Last Light: быстрая перезарядка и достаточно патронов для активного боя."));
    para(tr("It counts for all of you, and your co-op game keeps it.",
            "Настройка действует на всех игроков и сохраняется для коопа."));
    if (const Save save = checkpoint(); save.time)
        para(std::string(tr("The new game takes the place of your last checkpoint", "Новая игра перезапишет последнюю контрольную точку")) +
             (save.level.empty() ? "." : " (" + level_name(save.level) + ")."));
}

// One of the places in the lobby, null = free.
static void place(const SteamPlayer* p) {
    const float x = g_x + kCardW + 60, w = kCardW - 76, y = g_detail_y, h = 50;
    box(x, y, w, h, color(kWhite, p ? .11f : .04f));
    dirt(x, y, w, h, color(kWhite, .14f));
    box(x, y, 5, h, p && p->ready ? color(kRed) : color(kWhite, .22f));
    g_detail_y += h + 8;
    if (!p) { text(x + 18, y + 14, 21.5f, color(kGrey), std::string(tr("Waiting for a partner", "Ожидание напарника")) + dots()); return; }
    const std::string state = p->ready ? tr("READY", "ГОТОВ") : tr("NOT READY", "НЕ ГОТОВ");
    const std::string host_tag = tr("HOST", "ХОСТ");
    const float sw = text_width(18, state, g_bold), tag = p->host ? text_width(15, host_tag, g_bold) + 12 : 0;
    text(x + w - 13 - sw, y + 16.5f, 18, color(p->ready ? kWhite : kGrey), state, g_bold);
    const std::string name = fit(p->name, 24, w - 18 - 13 - sw - 14 - (tag ? tag + 10 : 0));
    text(x + 18, y + 12.5f, 24, color(kWhite), name);
    if (!tag) return;
    const float tx = x + 18 + text_width(24, name) + 10;
    box(tx, y + 15.5f, tag, 20, color(kText), 3);
    text(tx + 6, y + 18, 15, color(kBlack), host_tag, g_bold);
}

static void page_lobby(const CoopStatus& st) {
    const SteamPlayer* other = partner();
    bool ready = false;
    for (auto& p : g_lobby.players) if (p.me) ready = p.ready;
    const SteamLobby::State state = g_lobby.state;
    const bool loading = st.phase == CoopPhase::Loading;  // the host started a level in the game's own menu
    begin_page(g_lobby.host ? tr("YOUR LOBBY", "ВАШЕ ЛОББИ") : tr("LOBBY", "ЛОББИ"));
    bool out = false;
    if (state == SteamLobby::Entering) {
        row(std::string(g_lobby.host ? tr("OPENING", "ОТКРЫТИЕ") : tr("JOINING", "ПОДКЛЮЧЕНИЕ")) + dots(), "", false);  // first, so that a second Enter does not cancel
        out = row(tr("CANCEL", "ОТМЕНА"));
    } else if (g_lobby.host) {
        const Pick pick = lobby_pick(st);
        if (row(tr("LEVEL", "УРОВЕНЬ"), pick.kind == Pick::Checkpoint ? tr("LAST CHECKPOINT", "ПОСЛЕДНЯЯ ТОЧКА") : pick_name(pick, st), !loading)) go(P_HOST);
        rule_row();
        if (row(tr("INVITE FRIENDS", "ПРИГЛАСИТЬ ДРУЗЕЙ"), "", !lobby_full())) go(P_INVITE);
        if (row(other ? tr("START GAME", "НАЧАТЬ ИГРУ") : tr("START WITHOUT PARTNER", "НАЧАТЬ БЕЗ НАПАРНИКА"), "", !loading && all_ready())) host(pick, other != nullptr);
        if (row(tr("SETTINGS", "НАСТРОЙКИ"))) go(P_SETTINGS);
        out = row(tr("LEAVE LOBBY", "ПОКИНУТЬ ЛОББИ"));
    } else {
        if (row(ready ? tr("I AM NOT READY", "НЕ ГОТОВ") : tr("I AM READY", "ГОТОВ"), "", state != SteamLobby::Running)) {
            steam_set_ready(!ready);
            if (!ready) coop_run("@pass_title");  // so that this game can load the level at the same time as the host's
        }
        if (row(tr("SETTINGS", "НАСТРОЙКИ"))) go(P_SETTINGS);
        out = row(tr("LEAVE LOBBY", "ПОКИНУТЬ ЛОББИ"));
    }
    if (end_page(tr("SELECT", "ВЫБРАТЬ"), tr("CLOSE", "ЗАКРЫТЬ"))) g_open = false;
    const int sel = g_sel;
    if (out) { steam_leave_lobby(); go(P_MAIN); }

    detail(tr("PLAYERS", "ИГРОКИ"));
    if (state == SteamLobby::Entering) { para(std::string(g_lobby.host ? tr("Steam opens the lobby", "Steam открывает лобби") : tr("Getting into the lobby", "Вход в лобби")) + dots()); return; }
    for (int i = 0; i < g_lobby.places; ++i) place(i < (int)g_lobby.players.size() ? &g_lobby.players[i] : nullptr);
    g_detail_y += 8;
    const float x = g_x + kCardW + 60;
    text(x, g_detail_y, 17, color(kGrey), tr("TO PLAY", "ВЫБРАНО"), g_bold);
    text(x, g_detail_y + 21, 19, color(kWhite), fit(g_lobby.pick, 19, kCardW - 76));
    g_detail_y += 54;
    for (int i = 0; g_lobby.places < 3 && i < (int)std::size(kLevels); ++i)  // no room for it below three players
        if (g_lobby.pick == kLevels[i].name || g_lobby.pick.ends_with(std::string(": ") + kLevels[i].name) ||
            g_lobby.pick == kLevels[i].name_ru || g_lobby.pick.ends_with(std::string(": ") + kLevels[i].name_ru)) { metro_line(i, 140); break; }
    if (const size_t comma = g_lobby.rules.find(", "); comma != std::string::npos)
        fact(tr("DIFFICULTY", "СЛОЖНОСТЬ"), g_lobby.rules.substr(0, comma)), fact(tr("PLAY STYLE", "СТИЛЬ ИГРЫ"), g_lobby.rules.substr(comma + 2));
    if (!g_lobby.host) {
        fact(tr("IF ONE DIES", "ПРИ СМЕРТИ"), rule_name(g_lobby.revive));
        para(state == SteamLobby::Starting ? std::string(tr("The host is starting the game", "Хост запускает игру")) + dots() :
             state == SteamLobby::Running ? std::string(tr("The host's level runs. Your game joins it by itself", "Уровень хоста запущен. Подключение идёт автоматически")) + dots() :
             ready ? tr("The host can start the game now.", "Хост может запускать игру.") : tr("The host can start the game when you are ready.", "Хост сможет начать, когда вы нажмёте «Готов»."));
    } else if (sel == 0) para(tr("Go on from your last checkpoint, or begin a new game or a level you have reached.",
                                 "Продолжите с контрольной точки, начните новую игру или выберите открытый уровень."));
    else if (sel == 1) para(about_rule());
    else if (sel == 2) para(lobby_full() ? tr("The lobby is full.", "Лобби заполнено.") : tr("Friends also see your lobby in their co-op menu and can join there.", "Друзья также видят ваше лобби в меню коопа."));
    else if (sel == 3) para(!other ? tr("The level starts now. A friend can still join later.", "Уровень начнётся сейчас. Друг сможет зайти позже.")
                                   : all_ready() ? tr("Starts the level for all of you.", "Запускает уровень для всех.") : tr("Not everybody is ready yet.", "Не все ещё готовы."));
    else para(sel == 4 ? about_settings() : tr("Closes the lobby.", "Закрывает лобби."));
}

static void page_invite() {
    std::vector<SteamFriend> friends = steam_friends();
    std::stable_partition(friends.begin(), friends.end(), [](const SteamFriend& f) { return f.in_game; });
    follow_person(friends, 0, 1);
    begin_page(tr("INVITE FRIENDS", "ПРИГЛАСИТЬ ДРУЗЕЙ"));
    if (friends.empty()) note(tr("None of your friends is online", "Никого из друзей нет в сети"));
    const bool open = g_lobby.state >= SteamLobby::Open;
    for (auto& f : friends) if (row(f.name, f.invited ? tr("INVITED", "ПРИГЛАШЁН") : f.in_game ? tr("IN GAME    INVITE", "В ИГРЕ    ПРИГЛ.") : tr("INVITE", "ПРИГЛАСИТЬ"), open)) steam_invite(f.id);
    if (row(tr("STEAM OVERLAY", "ОВЕРЛЕЙ STEAM"), "", open)) steam_invite_overlay();
    if (end_page(tr("SELECT", "ВЫБРАТЬ"), tr("BACK", "НАЗАД"))) go(P_MAIN);

    const SteamFriend* f = selected_person(friends, 0);
    detail(f ? f->name : tr("STEAM OVERLAY", "ОВЕРЛЕЙ STEAM"));
    if (!f) { para(tr("Opens Steam's own window to invite friends. The Steam overlay must be turned on.",
                      "Открывает стандартное окно приглашений Steam. Оверлей должен быть включён.")); return; }
    if (f->in_game) para(tr("Plays Metro 2033 Redux right now.", "Сейчас играет в Metro 2033 Redux."));
    para(f->invited ? tr("The invite is on its way. They can accept it in Steam.", "Приглашение отправлено. Друг может принять его в Steam.")
                    : tr("Sends an invite in Steam. Your friend needs this mod too.", "Отправляет приглашение в Steam. У друга тоже должен быть этот мод."));
}

static bool address_ok(const std::string& a) {
    return !a.empty() && a.find_first_not_of("0123456789.:-abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ") == std::string::npos;
}

static void page_join() {
    const std::vector<LanGame> games = lan_games();
    begin_page(tr("JOIN A GAME", "ПОДКЛЮЧИТЬСЯ"));
    const LanGame* about = nullptr;
    for (auto& g : games) {
        if (g_row == g_sel) about = &g;
        const std::string name = g.compatible ? g.name.empty() ? g.address : g.name : g.address;
        const bool full = g.players >= g.places;
        if (row(name, !g.compatible ? tr("OTHER VERSION", "ДРУГАЯ ВЕРСИЯ") : g.loading ? tr("LOADING", "ЗАГРУЗКА") : full ? tr("FULL", "МЕСТ НЕТ") : level_name(g.level), g.compatible && !g.loading && !full))
            join(g.address, name);
    }
    if (games.empty()) row(std::string(tr("SEARCHING", "ПОИСК")) + std::string(1 + GetTickCount64() / 400 % 3, '.'), "", false);

    // typing goes to the address field, whatever is selected
    const int field = g_row;
    if (g_ev >= 0x20 && g_address.size() < 64 && address_ok(std::string(1, (char)g_ev)) && g_ev < 0x7F) { g_address += (char)g_ev; g_sel = field; }
    if (g_ev == EV_ERASE && !g_address.empty()) { g_address.pop_back(); g_sel = field; }
    const bool on_field = g_sel == field, caret = on_field && GetTickCount64() / 500 % 2;
    bool clicked = false;
    const bool picked = row(g_address + (caret ? "_" : ""), tr("ADDRESS", "АДРЕС"), true, &clicked);
    // a gamepad can't type: one row of keys, left/right picks one
    static const char kKeys[] = "1234567890.<";
    static int key = 0;
    const bool on_keys = g_device == PAD && g_row == g_sel;
    if (g_device == PAD) {
        if (on_keys && g_ev == EV_LEFT) key = (key + 11) % 12;
        if (on_keys && g_ev == EV_RIGHT) key = (key + 1) % 12;
        const float y = kList + (g_row - g_first) * kRowH;
        if (row("")) {
            if (kKeys[key] != '<') g_address += kKeys[key];
            else if (!g_address.empty()) g_address.pop_back();
        }
        for (int i = 0; i < 12; ++i) {
            const float x = g_x + 51 + i * 26.5f;
            if (on_keys && i == key) box(x - 5, y + 6, 24, 33, color(kRed));
            text(x, y + 10, 25, color(on_keys ? kWhite : kInk), std::string(1, kKeys[i]));
        }
    }
    const bool ok = address_ok(g_address);
    if ((row(tr("CONNECT", "ПОДКЛЮЧИТЬСЯ"), "", ok) || (picked && !clicked && ok))) join(g_address, g_address);
    if (end_page(on_keys ? tr("TYPE", "ВВЕСТИ") : tr("JOIN", "ВОЙТИ"), tr("BACK", "НАЗАД"))) go(P_LAN);

    if (about) {
        detail(about->name.empty() ? about->address : about->name);
        fact(tr("ADDRESS", "АДРЕС"), about->address);
        if (!about->compatible) { para(tr("This player has another version of the mod. You need the same one.", "У этого игрока другая версия мода. Нужна одна и та же.")); return; }
        fact(tr("LEVEL", "УРОВЕНЬ"), level_name(about->level));
        fact(tr("PLAYERS", "ИГРОКИ"), std::to_string(about->players) + tr(" OF ", " ИЗ ") + std::to_string(about->places));
        g_detail_y += 8;
        if (about->loading) para(tr("The host is loading a level. Wait a moment.", "Хост загружает уровень. Подождите."));
        else if (about->players >= about->places) para(tr("This game has no free place.", "В этой игре нет свободных мест."));
        return;
    }
    detail(g_sel < field ? tr("GAMES ON YOUR NETWORK", "ИГРЫ В СЕТИ") : tr("ADDRESS", "АДРЕС"));
    if (g_sel < field) {
        para(tr("Nobody on your network hosts right now. Your partner has to host first: their game shows up here as soon as their level runs.",
                "В локальной сети сейчас нет игр. Хост должен сначала загрузить уровень."));
        para(tr("Not in the list? Type the address your partner sees in this menu on their PC.",
                "Не видно в списке? Введите IP, который указан в этом меню у хоста."));
    } else {
        para(tr("Type your partner's address, or paste it with Ctrl+V. Your partner finds it in this menu while hosting.",
                "Введите IP напарника или вставьте через Ctrl+V. Хост видит его в этом меню."));
        para(tr("Over the internet you need their public address, and their router must forward UDP port 1000 to their PC.",
                "Через интернет нужен внешний IP хоста и проброшенный UDP порт 1000."));
    }
}

static void page_connect() {
    begin_page(tr("JOIN A GAME", "ПОДКЛЮЧИТЬСЯ"));
    bool cancel = row(tr("CANCEL", "ОТМЕНА"));
    cancel |= end_page(tr("SELECT", "ВЫБРАТЬ"), tr("CANCEL", "ОТМЕНА"));
    detail(tr("CONNECTING", "ПОДКЛЮЧЕНИЕ"));
    fact(tr("HOST", "ХОСТ"), g_join_name);
    g_detail_y += 8;
    para(std::string(tr("Waiting for the host's answer", "Ожидание ответа от хоста")) + std::string(1 + GetTickCount64() / 400 % 3, '.'));
    if (cancel) { leave(); go(P_JOIN); }
}

static void page_failed() {
    begin_page(g_answered ? tr("CONNECTION LOST", "СВЯЗЬ ПОТЕРЯНА") : tr("NO ANSWER", "НЕТ ОТВЕТА"));
    if (row(tr("TRY AGAIN", "ПОВТОРИТЬ"))) return join(g_join_address, g_join_name);
    const bool back = row(tr("BACK", "НАЗАД"));
    if (end_page(tr("SELECT", "ВЫБРАТЬ"), tr("BACK", "НАЗАД")) || back) go(P_JOIN);
    detail(g_answered ? tr("THE CONNECTION BROKE", "СОЕДИНЕНИЕ ПРЕРВАНО") : tr("THE HOST DID NOT ANSWER", "ХОСТ НЕ ОТВЕЧАЕТ"));
    fact(tr("HOST", "ХОСТ"), g_join_name);
    g_detail_y += 8;
    if (g_answered) {
        para(tr("The host answered, but the connection broke while the level was loading. Try it again.",
                "Хост ответил, но связь оборвалась во время загрузки уровня. Попробуйте ещё раз."));
        return;
    }
    para(tr("Is your partner hosting, and is their level running? While it loads nobody can join.",
            "Загрузил ли хост уровень? Во время загрузки подключиться нельзя."));
    para(tr("Is the address right? They see it in this menu.", "Проверьте адрес — он показан в меню у хоста."));
    para(tr("Does their Windows firewall let Metro through? The game uses UDP port 1000.",
            "Разрешён ли Metro в брандмауэре Windows? Игра использует UDP порт 1000."));
    para(tr("Over the internet their router must forward UDP port 1000 to their PC.",
            "Через интернет на роутере хоста должен быть проброшен UDP порт 1000."));
}

static void page_leave(const CoopStatus& st) {
    begin_page(tr("LEAVE THE SESSION?", "ПОКИНУТЬ СЕССИЮ?"));
    const bool stay = row(tr("STAY", "ОСТАТЬСЯ"));
    if (row(tr("LEAVE", "ВЫЙТИ"))) { leave(); g_open = false; }
    if (end_page(tr("SELECT", "ВЫБРАТЬ"), tr("BACK", "НАЗАД")) || stay) go(P_MAIN);
    detail(tr("LEAVE", "ВЫХОД"));
    para(st.host ? tr("The session ends for everybody. You go back to the main menu. What you did since the last checkpoint is lost.",
                      "Сессия завершится для всех. Прогресс после последней контрольной точки будет потерян.")
                 : tr("You go back to the main menu. The host keeps playing and you can join again.",
                      "Вы вернётесь в главное меню. Хост продолжит играть, и вы сможете вернуться."));
    if (has_lobby()) para(tr("You also leave the lobby.", "Вы также покинете лобби."));
}

// ---- without the menu: hint, waiting line, short messages ----------------------------------------------------------

struct Toast { std::string text; uint64_t until; };
static std::vector<Toast> g_toasts;

static bool only_two(const CoopStatus& st) { return st.players < 3 && g_lobby.players.size() < 3; }
static std::string partner_name(const CoopStatus& st) { return only_two(st) && partner() && !partner()->name.empty() ? partner()->name : st.partner; }  // empty = not known
static std::string waiting_line(const CoopStatus& st) {
    const std::string name = partner_name(st);
    const std::string other = !only_two(st) ? (st.partner_paused ? tr("ANOTHER PLAYER", "ДРУГОЙ ИГРОК") : tr("THE OTHERS", "ОСТАЛЬНЫХ"))
                                            : !name.empty() ? fit(name, 24, 260) : st.host || st.players < 2 ? tr("PLAYER 2", "ИГРОК 2") : tr("THE HOST", "ХОСТ");
    if (!g_lobby.host && (st.phase == CoopPhase::Menu || st.phase == CoopPhase::Level)) {
        if (g_lobby.state == SteamLobby::Starting) return tr("THE HOST IS STARTING THE GAME", "ХОСТ ЗАПУСКАЕТ ИГРУ");
        if (g_lobby_joins) return only_two(st) ? std::string(tr("JOINING ", "ПОДКЛЮЧЕНИЕ К ")) + other : tr("JOINING THE HOST", "ПОДКЛЮЧЕНИЕ К ХОСТУ");
    }
    switch (st.phase) {
        case CoopPhase::Connecting: return std::string(tr("CONNECTING TO ", "ПОДКЛЮЧЕНИЕ К ")) + (!name.empty() ? other : g_join_name.empty() ? tr("THE HOST", "ХОСТУ") : fit(g_join_name, 24, 260));
        case CoopPhase::Loading:  // the game has its own loading screen; ours is only for players who share the level
            if (at<int>(g_exe, kState) == 2) return engine_level_following() ? std::string(tr("WAITING FOR ", "ОЖИДАНИЕ: ")) + other : "";
            return g_session || g_hosting || g_joining ? std::string(tr("LOADING ", "ЗАГРУЗКА: ")) + level_name(st.level) : "";
        case CoopPhase::Waiting: return st.partner_paused ? other + tr(" PAUSED THE GAME", " НА ПАУЗЕ") : std::string(tr("WAITING FOR ", "ОЖИДАНИЕ: ")) + other;
        case CoopPhase::Menu: return g_hosting && g_pick_level ? tr("START YOUR LEVEL TO HOST IT", "ЗАПУСТИТЕ УРОВЕНЬ ДЛЯ ХОСТА") : "";
        default: return "";
    }
}

static std::string use_key(bool pad) {  // the key or button that the player has for "use". input+0x2C: the action of each key
    for (uint32_t key = pad ? K_PAD_UP : 1; g_input && key < (pad ? 0x120u : (uint32_t)K_PAD_UP); ++key) {
        if (at<uint32_t>(g_input, 0x2C + 4 * key) != 0x23) continue;
        if (key >= K_PAD_A && key < K_PAD_A + 4) return std::string(1, "ABXY"[key - K_PAD_A]);
        if (key >= K_MOUSE_L) return pad ? tr("USE", "ДЕЙСТВИЕ") : std::string(tr("MOUSE ", "МЫШЬ ")) + std::to_string(key - K_MOUSE_L + 1);
        char name[32] = {};
        GetKeyNameTextA((key & 0x7F) << 16 | (key & 0x80) << 17, name, sizeof(name));
        for (char& c : name) if (c < 0) return tr("USE", "ДЕЙСТВИЕ"); else c = (char)toupper(c);
        return *name ? name : tr("USE", "ДЕЙСТВИЕ");
    }
    return tr("USE", "ДЕЙСТВИЕ");
}
static void draw_down(const CoopStatus& st) {  // somebody lies on the ground
    const float mid = g_wide / 2;
    const bool pad = g_input && at<uint8_t>(g_input, kPadUsed);
    const auto line = [&](float y, float size, const std::string& t, ImFont* font) {
        const float x = mid - text_width(size, t, font) / 2;
        text(x + 1.5f, y + 1.5f, size, color(0, .7f), t, font);
        text(x, y, size, color(kWhite), t, font);
    };
    const std::string left = std::to_string((int)ceilf(st.down_left)) + tr(" SECONDS LEFT", " СЕК. ОСТАЛОСЬ");
    line(548, 30, st.down == 0 ? tr("YOU ARE DOWN", "ВЫ РАНЕНЫ") : (!partner_name(st).empty() ? fit(partner_name(st), 30, 300) : st.host ? tr("PLAYER 2", "ИГРОК 2") : tr("THE HOST", "ХОСТ")) + tr(" IS DOWN", " РАНЕН"), g_bold);
    line(582, 21, st.helped > 0 ? (st.down == 0 ? tr("YOUR PARTNER IS HELPING YOU", "НАПАРНИК ПОДНИМАЕТ ВАС") : tr("KEEP HOLDING", "УДЕРЖИВАЙТЕ")) :
                  st.down == 0 ? left : st.down_near ? std::string(tr("HOLD ", "УДЕРЖИВАЙТЕ ")) + use_key(pad) + tr(" TO HELP", ", ЧТОБЫ ПОМОЧЬ") : std::to_string((int)st.down_off) + tr(" M AWAY,  ", " М,  ") + left, g_medium);
    box(mid - 130, 614, 260, 7, color(kBlack, .75f));
    box(mid - 130, 614, 260 * std::clamp(st.helped > 0 ? st.helped : st.down_left / kDownSeconds, 0.f, 1.f), 7, color(st.helped > 0 ? kWhite : kRed));
    if (st.down == 0 || st.down_near) return;
    const auto from_middle = [&](float r, float turn) { return px(mid + sinf(st.down_turn + turn) * r, 384 - cosf(st.down_turn + turn) * r); };
    g_dl->AddTriangleFilled(from_middle(152, 0), from_middle(126, .13f), from_middle(126, -.13f), color(kRed));
}

static void draw_name(const CoopStatus& st, const CoopMate& m) {  // another player's, above their head
    const std::string name = only_two(st) ? partner_name(st) : m.name, t = !name.empty() ? fit(name, 20, 260) : m.number > 1 ? std::string(tr("PLAYER ", "ИГРОК ")) + std::to_string(m.number) : tr("THE HOST", "ХОСТ");
    const float x = m.x * g_wide - text_width(20, t) / 2, y = m.y * g_view_h / g_scale - 22;
    text(x + 1.5f, y + 1.5f, 20, color(0, .7f), t);
    text(x, y, 20, color(kWhite, .9f), t);
}

static void draw_messages(const CoopStatus& st) {
    const uint64_t now = GetTickCount64();
    for (auto& m : st.mates) if (!g_open) draw_name(st, m);
    if (st.down >= 0 && !g_open) draw_down(st);
    if (st.phase == CoopPhase::Menu && !g_open && !at<uint8_t>(g_exe, kVideoPlays)) {  // same height and look as the game's own "Esc QUIT GAME" on the right
        float x = 77;
        const bool pad = g_input && at<uint8_t>(g_input, kPadUsed);
        for (int shadow = 1; shadow >= 0; --shadow) {
            const float d = shadow * 1.5f;
            const std::string key = pad ? "BACK + START" : g_menu_key_name;
            const float w = pad ? pad_button(77, 699, 16, key) + 5 : text_width(24, key, g_bold);
            if (!pad) text(77 + d, 688.5f + d, 24, color(shadow ? 0 : kOrange, shadow ? .7f : 1), key, g_bold);
            text(82 + w + d, 688.5f + d, 24, color(shadow ? 0 : kWhite, shadow ? .7f : 1), has_lobby() ? tr("LOBBY", "ЛОББИ") : tr("CO-OP", "КООП"));
        }
    }
    if (const std::string line = waiting_line(st); !line.empty() && !g_open) {
        const float tw = text_width(24, line + "..."), x = (g_wide - tw) / 2;
        box(x - 26, 30, tw + 52, 46, color(kBlack, .82f), 6);
        box(x - 26, 30, 5, 46, color(kRed));
        text(x, 41, 24, color(kWhite), line + dots());
    }
    const float room = g_open ? (std::max)(150.f, g_x - 60) : 440.f;  // beside the open menu
    float y = 96;
    for (auto& t : g_toasts) {
        g_alpha = (std::min)(1.f, (t.until - now) / 400.f);
        const float w = (std::min)(room, text_width(21, t.text)), x = g_wide - w - (g_open ? 30 : 60);
        const float h = g_medium->CalcTextSizeA(roundf(21 * g_scale), FLT_MAX, (room + 1) * g_scale, t.text.c_str()).y / g_scale + 24;
        box(x - 22, y, w + 44, h, color(kBlack, .82f), 6);
        box(x - 22, y, 5, h, color(kRed));
        text(x, y + 12, 21, color(kWhite), t.text, g_medium, room + 1);
        y += h + 8;
    }
    g_alpha = 1;
}

// ---- the chat (render thread, g_mtx held) ------------------------------------------------------------------------------

struct Said { ChatLine line; std::string who; uint64_t at; };
static std::vector<Said> g_said;  // the last ones, oldest first
static std::wstring g_line;       // what the player is typing
constexpr int kSaidFor = 10000;   // ms on the screen
static int said_left(const Said& s) { return (int)(s.at + kSaidFor - GetTickCount64()); }
static std::string utf8(const std::wstring& s) {
    std::string t(3 * s.size(), 0);
    t.resize(WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), t.data(), (int)t.size(), nullptr, nullptr));
    return t;
}

static void track_chat(const CoopStatus& st) {
    const std::string own = lan_player_name(), partner = partner_name(st);
    for (auto& l : coop_take_chat())
        g_said.push_back({l, l.own ? (own.empty() ? tr("YOU", "ВЫ") : own) : !l.name.empty() ? l.name : only_two(st) && !partner.empty() ? partner : l.from ? std::string(tr("PLAYER ", "ИГРОК ")) + std::to_string(l.from + 1) : tr("THE HOST", "ХОСТ"), GetTickCount64()});
    if (g_said.size() > 8) g_said.erase(g_said.begin(), g_said.end() - 8);
    if (st.phase == CoopPhase::Menu || st.phase == CoopPhase::Hosting) std::erase_if(g_said, [](const Said& s) { return said_left(s) <= 0; });  // the next partner has not said that
    if (g_open || at<int>(g_exe, kState) == 1)  // nobody sees them now
        for (auto& s : g_said) if (said_left(s) > 0) s.at = GetTickCount64();
    if (st.players < 2 || (at<int>(g_exe, kState) == 2 && !engine_level_following())) g_typing = false;  // "press any key" wants one
}

static void type_chat() {
    for (const uint32_t ev : g_events) {
        if (ev >= 0x20 && g_line.size() < kChatLetters) g_line += (wchar_t)ev;
        if (ev == EV_ERASE && !g_line.empty()) g_line.resize(g_line.size() - (g_line.size() > 1 && IS_LOW_SURROGATE(g_line.back()) ? 2 : 1));
        if (ev == EV_OK && g_line.find_first_not_of(L' ') != std::wstring::npos) coop_say(utf8(g_line));
        if (ev == EV_OK || ev == EV_BACK) { g_typing = false; break; }
    }
}

static void draw_chat() {  // bottom left, the last line at the bottom
    constexpr float kLeft = 60, kWidth = 440, kSize = 21;
    const auto height = [&](const std::string& t, float width) { return g_medium->CalcTextSizeA(roundf(kSize * g_scale), FLT_MAX, width * g_scale, t.c_str()).y / g_scale; };
    float y = 640;
    if (g_typing) {
        const std::string typed = g_line.empty() ? tr("ENTER SENDS,  ESC CLOSES", "ENTER — ОТПРАВИТЬ,  ESC — ЗАКРЫТЬ") : utf8(g_line);
        const float h = height(typed + "_", kWidth) + 20;
        y -= h;
        box(kLeft - 22, y, kWidth + 44, h, color(kBlack, .82f), 6);
        box(kLeft - 22, y, 5, h, color(kRed));
        text(kLeft, y + 10, kSize, color(g_line.empty() ? kGrey : kWhite), typed + (GetTickCount64() / 500 % 2 ? "_" : ""), g_medium, kWidth);
        y -= 6;
    }
    for (auto s = g_said.rbegin(); s != g_said.rend(); ++s) {
        g_alpha = g_typing ? 1 : std::clamp(said_left(*s) / 600.f, 0.f, 1.f);
        if (g_alpha <= 0) break;
        const std::string who = fit(s->who, kSize, 160) + ":";
        const float in = text_width(kSize, who, g_bold) + 7;
        y -= height(s->line.text, kWidth - in) + 3;
        for (const float shade : {1.5f, 0.f}) {
            text(kLeft + shade, y + shade, kSize, color(shade ? 0 : s->line.own ? kGrey : kOrange, shade ? .8f : 1), who, g_bold);
            text(kLeft + in + shade, y + shade, kSize, color(shade ? 0 : kWhite, shade ? .8f : 1), s->line.text, g_medium, kWidth - in);
        }
    }
    g_alpha = 1;
}

// ---- one frame ----------------------------------------------------------------------------------------------------

static bool session() { return g_session || g_joining || g_hosting; }

// The lobby page comes up by itself, also after an invite, and goes away when the game starts.
static void track_lobby(const CoopStatus& st) {
    static SteamLobby last;
    static bool show = false;
    g_lobby = steam_lobby();
    for (size_t i = 0; i < g_lobby.players.size(); ++i)
        if (auto& p = g_lobby.players[i]; p.name.empty() || p.name == "[unknown]") p.name = p.host ? tr("The host", "Хост") : std::string(tr("Player ", "Игрок ")) + std::to_string(i + 1);  // not known yet
    if (has_lobby() != (last.state != SteamLobby::None)) {
        if (!g_hosting && !st.host) go(P_MAIN);  // a host in a level gets a lobby with the first invite, see page_session()
        show = has_lobby();
        g_pick = {};
    }
    if (g_lobby.state == SteamLobby::Running) show = false;
    if (show && !session()) { go(P_MAIN); g_open = true; show = false; }
    if (g_open && g_lobby.host) steam_friends();  // so that the invite page has its list at once
    if (g_page == P_INVITE && ((has_lobby() && lobby_full()) || (!has_lobby() && last.state != SteamLobby::None))) go(P_MAIN);
    g_lobby_joins = g_lobby.state == SteamLobby::Running && !g_lobby.host;
    if (g_lobby_joins && last.state != SteamLobby::Running && !session()) g_open = false;
    static bool ahead = false;
    if (engine_level_following() != ahead && (ahead = !ahead) && !session()) g_open = false;  // the loading screen instead of the lobby

    static bool was_ready = false;
    const bool ready = g_lobby.host && partner() && all_ready();
    if (ready && !was_ready && !g_open && !session()) g_toasts.push_back({g_lobby.players.size() > 2 ? tr("Everybody is ready.", "Все готовы.") : partner()->name + tr(" is ready.", " готов(а)."), GetTickCount64() + 6000});
    was_ready = ready;

    // tell the lobby what we play: the pick, then the level that runs
    static std::string told;
    if (!g_lobby.host || g_lobby.state < SteamLobby::Open) told.clear();
    else {
        const Pick p = lobby_pick(st);
        const bool runs = session() && !st.level.empty();
        const std::string pick = runs ? level_name(st.level) : pick_name(p, st), rules = runs ? rules_name(st.difficulty, st.survival) : pick_rules(p, st);
        if (pick + rules != told) steam_set_pick(pick, rules), told = pick + rules;
    }
    last = g_lobby;
}

// Follows what the player started here until it works or fails.
static void track(const CoopStatus& st) {
    const uint64_t now = GetTickCount64();
    for (auto& text : coop_take_notices()) g_toasts.push_back({text, now + 6000});
    if (at<int>(g_exe, kState) == 1)  // a level loads: the message stays until the player looks at the game again
        for (auto& t : g_toasts) t.until = (std::max)(t.until, now + 4000);
    std::erase_if(g_toasts, [&](const Toast& t) { return now >= t.until; });
    if (g_toasts.size() > 4) g_toasts.erase(g_toasts.begin(), g_toasts.end() - 4);
    if (st.phase != CoopPhase::Loading) g_session = st.phase != CoopPhase::Menu && st.phase != CoopPhase::Level;
    track_lobby(st);
    if (g_joining) {  // phases: as before, Loading (the host answered), Connecting (until the player has a body), Playing
        if (st.phase == CoopPhase::Playing || st.phase == CoopPhase::Waiting || (g_answered && st.phase == CoopPhase::Menu)) g_joining = false;
        if (!engine_level_starts()) g_started = now;  // still at the title screen
        if (st.phase == CoopPhase::Loading) {
            g_started = now;
            if (!g_answered && g_page == P_CONNECT) g_open = false;
            g_answered = true;
        }
        // without an answer the engine gives up after about 6.4 s and says nothing
        if (g_joining && now - g_started > (g_answered ? 30000 : 10000)) {
            leave();
            go(P_FAILED);
            g_open = true;
        }
    }
    // the level waits for the partner: say so, with the way to start without them, and go away when it starts
    static bool lobby = false;
    if (g_hosting && st.phase == CoopPhase::Waiting && !lobby) lobby = g_open = true;
    if (lobby && st.phase != CoopPhase::Waiting) {
        lobby = false;
        if (g_page == P_MAIN) g_open = false;
    }
    static int players = 1;
    static uint64_t loaded = 0;  // at a level change the partner goes and comes back, that is no news
    if (st.phase == CoopPhase::Loading || (st.phase == CoopPhase::Waiting && players > 1)) loaded = now;
    if ((st.phase == CoopPhase::Hosting || st.phase == CoopPhase::Playing) && (st.players == players || now - loaded > 5000)) {
        if (st.host && st.players != players && (st.players > players || partner() || !has_lobby()))  // else "... left the lobby" was there already
            g_toasts.push_back({((std::max)(st.players, players) > 2 || !only_two(st) ? tr("A player", "Игрок") : partner() ? partner()->name : tr("Player 2", "Игрок 2")) + (st.players > players ? tr(" joined.", " подключился.") : tr(" left.", " вышел.")), now + 6000});
        players = st.players;
        static bool told = false;
        if (players > 1 && !std::exchange(told, true)) g_toasts.push_back({tr("Enter opens the chat.", "Enter открывает чат."), now + 8000});
    } else if (st.phase == CoopPhase::Menu || st.phase == CoopPhase::Level || st.phase == CoopPhase::Connecting) players = 1;
    if (g_hosting) {
        if (st.phase != CoopPhase::Level && st.phase != CoopPhase::Waiting) g_started = now;  // still loading, or the player picks a level in the game's menu
        if (st.host && st.phase != CoopPhase::Waiting) g_toasts.push_back({tr("You are hosting. Friends can join now.", "Вы создали игру. Друзья могут подключаться."), now + 8000});
        else if (now - g_started > 20000) g_toasts.push_back({tr("Hosting did not start. Does another program use UDP port 1000?", "Не удалось создать игру. Возможно, UDP порт 1000 занят?"), now + 8000});
        if (g_alone && st.phase == CoopPhase::Waiting && !partner()) { coop_run("@nowait"); g_alone = false; }  // through the game's own menu
        g_hosting = !st.host && now - g_started <= 20000;
    }
}

// Between two levels, and while a join waits for the host's answer, the game shows its developer console. Cover it.
static bool no_level() { return engine_level_starts() && !at<void*>(g_exe, kLevel) && at<int>(g_exe, kState) != 1; }

static void draw(const CoopStatus& st, float width, float height) {
    static bool was_open = false;
    static uint64_t opened = 0;
    const uint64_t now = GetTickCount64();
    g_view_w = width;
    g_view_h = height;
    g_scale = (std::min)(height / 768, width / 900);  // 900: both cards still fit into a narrow window
    g_wide = width / g_scale;
    g_dl = ImGui::GetBackgroundDrawList();
    g_alpha = 1;
    // held: all black, or the game's own "GAME PAUSED" would show between the cards
    const bool black = no_level() || (g_open && st.phase == CoopPhase::Waiting);
    if (g_open || black) g_dl->AddRectFilled(ImVec2(0, 0), ImVec2(width, height), IM_COL32(0, 0, 0, black ? 255 : 150));
    if (!g_open) {
        was_open = false;
        go(P_MAIN);
        if (g_typing) type_chat();
        if (!g_typing) g_line.clear();
        g_events.clear();
        draw_messages(st);
        draw_chat();
        return;
    }
    if (!was_open) {
        was_open = true;
        opened = now;
        if (g_joining && !g_answered) go(P_CONNECT);
        g_events.clear();
        g_mx = width * .3f;
        g_my = height * .5f;
        char last[80] = {};
        GetPrivateProfileStringA("coop", "join_address", "", last, sizeof(last), g_ini.c_str());
        if (address_ok(last)) g_address = last;
    }
    g_ev = EV_NONE;
    if (coop_passing_title()) g_events.clear();
    if (!g_events.empty()) { g_ev = g_events.front(); g_events.pop_front(); }
    g_x = (g_wide - 2 * kCardW - 22) / 2;
    g_alpha = (std::min)(1.f, (now - opened) / 150.f);
    switch (g_page) {
        case P_MAIN: session() ? page_session(st) : has_lobby() ? page_lobby(st) : page_start(st); break;
        case P_LAN: page_lan(st); break;
        case P_HOST: page_host(st); break;
        case P_RULES: page_rules(); break;
        case P_JOIN: page_join(); break;
        case P_CONNECT: page_connect(); break;
        case P_FAILED: page_failed(); break;
        case P_LEAVE: page_leave(st); break;
        case P_INVITE: page_invite(); break;
        case P_SETTINGS: page_settings(); break;
    }
    draw_messages(st);
    g_mouse_moved = false;
    if (g_device == MOUSE) {  // the game's pointer: a yellow tip on black legs
        const ImVec2 shape[] = {{0, 0}, {21, 32}, {16, 34}, {9, 24}, {9, 35}, {3, 27}, {3, 38}, {-2, 39}};
        ImVec2 p[8];
        for (int i = 0; i < 8; ++i) p[i] = ImVec2(g_mx + shape[i].x * g_scale, g_my + shape[i].y * g_scale);
        g_dl->AddConcavePolyFilled(p, 8, color(kBlack));
        const ImVec2 tip[] = {p[0], {g_mx + 9 * g_scale, g_my + 14 * g_scale}, {g_mx + 6 * g_scale, g_my + 21 * g_scale}, {g_mx - 1 * g_scale, g_my + 17 * g_scale}};
        g_dl->AddConvexPolyFilled(tip, 4, color(0xF0B40C));
        g_dl->AddPolyline(p, 8, color(0xE0940C), 1.4f * g_scale, ImDrawFlags_Closed);
    }
}

static void render(ID3D11Device* device, ID3D11DeviceContext* context, float width, float height, const CoopStatus& st) {
    static ID3D11Device* ready = nullptr;
    static uint64_t last = 0;
    if (!ImGui::GetCurrentContext()) {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGui::GetIO().IniFilename = nullptr;
        g_medium = load_font("framd.ttf", "seguisb.ttf", 1.09f);  // scaled to the same letter height as the bold one
        g_bold = load_font("arialbd.ttf", "segoeuib.ttf", 1);
        make_dirt();
    }
    if (device != ready) {  // the game replaced its device, e.g. for another graphics card
        if (ready) ImGui_ImplDX11_Shutdown();
        ImGui_ImplDX11_Init(device, context);
        ready = device;
    }
    const uint64_t now = GetTickCount64();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(width, height);
    io.DeltaTime = std::clamp((now - last) / 1000.f, .001f, .1f);
    last = now;
    ImGui_ImplDX11_NewFrame();
    ImGui::NewFrame();
    draw(st, width, height);
    ImGui::Render();
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
}

using present_t = uint64_t(__fastcall*)(uint8_t*);
static present_t g_present_orig = nullptr;
static uint64_t __fastcall present_hook(uint8_t* renderer) {
    auto* chain = at<IDXGISwapChain*>(renderer, 0x330);
    auto* device = at<ID3D11Device*>(renderer, 0x338);
    auto* context = at<ID3D11DeviceContext*>(renderer, 0x340);
    if (at<int>(g_exe, kNoPresent) > 0 || !chain || !device || !context) return g_present_orig(renderer);

    std::unique_lock<std::mutex> lk(g_mtx);
    const CoopStatus st = coop_status();
    track(st);
    track_chat(st);
    ID3D11Texture2D* back = nullptr;
    static bool was_open = false;  // one frame more after closing: draw() sets the menu back to its first page then
    const bool visible = g_open || was_open || !g_toasts.empty() || st.phase == CoopPhase::Menu || !waiting_line(st).empty() || no_level() || st.down >= 0 || !st.mates.empty() ||
                         g_typing || (!g_said.empty() && said_left(g_said.back()) > 0);
    was_open = g_open;
    // the back buffer is asked for every frame, so nothing of ours is in the way when the game resizes its window
    if (visible && SUCCEEDED(chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back))) {
        D3D11_TEXTURE2D_DESC desc;
        back->GetDesc(&desc);
        ID3D11RenderTargetView* target = nullptr;
        if (SUCCEEDED(device->CreateRenderTargetView(back, nullptr, &target))) {
            auto* lock = (CRITICAL_SECTION*)(g_exe + kContextLock);
            EnterCriticalSection(lock);
            ID3D11RenderTargetView* old_targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
            ID3D11DepthStencilView* old_depth = nullptr;
            context->OMGetRenderTargets((UINT)std::size(old_targets), old_targets, &old_depth);  // ImGui restores everything else
            context->OMSetRenderTargets(1, &target, nullptr);
            render(device, context, (float)desc.Width, (float)desc.Height, st);
            context->OMSetRenderTargets((UINT)std::size(old_targets), old_targets, old_depth);
            LeaveCriticalSection(lock);
            for (auto* t : old_targets) if (t) t->Release();
            if (old_depth) old_depth->Release();
            target->Release();
        }
        back->Release();
    }
    lk.unlock();
    return g_present_orig(renderer);
}

// ---- the game's own menus in a session ----------------------------------------------------------------------------
// What a player picks in the pause menu or on the death screen ends in one of these console commands.

using command_t = uint64_t(__fastcall*)(void*, const char*);
static command_t g_change_map_orig = nullptr, g_gameload_orig = nullptr, g_quit_orig = nullptr, g_video_orig = nullptr;
static bool in_session() { return engine_hosting() || engine_client_in_session() || coop_status().phase == CoopPhase::Waiting; }

static uint64_t __fastcall change_map_hook(void* command, const char* level) {  // "Quit to main menu"
    if (!in_session() || !level || !strstr(level, "\\000")) return g_change_map_orig(command, level);
    coop_run("@leave");
    return 0;
}
static uint64_t __fastcall gameload_hook(void* command, const char* save) {  // "Load last checkpoint"
    if (!in_session()) {
        engine_save_chosen(save);
        return engine_gameload(g_gameload_orig, command, save);
    }
    if (engine_hosting() || coop_status().players < 2) coop_run("@reload");
    else if (coop_notice(tr("Only the host can load a checkpoint.", "Загружать контрольную точку может только хост.")); !engine_host_reloads()) coop_say(tr("Can we go back to the last checkpoint?", "Можем вернуться к последней контрольной точке?"));
    return 0;
}
static uint64_t __fastcall quit_hook(void* command, const char* args) {  // "Quit game", Alt+F4, the window's X
    static bool said = false;
    if (!engine_hosting() || said) return g_quit_orig(command, args);
    said = true;
    coop_run("@bye;@wait 0.3;quit");  // so the partner doesn't wait for this game to come back
    return 0;
}

// "r_video <name>" does nothing while the engine's multiplayer mode is on, so the story ended without its last video.
// "@leave", which comes next, plays it on the way to the menu.
static std::string g_end_video;
std::string& ui_end_video() { return g_end_video; }
static uint64_t __fastcall video_hook(void* command, const char* name) {
    if (!in_session() || !name) return g_video_orig(command, name);
    g_end_video = name;
    return 0;
}

void ui_init(const std::string& ini) {
    g_exe = (uint8_t*)GetModuleHandleA(nullptr);
    g_ini = ini;
    char key[8] = {};
    GetPrivateProfileStringA("coop", "menu_key", "F7", key, sizeof(key), ini.c_str());
    // F10 opens the window menu in Windows and stops the game's main loop (it hung once), so it can't be used
    if (const int n = (key[0] | 32) == 'f' ? atoi(key + 1) : 0; n >= 1 && n <= 12 && n != 10) {
        g_menu_key = n <= 9 ? K_F1 + n - 1 : n == 11 ? K_F11 : K_F12;
        g_menu_key_name = "F" + std::to_string(n);
    }
    for (auto [name, on] : {std::pair{"discord_status", &g_show_discord}, std::pair{"steam_status", &g_show_steam}, std::pair{"epic_status", &g_show_epic}}) {
        char v[8] = {};
        GetPrivateProfileStringA("coop", name, "true", v, sizeof(v), ini.c_str());
        *on = _stricmp(v, "false") != 0;
    }
    char rule[8] = {};
    GetPrivateProfileStringA("coop", "revive", "false", rule, sizeof(rule), ini.c_str());
    engine_set_revive(_stricmp(rule, "true") == 0);
    g_rules.difficulty = GetPrivateProfileIntA("coop", "difficulty", 1, ini.c_str());
    if (difficulty_name(g_rules.difficulty).empty()) g_rules.difficulty = 1;
    GetPrivateProfileStringA("coop", "survival", "false", rule, sizeof(rule), ini.c_str());
    g_rules.survival = _stricmp(rule, "true") == 0;
    struct { uintptr_t rva; void* hook; void** orig; } hooks[] = {
        {kPresent, (void*)&present_hook, (void**)&g_present_orig},
        {kInputUpdate, (void*)&update_hook, (void**)&g_update_orig},
        {kKeyDown, (void*)&key_down_hook, (void**)&g_key_down_orig},
        {kChangeMap, (void*)&change_map_hook, (void**)&g_change_map_orig},
        {kGameload, (void*)&gameload_hook, (void**)&g_gameload_orig},
        {kQuit, (void*)&quit_hook, (void**)&g_quit_orig},
        {kVideo, (void*)&video_hook, (void**)&g_video_orig},
    };
    for (auto& h : hooks)
        if (MH_CreateHook(g_exe + h.rva, h.hook, h.orig) != MH_OK || MH_EnableHook(g_exe + h.rva) != MH_OK) {
            LOG_ERROR("ui: hook failed, no in-game menu");
            return;
        }
    // In a session the game opens the pause menu of its old multiplayer mode: placeholder look, "Quit to main menu" does
    // nothing. Without the menu's name in the command it opens the normal one.
    char* pause = (char*)g_exe + kPauseMenu;
    if (DWORD old; !strcmp(pause, "mainmenu default_mp") && VirtualProtect(pause, 20, PAGE_READWRITE, &old)) {
        pause[8] = 0;
        VirtualProtect(pause, 20, old, &old);
    }
    LOG_INFO("ui: menu on " + g_menu_key_name);
}

}  // namespace metro_coop
