// 4A engine access. RVAs are for metro_nextgen_patched.exe (SHA-256 097df1a2...); functions are found by pattern.
//   slog       RVA 0x65C0C0  void slog(const char* line)            - raw line logger, called by rlog (printf) at 0x65C460
//   GetConsole RVA 0x667E40  console* GetConsole()                  - global at RVA 0xFBD770
//   console->vtbl[0x40/8](console, const char* cmd)                 - execute command string (used for "-map"/"-server")
#include "engine.h"
#include "lan.h"
#include "lang.h"
#include "limbs.h"
#include "logger.h"
#include "status.h"
#include "guest.h"
#include "steady.h"
#include "steam.h"
#include "ui.h"
#include "MinHook.h"

#include <windows.h>
#include <tlhelp32.h>
#include <DirectXPackedVector.h>
#include <cstdio>
#include <intrin.h>
#include <share.h>
#include <mutex>
#include <shared_mutex>
#include <vector>
#include <unordered_map>
#include <set>
#include <unordered_set>
#include <algorithm>
#include <array>
#include <utility>
#include <atomic>
#include <chrono>
#include <optional>
#include <thread>

namespace metro_coop {

static FILE* g_engine_log = nullptr;
static std::mutex g_engine_log_mutex;
using slog_t = void(__fastcall*)(const char*);
static slog_t g_slog_orig = nullptr;
using get_console_t = void*(__fastcall*)();
static get_console_t g_get_console = nullptr;
using peek_t = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
static peek_t g_peek_orig = nullptr;
static BOOL WINAPI peek_hook(LPMSG m, HWND h, UINT a, UINT b, UINT r);
static uint16_t g_connect_port = 0;  // see host_connect_hook
static void set_connect_port(uint16_t port);
static bool install_player_slot_fix();
static void install_netframe_counter();
static bool g_minimal = false;  // `metro_coop/minimal`: automation hooks only (see engine_init)
static int local_slot();
static void guns_received(std::vector<std::vector<uint8_t>>& out);
static uint8_t* controlled();
static void engine_watch_net_time();
void engine_watch_write(uintptr_t addr);
static void pad_command(const std::string& args);
static void aim_command(unsigned id, unsigned ms);
static bool is_player(uint8_t* e);
// Everybody has a number, the engine's slot for them: 0 the host, from 1 on the guests, each the same one every time they come back (see guest_comes). So it
// also says whose things, loot and scripts these are.
constexpr int kSlots = 8, kNobody = 0xFF;
static std::atomic<int> g_max_players{2};  // "max_players" in the ini
void engine_set_max_players(int n) { g_max_players = (std::clamp)(n, 2, 4); }
static int my_side();
static int side_of(const uint8_t* body);
static uint8_t* body_of(int side);
static LONG CALLBACK av_veh(EXCEPTION_POINTERS* e);
static std::atomic<int> g_spawn_slot{-1};      // pending body spawn (engine_tick runs it at g_spawn_at)
static std::atomic<uint64_t> g_spawn_at{0};
static std::atomic<bool> g_spawn_force{false};  // respawn: spawn even though the slot still has a (dead) actor
// Engine MP flag (RVA 0xFBDF2A). net start (RVA 0x6B7EA0): with an address arg it sets the flag and connects as a
// client; without one it becomes the network server only if this flag is already 1, else a local-only game.
// So hosting = "@mp 1" then "server" (no arg).
static uint8_t* g_mp_flag = nullptr;
static std::atomic<bool> g_host_gone{false};  // client: the host left (ENet disconnect) or changed the level
// Client: the host changed the level (change_map_cl). Until the host says its new level is ready (MSG_LEVEL), the
// ENet link stays up for our channel but engine packets are dropped both ways, so neither side applies the other
// level's state. Then dllmain runs "disconnect; @join" in this process (FINDINGS 5).
static std::atomic<bool> g_level_follow{false};
static std::atomic<bool> g_level_ready{false};
static std::atomic<uint64_t> g_level_told{0};  // when MSG_LEVEL came last
// Client: it loads the next level at the same time as the host ("@ahead"). 1 = it loads or waits at the loading screen, 2 = on to the host's own copy
static std::atomic<int> g_preload{0};
static int loader_state() { return *(int*)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBDFC0); }  // 1 loads a map, 4 a save, 2 "press any key"
// net_core global (RVA 0xFD5020): +0 ENetHost* host (1 = local-only marker), +8 local player index, +0x18 players.
struct PlayersVec { void* array; uint16_t capacity; uint16_t size; };
static PlayersVec* g_players = nullptr;
using resize_t = bool(__fastcall*)(PlayersVec*, uint32_t);
static resize_t g_resize = nullptr;  // RVA 0x4E8B0, constructs/destroys entries
// Every game save (console "gamesave [name]" = RVA 0x53D70, checkpoints from RVA 0x519C0) is
// (*g_savemgr)->vtbl[0x110](g_savemgr, name), g_savemgr at RVA 0xFBD7A8. A save written with the MP flag set
// can't be loaded (crash RVA 0x3174B/0x3175A); one written with the flag cleared loads (FINDINGS 6). The call
// only queues the save (RVA 0x672130: name at +0x1D98, state +0x1D90 = 1); a later frame serializes it (RVA 0x6756D0),
// see serialize_hook.
using save_t = uintptr_t(__fastcall*)(void*, const char*);
static save_t g_save_orig = nullptr;
static bool g_saving = false;                        // game thread: a game save is being serialized right now
static std::atomic<bool> g_join_save{false};         // the same for the quick save that a joining client loads
static std::atomic<int> g_own_difficulty{-1};         // that of the co-op game that runs, -1 = none runs, see difficulty_hook
static bool own_game() { return g_own_difficulty >= 0; }
static std::atomic<int> g_lead{0};                   // host: who is ahead in the story, see story_goes_on
static std::atomic<uint64_t> g_lead_at{0};           // when that was
struct Step { float at[3]; uint64_t when; };
static std::vector<Step> g_trail[kSlots];            // host: where each player has been, a point every 5 m (g_act_mtx)
static uint8_t* parent_of(uint8_t* e);
static uint8_t* seat_of_both(uint8_t* e);
static uint8_t* platform_of(uint8_t* player);
static void walls_in_save(bool open);
static bool is_kit(uint8_t* e);
static bool is_hung(uint8_t* e);
static int slot_state(int i);
static std::array<std::vector<uint16_t>, kSlots> g_kit_loose;  // a guest's own things, made again, until its body has come
static bool is_loose(uint8_t* e) {
    const uint16_t id = *(uint16_t*)(e + 0x108);
    return std::any_of(g_kit_loose.begin(), g_kit_loose.end(), [id](auto& v) { return std::find(v.begin(), v.end(), id) != v.end(); });
}
// Every body a joiner had in this level, dead ones too (root + children, from @spawn_player): id -> entity, null until
// game_tick looks it up. The engine reuses ids, so the entity has to match too. The save loop (RVA 0x3CD210) leaves the bodies out,
// a hosted save that held one crashed on load (AV at RVA 0x108BE89), and what the partner carries at that moment: that is in the
// .kit. What it took from the world has to be gone from there after loading, and what it dropped has to lie there; the engine makes
// only the things that the save lists. Patch: at RVA 0x3CD59C (per-entity
// "save or skip" decision, entity in rsi) a stub asks save_decide: 1 = the loop's next entity (RVA 0x3CD9AD), 2 = write it
// (RVA 0x3CD6E8), 0 = run the two replaced instructions and continue.
static std::unordered_map<uint16_t, uint8_t*> g_bodies;  // game thread
static uint64_t g_bodies_at = 0;                         // game thread: when to look up the new ones, 0 = nothing to do
static bool scenery_changed(uint8_t* e);
static uint8_t __fastcall save_decide(uint8_t* ent) {
    if (!g_saving && !g_join_save) return 0;  // playing alone
    // What is about to go stays out of a newcomer's world (0x200: RVA 0x6A9710 sets it with the order). The order is an event, it waits while the host's game is held for
    // the newcomer, who never hears of it: a guest who came back at once found its old body there, whose ids the host then gave to the new one's things, and crashed.
    for (uint8_t* e = g_join_save ? ent : nullptr; e; e = parent_of(e)) if (*(uint32_t*)(e + 0x10C) & 0x200) return 1;
    if (g_join_save && scenery_changed(ent)) return 2;
    // only game saves: the same loop writes the qsave a joining client loads, which must hold the body
    auto from_body = [](uint8_t* e) { auto b = g_bodies.find(*(uint16_t*)(e + 0x108)); return b != g_bodies.end() && (!b->second || b->second == e); };
    if (g_saving && !is_hung(ent)) {
        if (from_body(ent) && !is_kit(ent)) return 1;  // its hands, even while a door has them
        for (uint8_t* e = ent; e; e = parent_of(e))
            if (from_body(e) && (is_player(e) || is_loose(e))) return 1;
    }
    // A magazine, butt or silencer on a loose gun has no state of its own, so the engine only notes "as in the level file". One
    // that was made during the game (on a gun a player dropped) is not in that file and would be gone after loading.
    return *(uint8_t**)ent - (uint8_t*)GetModuleHandleA(nullptr) == 0xAFF750 ? 2 : 0;
}
static uint8_t* near_page(uint8_t* exe) {  // within +-2 GB of the exe for a rel32 jmp or call
    uint8_t* p = nullptr;
    for (uintptr_t a = ((uintptr_t)exe - 0x100000) & ~0xFFFFull; !p && a > (uintptr_t)exe - 0x70000000; a -= 0x10000)
        p = (uint8_t*)VirtualAlloc((void*)a, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!p) LOG_ERROR("engine: no stub memory near the exe");
    return p;
}
static void install_save_skip(uint8_t* exe) {
    uint8_t* at = exe + 0x3CD59C;
    if (memcmp(at, "\x45\x85\xE4\x0F\x84\x43\x01\x00\x00", 9) != 0) { LOG_ERROR("engine: save loop bytes differ"); return; }
    uint8_t* stub = near_page(exe);
    if (!stub) return;
    uint8_t code[] = {
        0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53,  // push rax rcx rdx r8 r9 r10 r11
        0x55, 0x48, 0x89, 0xE5, 0x48, 0x83, 0xE4, 0xF0, 0x48, 0x83, 0xEC, 0x20,  // push rbp; mov rbp,rsp; align; shadow
        0x48, 0x89, 0xF1,                                      // mov rcx, rsi
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,                    // mov rax, save_decide   (offset 28)
        0xFF, 0xD0, 0x48, 0x89, 0xEC, 0x5D, 0x3C, 0x01,        // call rax; mov rsp,rbp; pop rbp; cmp al,1
        0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, 0x58,  // pops (flags kept)
        0x75, 0x0E, 0xFF, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  // jne +14; jmp [0x3CD9AD]   (offset 63)
        0x77, 0x05,                                            // ja +5: to the next jmp
        0x45, 0x85, 0xE4, 0x75, 0x0E, 0xFF, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  // test r12d; jnz +14; jmp [0x3CD6E8] (offset 84)
        0xFF, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,        // jmp [0x3CD5A5]   (offset 98)
    };
    auto put = [&](size_t off, const void* v) { memcpy(code + off, &v, 8); };
    put(28, (const void*)&save_decide);
    put(63, exe + 0x3CD9AD);
    put(84, exe + 0x3CD6E8);
    put(98, exe + 0x3CD5A5);
    memcpy(stub, code, sizeof(code));
    DWORD old;
    VirtualProtect(at, 9, PAGE_EXECUTE_READWRITE, &old);
    uint8_t jmp[9] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};
    int32_t rel = (int32_t)(stub - (at + 5));
    memcpy(jmp + 1, &rel, 4);
    memcpy(at, jmp, 9);
    VirtualProtect(at, 9, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 9);
    LOG_INFO("engine: save loop skips the joiner's body");
}
// Level change worker RVA 0x540C0 ("disconnect 1; [server 1;] map <level>"): story transitions run console
// "change_map <level>"; a host keeps its ENet session through it, and its net code then sends clients
// "change_map_cl <level>". A client that follows loads the level itself and crashed applying the level's
// .player data (AV RVA 0x3CA468, FINDINGS 5). So a client in a session skips it and counts the host as gone:
// dllmain restarts it and it joins the host's new level like after a host death.
// Session 13: instead it follows in this process (g_level_follow above); the restart is the fallback.
static void tracks_dump(bool raw);
static void key_run_remote(const std::string& args);  // "@key_press <owner id hex> <count> <index> <class rva hex> <action hex> <1|2>"
static void own_command(const std::string& args);  // "@own <owner id hex> <count> <class rva hex> <0 host|1 client|-1 nobody|-2 and as before>"
static void link_command(const std::string& args);  // "@link <owner id hex> <count> <index> <class rva hex> <offset hex>"
static void shot_command(const std::string& args);  // "@shot <mounted gun's id hex> <rounds left> <position, direction, spread: 7 floats as hex>", as in Shot
static void give_command(const std::string& args);  // "@give <entity id hex> <times> <flag> <item+0xAA..0xB1 hex>"
static void take_command(const std::string& args);  // "@take <entity id hex> <by: 0 the host | 1 the partner | 2 nobody> <flag> <both>", see struct Take
static void act_run_local(const std::string& args);  // "@act <slot code> <owner id hex> <count> <index> <class rva hex> <age ms> [1 = don't wait for the animation]"
static void burn_command(const std::string& args);  // "@burn <web's id hex>"
static void act_pending_run();
static void game_tick();
static void remove_entity(uint8_t* e);
static void partner_dies(uint8_t* e);
static void msg_forget_peers();
static uint8_t* partner_entity();
static uint8_t* entity_child(uint8_t* e, int i);
static uint8_t* entity_by_id(unsigned id);
static const char* entity_name(uint8_t* e);
extern std::string g_dump_dir;  // folder of this DLL's logs
struct Packed { int parent, count; std::vector<uint8_t> data; };  // see "the partner's own things"; parent: its place in the list, -1 = the partner
using Kits = std::array<std::vector<Packed>, kSlots>;      // of each guest
static Kits g_kit, g_kit_next;                             // game thread; next: until the level is there that it is for
static void kit_arrives() { if (std::any_of(g_kit_next.begin(), g_kit_next.end(), [](auto& k) { return !k.empty(); })) g_kit = std::exchange(g_kit_next, {}); }
static uint64_t g_kit_loose_until[kSlots] = {};
static std::vector<std::array<uint16_t, 3>> g_kit_counts;  // {thing of a guest's new body, how many, whose}
static std::vector<Packed> kit_of(uint8_t* body);
static Kits kits_now();
struct Mine { uint16_t what; uint8_t side, seen; };  // see "Loot". side: whose, kNobody = nobody's own; seen: it can be seen, by whom it is for
static std::vector<Mine> g_loot_next, g_loot_save;  // as g_kit_next and g_kit_save
static std::vector<Mine> loot_list(bool all);
static void loot_begin(std::vector<Mine> with);
static std::vector<uint8_t> stills(), g_stills_save;  // see "Bodies that the story has switched off"
static void stills_begin(std::vector<uint8_t> with);
static int count_of(uint8_t* e);
static void count_set(uint8_t* e, int n);
static int count_slot(uint8_t* e);
static int slot_split(uint8_t* e, int& n);
static uint8_t* item_of(uint8_t* e);
// See "Down instead of dead". MSG_DOWN from the host is this struct, with the rules of the game beside it. who: whose player, -1 nobody
struct Down { int8_t who = -1; uint8_t rule = 0; uint16_t left = 0, help = 0; uint8_t difficulty = 1, survival = 0; };  // ms until it is over, ms helped so far
static std::atomic<Down> g_down;
static std::atomic<bool> g_rules_told{false};  // client: g_down has just come from the host
static void play_style(bool survival);
static void down_up(const char* why);
static bool goes_down(uint8_t* e, const uint8_t* hit = nullptr);
static bool unhurt(uint8_t* e);
static bool in_the_air(int side);
using change_map_t = void(__fastcall*)(const char*);
static change_map_t g_change_map_orig = nullptr;
static void __fastcall change_map_hook(const char* level) {
    // a second call follows after the net state was reset (verified), so once rejoining, block every one
    // The MP flag is already 0 here (the client's level-change code clears it, expecting the worker to load the
    // level). The net frame (RVA 0x6BB150) only runs while it is set, so put it back: our channel must keep running.
    if (g_level_follow || (g_mp_flag && local_slot() >= 1 && g_players && g_players->size >= 2)) {
        LOG_INFO(std::string("engine: host changes level to ") + (level ? level : "?") + ", following (mp was " +
                 std::to_string(g_mp_flag ? *g_mp_flag : -1) + ")");
        // When this news is lost and repeated, "level ready" comes along with it, and our messages are read a frame before the engine's. The guest then waited for one that had already come
        if (!g_level_follow.exchange(true) && GetTickCount64() - g_level_told < 1000) g_level_ready = true;
        if (g_mp_flag) *g_mp_flag = 1;
        return;
    }
    LOG_INFO(std::string("engine: change level to ") + (level ? level : "?"));
    down_up("the next level");
    if (engine_hosting()) {
        g_kit_next = kits_now();
        engine_msg_send(33 /* MSG_NEXT */, level, level ? strlen(level) : 0);
    }
    stills_begin({});
    g_change_map_orig(level);
}
// RVA 0x3CA400 (virtual, no direct callers) replaces the controlled player *(g_level+0x38) with the one in a level's
// "<level>.player" carry-over data (chunk_player_data). A client loading the host's level after a story level
// change has no controlled entity yet and crashed on the null (AV RVA 0x3CA468); its body comes from the host.
using player_data_t = uintptr_t(__fastcall*)(void*, void*, int);
static player_data_t g_player_data_orig = nullptr;
static uintptr_t __fastcall player_data_hook(void* a, void* data, int flag) {
    uint8_t* lvl = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD820);  // shortcut: fixed RVA (g_level)
    if (lvl && !*(void**)(lvl + 0x38)) {
        LOG_INFO("engine: level player data skipped (no controlled entity)");
        return 1;
    }
    // Host on a story level change: the record creator RVA 0x6A5B90 gives the carried-over items low ids
    // (0x0..0x23: record ids < 0x100 kept, children from the low pool RVA 0x4B170), and a client joining that
    // world crashed in the qsave load (FINDINGS 5). While hosting, three patches send every record through the
    // normal allocator RVA 0x4BBE0 (ids >= 0x100, old->new pair in the remap map) and remap low parent ids too.
    struct { uint32_t rva; const char* orig; const char* patch; int n; } p[] = {
        {0x6A5DA3, "\x0F\x86\x9D\x01\x00\x00", "\x90\x90\x90\x90\x90\x90", 6},  // id < 0x100: no keep-as-is branch
        {0x6A5E23, "\x74\x0E", "\xEB\x0E", 2},                                // child: 0x4BBE0, not the low pool
        {0x6A5F8C, "\xB9\x00\x01\x00\x00", "\xB9\x00\x00\x00\x00", 5},        // parent remap from id 0, not 0x100
    };
    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    bool patch = engine_hosting();
    for (auto& q : p) patch = patch && memcmp(exe + q.rva, q.orig, q.n) == 0;
    if (engine_hosting() && !patch) {
        LOG_INFO("engine: level player data skipped (hosting, unknown exe bytes)");
        return 1;
    }
    auto put = [&](bool on) {
        for (auto& q : p) {
            DWORD old;
            VirtualProtect(exe + q.rva, q.n, PAGE_EXECUTE_READWRITE, &old);
            memcpy(exe + q.rva, on ? q.patch : q.orig, q.n);
            VirtualProtect(exe + q.rva, q.n, old, &old);
        }
        FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
    };
    if (patch) put(true);
    uintptr_t r = g_player_data_orig(a, data, flag);
    if (patch) {
        put(false);
        LOG_INFO("engine: level player data applied with new ids (hosting)");
    }
    kit_arrives();  // the host keeps its equipment on this level, so does the partner
    return r;
}
// Serializes the world: bool f(mgr, buffer, mode), mode 0 = game save, 1 = the qsave for a joining client. Returns 0
// when it can't save right now; the engine asks again next frame. A hosted game save must be written with the MP flag
// cleared (above), but with the flag cleared the engine refuses while network events are queued (count at net_core+0x112),
// so wait for an empty queue with the flag still set: the net frame that empties it only runs with the flag. (Clearing it
// from the request on stalled l11_dry's checkpoint for 15 s and the client dropped out.)
using serialize_t = uint32_t(__fastcall*)(void*, void*, uint32_t);
static serialize_t g_serialize_orig = nullptr;
static void act_replay_make();
static void ghost_update(bool joins = false);
// A save holds the engine's timed calls (RVA 0xFC10B8: lock, entries +8, count +0x12; an entry is 24 bytes, the call at +8).
// One for a script block without a script (+0x10) crashes the save (RVA 0x7534B5): seen on the host when the partner joined
// again after both had died. Such a block is gone, so its calls are taken out with the engine's own remove (RVA 0x694200).
static int drop_dead_timers() {
    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    uint8_t* list = exe + 0xFC10B8;
    if (memcmp(exe + 0x7534B5, "\x48\x8B\x49\x58", 4) != 0) return 0;
    uint64_t dead[16][2]; int n = 0;
    while (InterlockedCompareExchange((volatile LONG*)list, -1, 0)) YieldProcessor();
    for (int i = 0; i < *(uint16_t*)(list + 0x12) && n < 16; ++i) {
        const uint64_t* call = (const uint64_t*)(*(uint8_t**)(list + 8) + 24 * i + 8);
        if (!(call[0] >> 63) || (call[0] & 3)) continue;  // not a script block
        uint64_t script = 0;
        __try { script = *(uint64_t*)((call[0] & ~(1ull << 63)) + 0x10); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        if (!script) { dead[n][0] = call[0]; dead[n++][1] = call[1]; }
    }
    *(volatile LONG*)list = 0;
    for (int i = 0; i < n; ++i) ((uint64_t(__fastcall*)(void*, void*))(exe + 0x694200))(list, dead[i]);
    return n;
}
// A player's own inventory (vtable RVA 0xB2D218) saves one byte more, _fsm_update_mode at its end, than the inventory of
// somebody else's body (vtable RVA 0xB2CF10) loads. The joiner loads the host's body as the latter, so it read everything
// after that byte shifted by one. Often it got back in step by luck; with a crosshair spread of 0 it crashed.
using inv_save_t = uint64_t(__fastcall*)(void*, uint8_t**);
static inv_save_t g_inv_save_orig = nullptr;
static uint64_t __fastcall inv_save_hook(void* inv, uint8_t** stream) {
    uint64_t r = g_inv_save_orig(inv, stream);
    if (g_join_save) --*(uint8_t**)(*(uint8_t**)(*stream + 0x90) + 8);  // the buffer's write position
    return r;
}
// ---- the partner's own things -------------------------------------------------------------------------------------
// A new body of the partner is a copy of the host's player. What the partner itself had, guns, ammo, medkits, comes along instead
// of the host's: the spawn event (@spawn_player) copies from any entities that both games have.
//  - After a death from the old body, which is still there.
//  - On the next level, after a checkpoint or a new connection the host makes the things again, loose and not drawn, right before
//    the joiner's copy of the world is written. It wrote them down the way the engine copies an entity (RVA 0x6A85C0).
// Every save of a hosted game has them in "<save>.kit" next to our logs. Without such a file, and on a level that starts without
// the host's old equipment (l01_hunter), the partner gets a copy of the host's things.
static uintptr_t class_of(uint8_t* e) { return *(uint8_t**)e - (uint8_t*)GetModuleHandleA(nullptr); }
using triples_t = void(__fastcall*)(void* server, void** what, void* list, uint16_t in);
using spawn_ev_t = void(__fastcall*)(void*, uint8_t, void* list, void**, void**, void**, int no_bone, int is_player, int slot, uint8_t, int, void*, void*);
// Host: a copy of a thing and all it holds, in both games, in the same place, or at the same bone of the entity `in` (0xFFFF none). Returns its id; it is there
// some frames later, before any use that is queued after it. The way of the engine's "spawn N copies" (RVA 0x6951C0): RVA 0x6A9A80 lists {source id, new id,
// parent}, the thing itself last, and RVA 0x6BA940 queues the event.
static uint16_t thing_copy(uint8_t* e, uint16_t in) {
    auto* exe = (uint8_t*)GetModuleHandleA(nullptr);
    struct { uint16_t* data; uint16_t cap, size; } list{};  // shortcut: data leaks (a few bytes per copy), the engine frees it with its own allocator
    void *src = *(void**)(e + 0xA0), *none = nullptr;
    if (src) ((triples_t)(exe + 0x6A9A80))(*(void**)(exe + 0xFBD850), &src, &list, in);
    if (!list.size) return 0xFFFF;
    const uint16_t id = list.data[(list.size - 1) * 3 + 1];  // the event empties the list
    ((spawn_ev_t)(exe + 0x6BA940))(nullptr, 0, &list, &src, &none, &none, 0, 0, -1, 0, 0, nullptr, nullptr);
    return id;
}
static const uintptr_t kMountedGun = 0xA75EF8;  // +0x4A0 stage, +0x4B3 in use, +0x4C0 handle of who, +0x6C8 height and side in percent
struct Archive {  // the engine's archive in memory: vtable RVA 0xE28D20, constructor 0x50C30, start 0x6BB3A0
    alignas(16) uint8_t b[0x100] = {};
    uint8_t* buf;  // references +0xC, +0x10 {data**, position, capacity}
    explicit Archive(const std::vector<uint8_t>* from, uint32_t flags = 0x10) {  // 0x10: names as text
        uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
        buf = ((uint8_t*(__fastcall*)())(exe + 0x3C900))();
        *(int*)(buf + 0xC) = 1;
        if (from) {
            ((void(__fastcall*)(void*, uint32_t, uint32_t, uint32_t))(exe + 0x2D780))(buf + 0x10, (uint32_t)from->size() + 16, 0, 0);
            memcpy(start(), from->data(), from->size());
            *(uint8_t**)(buf + 0x18) = start() + from->size();
        }
        ((void(__fastcall*)(void*))(exe + 0x50C30))(b);
        *(void**)b = exe + 0xE28D20;
        ((void(__fastcall*)(void*, void*, uint32_t, uint32_t, void*))(exe + 0x6BB3A0))(b, &buf, !from, flags, nullptr);
        *(int*)(b + 0x14) = 1 << 20;  // references: it lives on our stack
    }
    ~Archive() {  // as 0x6A85C0 does
        uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
        auto let_go = [&](uint8_t** h) {
            if (*h && InterlockedDecrement((LONG*)(*h + 0xC)) == 0) ((void(__fastcall*)(void*, void*))(exe + 0x2F2B0))(h, *h);
            *h = nullptr;
        };
        let_go((uint8_t**)(b + 0xB0));
        *(void**)b = exe + 0xE28D78;
        ((void(__fastcall*)(void*))(exe + 0x50A80))(b);
        let_go(&buf);
    }
    uint8_t* start() const { return **(uint8_t***)(buf + 0x10); }
    uint8_t* end() const { return *(uint8_t**)(buf + 0x18); }
};
// Scripts hang effects (a voice in the player's ear, l36's dust) and props (l19: the child on the back) on "the player".
static bool is_hung(uint8_t* e) { return class_of(e) == 0xA69168 || (class_of(e) == 0xB14808 && strcmp(entity_name(e + 0xA0), "han_shooting") != 0); }
static bool is_kit(uint8_t* e) {  // no part of the body: map, timers, hands and knife, "han_shooting", torch, lighter, charger
    for (uintptr_t part : {0xAF0178, 0xA721E0, 0xA71310, 0xA70490, 0xB14808, 0xA6E848, 0xAF5610, 0xB0EDB8}) if (class_of(e) == part) return false;
    return !is_hung(e);
}
static std::vector<uint8_t*> parts_of(uint8_t* body) {
    std::vector<uint8_t*> out;
    for (int i = 0; i < *(uint16_t*)(body + 0x15A); ++i) if (uint8_t* c = entity_child(body, i); c && !is_kit(c) && !is_hung(c)) out.push_back(c);
    return out;
}
static void mask_on_head(uint8_t* mask, bool on);
static std::vector<uint8_t*> kit_on(uint8_t* body) {
    std::vector<uint8_t*> out;
    for (int i = 0; i < *(uint16_t*)(body + 0x15A); ++i) if (uint8_t* c = entity_child(body, i); c && is_kit(c)) out.push_back(c);
    for (uint8_t* e : out) if (class_of(e) == 0xAFAA90) mask_on_head(e, false);  // a copy made on the head would hang in the air
    return out;
}
static void kit_pack(uint8_t* e, int parent, std::vector<Packed>& out) {
    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    Archive a(nullptr);
    void *ar = a.b, *h = *(void**)(e + 0xA0);
    ((void(__fastcall*)(void*, void**, void**))(exe + 0x6A6760))(*(void**)(exe + 0xFBD850), &h, &ar);
    out.push_back({parent, count_slot(e), std::vector<uint8_t>(a.start(), a.end())});
    const int me = (int)out.size() - 1;
    for (int i = 0; i < *(uint16_t*)(e + 0x15A) && out.size() < 512; ++i) if (uint8_t* c = entity_child(e, i)) kit_pack(c, me, out);
}
static std::vector<Packed> kit_of(uint8_t* body) {
    std::vector<Packed> out;
    for (uint8_t* e : kit_on(body)) kit_pack(e, -1, out);
    LOG_INFO("engine: the partner's own things: " + std::to_string(out.size()));
    return out;
}
static Kits kits_now() {  // of a guest without a body: what waits for them
    Kits all = g_kit;
    for (int s = 1; s < kSlots && engine_hosting(); ++s) if (uint8_t* e = body_of(s)) all[s] = kit_of(e);
    return all;
}
static uint8_t* thing_make(const Packed& p, const float* at, uint16_t on, uint16_t id) {  // on: 0xFFFF = lies loose; id: 0xFFFF = the next free one
    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    Archive a(&p.data);
    void* ar = a.b;
    struct { uint8_t*** data; uint16_t cap, size; } made{};
    ((void(__fastcall*)(void*, uint32_t, void*, uint32_t, const float*, void**, void*, uint32_t, uint32_t, uint64_t))(exe + 0x6A8A10))(  // the last one: it writes there
        *(void**)(exe + 0xFBD850), 0x1E, &made, on, at, &ar, nullptr, id, p.parent < 0, 0);
    uint8_t* e = made.size && made.data[0] && *made.data[0] ? *made.data[0] - 0xA0 : nullptr;
    if (!e) return nullptr;
    *(uint32_t*)(e + 0x10C) &= ~2u;  // not drawn
    int n = p.count;  // the number of medkits and the slot of a gun are no part of what is written down
    if (const int slot = slot_split(e, n)) item_of(e)[0xAA] = (uint8_t)slot;
    if (count_of(e) != n) count_set(e, n);
    return e;
}
struct Made { uint16_t id, on; int count; uint32_t size; };  // MSG_KIT: the place (16 floats), then this and the data of each thing
static bool kit_unpack(int side) {  // true: made just now
    uint8_t* me = controlled();
    auto &kit = g_kit[side];
    auto &loose = g_kit_loose[side];
    if (kit.empty() || !loose.empty() || !me) return false;
    g_kit_loose_until[side] = 0;  // until the body has come
    alignas(16) float at[16];
    memcpy(at, me + 0xC0, sizeof(at));
    at[13] -= 50;  // out of sight: the joiner's game draws the parts of the guns
    std::vector<uint16_t> ids;
    std::vector<uint8_t> tell((uint8_t*)at, (uint8_t*)(at + 16));
    for (auto& p : kit) {
        const uint16_t on = p.parent < 0 ? 0xFFFF : ids[p.parent];
        uint8_t* e = thing_make(p, at, on, 0xFFFF);
        ids.push_back(e ? *(uint16_t*)(e + 0x108) : 0xFFFF);
        if (!e) continue;
        g_bodies[ids.back()] = e;  // no save may hold it
        if (p.parent < 0) loose.push_back(ids.back());
        const Made m = {ids.back(), on, p.count, (uint32_t)p.data.size()};
        tell.insert(tell.end(), (uint8_t*)&m, (uint8_t*)(&m + 1)), tell.insert(tell.end(), p.data.begin(), p.data.end());
    }
    // Every game copies the new body from its own entities (0x6B2490). Guests who have the host's world already would not know these: a third player had no guns there.
    uint32_t to = 0;
    for (int s = 1; s < kSlots; ++s) if (const int st = slot_state(s); st >= 3 && st <= 5) to |= 1u << s;
    if (to) engine_msg_send(35 /* MSG_KIT */, tell.data(), tell.size(), to);
    LOG_INFO("engine: made " + std::to_string(loose.size()) + " things of the partner again");
    return !loose.empty();
}
static void kits_received(std::vector<std::vector<uint8_t>>& out);
static void kits_make() {  // a guest: the things of another guest's next body
    std::vector<std::vector<uint8_t>> in;
    kits_received(in);
    float at[16];
    for (auto& m : in) for (size_t i = sizeof(at); i + sizeof(Made) <= m.size();) {
        Made t;
        memcpy(at, m.data(), sizeof(at)), memcpy(&t, &m[i], sizeof(t)), i += sizeof(t);
        if (t.size > m.size() - i) break;
        if (!entity_by_id(t.id)) thing_make({t.on == 0xFFFF ? -1 : 0, t.count, {m.begin() + i, m.begin() + i + t.size}}, at, t.on, t.id);
        i += t.size;
    }
    if (!in.empty()) LOG_INFO("engine: things for the next body of another guest, sets: " + std::to_string(in.size()));
}
static std::string kit_file(const char* save) { return g_dump_dir + std::string(save).substr(0, 64) + ".kit"; }
static Kits g_kit_save;  // game thread: as it was when the save was serialized
// The file is from the time of one guest: there a parent of -1 means theirs, and side 2 nobody. Now -2 and side 3 are the second one's, and so on.
static void kit_write(const char* save, const Kits& kits, std::vector<Mine> loot, const std::vector<uint8_t>& still) {
    FILE* f = nullptr;
    size_t things = 0;
    for (auto& kit : kits) things += kit.size();
    if (!things && loot.empty() && still.empty()) { DeleteFileA(kit_file(save).c_str()); return; }
    if (fopen_s(&f, kit_file(save).c_str(), "wb") != 0) return;
    const uint32_t head[] = {0x3154494B, (uint32_t)things};  // "KIT1"
    fwrite(head, 4, 2, f);
    for (int s = 1, first = 0; s < kSlots; first += (int)kits[s++].size())
        for (auto& p : kits[s]) {
            const int32_t h[] = {p.parent < 0 ? -s : first + p.parent, p.count, (int32_t)p.data.size()};
            fwrite(h, 4, 3, f), fwrite(p.data.data(), 1, p.data.size(), f);
        }
    for (Mine& m : loot) m.side = m.side == kNobody ? 2 : m.side > 1 ? m.side + 1 : m.side;
    fwrite(loot.data(), sizeof(Mine), loot.size(), f);
    const Mine end = {0xFFFF};
    fwrite(&end, sizeof(end), 1, f), fwrite(still.data(), 1, still.size(), f);
    fclose(f);
}
void engine_save_chosen(const char* save) {  // a save is about to be loaded: g_kit once its level is there
    g_kit_next = {}, g_loot_next.clear(), stills_begin({});
    FILE* f = nullptr;
    if (!save || strpbrk(save, "\\/:") || fopen_s(&f, kit_file(save).c_str(), "rb") != 0) return;
    uint32_t head[2] = {};
    bool ok = fread(head, 4, 2, f) == 2 && head[0] == 0x3154494B && head[1] <= 512 * kSlots;
    std::vector<std::pair<int, int>> place;  // {whose, where in their list}
    for (uint32_t i = 0; ok && i < head[1]; ++i) {
        int32_t h[3] = {};
        ok = fread(h, 4, 3, f) == 3 && h[0] > -kSlots && h[0] < (int)i && h[2] > 0 && h[2] < 1 << 20;
        if (!ok) break;
        const auto [side, parent] = h[0] < 0 ? std::pair(-h[0], -1) : place[h[0]];
        auto& kit = g_kit_next[side];
        place.push_back({side, (int)kit.size()});
        kit.push_back({parent, h[1], std::vector<uint8_t>(h[2])});
        ok = fread(kit.back().data.data(), 1, h[2], f) == (size_t)h[2];
    }
    for (Mine m; ok && fread(&m, sizeof(m), 1, f) == 1 && m.what != 0xFFFF;) m.side = m.side == 2 ? kNobody : m.side > 2 ? m.side - 1 : m.side, g_loot_next.push_back(m);
    std::vector<uint8_t> still, part(1 << 16);
    while (size_t n = ok ? fread(part.data(), 1, part.size(), f) : 0) still.insert(still.end(), part.begin(), part.begin() + n);
    stills_begin(std::move(still));
    fclose(f);
    if (!ok) g_kit_next = {};
    LOG_INFO("engine: the partner's own things in save '" + std::string(save) + "': " + std::to_string(ok ? place.size() : 0));
}
// What the partner's new body takes along, empty: a copy of the host's. Mask and filters are the better ones of the two players:
// nobody may come back into bad air without any.
static std::vector<uint8_t*> spawn_kit(int slot) {
    std::vector<uint8_t*> own;
    uint8_t *old = entity_by_id(*(uint16_t*)((uint8_t*)g_players->array + slot * 0x70 + 0x64)), *host = controlled();
    if (is_player(old)) own = kit_on(old);
    for (uint16_t id : g_kit_loose[slot]) if (uint8_t* e = entity_by_id(id)) own.push_back(e);
    if (own.empty() || !host) return {};
    auto air = [](uint8_t* e) {  // seconds; any mask is better than filters alone
        return class_of(e) == 0xAFAA90 ? 100000 + *(float*)(e + 0x44C) : class_of(e) == 0xB0BFA0 ? *(float*)(e + 0x680) : -1;
    };
    float hosts = 0, mine = 0;
    std::vector<uint8_t*> better;
    for (uint8_t* e : kit_on(host)) if (float s = air(e); s >= 0) hosts += s, better.push_back(e);
    for (uint8_t* e : own) mine += (std::max)(0.f, air(e));
    if (hosts > mine) {
        own.erase(std::remove_if(own.begin(), own.end(), [&](uint8_t* e) { return air(e) >= 0; }), own.end());
        own.insert(own.end(), better.begin(), better.end());
    }
    if (!g_kit_loose[slot].empty()) g_kit_loose_until[slot] = GetTickCount64() + 5000;
    LOG_INFO("engine: the partner's body gets " + std::to_string(own.size()) + " things of its own" + (hosts > mine ? ", mask and filters as the host's" : ""));
    return own;
}
// RVA 0x6753F0 (manager, &name): writes the file, seconds after the world was serialized for it. The .kit goes with it. The engine
// refuses a save when the player has little air left, and drops it when the host dies before this.
using save_file_t = uint64_t(__fastcall*)(void*, uint8_t**);
static save_file_t g_save_file_orig = nullptr;
static uint64_t __fastcall save_file_hook(void* mgr, uint8_t** name) {
    const std::string save = name && *name ? (const char*)*name + 0x14 : "";  // "2033_coop_session"
    uint64_t r = g_save_file_orig(mgr, name);
    if (save.find("_coop_") == 4) kit_write(save.c_str() + 5, g_kit_save, g_loot_save, g_stills_save), ui_rules_of_save(save.c_str() + 5);
    return r;
}
// A co-op game has a difficulty and saves of its own, and what belongs to the single-player game stays as it is: from "@own_saves", "@net_host" or
// "connect" until the main menu is back.
// The difficulty: the game keeps the player's in one setting for everything (the value of the command "g_game_difficulty", goes into user.cfg). Each new
// body of a player sends that command with number 300 of the player's statistics, or with 1 where the engine does not find the player, as in the next
// level of a co-op game. So a partner brought theirs into the host's game and went home with 1. Outside of co-op the command gets the setting: the number
// is 1 after a start of the game, and a save that was loaded then went on with 1.
static void own_game_begins() { if (!own_game()) g_own_difficulty = ((uint8_t*)GetModuleHandleA(nullptr))[0xFD51EB]; }  // a "g_game_difficulty" may follow
using difficulty_t = void(__fastcall*)(void*, const char*);
static difficulty_t g_difficulty_orig = nullptr;
static std::atomic<int> g_new_bodies{0};  // whose command is still on its way
static void __fastcall difficulty_hook(void* command, const char* value) {  // RVA 0x1D7C20
    const auto* exe = (uint8_t*)GetModuleHandleA(nullptr);
    const std::string right = std::to_string(own_game() ? g_own_difficulty.load() : *(int*)(exe + 0xF2E128));  // the setting
    if (g_new_bodies > 0) --g_new_bodies, value = right.c_str();
    const uint8_t mp = *g_mp_flag;
    if (own_game()) *g_mp_flag = 1;  // then the engine changes only what counts, not the setting
    g_difficulty_orig(command, value);
    *g_mp_flag = mp;
    if (own_game()) g_own_difficulty = exe[0xFD51EB];
}
using player_spawn_t = uint64_t(__fastcall*)(void*, void*, uint16_t);
static player_spawn_t g_player_spawn_orig = nullptr;
static uint64_t __fastcall player_spawn_hook(void* e, void* data, uint16_t size) { ++g_new_bodies; return g_player_spawn_orig(e, data, size); }  // RVA 0x1DB140
// The saves: checkpoints and what a level's end writes are "2033_coop_auto_save", the belongings that a level starts with "2033_coop_<level>.player".
// RVA 0x679CF0 (manager, &level, &name) writes a save. A level's end gives no name, that means "auto_save", and has the belongings written as well.
using write_save_t = uint64_t(__fastcall*)(void*, void**, uint8_t**);
static write_save_t g_write_save_orig = nullptr;
static bool g_writes_save = false;  // game thread
static uint64_t __fastcall write_save_hook(void* mgr, void** level, uint8_t** name) {
    if (own_game() && (!*name || !*(uint16_t*)(*name + 0xC))) {
        LOG_INFO("engine: the save of the level's end is 'coop_auto_save'");
        ((void*(__fastcall*)(void*, uint8_t**, const char*))((uint8_t*)GetModuleHandleA(nullptr) + 0x6792D0))(mgr, name, "coop_auto_save");  // the name with "2033_"
        kit_write("coop_auto_save", kits_now(), {}, {}), ui_rules_of_save("coop_auto_save");
    }
    g_writes_save = true;
    const uint64_t r = g_write_save_orig(mgr, level, name);
    g_writes_save = false;
    return r;
}
// RVA 0x672260 (manager, &name, level) names the file with the belongings, for all who write, read or list them. A level that only the
// single-player story has reached starts with what the player had there.
using player_file_t = uint64_t(__fastcall*)(void*, uint8_t**, const char*);
static player_file_t g_player_file_orig = nullptr;
static uint64_t __fastcall player_file_hook(void* mgr, uint8_t** name, const char* level) {
    if (!own_game() || !level || strncmp(level, "2033\\", 5) != 0) return g_player_file_orig(mgr, name, level);
    const std::string own = std::string("coop_") + (level + 5);
    return g_player_file_orig(mgr, name, g_writes_save || ui_save_there(own + ".player") ? ("2033\\" + own).c_str() : level);
}
// RVA 0x1E74D0 ("'player' rejects the save"): no checkpoint while a player stands in bad air with less than 90 s of filters, or both would come back to a
// place where that one dies again and again. The engine asks the host's player only. The partner's game asks for its own and tells it with MSG_STATE.
using no_save_t = bool(__fastcall*)(uint8_t*);
static no_save_t g_no_save_orig = nullptr;
static std::atomic<bool> g_chokes{false}, g_partner_chokes{false};
static std::atomic<uint8_t> g_camera{0};  // who holds it, see camera_held; told the same way
static bool __fastcall no_save_hook(uint8_t* player) { return g_no_save_orig(player) || (g_partner_chokes && engine_hosting() && partner_entity()); }
// Scenery (+0x10C & 0x400) comes out of a save as it was when its level began: in single player, too, a lamp that a script or a hand
// has switched and smoke that a script has started are in their first state after loading. The partner has to see ours, so its save
// holds what differs from the start. The engine keeps that (RVA 0x3CABE0 makes the list at 0xF5F3C0, sorted by id).
static bool scenery_changed(uint8_t* e) {
    struct Start { uint32_t id; uint8_t* made; int made_n; uint8_t* state; int state_n; };
    if ((*(uint32_t*)(e + 0x10C) & 0x10400) != 0x400) return false;
    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);  // shortcut: fixed RVAs
    const Start *all = *(Start**)(exe + 0xF5F3C0), *end = all + *(uint16_t*)(exe + 0xF5F3CA);
    const uint16_t id = *(uint16_t*)(e + 0x10A);
    const Start* s = std::lower_bound(all, end, id, [](const Start& a, uint16_t b) { return a.id < b; });
    if (s == end || s->id != id) return false;
    auto differs = [&](bool state, const uint8_t* was, int n, int most) {
        Archive a(nullptr, 0x30);
        void *ar = a.b, *h = *(void**)(e + 0xA0);
        using step_t = void(__fastcall*)(void*, uint32_t);
        (*(step_t**)ar)[3](ar, 0);  // begin
        if (state) (*(void(__fastcall***)(void*, void**))e)[0x160 / 8](e, &ar);
        else ((void(__fastcall*)(void*, void**, void**))(exe + 0x6A6760))(*(void**)(exe + 0xFBD850), &h, &ar);
        (*(step_t**)ar)[2](ar, 0);  // end
        if (a.end() - a.start() != n) return true;
        for (int i = 0; i < n; ++i) if (a.start()[i] != was[i] && --most < 0) return true;
        return false;
    };
    // An empty state is 9 bytes long: a point or a path has none. The first part holds four bytes that nobody has set.
    return (s->state_n > 9 && differs(true, s->state, s->state_n, 0)) || differs(false, s->made, s->made_n, 4);
}
static void swap_used(bool before, bool joins);
static uint32_t joiners();
static uint32_t __fastcall serialize_hook(void* mgr, void* buf, uint32_t mode) {
    if (mode == 1 && local_slot() == 0) {
        bool made = false;
        for (int s = 1; s < kSlots; ++s) if (joiners() >> s & 1) made |= kit_unpack(s);
        if (made) return 0;  // the engine asks again: it waits until the new things are ready
    }
    if (int n = drop_dead_timers()) LOG_INFO("engine: saving without " + std::to_string(n) + " timed calls of deleted scripts");
    if (mode == 1) {
        ghost_update(true);
        act_replay_make();
        g_join_save = true;
        swap_used(true, true);
        uint32_t r = g_serialize_orig(mgr, buf, mode);
        swap_used(false, true);
        g_join_save = false;
        return r;
    }
    const bool hosted = mode == 0 && g_mp_flag && *g_mp_flag && local_slot() == 0;
    if (hosted && *(uint16_t*)((uint8_t*)g_players - 0x18 + 0x112)) return 0;
    if (mode == 0) g_kit_save = kits_now(), g_loot_save = loot_list(true), g_stills_save = stills();
    if (!hosted) return g_serialize_orig(mgr, buf, mode);
    *g_mp_flag = 0;
    g_saving = true;
    swap_used(true, false);
    // A checkpoint is where the one ahead is, and both begin there again. The place where the host still stands may be cut off by then.
    uint8_t *me = controlled(), *ahead = me && g_lead > 0 && !parent_of(me) && !platform_of(me) ? body_of(g_lead) : nullptr;
    if (ahead && (parent_of(ahead) || *(float*)(ahead + 0x308) <= 0 || in_the_air(g_lead))) ahead = nullptr;
    alignas(16) uint8_t at[64];
    if (ahead) memcpy(at, me + 0xC0, 64), memcpy(me + 0xC0, ahead + 0xC0, 64);
    walls_in_save(true);
    uint32_t r = g_serialize_orig(mgr, buf, mode);
    walls_in_save(false);
    if (ahead) memcpy(me + 0xC0, at, 64);
    if (ahead && r) LOG_INFO("engine: the checkpoint is at the partner's place");
    swap_used(false, false);
    g_saving = false;
    *g_mp_flag = 1;
    LOG_INFO("engine: hosted game save serialized: " + std::to_string(r));
    return r;
}
// RVA 0x7531B0 finds the script block a save refers to; for a missing entity it stops the game, unless its last argument
// (silent) is set. A checkpoint leaves the joiner's body out (above), but not a timed script call that waits for that body,
// and such a save could not be loaded. Silent, the callers skip the reference.
using script_block_t = void*(__fastcall*)(uint16_t, void*, uint16_t, uint32_t);
static script_block_t g_script_block_orig = nullptr;
static void* __fastcall script_block_hook(uint16_t entity, void* name, uint16_t index, uint32_t silent) {
    void* block = g_script_block_orig(entity, name, index, 1);
    if (!block && !silent) LOG_INFO("engine: loading without the script call of missing entity " + std::to_string(entity));
    return block;
}
// RVA 0x6E5860 (stream, call) writes a timed call of an entity into a save, or an empty one if the engine never saves that entity (vtbl+0xB80). The same for
// what a checkpoint leaves out: a sound that still waited on the partner's body was a call of a missing entity, and the host crashed at every load (AV 0x6E577E).
using entity_call_t = uint64_t(__fastcall*)(void*, const uint64_t*);
static entity_call_t g_entity_call_orig = nullptr;
static uint64_t __fastcall entity_call_hook(void* stream, const uint64_t* call) {
    static const uint64_t none[2] = {};
    uint8_t* e = (uint8_t*)(call[0] & 0x7FFFFFFFFFFFFFFC);  // the lowest two bits and the highest say what kind of call it is
    return g_entity_call_orig(stream, g_saving && e && save_decide(e) == 1 ? none : call);
}
static uintptr_t __fastcall save_hook(void* mgr, const char* name) {
    uint8_t mp = g_mp_flag ? *g_mp_flag : 0;
    // A joiner's game is a copy of the host's world: its saves would replace the player's own progress with an
    // unloadable or meaningless save, so a client in a session writes none.
    if (g_preload || (mp && *(int32_t*)((uint8_t*)GetModuleHandleA(nullptr) + 0xFD5028) > 0)) {  // net_core local index
        LOG_INFO(std::string("engine: save '") + (name ? name : "?") + "' skipped (client)");
        return 0;
    }
    if (own_game() && name && !strcmp(name, "auto_save")) name = "coop_auto_save";
    int busy = *(int*)((uint8_t*)mgr + 0x1D90);  // RVA 0x672130 drops a request while it is
    if (uint8_t* me = controlled(); !busy && me && !(g_no_save_orig && no_save_hook(me))) down_up("a checkpoint");  // the save would hold a player without health whom nobody attacks
    LOG_INFO(std::string("engine: save '") + (name ? name : "?") + "' mp=" + std::to_string(mp) + " state=" + std::to_string(busy));
    return g_save_orig(mgr, name);
}
// With the MP flag on (byte at RVA 0xFBDF2A) the players live by deathmatch rules (FINDINGS 9). The checks for that
// (byte ptr [rip+disp]) read a byte that is always 0 instead, the lowest one of the constant 1.0f:
// - A player's own inventory gives every type of gun a fixed slot, swaps whatever is in that slot and can't draw a third gun.
// - Every bullet that reaches a player hurts, and cracks the gas mask as much. In the story chance decides about both, on the
//   lowest difficulty more than half of the bullets miss, and a crack costs the mask a tenth.
// - An empty gas mask filter chokes nobody.
// - The weapon wheel does not notice a new gun: an empty picture in its slot.
// - Everything in the shops is free: things have a second price for deathmatch, which is 0.
// - A script wants to know who pressed a button on a menu page. A shop's way out does not say: nobody could leave.
// - A gun found or taken from the dead brings two or three spare magazines, and the rounds its owner had left. In the story it
//   holds as many as the level says.
// - A tap of the use key takes a gun if its slot is free. In the story it takes the rounds, and holding the key takes the gun.
// - The prompt on a gun says "replace" even with a slot free.
// - A short press of the map button of a gamepad does not light the lighter.
// - Players start and stop at once, without the story's 27.5 and 25 m/s2.
// - Creatures don't mind attacking from in front of a player's eyes.
// - Monsters without a prey walk around ("scr_monster_walkaround", for soldiers "scr_human_walkaround"). In the story they stand,
//   or face what alarmed them.
// - The gun that the host lays down or swaps is deleted after two minutes. This check also makes the gun a networked one, so only
//   its timer goes.
// One more rule has no check of its own: the other player's body throws out an item when another one takes its slot. All ammo
// shares one slot and most guns another, so the partner's body kept one gun and one kind of ammo. What a player drops comes
// with MSG_GUNS, see guns_sync.
static void story_rules(uint8_t* exe) {
    static const struct { uint32_t disp; int tail; } check[] = {  // disp: RVA of the displacement, tail: from there to the next instruction
        {0x1E312D, 4}, {0x1E317C, 4}, {0x1E31BD, 4}, {0x1E3274, 5},                                // what a hit does to a player
        {0x1E3CF2, 4}, {0x1E3DCD, 4}, {0x32B610, 5},                                               // ... and to the gas mask
        {0x329301, 4}, {0x329379, 4},                                                              // the filter runs out
        {0x25CBBF, 4}, {0x25CD58, 5},                                                              // the slot for a new item
        {0x4E637E, 5}, {0x4E67F2, 5}, {0x4E69D1, 5}, {0x4E6EDD, 5}, {0x4E73F1, 5}, {0x4E8625, 4},  // the weapon keys
        {0x4E96E0, 5}, {0x4E9901, 4},                                                              // taking a gun
        {0x4E969E, 4},                                                                             // the first grenade taken is ready to throw
        {0x528DA8, 5}, {0x528EA2, 5},                                                              // the weapon wheel after a gun was taken
        {0x20D4DA, 4},                                                                             // what things cost
        {0x40A4F0, 4},                                                                             // what a menu page tells a script
        {0x2A88D1, 4}, {0x2AAF55, 5},                                                              // rounds that come with a gun
        {0x28D045, 5}, {0x2AB938, 4},                                                              // a tap on a gun, and its prompt
        {0x274234, 4},                                                                             // the lighter on a gamepad
        {0x277BCA, 5},                                                                             // how fast a player starts and stops
        {0x56D7D0, 5},                                                                             // where creatures attack from
        {0x587615, 5}, {0x5876F6, 5}, {0x587D4F, 5}, {0x587D7C, 5}, {0x587EEB, 5}, {0x587F28, 5},  // what they do meanwhile
        {0x587F54, 5},
        {0x748B69, 4}};                                                                            // what a player drops is deleted after 10 s
    const uint32_t mp_flag = 0xFBDF2A, zero = 0xE69124, rule = 0x25C571, timer = 0x2A8CD4;
    bool ok = *(uint32_t*)(exe + zero) == 0x3F800000 && memcmp(exe + rule, "\x75\x1A\x49\x8B\x3F", 5) == 0 &&
              memcmp(exe + timer, "\xBA\x01\x00\x00\x00\xE8", 6) == 0;  // mov edx,1; call: start it again
    for (auto& c : check) ok = ok && *(int32_t*)(exe + c.disp) == (int32_t)(mp_flag - c.disp - c.tail);
    if (!ok) { LOG_ERROR("engine: story rules: bytes differ"); return; }
    auto put = [&](uint32_t rva, const void* bytes, size_t n) {
        DWORD old;
        if (!VirtualProtect(exe + rva, n, PAGE_EXECUTE_READWRITE, &old)) return;
        memcpy(exe + rva, bytes, n);
        VirtualProtect(exe + rva, n, old, &old);
    };
    for (auto& c : check) { int32_t disp = zero - c.disp - c.tail; put(c.disp, &disp, 4); }
    put(rule, "\xEB", 1);  // jne -> jmp
    put(timer + 1, "\x00", 1);  // mov edx,0: only stop it
}

static bool code_patch(uint8_t* at, const void* was, const void* now, size_t n) {
    DWORD old;
    if (memcmp(at, was, n) != 0 || !VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, now, n);
    VirtualProtect(at, n, old, &old);
    return true;
}
static void ease_rule(uint8_t* exe) {  // the copies of players and creatures run after their place at 10 per second, 100 ms late. Now that the places come evenly (steady.h), 20 does
    if (!code_patch(exe + 0x1F63D2, "\xF3\x0F\x59\x05\x72\x2F\xC7\x00", "\xF3\x0F\x59\x05\xA6\x2F\xC7\x00", 8) ||  // mulss xmm0,[0xE6934C] -> [0xE69380]
        !code_patch(exe + 0x19E0B9, "\xF3\x0F\x59\x05\x8B\xB2\xCC\x00", "\xF3\x0F\x59\x05\xBF\xB2\xCC\x00", 8))
        LOG_ERROR("engine: ease of the other game's bodies: bytes differ");
}
// RVA 0x6B4D00 sends the world: one packet every 66 ms, filled with the most urgent creatures until it has 128 bytes, about seven
// of them. In a fight with 40 the partner saw running monsters 1.7 m, at worst 14 m, from where the host had them. Now every
// 33 ms and up to 1024 bytes, which still fits into one datagram.
static void send_rate_rule(uint8_t* exe) {
    if (!code_patch(exe + 0x6B4D61, "\x48\x83\xC0\x42", "\x48\x83\xC0\x21", 4) ||                    // add rax,66
        !code_patch(exe + 0x6B5929, "\x41\x81\xF8\x80\x00\x00", "\x41\x81\xF8\x00\x04\x00", 6))     // cmp r8d,128
        LOG_ERROR("engine: send rate: bytes differ");
    // ENet has no more than 32 KB on the way to a player before an answer has to come: throttle * window >> 5. Since its version 1.3.10 it is 64 KB, and the partner has the
    // host's world of up to 710 KB in about half the time
    if (!code_patch(exe + 0x93E657, "\x41\xC1\xE8\x05", "\x41\xC1\xE8\x04", 4)) LOG_ERROR("engine: ENet's window: bytes differ");
}

// A lamp's saved state (RVA 0x31E240) says whether it shines at this moment. One that is asked to but can't yet, like the side
// light of l21's searchlight before the script turns that on, stayed dark for the partner. Save what the lamp is asked to do.
static void lamp_save_rule(uint8_t* exe) {
    static const uint8_t orig[] = {0x48, 0x8B, 0x83, 0x80, 0x04, 0, 0, 0x48, 0x85, 0xC0, 0x74, 0x0E, 0x8B};  // light = [rbx+480h]; its bit 6
    static const uint8_t code[] = {0x8A, 0x93, 0xD9, 0x04, 0, 0, 0xD0, 0xEA, 0x80, 0xE2, 0x01, 0xEB, 0x0F};  // mov dl,[rbx+4D9h]; bit 1; jmp
    if (!code_patch(exe + 0x31E26B, orig, code, sizeof(code))) LOG_ERROR("engine: lamp state: bytes differ");
}

// The engine's lock for the physics scene (read side: RVA 0x138780) lets no new reader in while a writer waits. The jobs of
// monsters read the scene and wait in the middle of it for the lock of another monster's body, whose own job may stand in
// front of the scene: nobody moves any more. A single player rarely sees that. In co-op a whole pack turns to a respawned
// partner in one frame, and the host's game hung. While others are reading, readers may pass now: writers < 16 x readers.
static void reader_lock_rule(uint8_t* exe) {
    static const uint8_t orig[] = {0x83, 0xBB, 0xE4, 0, 0, 0, 0, 0x7C, 0x0D,                         // cmp [rbx+E4h],0; jl wait
                                   0x83, 0xBB, 0xE0, 0, 0, 0, 0, 0x0F, 0x8E, 0xA3, 0, 0, 0};         // cmp [rbx+E0h],0; jle take
    static const uint8_t code[] = {0x6B, 0x83, 0xE4, 0, 0, 0, 0x10, 0x3B, 0x83, 0xE0, 0, 0, 0,       // imul eax,[rbx+E4h],16; cmp eax,[rbx+E0h]
                                   0x0F, 0x8D, 0xA6, 0, 0, 0, 0x0F, 0x1F, 0x00};                     // jge take; nop
    static_assert(sizeof(orig) == sizeof(code), "same place");
    if (!code_patch(exe + 0x1387B6, orig, code, sizeof(code))) LOG_ERROR("engine: reader lock: bytes differ");
}

// The queue every hit goes through in MP mode (hit_send_hook) takes hits on creatures and on what physics moves by itself, and asks each thing for that (RVA
// 0x221AD0, only there). Hits on all else were lost, also for the scripts: no number of shots stopped the pursuers' vehicles in l17, which an animation moves.
static void hit_things_rule(uint8_t* exe) {
    if (!code_patch(exe + 0x221AD0, "\x40\x53\x48\x83\xEC\x20", "\xB8\x01\x00\x00\x00\xC3", 6)) LOG_ERROR("engine: hits on things: bytes differ");  // return 1
}

static void install_save_hook() {
    static bool done = false;
    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    // shortcut: fixed RVA for this exe build (checked against the gamesave handler's bytes)
    if (done || memcmp(exe + 0x53D81, "\x48\x8B\x0D", 3) != 0) return;
    void** mgr = *(void***)(exe + 0xFBD7A8);
    if (!mgr) return;
    void* fn = ((void**)*mgr)[0x110 / 8];
    done = true;  // one attempt
    install_save_skip(exe);
    if (memcmp(exe + 0x540C0, "\x40\x53\x48\x83\xEC\x20\x48\x8B\xD9", 9) == 0 &&
        MH_CreateHook(exe + 0x540C0, (LPVOID)&change_map_hook, (LPVOID*)&g_change_map_orig) == MH_OK &&
        MH_EnableHook(exe + 0x540C0) == MH_OK)
        LOG_INFO("engine: level change hook installed");
    else LOG_ERROR("engine: level change hook failed");
    if (memcmp(exe + 0x3CA400, "\x48\x8B\xC4\x55\x41\x55\x41\x56\x41\x57", 10) == 0 &&
        MH_CreateHook(exe + 0x3CA400, (LPVOID)&player_data_hook, (LPVOID*)&g_player_data_orig) == MH_OK &&
        MH_EnableHook(exe + 0x3CA400) == MH_OK)
        LOG_INFO("engine: level player data guard installed");
    else LOG_ERROR("engine: level player data guard failed");
    if (memcmp(exe + 0x6756D0, "\x40\x53\x57\x41\x57\x48\x83\xEC\x40", 9) != 0 ||
        MH_CreateHook(exe + 0x6756D0, (LPVOID)&serialize_hook, (LPVOID*)&g_serialize_orig) != MH_OK ||
        MH_EnableHook(exe + 0x6756D0) != MH_OK)
        LOG_ERROR("engine: serialize hook failed");
    if (memcmp(exe + 0x6753F0, "\x40\x53\x57\x41\x56\x41\x57\x48\x83\xEC\x28", 11) != 0 ||
        MH_CreateHook(exe + 0x6753F0, (LPVOID)&save_file_hook, (LPVOID*)&g_save_file_orig) != MH_OK ||
        MH_EnableHook(exe + 0x6753F0) != MH_OK)
        LOG_ERROR("engine: save file hook failed: the partner's own things are not saved");
    if (memcmp(exe + 0x672260, "\x40\x53\x48\x81\xEC\x40\x02\x00\x00", 9) != 0 || memcmp(exe + 0x6792D0, "\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10", 10) != 0 ||
        memcmp(exe + 0x679CF0, "\x48\x89\x5C\x24\x18\x48\x89\x6C\x24\x20", 10) != 0 ||
        MH_CreateHook(exe + 0x672260, (LPVOID)&player_file_hook, (LPVOID*)&g_player_file_orig) != MH_OK || MH_EnableHook(exe + 0x672260) != MH_OK ||
        MH_CreateHook(exe + 0x679CF0, (LPVOID)&write_save_hook, (LPVOID*)&g_write_save_orig) != MH_OK || MH_EnableHook(exe + 0x679CF0) != MH_OK)
        LOG_ERROR("engine: own saves failed: a level's end writes into the single-player saves");
    if (memcmp(exe + 0x1E74D0, "\x40\x53\x48\x83\xEC\x20\x48\x8B\x01\x48\x8B\xD9\xFF\x90\x18\x11", 16) != 0 ||
        MH_CreateHook(exe + 0x1E74D0, (LPVOID)&no_save_hook, (LPVOID*)&g_no_save_orig) != MH_OK || MH_EnableHook(exe + 0x1E74D0) != MH_OK)
        g_no_save_orig = nullptr, LOG_ERROR("engine: save check failed: a checkpoint may hold a partner who has no air left");
    if (memcmp(exe + 0x1DB140, "\x48\x89\x5C\x24\x18\x48\x89\x54\x24\x10\x48\x89\x4C\x24\x08\x55", 16) != 0 ||
        memcmp(exe + 0x1D7C20, "\x48\x85\xD2\x0F\x84\xCD\x00\x00\x00\x57", 10) != 0 || *(uint64_t*)(exe + 0xF2E110) != (uint64_t)exe + 0xB1F4C0 ||
        MH_CreateHook(exe + 0x1DB140, (LPVOID)&player_spawn_hook, (LPVOID*)&g_player_spawn_orig) != MH_OK || MH_EnableHook(exe + 0x1DB140) != MH_OK ||
        MH_CreateHook(exe + 0x1D7C20, (LPVOID)&difficulty_hook, (LPVOID*)&g_difficulty_orig) != MH_OK || MH_EnableHook(exe + 0x1D7C20) != MH_OK)
        LOG_ERROR("engine: difficulty hooks failed: the players bring their own into the game, and take its difficulty home");
    if (memcmp(exe + 0x4E1FE0, "\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x57\x48\x83\xEC\x20\x48\x8B\xF9", 18) != 0 ||
        MH_CreateHook(exe + 0x4E1FE0, (LPVOID)&inv_save_hook, (LPVOID*)&g_inv_save_orig) != MH_OK ||
        MH_EnableHook(exe + 0x4E1FE0) != MH_OK)
        LOG_ERROR("engine: inventory save hook failed");
    story_rules(exe);
    reader_lock_rule(exe);
    send_rate_rule(exe);
    ease_rule(exe);
    lamp_save_rule(exe);
    hit_things_rule(exe);
    // A player who died threw out the two best guns, as soldiers do (RVA 0x1E2CB0, players only). The partner comes back and keeps its things.
    if (!code_patch(exe + 0x1E2CB0, "\x40\x55\x56", "\xC3\x55\x56", 3)) LOG_ERROR("engine: guns of the dead partner: bytes differ");
    if (memcmp(exe + 0x7531B0, "\x40\x56\x57\x41\x57\xB8\x10\x11\x00\x00", 10) != 0 ||
        MH_CreateHook(exe + 0x7531B0, (LPVOID)&script_block_hook, (LPVOID*)&g_script_block_orig) != MH_OK ||
        MH_EnableHook(exe + 0x7531B0) != MH_OK)
        LOG_ERROR("engine: script block hook failed");
    if (memcmp(exe + 0x6E5860, "\x48\x89\x5C\x24\x10\x48\x89\x74\x24\x18\x48\x89\x7C\x24\x20\x41\x56\x48\x83\xEC\x50", 21) != 0 ||
        MH_CreateHook(exe + 0x6E5860, (LPVOID)&entity_call_hook, (LPVOID*)&g_entity_call_orig) != MH_OK || MH_EnableHook(exe + 0x6E5860) != MH_OK)
        LOG_ERROR("engine: entity call hook failed: a checkpoint may not load again");
    bool ok = MH_CreateHook(fn, (LPVOID)&save_hook, (LPVOID*)&g_save_orig) == MH_OK && MH_EnableHook(fn) == MH_OK;
    char b[96];
    snprintf(b, sizeof(b), "engine: save hook at RVA 0x%llX %s", (unsigned long long)((uint8_t*)fn - exe), ok ? "ok" : "FAILED");
    LOG_INFO(b);
}
// After a map loads the engine waits in "mapstate_loaded_and_waiting" (game paused, so net isn't serviced) until a
// key press calls loader_finish(&g_loader) (RVA 0x69E4C0, g_loader RVA 0xFBDEA0; input callback at RVA 0x69E310).
// "@finish_load" makes that call directly.
using loader_finish_t = void(__fastcall*)(void*);
static loader_finish_t g_loader_finish = nullptr;
static void* g_loader = nullptr;
using pause_pop_t = void(__fastcall*)(void*, void**);
static pause_pop_t g_pause_pop = nullptr;  // RVA 0x664380 POP PAUSE(engine, &reason)
// Level signals: igame_level_signal(nullptr, &name_handle, nullptr, 0) (RVA 0x70EE60); name handles come from the
// string container: str_shared(*g_strc (RVA 0xFBD588), chars, len, 0) (RVA 0x656DB0).
using str_shared_t = void*(__fastcall*)(void*, const char*, uint32_t, uint64_t);
static str_shared_t g_str_shared = nullptr;
static void** g_strc = nullptr;
// Hold: both games stand still until both have loaded, so scripts and cutscenes start together (FINDINGS 4.1), and
// when one player pauses. It is a pause with our own reason on the engine's pause stack (g_loader+0x16FE0 {void** handles;
// u16 cap; u16 size}). A paused engine still runs its net frame; it only stops sending, see send_job_hook.
enum : uint8_t { RUNNING = 0, LOADING = 1, PAUSED = 2 };      // MSG_STATE payload
static std::atomic<uint8_t> g_partner{RUNNING};               // the last state of the other games together: the slowest counts
static std::atomic<int> g_partner_died[kSlots] = {};          // host: that guest's player died there (MSG_DIED): 0 no, 1 yes, else 0x10000 | the body's id
static std::atomic<int> g_partner_dead{0};                    // host: the guest whose death sends all back to the last checkpoint (game_tick)
static std::atomic<uint64_t> g_host_reloads{0};               // client: when the host said that somebody died and it goes back
static const char* died_text(bool self) {
    return self ? tr("You died. Back to the last checkpoint.", "Вы погибли. Возврат к последней контрольной точке.")
                : tr("Your partner died. Back to the last checkpoint.", "Напарник погиб. Возврат к последней контрольной точке.");
}
static uint32_t game_clock();
static std::atomic<bool> g_partner_here{false};               // host: a client is connected; client: never, ask g_client_world
static std::atomic<int> g_guests_here{0};                     // host: how many
static std::atomic<int> g_expect{1};                          // host: for so many g_expect_until counts
static std::atomic<int> g_players_told{2}, g_places_told{2};  // client: how many play, us included, and how many can
static std::atomic<bool> g_state_anew{false};                 // host: each guest has to hear of the others' states
static std::mutex g_msg_mtx;
struct Guest { void *peer, *was; uint32_t ip; uint16_t port; uint8_t state, camera; bool chokes; int ping = -1; uint64_t heard = 0; };  // ping: what their lan_ping() says, with every ping of theirs; heard: when a packet of theirs last came
static Guest g_guests[kSlots] = {};                           // host, by slot (g_msg_mtx). No peer: not here; the address stays for when they come back; was: their connection to the level before
static uint8_t slower(uint8_t a, uint8_t b) { return a == LOADING || b == LOADING ? LOADING : a | b; }
static void guests_count() {
    std::lock_guard<std::mutex> lk(g_msg_mtx);
    int n = 0;
    uint8_t state = RUNNING;
    bool chokes = false;
    for (const Guest& g : g_guests) if (g.peer) ++n, state = slower(state, g.state), chokes |= g.chokes;
    g_partner = state, g_guests_here = n, g_partner_here = n > 0, g_state_anew = true;
    if (g_partner_chokes.exchange(chokes) != chokes) LOG_INFO(chokes ? "engine: no checkpoint for now, the partner runs out of air" : "engine: the partner has air again");
}
static int guest_slot(const void* peer) {  // g_msg_mtx held; -1 = no guest, or it comes back with a new connection
    for (int s = 1; s < kSlots; ++s) if (peer && g_guests[s].peer == peer) return s;
    return -1;
}
enum { NOTICE_SCENE, NOTICE_END, NOTICE_END_COME, NOTICE_CLOSED, NOTICE_BROUGHT };  // MSG_WAIT: one of them for the other game
static const char* notice_text(size_t n) {
    switch (n) {
        case NOTICE_SCENE: return tr("This moves everybody. Wait here until all of you are together.", "Эта сцена перенесёт всех. Подождите остальных.");
        case NOTICE_END: return tr("This goes on when everybody is here, or in 20 seconds.", "Переход начнётся, когда соберутся все, или через 20 секунд.");
        case NOTICE_END_COME: return tr("You are waited for further on, 20 seconds at most. F8 takes you there.", "Вас ждут дальше (не более 20 секунд). F8 перенесёт к ним.");
        case NOTICE_CLOSED: return tr("The way closes behind the other player. F8 or GO TO MY PARTNER takes you there.", "Проход закрылся за другим игроком. F8 или «К НАПАРНИКУ» перенесёт к нему.");
        case NOTICE_BROUGHT: return tr("The story went on over here: you were too far behind.", "Сюжет пошёл дальше — вы слишком отстали.");
        default: return "";
    }
}
constexpr size_t kNoticeCount = 5;
constexpr uint32_t kFull = 0x4C4C5546, kLoads = 0x44414F4C;   // host to a player too many, or to one who comes while the next level loads: the reason why it is disconnected
static std::atomic<int> g_refused{0};                         // that player's side
int engine_refused() { return g_refused.exchange(0); }
static std::atomic<uint64_t> g_expect_until{0};               // host: wait for a client that is about to (re)join
static std::atomic<uint64_t> g_lobby_until{0};                // "@lobby": a game about to host stands still for its guests until then
static std::atomic<int> g_lobby_n{1};                         // and for how many
static std::atomic<bool> g_hold_off{false};                   // "@nowait": don't hold again before the next level
static const uint32_t kLoadLimitMs = 120000;                  // the host waits no longer than this for the partner
static std::atomic<bool> g_held{false};
std::string g_dump_dir;
static uint32_t* g_net_time = nullptr;                       // game clock in ms, RVA 0xFC1124
static std::atomic<uint32_t> g_hold_from{0};                  // host: a new level is not held before this game time
static void* g_hold_reason = nullptr;
static void hold(bool on) {  // game thread
    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    if (on == g_held || !g_loader || !g_pause_pop || !g_str_shared) return;
    if (memcmp(exe + 0x664480, "\x48\x89\x5C\x24\x10\x48\x89\x74\x24\x18", 10) != 0) return;  // PUSH PAUSE, fixed RVA
    if (!g_hold_reason) g_hold_reason = g_str_shared(*g_strc, "coop", 4, 0);
    (on ? (pause_pop_t)(exe + 0x664480) : g_pause_pop)(g_loader, &g_hold_reason);
    g_held = on;
    LOG_INFO(on ? "hold: waiting for the other player" : "hold: go");
}
// Takes every pause with this reason (null = every pause but our own) off that stack. A handle is a string object, its
// characters are at +0x14.
static void unpause(const char* reason) {  // game thread
    if (!g_loader || !g_pause_pop) return;
    auto* base = (uint8_t*)g_loader;
    for (int i = *(uint16_t*)(base + 0x16FEA) - 1; i >= 0; --i) {
        void* h = (*(void***)(base + 0x16FE0))[i];
        const char* name = h ? (const char*)h + 0x14 : "?";
        if (reason ? strcmp(name, reason) != 0 : h == g_hold_reason && g_held) continue;
        LOG_INFO(std::string("engine: unpause '") + name + "'");
        g_pause_pop(g_loader, &h);
    }
}
static bool paused_by_player() {  // any pause reason but ours
    auto* st = (uint8_t*)g_loader + 0x16FE0;
    int n = g_loader ? *(uint16_t*)(st + 10) : 0;
    return n > (g_held ? 1 : 0);
}
static bool death_menu() {  // open in our game: its pause is called "ui_menu [die_in_game]". Any thread, hence the __try.
    __try {
        auto* st = (uint8_t*)g_loader + 0x16FE0;
        for (int i = g_loader ? *(uint16_t*)(st + 10) - 1 : -1; i >= 0; --i)
            if (uint8_t* h = (*(uint8_t***)st)[i]) if (strstr((const char*)h + 0x14, "die_in_game")) return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}
static bool has_body() {  // our slot is linked (state 5) to the entity we control; a loading client briefly controls the map's own player
    uint8_t* e = controlled();
    int i = local_slot();
    uint8_t* p = g_players && i >= 0 && i < g_players->size ? (uint8_t*)g_players->array + i * 0x70 : nullptr;
    return e && p && ((*(uint32_t*)(p + 0x68) >> 16) & 7) == 5 && *(uint16_t*)(p + 0x64) == *(uint16_t*)(e + 0x108);
}
static std::atomic<uint64_t> g_body_seen{0};  // 0 when a level starts
static bool lacks_body() {  // not for the frame or two in which a respawn's new id is here and its body isn't: both games stopped for that
    if (has_body()) g_body_seen = GetTickCount64();
    return GetTickCount64() - g_body_seen > 300;
}
static int slot_state(int i) {  // 1 host starting, 2 connected, 3 has the host's level, 4 waiting for a body, 5 has one, 6 left
    if (!g_players || i < 0 || i >= (int)g_players->size) return 0;
    return *(uint32_t*)((uint8_t*)g_players->array + i * 0x70 + 0x68) >> 16 & 7;
}
static bool we_lie();
static int player_cam(bool* exclusive);
static void come_along(bool spot, int to);
static void notice(int side, int n);
static uint32_t joiners() {  // host, net frame: a bit for each slot that gets a copy of the world next
    uint32_t m = 0;
    for (int i = 1; g_players && i < g_players->size && i < kSlots; ++i)
        if (const int st = slot_state(i); (st == 1 || st == 2) && *(void**)((uint8_t*)g_players->array + i * 0x70 + 0x30)) m |= 1u << i;
    return m;
}
static uint8_t* host_body();
static uint8_t* body_of(int side) {
    if (side == my_side()) return controlled();
    if (!side) return host_body();
    uint8_t* e = slot_state(side) == 5 ? entity_by_id(*(uint16_t*)((uint8_t*)g_players->array + side * 0x70 + 0x64)) : nullptr;
    return is_player(e) ? e : nullptr;
}
static uint8_t* partner_entity() {  // host: the first guest who has a body
    for (int i = 1; i < kSlots; ++i) if (uint8_t* e = body_of(i)) return e;
    return nullptr;
}
static int my_side() { return (std::max)(0, local_slot()); }
static int side_of(const uint8_t* body) {  // any thread. A body that is no player's any more counts as the host's for a guest, for the host as the first guest's
    if (body == controlled()) return my_side();
    int first = 0;
    for (int s = my_side() ? 0 : 1; s < kSlots; ++s) {
        if (s == my_side() || slot_state(s) != 5) continue;
        if (body && *(uint16_t*)((uint8_t*)g_players->array + s * 0x70 + 0x64) == *(uint16_t*)(body + 0x108)) return s;
        if (!first) first = s;
    }
    return my_side() ? 0 : (std::max)(first, 1);
}
static bool lives(const uint8_t* e) { return e && *(float*)(e + 0x308) > 0; }
static bool in_lobby() { return local_slot() < 1 && g_guests_here < g_lobby_n && GetTickCount64() < g_lobby_until; }
static bool want_hold() {
    if (!g_mp_flag || !g_players) return false;
    // The host died or left: the world stands still until we join again or leave. Without the host our own scripts and
    // creatures would run, and they killed the player in a world that is about to be thrown away. The same goes for the level loaded ahead.
    if (g_host_gone || g_preload) return true;
    if (g_hold_off) return false;
    if (g_net_time && (int32_t)(*g_net_time - g_hold_from) < 0) return false;
    if (in_lobby()) return true;
    if (local_slot() >= 1) return *g_mp_flag && !g_level_follow && (lacks_body() || g_partner != RUNNING);
    return engine_hosting() && ((g_partner_here && g_partner != RUNNING) || (g_guests_here < g_expect && GetTickCount64() < g_expect_until));
}
// RVA 0x3DDB10 draws the loading screen, and "press any key" on it once byte +0x21F7 is set. A partner who has loaded ahead waits for the host, their keys do nothing.
using draw_loading_t = uint64_t(__fastcall*)(uint8_t*);
static draw_loading_t g_draw_loading_orig = nullptr;
static uint64_t __fastcall draw_loading_hook(uint8_t* screen) {
    const uint8_t ask = screen[0x21F7];
    if (g_preload) screen[0x21F7] = 0;
    const uint64_t r = g_draw_loading_orig(screen);
    screen[0x21F7] = ask;
    return r;
}
// RVA 0x69E4C0: a loaded level starts to run. Hold it if the other player isn't there yet: the client from its first frame,
// the host after 200 ms. The level's scripts set the scene in the first frames, and a car has no position before the game
// ran: held from the first frame, l33_d6 attached the players to a car at (0, 0, 0) and they fell to their death.
static loader_finish_t g_loader_finish_orig = nullptr;
static std::atomic<bool> g_report_loaded{false};  // client: see engine_tick
static std::atomic<bool> g_called_back{false};    // host: this level's "level ready" is out. A partner who disconnects after it joins again, one who does before it has left
static uint8_t* g_seen_actors[4] = {};   // actors seen by aim_hook
static void __fastcall loader_finish_hook(void* engine) {
    if (g_preload == 1) return;  // the host isn't there yet: the loading screen stays, whatever key the player presses
    if (g_partner_here && engine_hosting()) {  // the clients drop their connections and come back with the new level
        g_expect = g_guests_here.load();
        { std::lock_guard<std::mutex> lk(g_msg_mtx); for (Guest& g : g_guests) g.was = std::exchange(g.peer, nullptr); }
        guests_count();
        g_expect_until = GetTickCount64() + kLoadLimitMs;
        g_called_back = false;
    }
    g_hold_off = false;
    g_body_seen = 0;
    memset(g_seen_actors, 0, sizeof(g_seen_actors));  // the last level's are gone, also when the player pressed "any key"
    g_hold_from = local_slot() >= 1 || !g_net_time ? 0 : *g_net_time + 200;
    if (want_hold()) hold(true);
    g_loader_finish_orig(engine);
    // It took one "loader" pause off, but CONTINUE after a hosted session loads two levels: the one of the auto save the
    // engine keeps in memory, then the one in the file (it differs, we save as "coop_auto_save"). The game stayed paused.
    unpause("loader");
    g_report_loaded = local_slot() >= 1;
}
using level_signal_t = void(__fastcall*)(void*, void**, void*, uint32_t);
static level_signal_t g_level_signal = nullptr;
using net_start_t = uint64_t(__fastcall*)(void*, const char*);
static net_start_t g_net_start = nullptr;  // RVA 0x6B7EA0 (this, address or nullptr)
// link_actor(net_player*, u16 entity id) (RVA 0x6B89F0): set_actor_id (RVA 0x4C330: +0x64 = id, drops +0x58 handle)
// and slot state |= 0x50000. The server's player spawner (RVA 0x6F6210) calls it after spawning a player entity,
// but only when net_core+8 == 0 (server), so a single-player level never links its actor to slot 0.
using link_actor_t = void(__fastcall*)(void*, uint16_t);
static link_actor_t g_link_actor = nullptr;
using actor_of_t = void***(__fastcall*)(void*, int);
static actor_of_t g_actor_of = nullptr;  // RVA 0x6B93F0: resolves +0x64 via g_server into the +0x58 handle, returns &+0x58

// "@wait_log <text>": dllmain's command runner arms this and waits until an engine log line contains <text>.
static std::mutex g_wait_mutex;
static std::string g_wait_text;
static std::atomic<bool> g_wait_hit{false};
void engine_wait_log(const std::string& text) {
    std::lock_guard<std::mutex> lock(g_wait_mutex);
    g_wait_text = text;
    g_wait_hit = false;
}
bool engine_wait_log_hit() { return g_wait_hit; }
bool engine_reads_save() {
    uint8_t* mgr = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD7A8);
    return mgr && *(uint32_t*)(mgr + 0x1D90) >= 5;  // 5 to 7: reading, 1 to 4: writing
}
bool engine_loads() { const int s = loader_state(); return s == 1 || s == 4; }
// The engine drops a "gameload" while the level's name at +0x2050 is empty. The main menu reads it from "auto_save" (RVA 0x678C40), and who has only played co-op has none.
// It gets a name for the time of the call and no longer: the game's own menu offers "Continue" by it.
uint64_t engine_gameload(uint64_t(__fastcall* load)(void*, const char*), void* command, const char* save) {
    uint8_t* mgr = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD7A8);
    uint8_t** level = (uint8_t**)(mgr + 0x2050);
    uint8_t* before = *level;
    if (before && *(uint16_t*)(before + 0xC)) return load(command, save);
    uint8_t* lent = *level = (uint8_t*)g_str_shared(*g_strc, "coop", 4, 0);
    const uint64_t result = load(command, save);
    if (*level == lent) *level = before, --*(int*)(lent + 8);  // else the engine has let go of it
    return result;
}

// Count of "loader_finish: mapstate_running" lines = level starts since injection (the main menu is one too).
static std::atomic<int> g_level_starts{0};
static std::atomic<int> g_hosted_start{0};  // the one that "@net_host" made a server of
int engine_level_starts() { return g_level_starts; }
static std::mutex g_status_mtx;
static std::string g_level_name;                  // e.g. "l04_riga"; empty = the menu (g_status_mtx)
static std::vector<std::string> g_notices;        // for the UI (g_status_mtx)
static std::atomic<bool> g_level_running{false};  // the last level load has finished
static std::atomic<int> g_ping_ms{-1};            // last ping -> pong time, with the waits for frames and sends in both games
static std::atomic<std::chrono::steady_clock::time_point> g_ping_at{};
static void level_loading(const char* path) {     // path = "2033\l04_riga\level"
    g_new_bodies = 0;
    std::string p(path);
    size_t a = p.find('\\'), b = a == std::string::npos ? a : p.find('\\', a + 1);
    std::lock_guard<std::mutex> lk(g_status_mtx);
    g_level_name = b == std::string::npos ? "" : p.substr(a + 1, b - a - 1);
    if (g_level_name == "000") g_level_name.clear(), g_own_difficulty = -1;  // the main menu
    g_level_running = false;
}

// Name of an entity (+0x110 -> string object, chars at +0x14); "?" if unreadable. Diagnostics only.
static const char* entity_name(uint8_t* e) {
    __try {
        uint8_t* n = e ? *(uint8_t**)(e + 0x110) : nullptr;
        return n ? (const char*)n + 0x14 : "?";
    } __except (EXCEPTION_EXECUTE_HANDLER) { return "?"; }
}

// Reads a u32 that may be unmapped; false if it faults. Diagnostics only.
static bool safe_u32(const void* p, uint32_t* out) {
    __try { *out = *(const uint32_t*)p; return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// a virtual function of an engine object
template <class R = void, class... A> static R px(void* o, int slot, A... a) { return (*(R(__fastcall***)(void*, A...))o)[slot / 8](o, a...); }

static bool is_creature(uint8_t* e) {  // or a player: what has a brain (entity+0xA38) has RVA 0x235750 at vtbl+0xD40
    __try { return (*(uint8_t***)e)[0xD40 / 8] == (uint8_t*)GetModuleHandleA(nullptr) + 0x235750; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// The id of a living creature's or player's current enemy, FFFF for none, -1 for anything else.
static int unit_enemy(uint8_t* e) {
    __try {
        if (!is_creature(e) || *(float*)(e + 0x308) <= 0) return -1;
        void** h = *(void***)(*(uint8_t**)(e + 0xA38) + 0xA60);
        return h && *h ? *(uint16_t*)((uint8_t*)*h + 0x68) : 0xFFFF;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// How many script triggers wait for the player to use this entity: the cast to a usable object (RVA 0x1F6970) + 0x3BA
static int use_listeners(uint8_t* e) {
    __try {
        uint8_t* u = ((uint8_t*(__fastcall*)(void*))((uint8_t*)GetModuleHandleA(nullptr) + 0x1F6970))(e + 0xA0);
        return u ? *(uint16_t*)(u + 0x3BA) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// g_server's entity with this id, or null. Table *(g_server+0x10), count u16 at +0x1A, sorted by id as the engine's own search needs it
// (RVA 0x6A2F60); up to 8000 entries.
static uint8_t* entity_by_id(unsigned id) {
    if (id >= 0xFFFF) return nullptr;  // "none"; effects of this game alone bear it too
    uint8_t* server = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD850);  // shortcut: fixed RVA
    struct Entry { uint16_t id; uint8_t* e; };
    const Entry *t = server ? *(Entry**)(server + 0x10) : nullptr, *end = t ? t + *(uint16_t*)(server + 0x1A) : nullptr;
    const Entry* at = std::lower_bound(t, end, id, [](const Entry& x, unsigned want) { return x.id < want; });
    return at != end && at->id == id ? at->e : nullptr;
}

// Only what has the flag "can be networked" (+0x10C & 4) goes to the partner, and the level data leaves it out for a few
// creatures (watch_mother and her young in l09): the partner saw them stay where they had once been. The joiner's copies get
// it with the host's save. 0x400 marks scenery such as flying bats; those may differ.
static void share_creatures() {
    uint8_t* server = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD850);  // shortcut: fixed RVA
    std::string out;
    for (int i = 0; server && i < *(uint16_t*)(server + 0x1A); ++i) {
        uint8_t* x = *(uint8_t**)(*(uint8_t**)(server + 0x10) + i * 16 + 8);
        if (!x || (*(uint32_t*)(x + 0x10C) & 0x404) || !is_creature(x)) continue;
        *(uint32_t*)(x + 0x10C) |= 4;
        out += std::string(" ") + entity_name(x + 0xA0);
    }
    if (!out.empty()) LOG_INFO("engine: sent to the partner as well:" + out);
}
static uint8_t* controlled() {
    uint8_t* lvl = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD820);  // shortcut: fixed RVA (as @goto)
    uint8_t* e = lvl && !g_preload ? *(uint8_t**)(lvl + 0x38) : nullptr;  // in a level loaded ahead no player is there, but some other thing
    return is_player(e) ? e : nullptr;
}
// Our player uses a thing. RVA 0x6B0F90 (net_core, user, target, operation, 0): a client sends it to the host, the host queues it for both.
// Handles: entity+0xA0. Operations: 0 = take, 2 = begin and end.
static void use_thing(uint8_t* e, uint32_t op) {
    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    if (uint8_t* me = controlled()) ((uint64_t(__fastcall*)(void*, void*, void*, uint32_t, uint8_t))(exe + 0x6B0F90))(exe + 0xFD5020, me + 0xA0, e + 0xA0, op, 0);
}
static int local_slot() { return g_players ? *(int32_t*)((uint8_t*)g_players - 0x18 + 8) : -1; }

static void act_log_clear();
static void blocks_dump(const std::string& text);
static void block_run(const std::string& text);
static void story_dump();
static int g_track_id = -1;
static std::atomic<bool> g_client_world{false};  // the current level was loaded to join a host
static std::atomic<bool> g_connected{false};     // on the network with "connect", not with "@net_host"
static void __fastcall slog_hook(const char* s) {
    if (const char* m = s ? strstr(s, "loading content\\maps\\") : nullptr) level_loading(m + 21);
    if (s && strstr(s, "creating main scene")) {  // a map or save load, before its entities exist
        act_log_clear();
        g_kit = {}, g_kit_loose = {}, g_kit_counts.clear();
        loot_begin({});
        g_client_world = g_mp_flag && *g_mp_flag && local_slot() != 0;
    }
    if (s && strstr(s, "loader_finish: mapstate_running")) {
        ++g_level_starts;
        g_level_running = true;
        g_bodies.clear();  // new level: old bodies gone
    }
    if (s && !g_wait_hit) {
        std::lock_guard<std::mutex> lock(g_wait_mutex);
        if (!g_wait_text.empty() && strstr(s, g_wait_text.c_str())) g_wait_hit = true;
    }
    if (g_engine_log && s) {
        std::lock_guard<std::mutex> lock(g_engine_log_mutex);
        // Collapse repeats: after @link_actor the weapon UI update (RVA 0x526AA0) logs "!No ammo item..." every frame
        // (~4000 lines/s), which made engine.log huge and slow.
        static std::string last;
        static unsigned repeats = 0;
        if (last == s) { ++repeats; g_slog_orig(s); return; }
        if (repeats) fprintf(g_engine_log, "    (previous line repeated %u more times)\n", repeats);
        last = s;
        repeats = 0;
        SYSTEMTIME t;
        GetLocalTime(&t);
        fprintf(g_engine_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
        fputs(s, g_engine_log);
        fputc('\n', g_engine_log);
        fflush(g_engine_log);
    }
    g_slog_orig(s);
}

// First match of "48 8B ? ?" ('?' = wildcard byte) in the executable sections of metro.exe.
static std::optional<uintptr_t> find(const char* sig) {
    std::vector<int> pat;  // -1 = wildcard
    for (const char* p = sig; *p;) {
        if (*p == ' ') { ++p; continue; }
        if (*p == '?') { pat.push_back(-1); while (*p == '?') ++p; continue; }
        pat.push_back((int)strtoul(p, (char**)&p, 16));
    }
    auto* base = (uint8_t*)GetModuleHandleA(nullptr);
    auto* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (int s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++sec) {
        if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) || sec->Misc.VirtualSize < pat.size()) continue;
        uint8_t* p = base + sec->VirtualAddress;
        for (size_t i = 0, n = sec->Misc.VirtualSize - pat.size(); i <= n; ++i) {
            size_t j = 0;
            while (j < pat.size() && (pat[j] < 0 || p[i + j] == pat[j])) ++j;
            if (j == pat.size()) return (uintptr_t)(p + i);
        }
    }
    return std::nullopt;
}

bool engine_init(const std::string& engine_log_path) {
    auto slog = find("40 53 B8 ? ? ? ? E8 ? ? ? ? 48 2B E0 0F B6 01 45 33 C0");
    auto gc = find("48 83 EC 28 48 8B 05 ? ? ? ? 48 85 C0 0F 85 ? ? ? ? 48 89 5C 24 38 48 89 74 24 40 48 89 7C 24 20 "
                   "E8 ? ? ? ? 48 8B C8 48 8B F8 FF 80 00 01 00 00 FF 15 ? ? ? ? 48 8B 4F 38 BA 28 21 00 00");
    if (gc) g_get_console = (get_console_t)*gc;
    if (auto mp = find("48 85 ED 74 0A B0 01 88 05 ? ? ? ? EB 07 0F B6 05"))  // mov [rip+disp], al at +7
        g_mp_flag = (uint8_t*)(*mp + 13 + *(int32_t*)(*mp + 9));
    LOG_INFO(std::string("engine: mp flag ") + (g_mp_flag ? "found" : "NOT FOUND"));
    if (auto lf = find("85 C0 74 1E 48 8B 03 48 8B CB FF 50 18 85 C0 74 11 48 8D 0D ? ? ? ? 48 83 C4 20 5B E9")) {
        g_loader = (void*)(*lf + 24 + *(int32_t*)(*lf + 20));                       // lea rcx,[rip+disp]
        g_loader_finish = (loader_finish_t)(*lf + 34 + *(int32_t*)(*lf + 30));     // jmp rel32
    }
    LOG_INFO(std::string("engine: loader_finish ") + (g_loader_finish ? "found" : "NOT FOUND"));
    if (auto pp = find("48 89 5C 24 08 57 48 83 EC 20 48 8B 02 48 8B D9 33 C9 48 8B FA 48 85 C0 48 8D 50 14 48 0F 44 D1"))
        g_pause_pop = (pause_pop_t)*pp;
    if (auto sc = find("48 8B 0D ? ? ? ? 48 8D 15 ? ? ? ? 45 33 C9 48 89 7C 24 40 41 B8 07 00 00 00 E8")) {
        g_strc = (void**)(*sc + 7 + *(int32_t*)(*sc + 3));
        g_str_shared = (str_shared_t)(*sc + 33 + *(int32_t*)(*sc + 29));
    }
    if (auto ls = find("48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 30 48 8B 35 ? ? ? ? "
                       "41 8B E9 4D 8B F0 48 8B FA FF 15"))
        g_level_signal = (level_signal_t)*ls;
    LOG_INFO(std::string("engine: level signal ") + (g_level_signal && g_str_shared ? "found" : "NOT FOUND"));
    if (auto ns = find("48 89 4C 24 08 55 48 81 EC A0 01 00 00 48 83 3D ? ? ? ? 00 48 8B EA"))
        g_net_start = (net_start_t)*ns;
    LOG_INFO(std::string("engine: slog ") + (slog ? "found" : "NOT FOUND") + ", GetConsole " + (gc ? "found" : "NOT FOUND"));
    if (!slog) return false;

    g_dump_dir = engine_log_path.substr(0, engine_log_path.find_last_of("\\/") + 1);
    g_engine_log = _fsopen(engine_log_path.c_str(), "w", _SH_DENYNO);  // shared so tests can read it live
    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) return false;
    if (MH_CreateHook((LPVOID)*slog, (LPVOID)&slog_hook, (LPVOID*)&g_slog_orig) != MH_OK ||
        MH_EnableHook((LPVOID)*slog) != MH_OK) {
        LOG_ERROR("engine: slog hook failed");
        return false;
    }
    if (uint8_t* draw = (uint8_t*)GetModuleHandleA(nullptr) + 0x3DDB10; memcmp(draw, "\x48\x8B\xC4\x55\x53\x57\x41\x56\x48\x8D\xA8\x78\xFB\xFF\xFF\x48", 16) != 0 ||
        MH_CreateHook(draw, (LPVOID)&draw_loading_hook, (LPVOID*)&g_draw_loading_orig) != MH_OK || MH_EnableHook(draw) != MH_OK)
        LOG_ERROR("engine: loading screen hook failed: it asks a waiting partner for a key as well");
    if (g_loader_finish && (MH_CreateHook((LPVOID)g_loader_finish, (LPVOID)&loader_finish_hook, (LPVOID*)&g_loader_finish_orig) != MH_OK ||
                            MH_EnableHook((LPVOID)g_loader_finish) != MH_OK))
        LOG_ERROR("engine: loader_finish hook failed");
    LOG_INFO("engine: engine log -> " + engine_log_path + (g_engine_log ? "" : " (OPEN FAILED)"));
    ((slog_t)*slog)("metro_coop: slog hook self-test");  // must show up as the first engine.log line

    // Diagnostics: file `metro_coop/minimal` in the game folder keeps only the automation hooks (engine log, main-thread
    // console, pad, keep-active) and skips every game-logic hook, for single-player baselines (session 14).
    if (GetFileAttributesA("metro_coop/minimal") != INVALID_FILE_ATTRIBUTES) {
        g_minimal = true;
        LOG_INFO("engine: MINIMAL mode (metro_coop/minimal): game-logic hooks not installed");
    } else {
        install_player_slot_fix();
        install_netframe_counter();
    }

    LPVOID peek = (LPVOID)GetProcAddress(GetModuleHandleA("user32.dll"), "PeekMessageA");
    if (MH_CreateHook(peek, (LPVOID)&peek_hook, (LPVOID*)&g_peek_orig) != MH_OK || MH_EnableHook(peek) != MH_OK) {
        LOG_ERROR("engine: PeekMessageA hook failed - console commands disabled");
        g_peek_orig = nullptr;
    }
    return gc.has_value();
}

// Console commands must run on the game's window/main thread (calling from our thread crashed inside "server 1").
// They are queued here and drained from the game's own PeekMessageA calls on the thread that owns the game window.
static std::mutex g_cmd_mutex;
static std::vector<std::string> g_cmd_queue;
static std::atomic<bool> g_cmd_pending{false};
static HWND g_game_hwnd = nullptr;
static DWORD game_window_thread() {
    struct Ctx { DWORD tid = 0; HWND h = nullptr; } ctx;
    EnumWindows([](HWND h, LPARAM l) -> BOOL {
        DWORD pid; DWORD tid = GetWindowThreadProcessId(h, &pid);
        char cls[32];
        if (pid == GetCurrentProcessId() && GetClassNameA(h, cls, sizeof(cls)) && !strcmp(cls, "_uengine_")) {
            ((Ctx*)l)->tid = tid; ((Ctx*)l)->h = h; return FALSE;
        }
        return TRUE;
    }, (LPARAM)&ctx);
    g_game_hwnd = ctx.h;
    return ctx.tid;
}

// When its window loses the focus, the game lets go of the mouse, shows the cursor (RVA 0x7536E0) and pauses (RVA 0x676CF0: stops the game clock RVA 0xFC1124,
// opens the menu). In a network game that stops the engine's send timer, so nothing is ever sent. With keep_active only the pause is left out: the rest is
// what brings mouse and cursor back when the player returns. Who plays alone gets the pause as without the mod.
static bool g_keep_active = false, g_keep_alone = false;
static void (*g_focus_pause_orig)(uint8_t*) = nullptr;
static void focus_pause_hook(uint8_t* app) {
    if (!g_keep_alone && coop_status().phase == CoopPhase::Level && !steam_in_lobby()) return g_focus_pause_orig(app);
    // Keys that were down at that moment stay down in the game (Alt-Tab while running): the input object's +0x210 (input, 1) lets go of all.
    if (uint8_t* input = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD7B0)) (*(void (**)(uint8_t*, uint8_t))(*(uint8_t**)input + 0x210))(input, 1);
}
// Main thread, every frame. The mouse belongs to DirectInput while the window is in front, but it does not always get it back after Alt-Tab: the hidden
// cursor then left the window, and a shot landed in the window beside it (owner report 2026-12-26).
static void hold_cursor() {
    static bool held = false;
    static RECT want = {}, got = {};
    if (GetForegroundWindow() != g_game_hwnd || IsIconic(g_game_hwnd)) {
        if (held) ClipCursor(nullptr);
        held = false;
        return;
    }
    RECT r, now;
    if (!GetClientRect(g_game_hwnd, &r) || IsRectEmpty(&r) || !GetClipCursor(&now)) return;
    MapWindowPoints(g_game_hwnd, nullptr, (POINT*)&r, 2);
    if (held && EqualRect(&r, &want) && EqualRect(&now, &got)) return;
    held = ClipCursor(&r) != 0;
    want = r;
    GetClipCursor(&got);  // smaller than wanted when the window hangs over the edge of the screen
}


void engine_keep_active(bool alone) {
    g_keep_active = true, g_keep_alone = alone;
    uint8_t* base = (uint8_t*)GetModuleHandleA(nullptr);
    if (MH_CreateHook(base + 0x676CF0, (LPVOID)&focus_pause_hook, (LPVOID*)&g_focus_pause_orig) != MH_OK || MH_EnableHook(base + 0x676CF0) != MH_OK)
        LOG_ERROR("engine: window hook failed");
}

// What an entity hangs on: the target of its parent handle (+0x118) is parent entity + 0xA0, so that target's +0x68 is the parent's id +0x108.
static uint8_t* parent_of(uint8_t* e) {
    void** ph = *(void***)(e + 0x118);
    return ph && *ph ? (uint8_t*)*ph - 0xA0 : nullptr;
}
// The engine's attach to a bone (kept at +0x120, 0xFFFF = none) with an offset (kept at +0x160, 3 x 4 floats), RVA 0x6D4690.
static void move_to(uint8_t* e, uint8_t* body) {
    uint8_t* fn = (uint8_t*)GetModuleHandleA(nullptr) + 0x6D4690;
    if (memcmp(fn, "\x40\x53\x55\x56\x57\x41\x54\x41\x56", 9) != 0) return;
    alignas(16) uint8_t at[48];
    memcpy(at, e + 0x160, sizeof(at));
    ((void(__fastcall*)(uint8_t*, uint8_t*, uint16_t, void*, uint32_t, uint32_t, uint32_t))fn)(e, body, *(uint16_t*)(e + 0x120), at, 0, 0, 0);
}
// The engine's attach, RVA 0x6DD360 (entity, &out handle, &parent handle, &flags), with no parent.
static bool detach(uint8_t* e) {
    uint8_t* fn = (uint8_t*)GetModuleHandleA(nullptr) + 0x6DD360;
    if (fn[0] != 0x40 || fn[3] != 0x56) return false;
    void *out = nullptr, *none = nullptr;
    uint8_t flags = 0;
    ((void*(__fastcall*)(void*, void**, void**, uint8_t*))fn)(e, &out, &none, &flags);
    return true;
}
// A train or a lift one walks about on (l05, l18, l30, l32, l33) is no seat but a platform: a script hangs the body on it, and its
// movement controller (player+0x4F8, the physics part at +8, the platform's handle there at +0x90) walks in the platform's
// space. On: RVA 0x3910C0 (controller, &handle), off: 0x3914F0 (controller).
static uint8_t* platform_of(uint8_t* player) {
    uint8_t *c = *(uint8_t**)(player + 0x4F8), *phys = c ? *(uint8_t**)(c + 8) : nullptr;
    uint8_t** h = phys ? *(uint8_t***)(phys + 0x90) : nullptr;
    return h && *h ? *h - 0xA0 : nullptr;
}
static void platform_set(uint8_t* player, uint8_t* platform) {  // null = off
    uint8_t *exe = (uint8_t*)GetModuleHandleA(nullptr), *c = *(uint8_t**)(player + 0x4F8);
    if (!c || memcmp(exe + 0x3910C0, "\x48\x89\x54\x24\x10", 5) != 0 || exe[0x3914F0] != 0xE9) return;
    if (!platform) ((void(__fastcall*)(uint8_t*))(exe + 0x3914F0))(c);
    else if (*(void**)(platform + 0xA0)) ((void(__fastcall*)(uint8_t*, void*))(exe + 0x3910C0))(c, platform + 0xA0);
}
// Client: the platform the host is on. Told by the level's script, or by the save on our copy of the host's body.
static uint8_t* g_platform = nullptr;
static uint16_t g_platform_id = 0;
static void platform_note(uint8_t* e) { g_platform = e, g_platform_id = e ? *(uint16_t*)(e + 0x108) : 0; }
static uint8_t* platform_now() {
    if (g_platform && entity_by_id(g_platform_id) != g_platform) g_platform = nullptr;  // another level
    return g_platform;
}
// Client: the host's body, else null.
static uint8_t* host_body() {
    if (local_slot() < 1 || g_players->size < 2 || g_preload) return nullptr;  // loaded ahead: the numbers in the list are still those of the last level
    return entity_by_id(*(uint16_t*)((uint8_t*)g_players->array + 0x64));
}
// Client: our old body goes in 2 s with all that hangs on it. What was not copied for it (flag 0x10000) belongs to the level: the host's
// hands, which a scene gave back to "the player", or a voice in the player's ear. The next copy of the host's player needs them.
static void old_body_lets_go(uint8_t* old, uint8_t* me) {
    std::vector<uint8_t*> stay;
    for (int i = 0; i < *(uint16_t*)(old + 0x15A); ++i)
        if (uint8_t* e = entity_child(old, i); e && !(*(uint32_t*)(e + 0x10C) & 0x10000) && !is_kit(e)) stay.push_back(e);
    for (uint8_t* e : stay) {
        uint8_t* to = class_of(e) == 0xB14808 ? me : host_body();
        if (!to) continue;
        char b[120];
        snprintf(b, sizeof(b), "engine: %X %s moves from our old body to %X", *(uint16_t*)(e + 0x108), entity_name(e + 0xA0), *(uint16_t*)(to + 0x108));
        LOG_INFO(b);
        move_to(e, to);
    }
}
// The other player's last footsteps, one point per 1.2 m walked. A spot they stood on is free floor, so that is
// where our body goes when it has to join them (new body, F8, left behind). While they haven't walked yet, sit or
// ride, that is their own spot: anywhere else we may stand in a wall, or in the picture of a scene. Players don't push each
// other, and partner_hide_update keeps the other body out of our view.
static uint8_t* other_body();
static int other_side();
static bool floor_below(const float* p);
struct Steps { float at[3][3]; int n; bool falls; float high; uint64_t when; };  // at[0] = newest; falls: or is thrown up: there is no floor where they are
static Steps g_steps[kSlots] = {};
static void track_other(int side) {
    uint8_t *h = engine_hosting() || engine_client_in_session() ? body_of(side) : nullptr, *me = controlled();
    Steps& t = g_steps[side];
    const uint64_t now = GetTickCount64();
    if (h && now - t.when > 100) t.falls = now - t.when < 1000 && fabsf(*(float*)(h + 0xF4) - t.high) > 4e-3f * (now - t.when), t.high = *(float*)(h + 0xF4), t.when = now;  // 4 m/s
    if (!h || t.falls || (engine_hosting() ? me && platform_of(me) : platform_now() != nullptr)) { t.n = 0; return; }  // a train leaves the footsteps behind, a lift leaves them below its floor
    float* p = (float*)(h + 0xF0);
    float d2 = 0;
    if (t.n) for (int i = 0; i < 3; ++i) d2 += (p[i] - t.at[0][i]) * (p[i] - t.at[0][i]);
    if (t.n && d2 < 1.44f) return;
    if (d2 > 25) t.n = 0;  // teleported or a new level: the old steps are elsewhere
    memmove(t.at[1], t.at[0], sizeof(t.at[0]) * 2);
    memcpy(t.at[0], p, 12);
    if (t.n < 3) ++t.n;
}
static void go_to(int side, bool spot = false) {
    uint8_t *h = engine_hosting() || engine_client_in_session() ? body_of(side) : nullptr, *e = controlled();
    if (!h || !e || h == e) return;
    const Steps& t = g_steps[side];
    float* p = (float*)(h + 0xF0);
    alignas(16) float m[16];
    memcpy(m, h + 0xC0, sizeof(m));  // face the same way
    m[3] = m[7] = m[11] = 0; m[15] = 1;
    int k = 0;
    for (; k < t.n; ++k) {
        float dx = t.at[k][0] - p[0], dz = t.at[k][2] - p[2];
        if (dx * dx + dz * dz > 1 && dx * dx + dz * dz < 16) break;
    }
    bool step = !spot && k < t.n && !parent_of(h);
    memcpy(m + 12, step ? t.at[k] : p, 12);
    using set_xform_t = void(__fastcall*)(void*, float*, int);
    (*(set_xform_t**)e)[0x190 / 8](e, m, 0);
    char b[128];
    snprintf(b, sizeof(b), "engine: to %s: (%.1f,%.1f,%.1f), %s", side ? "the partner" : "host", m[12], m[13], m[14], step ? "its footsteps" : "its spot");
    LOG_INFO(b);
}
static void to_axes(const uint8_t* vehicle, const float* point, float* out) {  // world point -> the vehicle's own axes
    const float* m = (const float*)(vehicle + 0xC0);  // rows right, up, forward, position
    for (int i = 0; i < 3; ++i)
        out[i] = (point[0] - m[12]) * m[4 * i] + (point[1] - m[13]) * m[4 * i + 1] + (point[2] - m[14]) * m[4 * i + 2];
}
static void from_axes(const uint8_t* vehicle, const float* in, float* out) {
    const float* m = (const float*)(vehicle + 0xC0);
    for (int i = 0; i < 3; ++i) out[i] = m[12 + i] + in[0] * m[i] + in[1] * m[4 + i] + in[2] * m[8 + i];
}

static void ride_tell();
static bool turret_seat(uint8_t* me, uint8_t* host, uint8_t* gun);
static void own_wagon(uint8_t* me, bool now);
// Client: takes the seat that the host has, on the same bone with the same offset, crouched if a script has the host crouch there.
static void sit_with(uint8_t* me, uint8_t* host, uint8_t* on) {
    memcpy(me + 0x120, host + 0x120, 2);
    memcpy(me + 0x160, host + 0x160, 48);
    move_to(me, on);
    *(uint32_t*)(me + 0x134C) |= *(uint32_t*)(host + 0x134C) & 0x10;  // what `actions/player/crouch` sets (RVA 0x1E5A50)
}
// Client: with the host on what carries them. On the handcar of l03 the script of each game seats its own player, both on the one seat of the story: each sits there in their own game, as at the turret of l17,
// and partner_hide_update keeps the other body out of the picture. A new body, or one that joined during the ride, was put there by no script.
static void ride_follow() {
    static uint64_t next_check = 0;
    static uint8_t* ride = nullptr;  // carries the host and not us
    static float start[3] = {};      // where it was then
    uint8_t *me = controlled(), *host = host_body();
    if (!me || !host || host == me) { ride = nullptr; return; }
    const auto off2 = [](const uint8_t* e, const float* p) { const float x = *(float*)(e + 0xF0) - p[0], z = *(float*)(e + 0xF8) - p[2]; return x * x + z * z; };
    if (GetTickCount64() >= next_check) {
        next_check = GetTickCount64() + 250;
        const bool near_host = off2(me, (float*)(host + 0xF0)) <= 25;  // a scripted teleport (l03's vision) puts us far away from them
        // A platform carries our own body itself. Our copy of the host's body has to come off it, a body with a parent does not
        // follow the network. A new body, or one that joined during the ride, has not been put on it by a script.
        for (int s = 0; s < kSlots; ++s)
            if (uint8_t* o = s == my_side() ? nullptr : body_of(s))
                if (uint8_t* p = platform_of(o)) platform_note(p), platform_set(o, nullptr);
        if (uint8_t* p = platform_now(); p && !platform_of(me) && !parent_of(me) && near_host) {
            platform_set(me, p);
            LOG_INFO(std::string("engine: on the platform ") + entity_name(p + 0xA0));
        }
        uint8_t* on = near_host && !platform_now() && !parent_of(me) ? parent_of(host) : nullptr;
        if (on && turret_seat(me, host, on)) on = nullptr;
        if (on && on != ride) memcpy(start, on + 0xF0, sizeof(start));
        ride = on;
    }
    if (!ride || off2(ride, start) <= 1) return;  // the seat at the bar of l04 sways 0.2 m: whoever was held there could not walk in Riga
    sit_with(me, host, ride);
    LOG_INFO(std::string("engine: ride: in the host's seat of ") + entity_name(ride + 0xA0));
    ride = nullptr;
}

// Diagnostics (session 14, `@hook_item`): log an item's virtual calls, only for the registered items, capped.
// Six-argument pass-through: extra stack slots are harmless when the original takes fewer.
static uint8_t* g_probe_items[8] = {};
static int g_probe_items_n = 0;
// item interface slots 0-5; weapon entity slots 6-7 (HUD hand-over check / hand-over in the shared draw RVA 0x2A0260)
static const int k_item_probe_offs[8] = {0xD0, 0xD8, 0xE8, 0x178, 0x180, 0x240, 0x1348, 0x1300};
using item_virt_t = uint64_t(__fastcall*)(uint8_t*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static item_virt_t g_item_probe_orig[8] = {};
template <int I>
static uint64_t __fastcall item_probe_hook(uint8_t* self, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e) {
    static int logged = 0;
    if (I == 0 && g_probe_items_n >= 2 && self == g_probe_items[0]) {
        // the shared draw RVA 0x2A0260 (item = self, entity = self - 0x430) skips the HUD hand-over when: item+0x630
        // handle set, item+0x88 null, entity vtbl+0xED0 != 0, no parent (entity+0x118), byte *(entity+0x1B8)+0x11B2 == 0,
        // or parent != controlled entity + 0xA0. Log them all before the draw.
        uint8_t* en = self - 0x430;
        uint8_t** h630 = *(uint8_t***)(self + 0x630);
        uint8_t** ph = *(uint8_t***)(en + 0x118);
        uint8_t* p1b8 = *(uint8_t**)(en + 0x1B8);
        uint8_t* ctl = controlled();
        int ed0 = ((int(__fastcall*)(uint8_t*))(*(void***)en)[0xED0 / 8])(en);
        char buf[200];
        snprintf(buf, sizeof(buf), "draw checks: en=%s h630=%p/%p i88=%p ed0=%d parent=%p 11B2=%d ctl+A0=%p match=%d",
                 en == g_probe_items[1] ? "ok" : "MISMATCH", h630, h630 ? *h630 : nullptr, *(void**)(self + 0x88), ed0,
                 ph ? *ph : nullptr, p1b8 ? p1b8[0x11B2] : -1, ctl ? ctl + 0xA0 : nullptr, ph && ctl && *ph == ctl + 0xA0);
        LOG_INFO(buf);
    }
    uint64_t r = g_item_probe_orig[I](self, a, b, c, d, e);
    for (int k = 0; k < g_probe_items_n; ++k)
        if (self == g_probe_items[k] && logged < 300) {
            ++logged;
            char buf[144];
            snprintf(buf, sizeof(buf), "item probe +0x%X obj%d a2=%llX a3=%llX ret=%llX caller RVA 0x%llX", k_item_probe_offs[I], k,
                     (unsigned long long)a, (unsigned long long)b, (unsigned long long)(r & 0xFFFFFFFF),
                     (unsigned long long)((uintptr_t)_ReturnAddress() - (uintptr_t)GetModuleHandleA(nullptr)));
            LOG_INFO(buf);
        }
    return r;
}
static void install_item_probes(void** vt, int from, int to) {
    static const LPVOID hooks[8] = {(LPVOID)&item_probe_hook<0>, (LPVOID)&item_probe_hook<1>, (LPVOID)&item_probe_hook<2>,
                                    (LPVOID)&item_probe_hook<3>, (LPVOID)&item_probe_hook<4>, (LPVOID)&item_probe_hook<5>,
                                    (LPVOID)&item_probe_hook<6>, (LPVOID)&item_probe_hook<7>};
    static LPVOID targets[8] = {};  // one trampoline per slot: only the first item class's functions get hooked
    for (int i = from; i < to; ++i) {
        LPVOID t = vt[k_item_probe_offs[i] / 8];
        if (!targets[i]) {
            if (MH_CreateHook(t, hooks[i], (LPVOID*)&g_item_probe_orig[i]) == MH_OK && MH_EnableHook(t) == MH_OK) targets[i] = t;
        } else if (targets[i] != t) {
            LOG_WARN("engine: hook_item: slot +0x" + std::to_string(k_item_probe_offs[i]) + " differs for this class, not logged");
        }
    }
}

// The game loads the US keyboard layout for the names of the keys (RVA 0x94A710) and never gives it back: after a game Windows lists it as one more language, and
// Alt+Shift or Win+Space switches to it. So it goes when the game quits, unless the player has it in their own list.
static void us_layout_back() {
    HKL loaded[64];
    const int n = GetKeyboardLayoutList(64, loaded);
    const HKL us = (HKL)(uintptr_t)0x04090409;
    if (std::find(loaded, loaded + n, us) == loaded + n) return;
    for (int i = 1; i < 32; ++i) {
        char name[16] = {};
        DWORD size = sizeof(name) - 1;
        if (RegGetValueA(HKEY_CURRENT_USER, "Keyboard Layout\\Preload", std::to_string(i).c_str(), RRF_RT_REG_SZ, nullptr, name, &size) == ERROR_SUCCESS && !strcmp(name, "00000409")) return;
    }
    LOG_INFO(std::string("engine: the game's US keyboard layout ") + (UnloadKeyboardLayout(us) ? "is gone again" : "stays"));
}
static BOOL WINAPI peek_hook(LPMSG m, HWND h, UINT a, UINT b, UINT r) {
    static DWORD main_tid = 0;
    if (g_keep_active) {
        if (!main_tid) main_tid = game_window_thread();
        if (g_game_hwnd && GetCurrentThreadId() == main_tid) {
            static bool first = true;
            uint8_t *base = (uint8_t*)GetModuleHandleA(nullptr), *app = *(uint8_t**)(base + 0xFBD7A8);
            if (first && app) {  // injected by the launcher, the mod comes after the window has lost the focus once: end that pause
                first = false;
                if (!base[0xFBDF54]) (*(void (**)(uint8_t*))(*(uint8_t**)app + 0x30))(app);
            }
            hold_cursor();
            // The game's Windows-wide keyboard hook (RVA 0x6629A0) swallows every key while it is in front in full screen: Alt+Tab, Alt+Enter, the volume
            // keys, the talk key of a voice chat. In a window it lets them all through. The game itself reads the keyboard with DirectInput.
            if (HHOOK& keys = *(HHOOK*)(base + 0xFBD710)) UnhookWindowsHookEx(std::exchange(keys, nullptr));
        }
    }
    if (g_players) {
        if (!main_tid) main_tid = game_window_thread();
        if (GetCurrentThreadId() == main_tid) game_tick();
    }
    if (g_players && g_players->size >= 2) {
        if (!main_tid) main_tid = game_window_thread();
        if (GetCurrentThreadId() == main_tid) {
            // A client that has no body yet gets the host's level change in a single call, and the engine clears the flag
            // after it (see change_map_hook): "level ready" would never arrive. Not while a level loads: that has to happen without the flag
            if (g_level_follow && g_mp_flag && loader_state() != 1) *g_mp_flag = 1;
            for (int s = 0; s < kSlots; ++s) if (s != my_side()) track_other(s);
            ride_follow(), own_wagon(controlled(), false), ride_tell();
        }
    }
    if (g_cmd_pending) {
        if (!main_tid) main_tid = game_window_thread();
        if (GetCurrentThreadId() == main_tid) {
            std::vector<std::string> cmds;
            { std::lock_guard<std::mutex> lock(g_cmd_mutex); cmds.swap(g_cmd_queue); g_cmd_pending = false; }
            using exec_t = void(__fastcall*)(void*, const char*);
            for (auto& c : cmds) {
                // A "disconnect" while the loader thread works (RVA 0xFBDFC0: 1 = a map, 4 = a save) frees what that thread
                // uses: heap crash at RVA 0x65856A. At 2 = "press any key" the next map would never load. So it waits here,
                // with everything behind it, until the level that loads is in and running.
                const int loader = loader_state();
                if (c == "disconnect" && (loader == 1 || loader == 4 || loader == 2)) {
                    if (g_preload) g_preload = 2;
                    if (loader == 2 && g_loader_finish) g_loader_finish(g_loader);
                    std::lock_guard<std::mutex> lock(g_cmd_mutex);
                    g_cmd_queue.insert(g_cmd_queue.begin(), std::make_move_iterator(&c), std::make_move_iterator(cmds.data() + cmds.size()));
                    g_cmd_pending = true;
                    break;
                }
                if (c.rfind("@mp ", 0) == 0) {  // our pseudo-command: set the engine's MP flag (see g_mp_flag)
                    if (g_mp_flag) *g_mp_flag = (uint8_t)atoi(c.c_str() + 4);
                    LOG_INFO("engine: mp flag = " + std::to_string(g_mp_flag ? *g_mp_flag : -1));
                    continue;
                }
                if (c == "@watch_net_time") {  // diagnostics: who writes the net send clock?
                    engine_watch_net_time();
                    continue;
                }
                if (c.rfind("@watch ", 0) == 0) {  // diagnostics: "@watch <rva hex>" = hardware write-watch
                    engine_watch_write((uintptr_t)GetModuleHandleA(nullptr) + strtoull(c.c_str() + 7, nullptr, 16));
                    continue;
                }
                if (c.rfind("@signal ", 0) == 0) {  // raise a level signal (MetroDeveloper binds "mp_respawn" to key B)
                    std::string name = c.substr(8);
                    // signal() dereferences g_level (RVA 0xFBD820, read at +0x1A in it); no level -> crash
                    void* level = g_level_signal ? *(void**)((uint8_t*)g_level_signal + 0x21 + *(int32_t*)((uint8_t*)g_level_signal + 0x1D)) : nullptr;
                    if (!level) LOG_WARN("engine: signal '" + name + "' skipped (no level)");
                    else if (g_str_shared) {
                        void* h = g_str_shared(*g_strc, name.c_str(), (uint32_t)name.size(), 0);
                        LOG_INFO("engine: signal '" + name + "'");
                        g_level_signal(nullptr, &h, nullptr, 0);
                    }
                    continue;
                }
                if (c.rfind("@pad ", 0) == 0) { pad_command(c.substr(5)); continue; }
                if (c.rfind("@title ", 0) == 0) {  // rename this instance's window (runs on the window thread)
                    static std::string title;
                    title = c.substr(7);
                    EnumThreadWindows(GetCurrentThreadId(), [](HWND w, LPARAM) -> BOOL {
                        if (IsWindowVisible(w) && !GetParent(w)) SetWindowTextA(w, title.c_str());
                        return TRUE;
                    }, 0);
                    continue;
                }
                if (c.rfind("@place ", 0) == 0) {
                    // "@place left|right": windowed only. left = left edge of its monitor; right = just right of the
                    // "Metro Redux [host]" window when that runs on this PC (else the monitor's right edge). Next to
                    // the host instead of the monitor edge because the game is not DPI aware: with display scaling
                    // it sees a 2560 px monitor as 1920 px wide.
                    static bool right;
                    right = c.substr(7) == "right";
                    EnumThreadWindows(GetCurrentThreadId(), [](HWND w, LPARAM) -> BOOL {
                        if (!IsWindowVisible(w) || GetParent(w) || !(GetWindowLongA(w, GWL_STYLE) & WS_CAPTION)) return TRUE;
                        if (IsIconic(w)) ShowWindow(w, SW_SHOWNOACTIVATE);  // unfocused copies start minimized
                        MONITORINFO mi{sizeof(mi)};
                        GetMonitorInfoA(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi);
                        RECT r, h;
                        GetWindowRect(w, &r);
                        int x = mi.rcWork.left - 7;  // visible edge at the monitor edge (7 px invisible border)
                        HWND host = right ? FindWindowA(nullptr, "Metro Redux [host]") : nullptr;
                        if (host && host != w && GetWindowRect(host, &h)) x = h.right - 14;  // 2 x 7 px invisible border
                        else if (right) x = mi.rcWork.right - (r.right - r.left);
                        SetWindowPos(w, nullptr, x, mi.rcWork.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                        return TRUE;
                    }, 0);
                    continue;
                }
                if (c.rfind("@aim ", 0) == 0) {
                    unsigned id = 0xFFFF, ms = 3000;  // "@aim <id hex|s<slot>> [ms]"
                    int slot = -1;
                    if (c[5] == 's') {
                        sscanf_s(c.c_str() + 6, "%d %u", &slot, &ms);
                        if (g_players && slot >= 0 && slot < g_players->size)
                            id = *(uint16_t*)((uint8_t*)g_players->array + slot * 0x70 + 0x64);
                    } else sscanf_s(c.c_str() + 5, "%x %u", &id, &ms);
                    aim_command(id, ms);
                    continue;
                }
                if (c.rfind("@watch_slot ", 0) == 0) {  // diagnostics: who assigns an actor id to net player <idx>?
                    int i = atoi(c.c_str() + 12);
                    if (g_players && i < g_players->size)
                        engine_watch_write((uintptr_t)g_players->array + i * 0x70 + 0x64);
                    continue;
                }
                if (c.rfind("@players ", 0) == 0) {  // experiment: resize net_core.players with the engine's resize
                    if (g_players && g_resize) {
                        LOG_INFO("engine: players " + std::to_string(g_players->size) + " -> " + c.substr(9));
                        g_resize(g_players, (uint32_t)atoi(c.c_str() + 9));
                    }
                    continue;
                }
                if (c == "@level_ready") {  // host, after re-hosting a new level: tell clients to rejoin now
                    engine_msg_send(4 /* MSG_LEVEL */, "", 0);
                    g_called_back = true;
                    LOG_INFO("engine: level ready sent");
                    continue;
                }
                if (c.rfind("@say ", 0) == 0) {
                    coop_say(c.substr(5));
                    continue;
                }
                if (c == "@awake") {  // no picture and no level without the focus (FINDINGS 10.3): tell the engine that its window is in front, until it really is
                    uint8_t* base = (uint8_t*)GetModuleHandleA(nullptr);
                    if (!base[0xFBDF54] && base[0xFBDF55] && g_game_hwnd && !IsIconic(g_game_hwnd)) {
                        LOG_INFO("engine: goes on without the focus");
                        ((void(__fastcall*)(HWND, uint8_t))(base + 0x7536E0))(g_game_hwnd, 1);
                    }
                    continue;
                }
                if (c == "@bye") {  // host, before it leaves: clients leave too, instead of restarting to join again
                    if (engine_hosting()) engine_msg_send(8 /* MSG_BYE */, "", 0);
                    continue;
                }
                // The host has begun to load this level, so load it here as well: in a session or in a Steam lobby. What takes the time stays in memory, and when the
                // host is ready, the usual join has its own copy of the level within a second. The engine's own worker does it: it keeps a connection.
                if (c.rfind("@ahead ", 0) == 0) {
                    if (engine_hosting() || g_preload || loader == 1 || loader == 4 || loader == 2) continue;  // then as before: the level after the host's
                    g_level_follow = true;  // first: "level ready" may come at this moment
                    if (GetTickCount64() - g_level_told < 1000) {  // our line or our game was held up, and it has come together with this
                        g_level_follow = false;
                        continue;
                    }
                    LOG_INFO("engine: loading " + c.substr(7) + " together with the host");
                    g_preload = 1;
                    if (g_mp_flag) *g_mp_flag = 0;
                    g_change_map_orig(c.c_str() + 7);
                    continue;
                }
                if (c == "@follow_done") {  // client, right after its "disconnect": engine traffic flows again
                    g_level_follow = g_level_ready = false;
                    g_preload = 0;
                    g_host_gone = false;  // our own disconnect may have looked like the host leaving
                    hold(false);
                    { std::lock_guard<std::mutex> lk(g_msg_mtx); for (Guest& g : g_guests) g.peer = nullptr; }
                    guests_count();  // and it gives us no ENet event: without this the next "@lobby" would not hold
                    g_expect_until = 0;
                    g_players_told = g_places_told = 2;
                    msg_forget_peers();
                    continue;
                }
                if (c == "@net_host") {
                    g_connected = false;
                    // Experiment: turn an already-loaded single-player level (which has the player actor; MP-mode loads
                    // don't spawn one) into a network server without unloading it. net start (RVA 0x6B7EA0) returns
                    // early while net_core.host is set (1 = local-only marker), so clear it, set the MP flag, call it
                    // with no address -> server, player slot 0.
                    if (g_net_start && g_players && g_mp_flag) {
                        void** host = (void**)((uint8_t*)g_players - 0x18);
                        LOG_INFO("engine: net_host (net_core.host was " + std::to_string((uintptr_t)*host) + ")");
                        if ((uintptr_t)*host == 1) *host = nullptr;
                        *g_mp_flag = 1;
                        own_game_begins();
                        uint8_t* lvl = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD820);  // shortcut: fixed RVA
                        void* ctl_before = lvl ? *(void**)(lvl + 0x38) : nullptr;
                        share_creatures();
                        g_net_start(nullptr, nullptr);
                        // It adds a second slot 0 behind ours. Drop it at once: a partner who is already knocking comes in
                        // with the next frame and would get the slot after it.
                        if (g_resize) g_resize(g_players, 1);
                        g_hosted_start = g_level_starts.load();
                        // Link slot 0 to the SP player in the same frame: with the MP flag set, the controlled entity
                        // *(g_level+0x38) goes null until slot 0 has an actor, and l19_defence crashed at RVA 0x361292
                        // (reads it every frame) before a separate "@link_actor" ran (verified 13:53).
                        if (ctl_before && g_link_actor && g_players->size > 0)
                            g_link_actor((uint8_t*)g_players->array, *(uint16_t*)((uint8_t*)ctl_before + 0xA0 + 0x68));
                        char b2[96];
                        snprintf(b2, sizeof(b2), "engine: net_host ctl %p -> %p", ctl_before, lvl ? *(void**)(lvl + 0x38) : nullptr);
                        LOG_INFO(b2);
                        // note: slot 0's actor link (+0x58 handle / +0x64 id) is empty (0xFFFF) both before and after,
                        // even in plain SP - the SP actor is not tied to a net_player (verified 05:05).
                    }
                    continue;
                }
                if (c.rfind("@link_actor", 0) == 0) {
                    // "@link_actor [slot] [id hex]": tie net player <slot> (default 0) to an actor. Without an id it
                    // uses the single-player actor *(g_level+0x38) (RVA 0xFBD820): handles point at entity+0xA0 and
                    // the entity id is a u16 at +0x68 from there (see player lookup RVA 0x6B78F0).
                    int slot = 0; unsigned id = 0xFFFF;
                    sscanf(c.c_str() + 11, "%d %x", &slot, &id);
                    uint8_t* level = g_level_signal ? *(uint8_t**)((uint8_t*)g_level_signal + 0x21 + *(int32_t*)((uint8_t*)g_level_signal + 0x1D)) : nullptr;
                    uint8_t* player = level ? *(uint8_t**)(level + 0x38) : nullptr;
                    if (!player) player = g_seen_actors[0];  // first actor seen by the aim hook
                    if (id == 0xFFFF && player) id = *(uint16_t*)(player + 0xA0 + 0x68);
                    char buf[200];
                    snprintf(buf, sizeof(buf), "engine: link_actor slot %d id 0x%X (level %p player %p)", slot, id, level, player);
                    LOG_INFO(buf);
                    if (g_link_actor && g_players && slot < g_players->size && id != 0xFFFF) {
                        uint8_t* s = (uint8_t*)g_players->array + slot * 0x70;
                        g_link_actor(s, (uint16_t)id);
                        // check: does the id resolve back to the same actor? (handles point at entity+0xA0)
                        void** h = g_actor_of ? *g_actor_of(s, 1) : nullptr;
                        // entity name: handle at +0x110, chars at +0x14 ("no empty slot for player [%s]" in RVA 0x6B04C0)
                        snprintf(buf, sizeof(buf), "engine: link_actor check: resolves to %p '%s'/'%s' (want %p '%s')",
                                 h && *h ? *h : nullptr, h && *h ? entity_name((uint8_t*)*h) : "",
                                 h && *h ? entity_name((uint8_t*)*h - 0xA0) : "", player, entity_name(player));
                        LOG_INFO(buf);
                    }
                    continue;
                }
                if (c.rfind("@spawn ", 0) == 0) {  // "@spawn <id hex>" (server only): a copy of a thing in the same place
                    uint8_t* e = entity_by_id(strtoul(c.c_str() + 7, nullptr, 16));
                    char buf[160];
                    snprintf(buf, sizeof(buf), "engine: copy of '%s': %X", e ? entity_name(e + 0xA0) : "", e ? thing_copy(e, 0xFFFF) : 0xFFFF);
                    LOG_INFO(buf);
                    continue;
                }
                if (c.rfind("@spawn_player", 0) == 0) {
                    // "@spawn_player [slot]" (server only): spawn a copy of the SP player for net player <slot>
                    // (default 1) the way the engine's player spawner (RVA 0x6F6210) does it: build clone id triples
                    // {src id, new id, parent} with RVA 0x6A9A80, then queue a reliable spawn event with RVA 0x6BA940
                    // (is_player=1: links the slot to the new root id right away; the event is executed locally by
                    // RVA 0x6B2490 and replicated to clients).
                    // shortcut: fixed RVAs for one exe build (SHA-256 097df1a2...), checked by prologue bytes.
                    int slot = 1;
                    sscanf(c.c_str() + 13, "%d", &slot);
                    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
                    uint8_t* player = g_seen_actors[0];
                    void* server = *(void**)(exe + 0xFBD850);
                    bool ok = exe[0x6A9A80] == 0x66 && exe[0x6BA940] == 0x48 && exe[0x6BA941] == 0x8B;
                    char buf[200];
                    snprintf(buf, sizeof(buf), "engine: spawn_player slot %d from %p '%s' (server %p, players %d, ok %d)",
                             slot, player, entity_name(player), server, g_players ? g_players->size : -1, ok);
                    LOG_INFO(buf);
                    if (c.find(" force") == std::string::npos && g_players && slot < g_players->size &&
                        *(uint16_t*)((uint8_t*)g_players->array + slot * 0x70 + 0x64) != 0xFFFF) {
                        LOG_INFO("engine: spawn_player skipped, slot already has an actor");
                    } else if (ok && player && server && g_players && slot < g_players->size) {
                        struct { void* data; uint16_t cap; uint16_t size; } list{};
                        void* src = *(void**)(player + 0xA0);  // entity's handle object
                        void* none = nullptr;
                        // the body and its parts from the host's player, the rest its own; the body comes last
                        const uint16_t me = (uint16_t)(((uint16_t(__fastcall*)(void*))(exe + 0x4BAC0))((uint8_t*)server + 0x148) + 0x100);
                        auto add = [&](uint8_t* e) { void* h = *(void**)(e + 0xA0); ((triples_t)(exe + 0x6A9A80))(server, &h, &list, me); };
                        auto own = spawn_kit(slot), parts = parts_of(player);
                        if (own.empty()) own = kit_on(player);
                        // While a door or a scene has the host's hands, the partner's old body lends its own.
                        uint8_t* old = entity_by_id(*(uint16_t*)((uint8_t*)g_players->array + slot * 0x70 + 0x64));
                        auto hands = [](const std::vector<uint8_t*>& v) { return std::any_of(v.begin(), v.end(), [](uint8_t* e) { return class_of(e) == 0xA70490; }); };
                        if (!hands(parts) && is_player(old) && hands(parts_of(old))) parts = parts_of(old);
                        for (uint8_t* e : parts) add(e);
                        for (uint8_t* e : own) add(e);
                        std::vector<uint16_t> mixed((uint16_t*)list.data, (uint16_t*)list.data + list.size * 3);
                        for (int v : {(int)*(uint16_t*)(player + 0x108), (int)me, 0xFFFF}) mixed.push_back((uint16_t)v);
                        list.data = mixed.data(), list.cap = list.size = (uint16_t)(mixed.size() / 3);  // the event copies it
                        const uint16_t n = list.size, root = me;
                        for (uint16_t i = 0; i < n; ++i) g_bodies[((uint16_t*)list.data)[i * 3 + 1]] = nullptr;
                        g_bodies_at = GetTickCount64() + 3000;  // they exist once the host has run its own spawn event
                        snprintf(buf, sizeof(buf), "engine: spawn_player %u entities, root new id 0x%X", n, root);
                        LOG_INFO(buf);
                        std::string names = "engine: spawn_player sources:";  // diagnostics (FINDINGS 3.1)
                        std::erase_if(g_kit_counts, [&](auto& c) { return c[2] == slot; });
                        for (uint16_t i = 0; i < n; ++i) {
                            uint16_t sid = ((uint16_t*)list.data)[i * 3];
                            uint8_t* se = entity_by_id(sid);
                            if (int k = se && i + 1 < n ? count_slot(se) : -1; k >= 0) g_kit_counts.push_back({((uint16_t*)list.data)[i * 3 + 1], (uint16_t)k, (uint16_t)slot});
                            snprintf(buf, sizeof(buf), " %X:%s", sid, se ? entity_name(se + 0xA0) : "-");
                            names += buf;
                        }
                        LOG_INFO(names);
                        // no_bone (event word5 bit 0): script spawners (e.g. RVA 0x4F7050) pass 1, the player spawn 0
                        ((spawn_ev_t)(exe + 0x6BA940))(nullptr, 0, &list, &src, &none, &none, 0, 1, slot, 0, 0, nullptr, nullptr);
                        // shortcut: list.data leaks (a few bytes per spawn); the engine frees it with its own allocator.
                    }
                    continue;
                }
                if (c.rfind("@dump", 0) == 0) {
                    // "@dump [name filter | net | use | units | near <metres from the camera>]": log id, name, position of g_server's entities (table *(g_server+0x10),
                    // 16-byte entries with the entity at +8, count u16 at +0x1A; walked like the save job RVA 0x3CD210)
                    std::string filter = c.size() > 6 ? c.substr(6) : "";
                    uint8_t* server = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD850);  // shortcut: fixed RVA
                    int n = server ? *(uint16_t*)(server + 0x1A) : 0, shown = 0;
                    float near_r = filter.rfind("near ", 0) == 0 ? (float)atof(filter.c_str() + 5) : 0;
                    const float* cam = (float*)((uint8_t*)GetModuleHandleA(nullptr) + 0xFC1170);
                    for (int i = 0; i < n && shown < (near_r ? 1000 : 64); ++i) {
                        uint8_t* e = *(uint8_t**)(*(uint8_t**)(server + 0x10) + i * 16 + 8);
                        const char* name = e ? entity_name(e + 0xA0) : "?";
                        if (!e) continue;
                        if (near_r) {
                            float* p = (float*)(e + 0xF0), x = p[0] - cam[0], y = p[1] - cam[1], z = p[2] - cam[2];
                            if (x * x + y * y + z * z > near_r * near_r) continue;
                        } else if (filter == "net") {  // only the networked entities (net_core+0x168, see ctl_str)
                            uint8_t* nc = g_players ? (uint8_t*)g_players - 0x18 : nullptr;
                            bool in = false;
                            for (int k = 0; nc && k < *(uint16_t*)(nc + 0x172) && !in; ++k)
                                in = *(uint16_t*)(*(uint8_t**)(nc + 0x168) + k * 16) == *(uint16_t*)(e + 0x108);
                            if (!in) continue;
                        } else if (filter == "use") {  // only what a script waits for the player to use
                            if (!use_listeners(e)) continue;
                        } else if (filter == "units") {  // living creatures, awake ones only
                            if (!e[0x321] || unit_enemy(e) < 0 || (*(uint32_t*)(e + 0x10C) & 0x40)) continue;
                        } else if (!filter.empty() && !strstr(name, filter.c_str())) continue;
                        char buf[200];
                        // f = flags +0x10C (8 = networked, 0x20/0x204 checked by make-relevant RVA 0x747F60);
                        // b6/b7 = bytes written by the activate/deactivate update RVA 0x6D6DA0
                        // h = health float at +0x308 (loader RVA 0x21C130 reads "health" there; meaningful for
                        // entities of that class only)
                        // fwd = x/z of the matrix forward row (+0xE0), shows a door's rotation
                        // p = parent id: handle at +0x118 (attach/detach RVA 0x6DD360), id u16 at handle target +0x68
                        void** ph = *(void***)(e + 0x118);
                        unsigned pid = ph && *ph ? *(uint16_t*)((uint8_t*)*ph + 0x68) : 0xFFFF;
                        snprintf(buf, sizeof(buf), "engine: dump %X '%s' (%.2f,%.2f,%.2f) fwd=(%.2f,%.2f) f=%X b6=%u b7=%u h=%.3f p=%X",
                                 *(uint16_t*)(e + 0x108), name, *(float*)(e + 0xF0), *(float*)(e + 0xF4),
                                 *(float*)(e + 0xF8), *(float*)(e + 0xE0), *(float*)(e + 0xE8), *(uint32_t*)(e + 0x10C),
                                 e[0xB6], e[0xB7], *(float*)(e + 0x308), pid);
                        if (filter == "units") snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), " team=%u enemy=%X", e[0x321], unit_enemy(e));
                        LOG_INFO(buf);
                        ++shown;
                    }
                    LOG_INFO("engine: dump done, " + std::to_string(n) + " entities, " + std::to_string(shown) + " shown");
                    continue;
                }
                if (c.rfind("@use ", 0) == 0) {  // "@use <id hex> [op]": our player uses this entity, as with the use key
                    unsigned id = 0xFFFF, op = 2;
                    sscanf_s(c.c_str() + 5, "%x %x", &id, &op);
                    uint8_t* e = entity_by_id(id);
                    LOG_INFO("engine: use " + c.substr(5) + (e ? " '" + std::string(entity_name(e + 0xA0)) + "'" : " (no such entity)"));
                    if (e) use_thing(e, op);
                    continue;
                }
                if (c.rfind("@hook_item ", 0) == 0) {
                    // "@hook_item <id hex>": log calls of this item's virtuals (draw +0xD0/+0xD8, holster +0xE8,
                    // +0x178/+0x180, hide +0x240) with time and caller (FINDINGS 9, weapon switch)
                    uint8_t* e = entity_by_id(strtoul(c.c_str() + 11, nullptr, 16));
                    using cast_t = uint8_t*(__fastcall*)(uint8_t*);
                    uint8_t* item = e ? ((cast_t)(*(void***)e)[0x6F0 / 8])(e) : nullptr;
                    if (!item || g_probe_items_n >= 7) { LOG_WARN("engine: hook_item: no item"); continue; }
                    g_probe_items[g_probe_items_n++] = item;  // objN: even N = item interface, odd N = its entity
                    g_probe_items[g_probe_items_n++] = e;
                    void** vt = *(void***)item;
                    uintptr_t base = (uintptr_t)GetModuleHandleA(nullptr);
                    install_item_probes(vt, 0, 6);
                    install_item_probes(*(void***)e, 6, 8);
                    char b[128];
                    snprintf(b, sizeof(b), "engine: hook_item %X item=%p vt RVA %llX draw RVA %llX", *(uint16_t*)(e + 0x108), item,
                             (unsigned long long)((uintptr_t)vt - base), (unsigned long long)((uintptr_t)vt[0xD0 / 8] - base));
                    LOG_INFO(b);
                    continue;
                }
                if (c.rfind("@resolve_links ", 0) == 0) {
                    // "@resolve_links <id hex|ctl>": run the engine's lazy link resolver (RVA 0x34B50, link* -> 1 if
                    // resolved) on the player's six entity links (+0x1740.. hands, knife, torch, heap, timer,
                    // timer_2033). A cloned body has null handles there (FINDINGS 9).
                    uint8_t* e = c.compare(15, 3, "ctl") == 0 ? controlled() : entity_by_id(strtoul(c.c_str() + 15, nullptr, 16));
                    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
                    if (!e || exe[0x34B50] != 0x40 || exe[0x34B56] != 0x48) { LOG_WARN("engine: resolve_links: no entity / bad build"); continue; }
                    using resolve_t = char(__fastcall*)(uint8_t*);
                    std::string out = "engine: resolve_links " + std::to_string(*(uint16_t*)(e + 0x108)) + ":";
                    for (unsigned off = 0x1740; off <= 0x1790; off += 0x10)
                        out += ((resolve_t)(exe + 0x34B50))(e + off) ? " 1" : " 0";
                    LOG_INFO(out);
                    continue;
                }
                if (c.rfind("@links ", 0) == 0) {  // diagnostics: "@links <id hex>": entity ids behind the player's
                    // hands/knife/torch/heap/timer links (+0x1740.., loader RVA 0x1DB3D0), for base e and e+0xA0
                    unsigned id = 0;
                    sscanf(c.c_str() + 7, "%x", &id);
                    uint8_t* e = entity_by_id(id);
                    for (int base = 0; e && base <= 0xA0; base += 0xA0) {
                        std::string out = "engine: links " + std::to_string(id) + " base+" + std::to_string(base) + ":";
                        for (unsigned off = 0x1740; off <= 0x17A0; off += 0x10) {
                            uint32_t lo, hi, t_lo, t_hi, idw = 0;
                            char b[32] = " ?";
                            if (safe_u32(e + base + off, &lo) && safe_u32(e + base + off + 4, &hi)) {
                                uint8_t* ph = (uint8_t*)(((uint64_t)hi << 32) | lo);
                                if (!ph) snprintf(b, sizeof(b), " null");
                                else if (safe_u32(ph, &t_lo) && safe_u32(ph + 4, &t_hi)) {
                                    uint8_t* t = (uint8_t*)(((uint64_t)t_hi << 32) | t_lo);
                                    snprintf(b, sizeof(b), t && safe_u32(t + 0x68, &idw) ? " %X" : " t0", idw & 0xFFFF);
                                }
                            }
                            out += b;
                            if (safe_u32(e + base + off + 8, &idw)) {  // link: {handle*, u16 id, bool valid}
                                snprintf(b, sizeof(b), "[%X/%u]", idw & 0xFFFF, (idw >> 16) & 0xFF);
                                out += b;
                            }
                        }
                        LOG_INFO(out);
                    }
                    continue;
                }
                if (c.rfind("@inv ", 0) == 0) {
                    // "@inv <id hex>": the body's inventory (*(e+0xB70)): state byte at +8 (low 5 bits = active slot,
                    // 0x20 = gas mask; applied by RVA 0x25DB20). Items as the slot getter RVA 0x25C740 walks them:
                    // owner = *(*(inv+0x28)+8), handles at owner+0x150 (count u16 +0x15A) -> entity+0xA0; item
                    // interface = entity vtbl+0x6F0, slot byte at item+0xAA, item vtbl+0x48 = usable.
                    uint8_t* e = c.compare(5, 3, "ctl") == 0 ? controlled() : entity_by_id(strtoul(c.c_str() + 5, nullptr, 16));
                    uint8_t* inv = e ? *(uint8_t**)(e + 0xB70) : nullptr;
                    if (!inv) { LOG_WARN("engine: inv: no entity/inventory"); continue; }
                    uint8_t* owner = *(uint8_t**)(*(uint8_t**)(inv + 0x28) + 8);
                    std::string out = "engine: inv state=" + std::to_string(inv[8]) + ":";
                    for (int k = 0; owner && k < *(uint16_t*)(owner + 0x15A); ++k) {
                        uint8_t* t = **(uint8_t***)(*(uint8_t**)(owner + 0x150) + k * 8);
                        if (!t) continue;
                        uint8_t* it_e = t - 0xA0;
                        using vf_t = uint8_t*(__fastcall*)(void*);
                        uint8_t* item = ((vf_t)(*(void***)it_e)[0x6F0 / 8])(it_e);
                        char b[112];
                        snprintf(b, sizeof(b), " %X'%s'f%X", *(uint16_t*)(it_e + 0x108), entity_name(t), *(uint32_t*)(it_e + 0x10C));
                        out += b;
                        if (item) {
                            snprintf(b, sizeof(b), "=s%u", item[0xAA]);
                            out += b;
                        }
                    }
                    LOG_INFO(out);
                    continue;
                }
                if (c.rfind("@invst ", 0) == 0) {
                    // diagnostics: "@invst <id hex|ctl>": single-player inventory state stack (FINDINGS 9): up to 3
                    // states of 0x1E0 bytes at inv+0x100, count u16 at inv+0x6A0; state u16 +0 = weapon index (0..3 ->
                    // slot 1/2/16/6, else 22 = none, RVA 0x4EBE00); plus inv+0x8A8/0x8A9 and the vtbl+0x300 state byte
                    uint8_t* e = c.compare(7, 3, "ctl") == 0 ? controlled() : entity_by_id(strtoul(c.c_str() + 7, nullptr, 16));
                    uint8_t* inv = e ? *(uint8_t**)(e + 0xB70) : nullptr;
                    if (!inv) { LOG_WARN("engine: invst: no entity/inventory"); continue; }
                    uint8_t st = 0;
                    using get_t = void(__fastcall*)(void*, uint8_t*);
                    ((get_t)(*(void***)inv)[0x300 / 8])(inv, &st);
                    uintptr_t vt = (uintptr_t)*(void**)inv - (uintptr_t)GetModuleHandleA(nullptr);
                    char b[160];
                    snprintf(b, sizeof(b), "engine: invst vt=%llX st=%X 8A8=%X 8A9=%X 6B0=%X 6B2=%X n=%u:", (unsigned long long)vt, st,
                             inv[0x8A8], inv[0x8A9], *(uint16_t*)(inv + 0x6B0), inv[0x6B2], *(uint16_t*)(inv + 0x6A0));
                    std::string out = b;
                    for (int k = 0; vt == 0xB2D218 && k < 3; ++k) {
                        uint8_t* s = inv + 0x100 + k * 0x1E0;
                        snprintf(b, sizeof(b), " [w%X f%02X%02X%02X %02X%02X%02X%02X%02X%02X%02X]", *(uint16_t*)s, s[0x18], s[0x19],
                                 s[0x1A], s[0x1B], s[0x1C], s[0x1D], s[0x1E], s[0x1F], s[0x20], s[0x21]);
                        out += b;
                        out += "{";  // raw bytes 0..0x21 (session 14: select RVA 0x4EB890 branches on +2 and +0x18..+0x21)
                        for (int j = 0; j < 0x22; ++j) { snprintf(b, sizeof(b), "%02X", s[j]); out += b; }
                        out += "}";
                    }
                    LOG_INFO(out);
                    continue;
                }
                if (c.rfind("@ids ", 0) == 0) {  // diagnostics: "@ids <from hex> <to hex>": existing entities in an id range
                    unsigned lo = 0, hi = 0;
                    sscanf(c.c_str() + 5, "%x %x", &lo, &hi);
                    std::string out = "engine: ids";
                    for (unsigned id = lo; id <= hi && id < 0xFFFF; ++id)
                        if (uint8_t* x = entity_by_id(id)) {
                            char b[96];
                            snprintf(b, sizeof(b), " %X'%s'f%X", id, entity_name(x + 0xA0), *(uint32_t*)(x + 0x10C));
                            out += b;
                        }
                    LOG_INFO(out);
                    continue;
                }
                if (c.rfind("@health ", 0) == 0) {  // tests: "@health <v>" sets our own body's health float (+0x308)
                    // not a dead one's: the engine cannot bring a player back to life (crash at RVA 0x2F13D7)
                    if (uint8_t* e = controlled(); e && *(float*)(e + 0x308) > 0) *(float*)(e + 0x308) = (float)atof(c.c_str() + 8);
                    LOG_INFO("engine: " + c.substr(1));
                    continue;
                }
                if (c.rfind("@revive ", 0) == 0) { engine_set_revive(c[8] == '1'); continue; }  // tests: the host's choice without the menu
                if (c.rfind("@down ", 0) == 0) {  // tests: "@down <slot> [seconds]", as if a hit had killed that player: 0 the host's, 1 the first guest's
                    if (uint8_t* e = body_of(atoi(c.c_str() + 6) & 7); e && goes_down(e) && c.size() > 8) {
                        Down d = g_down;
                        d.left = (uint16_t)(atoi(c.c_str() + 8) * 1000);  // up to 65
                        g_down = d;
                    }
                    continue;
                }
                if (c.rfind("@enemy ", 0) == 0) {  // tests: "@enemy <creature id hex> <id hex>" makes a creature hunt somebody
                    unsigned who = 0, whom = 0;
                    sscanf(c.c_str() + 7, "%x %x", &who, &whom);
                    uint8_t *w = entity_by_id(who), *t = entity_by_id(whom);
                    if (w && t && is_creature(w) && (is_player(t) || is_creature(t)))
                        if (void* brain = *(void**)(w + 0xA38)) ((void(__fastcall*)(void*, void*))((uint8_t*)GetModuleHandleA(nullptr) + 0x3B2340))(brain, t + 0xA0);
                    continue;
                }
                if (c.rfind("@detach ", 0) == 0) {  // diagnostics: "@detach <id hex>"
                    uint8_t* x = entity_by_id(strtoul(c.c_str() + 8, nullptr, 16));
                    if (x && detach(x)) LOG_INFO(std::string("engine: detach ") + entity_name(x + 0xA0));
                    continue;
                }
                if (c.rfind("@select ", 0) == 0) {
                    // "@select <id hex> <state hex>": apply an inventory state byte to the body (inventory vtbl+0x2F8 =
                    // RVA 0x25DB20: low 5 bits = slot to draw, 0x20 = gas mask; holsters the old slot's item, draws
                    // the new one and notifies the weapon controller)
                    unsigned id = 0, st = 0;
                    sscanf(c.c_str() + 8, "%x %x", &id, &st);
                    uint8_t* x = entity_by_id(id);
                    uint8_t* inv = x ? *(uint8_t**)(x + 0xB70) : nullptr;
                    if (!inv) { LOG_WARN("engine: select: no inventory"); continue; }
                    uint8_t b8 = (uint8_t)st, was = inv[8];
                    using apply_t = void(__fastcall*)(void*, uint8_t*);
                    ((apply_t)(*(void***)inv)[0x2F8 / 8])(inv, &b8);
                    char b[96];
                    snprintf(b, sizeof(b), "engine: select %X state %X -> %X (apply %p)", id, was, inv[8], (*(void***)inv)[0x2F8 / 8]);
                    LOG_INFO(b);
                    continue;
                }
                if (c.rfind("@refs ", 0) == 0) {
                    // "@refs <id hex> [len hex]": diagnostics. Scan the entity's first len bytes for references to
                    // other entities: a pointer to e+0xA0 (uobject base) or to a handle block whose first qword is one.
                    // "[via hex]": scan the object at *(e+via) instead (inventory +0xB70, weapon controller +0x12A8)
                    unsigned id = 0, len = 0x2000, via = 0;
                    sscanf(c.c_str() + 6, "%x %x %x", &id, &len, &via);
                    uint8_t* self = entity_by_id(id);
                    uint8_t* e = self && via ? *(uint8_t**)(self + via) : self;
                    std::string out = "engine: refs " + std::to_string(id) + " via " + std::to_string(via) + ":";
                    auto as_entity = [](uint64_t p) -> uint8_t* {  // p == x+0xA0 of a real entity x?
                        uint32_t lo, hi, idw;
                        if (p < 0x10000 || p > 0x7FFFFFFFFFFF || (p & 7) || !safe_u32((void*)(p + 0x68), &idw)) return nullptr;
                        uint8_t* x = entity_by_id(idw & 0xFFFF);
                        (void)lo; (void)hi;
                        return x && x + 0xA0 == (uint8_t*)p ? x : nullptr;
                    };
                    for (unsigned o = 0; e && o + 8 <= len; o += 8) {
                        uint32_t lo, hi;
                        if (!safe_u32(e + o, &lo) || !safe_u32(e + o + 4, &hi)) break;
                        uint64_t p = ((uint64_t)hi << 32) | lo;
                        uint8_t* x = as_entity(p);
                        const char* how = "";
                        if (!x && p > 0x10000 && p < 0x7FFFFFFFFFFF && !(p & 7) && safe_u32((void*)p, &lo) && safe_u32((void*)(p + 4), &hi)) {
                            x = as_entity(((uint64_t)hi << 32) | lo);
                            how = "h";
                        }
                        if (!x || x == self) continue;
                        char b[80];
                        snprintf(b, sizeof(b), " +%X%s=%X'%s'", o, how, *(uint16_t*)(x + 0x108), entity_name(x + 0xA0));
                        out += b;
                    }
                    LOG_INFO(out);
                    continue;
                }
                if (c.rfind("@key_press ", 0) == 0) { key_run_remote(c.substr(11)); continue; }
                if (c.rfind("@own ", 0) == 0) { own_command(c.substr(5)); continue; }
                if (c.rfind("@link ", 0) == 0) { link_command(c.substr(6)); continue; }
                if (c.rfind("@give ", 0) == 0) { give_command(c.substr(6)); continue; }
                if (c.rfind("@take ", 0) == 0) { take_command(c.substr(6)); continue; }
                if (c.rfind("@shot ", 0) == 0) { shot_command(c.substr(6)); continue; }
                if (c.rfind("@act ", 0) == 0) { act_run_local(c.substr(5)); continue; }  // host's script action, forwarded
                if (c.rfind("@burn ", 0) == 0) { burn_command(c.substr(6)); continue; }
                if (c.rfind("@poke ", 0) == 0) {
                    // diagnostics: "@poke <id hex|s<slot>|ctl> <offset hex> <size 0|1|2|4> <value hex>": write an entity field
                    // (size 0 = write nothing), then log the entity's position (+0xF0)
                    unsigned id = 0, off = 0, size = 0, val = 0;
                    uint8_t* e = nullptr;
                    if (c.compare(6, 3, "ctl") == 0) { sscanf(c.c_str() + 9, "%x %u %x", &off, &size, &val); e = controlled(); }
                    else if (c[6] == 's') {
                        sscanf(c.c_str() + 7, "%u %x %u %x", &id, &off, &size, &val);
                        if (g_players && (int)id < g_players->size && slot_state((int)id) == 5) e = entity_by_id(*(uint16_t*)((uint8_t*)g_players->array + id * 0x70 + 0x64));
                    } else { sscanf(c.c_str() + 6, "%x %x %u %x", &id, &off, &size, &val); e = entity_by_id(id); }
                    if (!e) { LOG_WARN("engine: poke: no entity"); continue; }
                    if (off == 0x308 && *(float*)(e + 0x308) <= 0) { LOG_WARN("engine: poke: it is dead"); continue; }  // health without a brain crashes at RVA 0x95BEC1
                    if (size == 1) e[off] = (uint8_t)val;
                    else if (size == 2) *(uint16_t*)(e + off) = (uint16_t)val;
                    else if (size == 4) *(uint32_t*)(e + off) = val;
                    char b[128];
                    snprintf(b, sizeof(b), "engine: poke +%X=%X (%u) pos (%.2f,%.2f,%.2f)", off, val, size,
                             *(float*)(e + 0xF0), *(float*)(e + 0xF4), *(float*)(e + 0xF8));
                    LOG_INFO(b);
                    continue;
                }
                if (c.rfind("@hexdump ", 0) == 0) {  // diagnostics: "@hexdump <id hex> [len hex]" raw entity bytes
                    unsigned id = 0, len = 0x600;
                    uint8_t* e = nullptr;
                    if (c.compare(9, 3, "ctl") == 0) { sscanf(c.c_str() + 12, "%x", &len); if ((e = controlled())) id = *(uint16_t*)(e + 0x108); }
                    else { sscanf(c.c_str() + 9, "%x %x", &id, &len); e = entity_by_id(id); }
                    for (unsigned o = 0; e && o < len; o += 32) {
                        char b[160];
                        int n = snprintf(b, sizeof(b), "engine: hex %X +%03X:", id, o);
                        uint32_t v;
                        bool ok = true;
                        for (unsigned k = 0; k < 32 && (ok = safe_u32(e + o + k, &v)); k += 4) n += snprintf(b + n, sizeof(b) - n, " %08X", v);
                        if (!ok) break;
                        LOG_INFO(b);
                    }
                    continue;
                }
                if (c.rfind("@setflag ", 0) == 0) {  // diagnostics: "@setflag <id hex> <clear hex> <set hex>" on +0x10C
                    unsigned id = 0, clr = 0, set = 0;
                    sscanf(c.c_str() + 9, "%x %x %x", &id, &clr, &set);
                    if (uint8_t* e = entity_by_id(id)) {
                        uint32_t& f = *(uint32_t*)(e + 0x10C);
                        uint32_t was = f;
                        f = (f & ~clr) | set;
                        char b[96];
                        snprintf(b, sizeof(b), "engine: setflag %X f %X -> %X", id, was, f);
                        LOG_INFO(b);
                    } else LOG_WARN("engine: setflag: no entity " + std::to_string(id));
                    continue;
                }
                if (c.rfind("@slotdump", 0) == 0) {  // "@slotdump [slot]": hex of the 0x70-byte net_player
                    int slot = 1;
                    sscanf_s(c.c_str() + 9, "%d", &slot);
                    std::string h = "engine: slot " + std::to_string(slot) + ":";
                    if (g_players && slot >= 0 && slot < g_players->size) {
                        uint8_t* p = (uint8_t*)g_players->array + slot * 0x70;
                        char x[4];
                        for (int i = 0; i < 0x70; ++i) { snprintf(x, sizeof(x), "%s%02X", i % 8 ? "" : " ", p[i]); h += x; }
                    }
                    LOG_INFO(h);
                    continue;
                }
                if (c.rfind("@respawn", 0) == 0) {
                    // "@respawn [slot]" (host): spawn a new body onto the still-linked slot (link_actor in the spawn
                    // event re-links it). Not the engine's slot reset (RVA 0x6B8E30): that makes the client reload
                    // the level (change_map_cl) and the reload crashed in a heap free (FINDINGS 3.3).
                    int slot = 1;
                    sscanf_s(c.c_str() + 8, "%d", &slot);
                    g_spawn_force = true;  // engine_tick spawns (skipping the "slot has an actor" check) and fixes its ammo
                    g_spawn_at = GetTickCount64();
                    g_spawn_slot = slot;
                    continue;
                }
                if (c == "@tohost") { if (!g_steps[other_side()].falls) go_to(other_side()); continue; }  // next to the other player, on their footsteps
                if (c.rfind("@come ", 0) == 0) { const bool spot = c.rfind("@come spot ", 0) == 0; come_along(spot, atoi(c.c_str() + (spot ? 11 : 6)) % kSlots); continue; }  // to that slot's player
                if (c.rfind("@goto ", 0) == 0) {
                    // "@goto <id hex|s<slot>> <dist> [x y z]": put the controlled entity <dist> m in front of entity <id>, and x y z from there.
                    // Guess: matrix rows at +0xC0 right, +0xD0 up, +0xE0 forward, +0xF0 position.
                    // "s<slot>" instead of an id = that net slot's actor (+0x64)
                    unsigned id = 0xFFFF; float dist = 2, add[3] = {}; int slot = -1;
                    if (c[6] == 's') {
                        sscanf_s(c.c_str() + 7, "%d %f %f %f %f", &slot, &dist, &add[0], &add[1], &add[2]);
                        if (g_players && slot >= 0 && slot < g_players->size)
                            id = *(uint16_t*)((uint8_t*)g_players->array + slot * 0x70 + 0x64);
                    } else sscanf_s(c.c_str() + 6, "%x %f %f %f %f", &id, &dist, &add[0], &add[1], &add[2]);
                    uint8_t* lvl = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD820);  // shortcut: fixed RVA
                    uint8_t* e = lvl ? *(uint8_t**)(lvl + 0x38) : nullptr;
                    uint8_t* t = entity_by_id(id);
                    if (e && t) {
                        alignas(16) float m[16], tm[16];
                        memcpy(tm, t + 0xC0, sizeof(tm));
                        // same facing as the target: facing it made "forward" run into the host's body (16:40)
                        for (int i = 0; i < 12; ++i) m[i] = (i % 4 == 3) ? 0 : tm[i];
                        // horizontal forward only, same height as the target (the forward row can tilt)
                        float fl = sqrtf(tm[8] * tm[8] + tm[10] * tm[10]);
                        if (fl < 1e-3f) fl = 1;
                        m[12] = tm[12] + tm[8] / fl * dist; m[13] = tm[13]; m[14] = tm[14] + tm[10] / fl * dist;
                        m[15] = 1;
                        for (int i = 0; i < 3; ++i) m[12 + i] += add[i];
                        using set_xform_t = void(__fastcall*)(void*, float*, int);
                        (*(set_xform_t**)e)[0x190 / 8](e, m, 0);
                    }
                    char buf[128];
                    snprintf(buf, sizeof(buf), "engine: goto %X dist %.1f: %p -> %p", id, dist, t, e);
                    LOG_INFO(buf);
                    continue;
                }
                if (c.rfind("@teleport", 0) == 0) {
                    // "@teleport <dx> <dy> <dz>": move the controlled entity (*(g_level+0x38)) by an offset. Its 4x4
                    // transform is at entity+0xC0 (translation row at +0xF0); set_transform = entity vtbl+0x190(&m, 0),
                    // as the clone placement (RVA 0x694DA0) uses it. Clients own their body's position, so run it there.
                    // optional 4th arg: entity id (hex) instead of the controlled entity
                    float d[3] = {};
                    unsigned id = 0xFFFF;
                    sscanf_s(c.c_str() + 9, "%f %f %f %x", &d[0], &d[1], &d[2], &id);
                    uint8_t* level = g_level_signal ? *(uint8_t**)((uint8_t*)g_level_signal + 0x21 + *(int32_t*)((uint8_t*)g_level_signal + 0x1D)) : nullptr;
                    uint8_t* e = level ? *(uint8_t**)(level + 0x38) : nullptr;
                    if (id != 0xFFFF) e = entity_by_id(id);
                    if (e) {
                        alignas(16) float m[16];
                        memcpy(m, e + 0xC0, sizeof(m));
                        m[12] += d[0]; m[13] += d[1]; m[14] += d[2];
                        using set_xform_t = void(__fastcall*)(void*, float*, int);
                        (*(set_xform_t**)e)[0x190 / 8](e, m, 0);
                    }
                    char buf[128];
                    snprintf(buf, sizeof(buf), "engine: teleport %p by (%.1f,%.1f,%.1f)", e, d[0], d[1], d[2]);
                    LOG_INFO(buf);
                    continue;
                }
                // a pause pushed before we were injected is never popped and keeps the game clock frozen
                if (c == "@unpause_all") { unpause(nullptr); continue; }
                if (float p[3]; sscanf_s(c.c_str(), "@floor %f %f %f", &p[0], &p[1], &p[2]) == 3) { LOG_INFO(c + (floor_below(p) ? ": yes" : ": no")); continue; }
                if (c == "@hold 1" || c == "@hold 0") { hold(c[6] == '1'); continue; }

                if (c.rfind("@savectl ", 0) == 0) {  // diagnostics: the controlled player's first 0x2400 bytes into a file
                    uint8_t* e = controlled();
                    FILE* f = nullptr;
                    if (e && fopen_s(&f, (g_dump_dir + c.substr(9) + ".bin").c_str(), "wb") == 0) { fwrite(e, 1, 0x2400, f); fclose(f); }
                    continue;
                }
                if (c.rfind("@tracks", 0) == 0) { tracks_dump(c.size() > 7); continue; }
                if (c == "@loaded") {
                    auto* exe = (uint8_t*)GetModuleHandleA(nullptr);
                    if (memcmp(exe + 0x6BA5E0, "\x48\x89\x4C\x24\x08\x48\x83\xEC\x38\x0F\xB7\x05", 12) == 0) ((void(__fastcall*)(void*))(exe + 0x6BA5E0))(exe + 0xFD5020);
                    LOG_INFO("engine: level loaded reported late, slot state " + std::to_string(slot_state(local_slot())));
                    continue;
                }
                if (c.rfind("@survival ", 0) == 0) { play_style(c[10] == '1'); continue; }
                if (c == "@own_saves") { own_game_begins(), engine_save_chosen(nullptr); continue; }
                if (c == "@nowait") { g_hold_off = g_state_anew = true; g_lobby_until = 0; hold(want_hold()); continue; }
                if (c.rfind("@lobby", 0) == 0) {
                    // "@lobby [s [guests]]", before a level is loaded to host it: the level stands still at its start until the partner
                    // (or so many) is in, at most <s> seconds (none = no limit, 0 = off). "@nowait" ends it.
                    int sec = -1, n = 1;
                    sscanf(c.c_str() + 6, "%d %d", &sec, &n);
                    g_lobby_n = n;
                    g_lobby_until = sec < 0 ? UINT64_MAX : sec ? GetTickCount64() + sec * 1000ull : 0;
                    continue;
                }
                if (c.rfind("@blocks ", 0) == 0) { blocks_dump(c.substr(8)); continue; }
                if (c.rfind("@run ", 0) == 0) { block_run(c.substr(5)); continue; }
                if (c == "@story") { story_dump(); continue; }
                if (c.rfind("@track ", 0) == 0) { g_track_id = strtol(c.c_str() + 7, nullptr, 16); continue; }
                if (c == "@finish_load") {
                    LOG_INFO("engine: finish_load");
                    if (g_loader_finish) g_loader_finish(g_loader);
                    continue;
                }
                if (c.rfind("@connect ", 0) == 0) {  // "@connect <ip>[:<port>]"
                    const size_t colon = c.find(':');
                    if (colon != std::string::npos) set_connect_port((uint16_t)atoi(c.c_str() + colon + 1));
                    c = "connect " + c.substr(9, colon == std::string::npos ? colon : colon - 9);
                }
                if (c.rfind("connect ", 0) == 0) g_connected = true, own_game_begins();
                void* console = g_get_console();
                LOG_INFO("engine: exec '" + c + "' (main thread)");
                (*(exec_t**)console)[0x40 / 8](console, c.c_str());
                g_connect_port = 0;
            }
        }
    }
    const BOOL got = g_peek_orig(m, h, a, b, r);
    if (got && m->message == WM_QUIT) us_layout_back();
    return got;
}

// net start (RVA 0x6B7EA0) fills two ENetAddress {ip, port=1000}: [rsp+1C0] = local bind (passed to
// enet_host_create), [rsp+1B0] = remote for "connect <ip>". A client on the same PC as the server can't bind 1000
// too; enet_host_create returns NULL and the game crashes at RVA 0x6B8032. Patching the shared `mov ecx,1000` would
// also move the remote port, so we hook enet_host_create (RVA 0x93AB20) and change only the bind address.
static uint16_t g_bind_port = 0;
using host_create_t = void*(__fastcall*)(uint32_t*, size_t, size_t, uint32_t, uint32_t);
static host_create_t g_host_create_orig = nullptr;

static void* __fastcall host_create_hook(uint32_t* addr, size_t peers, size_t channels, uint32_t in_bw, uint32_t out_bw) {
    if (addr && g_bind_port) ((uint16_t*)addr)[2] = g_bind_port;  // ENetAddress { u32 host; u16 port; }
    const bool steam = steam_in_lobby();
    if (steam) steam_drop_packets();
    // 127.0.0.1: nothing comes from outside, so Windows Firewall has nothing to ask. But a host with room for three lets friends without Steam in by its address.
    if (const SteamLobby lobby = steam_lobby(); addr && steam && !(lobby.host && lobby.places > 2)) addr[0] = 0x0100007F;
    void* host = g_host_create_orig(addr, peers, channels, in_bw, out_bw);
    if (host && steam) {  // largest packet (engine: 1264), so that Steam sends each in one piece; the peers have copied it already
        ((uint32_t*)host)[7] = 1200;
        for (uint64_t i = 0; i < ((uint64_t*)host)[6]; ++i)  // peerCount; the engine's call leaves our "peers" argument unset
            *(uint32_t*)(((uint8_t**)host)[5] + i * 0x1C0 + 0xC0) = 1200;
    }
    return host;
}

// "connect <ip>" always goes to UDP port 1000. "@connect <ip>:<port>" sets another one in enet_host_connect(host,
// ENetAddress*) (RVA 0x93AF10), only while that command runs: the engine's peer mesh uses the same function.
using host_connect_t = void*(__fastcall*)(void*, uint32_t*, uint64_t, uint64_t);
static host_connect_t g_host_connect_orig = nullptr;
static void* __fastcall host_connect_hook(void* host, uint32_t* addr, uint64_t a, uint64_t b) {
    if (g_connect_port) ((uint16_t*)addr)[2] = g_connect_port;
    return g_host_connect_orig(host, addr, a, b);
}
static void set_connect_port(uint16_t port) {
    uint8_t* fn = (uint8_t*)GetModuleHandleA(nullptr) + 0x93AF10;
    if (!g_host_connect_orig && (MH_CreateHook(fn, (LPVOID)&host_connect_hook, (LPVOID*)&g_host_connect_orig) != MH_OK || MH_EnableHook(fn) != MH_OK))
        LOG_ERROR("engine: enet_host_connect hook failed");
    g_connect_port = port;
}

// The same fix as MetroDeveloper's multiplayer_fix, written for the Next-Gen exe. net_core is a global (RVA 0xFD5020); its players
// vector is at +0x18: { net_player* array; u16 capacity; u16 size; }, net_player = 0x70 bytes. When a peer connects,
// the server (net update RVA 0x6B32F0, "[net] incoming connection") looks for a free slot and, if there is none,
// uses index == size without growing the vector, then send_props_pack(pid) (RVA 0x4CA00) and touches the
// unconstructed entry -> crash at RVA 0x6B8E7C. We grow the vector with the engine's own resize (RVA 0x4E8B0,
// constructs entries) right before that call.
using spp_t = uint64_t(__fastcall*)(uint32_t, void*);
static spp_t g_spp_orig = nullptr;

static uint8_t* item_of(uint8_t* e) { return ((uint8_t*(__fastcall*)(void*))(*(void***)e)[0x6F0 / 8])(e); }
static bool gun_slot(uint8_t s) { return s == 1 || s == 2 || s == 16; }

// RVA 0x25CAB0 (inventory, &{int room, slot}, item, with the rounds in guns, ...): how much more of a thing fits. The network inventory, which the copy of
// the other player's body has, counts nothing (vtbl+0xB8 and +0xF8 return 0), so there was always room: what a full player had to leave on a corpse was gone in
// the other game, and a second gas mask went there a step too early, after which the host refused the swap. Now the story's counting goes over the copy's things.
static uint64_t(__fastcall* g_room_orig)(uint8_t*, int*, uint8_t*, uint32_t, uint32_t, uint32_t, uint8_t*) = nullptr;
static uint64_t __fastcall room_hook(uint8_t* inv, int* out, uint8_t* item, uint32_t rounds, uint32_t b, uint32_t more, uint8_t* but) {
    const uint64_t r = g_room_orig(inv, out, item, rounds, b, more, but);
    auto* exe = (uint8_t*)GetModuleHandleA(nullptr);
    uint8_t* body = *out > 0 && *(uint8_t**)inv == exe + 0xB2CF10 ? *(uint8_t**)(*(uint8_t**)(inv + 0x28) + 8) : nullptr;
    if (!body) return r;
    std::vector<uint8_t*> things;
    for (int i = 0; i < *(uint16_t*)(body + 0x15A); ++i)
        if (uint8_t* e = entity_child(body, i))
            if (uint8_t* it = item_of(e); it && it != item && it != but) things.push_back(it);
    uint8_t story[0x100] = {};  // the fields those two functions read
    memcpy(story, inv, 0x30);
    *(uint8_t***)(story + 0xF0) = things.data();
    *(uint16_t*)(story + 0xFA) = (uint16_t)things.size();
    const bool ammo = ((uint8_t*(__fastcall*)(void*))(*(void***)item)[0x410 / 8])(item) != nullptr;
    const int have = ammo ? ((int(__fastcall*)(void*, void*, uint32_t, void*))(exe + 0x4E5730))(story, *(uint8_t**)(**(uint8_t***)(item + 0x98) + 0x118) + 4, rounds, nullptr)
                          : ((int(__fastcall*)(void*, uint32_t, uint32_t, uint32_t))(exe + 0x4E55E0))(story, ((uint8_t*)out)[4], rounds, 0);
    if (have > 0) *out = (std::max)(0, *out - have);  // -1 = none
    return r;
}
// The guns a body carries, as {entity, item interface}. Only they use the slots 1, 2 and 16 (item+0xAA).
static std::vector<std::pair<uint8_t*, uint8_t*>> guns_of(uint8_t* body) {
    std::vector<std::pair<uint8_t*, uint8_t*>> out;
    for (int k = 0; body && k < *(uint16_t*)(body + 0x15A); ++k) {
        uint8_t* t = **(uint8_t***)(*(uint8_t**)(body + 0x150) + k * 8);
        uint8_t* e = t ? t - 0xA0 : nullptr;
        uint8_t* item = e ? item_of(e) : nullptr;
        if (item && gun_slot(item[0xAA])) out.push_back({e, item});
    }
    return out;
}

// The guns of a new body come with the slot of their type, so two rifles share one and a key finds only the first of them.
// The gun in hand (inventory vtbl+0x68) keeps its slot, the others get a free one.
static void deal_slots(uint8_t* body) {
    auto guns = guns_of(body);
    auto users = [&](uint8_t slot) { int n = 0; for (auto& g : guns) n += g.second[0xAA] == slot; return n; };
    uint8_t* inv = *(uint8_t**)(body + 0xB70);
    if (!inv) return;
    uint8_t* hand = ((uint8_t*(__fastcall*)(void*, uint64_t, uint64_t, uint64_t))(*(void***)inv)[0x68 / 8])(inv, 0, 0, 0);
    for (auto& [e, item] : guns)
        for (uint8_t slot : {1, 2, 16})
            if (item != hand && users(item[0xAA]) > 1 && !users(slot)) item[0xAA] = slot;
    // Our own inventory (single-player class) looks a slot up in a table, which it fills again when this flag is 0
    if (*(uint8_t**)inv == (uint8_t*)GetModuleHandleA(nullptr) + 0xB2D218) *(uint32_t*)(inv + 0xE8) = 0;
}

// Which slots the guns of our old body had, and which one was in hand, comes from the host (see count_slot): each keeps its key. The state of the
// hands (inventory+0x100, 0x1E0 bytes each, their number at +0x6A0) and the wanted one (+0x6B0) begin with the number of the slot.
static std::unordered_map<uint16_t, uint8_t> g_slots_told;  // by gun; +8 = in hand
static void slots_back(uint8_t* body) {
    uint8_t* inv = *(uint8_t**)(body + 0xB70);
    if (g_slots_told.empty() || !inv || *(uint8_t**)inv != (uint8_t*)GetModuleHandleA(nullptr) + 0xB2D218) return;
    uint8_t *hand = px<uint8_t*>(inv, 0x68, 0ull, 0ull, 0ull), draw = 0;
    for (auto [e, item] : guns_of(body)) {
        auto t = g_slots_told.find(*(uint16_t*)(e + 0x108));
        if (t == g_slots_told.end()) continue;
        item[0xAA] = t->second & ~8;
        if (t->second & 8 && item != hand) draw = item[0xAA];
    }
    g_slots_told.clear();
    *(uint32_t*)(inv + 0xE8) = 0;  // as in deal_slots
    if (const int states = *(uint16_t*)(inv + 0x6A0); hand && states && gun_slot(hand[0xAA]))
        *(uint16_t*)(inv + 0x100 + 0x1E0 * (states - 1)) = *(uint16_t*)(inv + 0x6B0) = hand[0xAA] == 16 ? 2 : hand[0xAA] - 1;
    if (draw) px<uint32_t>(inv, 0x40, draw, 0u, 0u);  // as a script does it (RVA 0x3F3BC1)
}

// What parts a gun has (sight, barrel, ...): vtbl+0x1280(gun, out) and +0x10F0(gun, in), one mask
static uint64_t* gun_parts(uint8_t* e) {
    return (*(uint8_t***)e)[0x1280 / 8] == (uint8_t*)GetModuleHandleA(nullptr) + 0x1BAD60 ? (uint64_t*)(e + 0xBB8) : nullptr;
}
static struct { std::string name; uint8_t slot = 0; uint64_t at = 0; } g_bought;  // see give_hook
static uint64_t g_gift_gun_at = 0;                                                // see take_command

// The throw key throws the kind in inventory+0x8A8 (an item slot, 22 = none; the story saves it as "_fast_slot"). The partner's new body came with things to throw
// but none chosen, and the key did nothing. It gets the last choice if there is any left of that, else the engine picks (RVA 0x4EA410, as after taking something).
static void throw_choice(uint8_t* body) {
    static uint8_t last = 22;
    uint8_t* inv = *(uint8_t**)(body + 0xB70);
    if (!inv || *(uint8_t**)inv != (uint8_t*)GetModuleHandleA(nullptr) + 0xB2D218) return;
    for (int i = 0; inv[0x8A8] == 22 && last != 22 && i < *(uint16_t*)(body + 0x15A); ++i)
        if (uint8_t* e = entity_child(body, i))
            if (uint8_t* item = item_of(e); item && item[0xAA] == last && count_of(e) > 0) inv[0x8A8] = last;
    if (inv[0x8A8] == 22) ((void(__fastcall*)(void*))(*(void***)inv)[0x238 / 8])(inv);
    if (inv[0x8A8] != 22) last = inv[0x8A8];
}

// How the other player's body holds the gun in hand, `player_weapon`: 0 and 3 a rifle, 1 and 4 the revolver, 2 and 5 the rest. The engine sets it when the state from the network is a change (RVA 0x27DD80).
// With a new body it often is none: its guns come in one by one and each notes its slot as the one in hand, and which gun has that slot is settled later still. The revolver was held like a rifle then.
static void hold_by_kind(uint8_t* body, uint8_t* inv) {
    uint8_t *exe = (uint8_t*)GetModuleHandleA(nullptr), *values = *(uint8_t**)(body + 0x460);
    const uint8_t slot = inv[8] & 31;
    uint8_t* gun = gun_slot(slot) ? px<uint8_t*>(inv, 0xC8, slot, 1u) : nullptr;
    if (!gun || !values || !*(void**)(body + 0x448) || !*(void**)(body + 0xA38)) return;
    const uint16_t i = ((uint16_t(__fastcall*)(uint8_t*, uint8_t*))(exe + 0x269230))(body, ((uint8_t*(__fastcall*)())(exe + 0x3841A0))() + 0xC0);
    if (i < *(uint16_t*)(values + 0x10A) && (int)*(float*)(*(uint8_t**)(values + 0x100) + 0x20 * i) % 3 != px<uint8_t>(gun, 0x260))
        ((void(__fastcall*)(uint8_t*, uint8_t, uint8_t*))(exe + 0x27DFC0))(body, slot, gun);  // that part of 0x27DD80 alone
}

// Which gun is in which slot, and which one is dropped for a new one, is decided in the game of the player who carries them.
// The engine tells the other game only what is taken, and then the number of the slot that is in hand. The rest is MSG_GUNS:
// {u16 body; u8 stance[3]; {u16 gun; u8 slot; u64 parts} each}, sent when it changes. A gun that was on the last list and is not on
// this one was dropped. Stance: the calmest and the tensest state of mind the body may show (brain+0x170A, +0x170B, 0xFF = any) and the
// present one (+0x87A). Only our player's own script sets them, at the door of a station: outside, the other one's hands stayed empty.
constexpr size_t kGunEach = 11, kGunHead = 5;
static void guns_show(uint8_t* body, const std::vector<uint8_t>& have) {  // have: the last MSG_GUNS about it
    constexpr size_t each = kGunEach, head = kGunHead;
    auto id = [](const std::vector<uint8_t>& v, size_t i) { return *(const uint16_t*)&v[i]; };
    uint8_t* theirs = *(uint8_t**)(body + 0xA38);
    if (theirs && (memcmp(theirs + 0x170A, &have[2], 2) || theirs[0x87A] != have[4])) {
        memcpy(theirs + 0x170A, &have[2], 2);
        ((uint8_t(__fastcall*)(uint8_t*, uint8_t))(*(void***)theirs)[0x450 / 8])(theirs, have[4]);
    }
    // The copy knows what it holds by the slot (inventory+8, lowest 5 bits, 22 = none). If that slot gets another gun, the old one is put away first.
    uint8_t* inv = *(uint8_t**)(body + 0xB70);
    const uint8_t state = inv ? inv[8] : 22;
    auto draw = [&](uint8_t s) { px<void>(inv, 0x2F8, &s); };
    auto entry = [&](uint8_t* e) {
        for (size_t i = head; i < have.size(); i += each) if (id(have, i) == *(uint16_t*)(e + 0x108) && gun_slot(have[i + 2])) return i;
        return (size_t)0;
    };
    bool other = false;
    for (auto [e, item] : guns_of(body))
        if (const size_t i = entry(e)) other |= item[0xAA] != have[i + 2] && ((state & 31) == item[0xAA] || (state & 31) == have[i + 2]);
    if (other) draw((state & ~31) | 22);
    for (auto [e, item] : guns_of(body)) {
        const size_t i = entry(e);
        if (!i) continue;
        item[0xAA] = have[i + 2];
        uint64_t *parts = gun_parts(e), *want = (uint64_t*)&have[i + 3];
        if (parts && *parts != *want) ((uint64_t(__fastcall*)(uint8_t*, uint64_t*, uint64_t))(*(void***)e)[0x10F0 / 8])(e, want, 0);
    }
    if (other) draw(state);
    if (inv) hold_by_kind(body, inv);
}
static void guns_sync() {
    constexpr size_t each = kGunEach, head = kGunHead;
    static std::vector<uint8_t> sent;
    static std::unordered_map<uint16_t, std::vector<uint8_t>> lists;  // of the other players, by body
    uint8_t* me = controlled();
    if (me) for (auto [gun, item] : guns_of(me)) *(uint64_t*)(gun + 0xBE0) = *(uint32_t*)(gun + 0xBE8) = 0;  // see trigger_hook
    const bool together = engine_hosting() ? g_partner_here.load() : engine_client_in_session();
    if (!me || !together || !g_level_running) lists.clear();
    if (!me || !together || !g_level_running || g_partner != RUNNING) { sent.clear(); return; }
    std::vector<uint8_t> now(me + 0x108, me + 0x10A);
    if (const uint8_t* mind = *(uint8_t**)(me + 0xA38)) {
        if (!mind[0x170B] && *(uint32_t*)(me + 0x1348) & 0x10) now.insert(now.end(), 3, 1);  // at ease a body has no crouch: the other game saw it stand
        else now.insert(now.end(), {mind[0x170A], mind[0x170B], mind[0x87A]});
    } else now.insert(now.end(), {0xFF, 0xFF, 0});
    auto id = [](const std::vector<uint8_t>& v, size_t i) { return *(const uint16_t*)&v[i]; };
    if (sent.empty() || memcmp(&sent[0], &now[0], 2)) deal_slots(me);  // first look at this body
    slots_back(me);
    throw_choice(me);
    if (g_gift_gun_at) {  // our copy arrives about now, with the slot of its type
        deal_slots(me);
        if (GetTickCount64() - g_gift_gun_at > 500) {
            // Empty hands draw what they take (RVA 0x4E95F0 sets a timer for it, 0x262190), but not what comes from the network.
            uint8_t* inv = *(uint8_t**)(me + 0xB70);
            if (!((uint8_t*(__fastcall*)(void*, uint64_t, uint64_t, uint64_t))(*(void***)inv)[0x68 / 8])(inv, 0, 0, 0)) {
                ((void(__fastcall*)(void*, uint32_t))((uint8_t*)GetModuleHandleA(nullptr) + 0x262190))(me, 0);
                inv[0x8B0] = 1;
            }
            g_gift_gun_at = 0;
        }
    }
    auto guns = guns_of(me);
    for (size_t i = head; i < sent.size(); i += each) {  // a gun that gets new parts in a shop hangs on the shelf meanwhile
        uint8_t *e = entity_by_id(id(sent, i)), *on = e ? parent_of(e) : nullptr;
        if (on && !is_player(on)) guns.push_back({e, item_of(e)});
    }
    for (auto [e, item] : guns) {
        if (item[0xAA] != g_bought.slot && GetTickCount64() - g_bought.at < 5000 && g_bought.name == entity_name(e + 0xA0)) {
            item[0xAA] = g_bought.slot;
            *(uint32_t*)(*(uint8_t**)(me + 0xB70) + 0xE8) = 0;  // as in deal_slots
            g_bought.at = 0;
        }
        const uint64_t* parts = gun_parts(e);
        const uint64_t mask = parts ? *parts : 0;
        now.insert(now.end(), {e[0x108], e[0x109], item[0xAA]});
        now.insert(now.end(), (uint8_t*)&mask, (uint8_t*)(&mask + 1));
    }
    if (now != sent && engine_msg_send(10 /* MSG_GUNS */, now.data(), now.size())) sent = now;

    std::vector<std::vector<uint8_t>> in;
    guns_received(in);
    for (auto& v : in) {
        auto& have = lists[id(v, 0)];
        for (size_t i = head; i < have.size(); i += each) {
            bool kept = false;
            for (size_t j = head; j < v.size(); j += each) kept |= id(v, j) == id(have, i);
            uint8_t* e = kept ? nullptr : entity_by_id(id(have, i));
            if (e && parent_of(e) && parent_of(e) != me && parent_of(e) == entity_by_id(id(v, 0))) {
                LOG_INFO("engine: the partner dropped '" + std::string(entity_name(e + 0xA0)) + "'");
                ((void(__fastcall*)(void*))((uint8_t*)GetModuleHandleA(nullptr) + 0x6D3790))(e + 0xA0);  // detach with the next update
            }
        }
        have = v;
    }
    for (auto& [of, have] : lists) if (uint8_t* body = entity_by_id(of); is_player(body) && body != me) guns_show(body, have);
}

void engine_tick() {  // the mod's own thread
    if (engine_client_in_session()) act_pending_run();
    if (!g_minimal) install_save_hook();  // once the save manager exists (both host and client write checkpoints)
    // Tell the other game what we are doing (on change, and every second for a new peer), and hold while either side
    // loads or is paused.
    if (g_lobby_until)  // a start with two friends: who has left the lobby since is not waited for
        if (const SteamLobby lobby = steam_lobby(); lobby.host) g_lobby_n = (std::min)(g_lobby_n.load(), (std::max)((int)lobby.players.size() - 1, 1));
    if (g_guests_here >= g_lobby_n && g_partner == RUNNING) g_lobby_until = 0;
    if (g_guests_here >= g_expect && g_partner == RUNNING) g_expect_until = 0;  // here they are. Who leaves now is not waited for
    if (engine_hosting() || in_lobby() || (g_mp_flag && *g_mp_flag && g_players)) {
        const std::array<uint8_t, 4> st{!g_level_running || g_level_follow || lacks_body() ? LOADING : paused_by_player() ? PAUSED : RUNNING, (uint8_t)(g_chokes | g_camera << 1),
                                        (uint8_t)(g_guests_here + 1), (uint8_t)g_max_players};
        static std::array<uint8_t, 4> sent{0xFF};
        static uint64_t sent_at = 0, held_since = 0;
        if (g_state_anew.exchange(false) || st != sent || GetTickCount64() - sent_at > 1000) {
            engine_msg_send(5 /* MSG_STATE */, st.data(), st.size());
            sent = st; sent_at = GetTickCount64();
        }
        bool want = want_hold();
        if (want != g_held && g_level_running) engine_exec(want ? "@hold 1" : "@hold 0");
        // Without the host the partner has no world to go on in: it runs on, and the train of l32 dropped the player into the void.
        if (!g_held || g_partner == PAUSED || in_lobby() || g_host_gone || (local_slot() >= 1 && g_partner == LOADING)) held_since = GetTickCount64();
        else if (GetTickCount64() - held_since > kLoadLimitMs) {
            coop_notice(tr("The other player is taking too long. Going on.", "Другой игрок слишком долго ждёт. Продолжаем."));
            engine_exec("@nowait");
        }
    } else if (g_held) engine_exec("@hold 0");
    // Client: the end of a level load (RVA 0x69E4C0) tells the host "level loaded" (engine message 12), but only if our slot
    // is in state 3 by then. When that comes later, the host never gives us a body: report it with the engine's own
    // function for this, RVA 0x6BA5E0.
    if (g_report_loaded && slot_state(local_slot()) >= 3) {
        g_report_loaded = false;
        if (slot_state(local_slot()) == 3) engine_exec("@loaded");
    }
    // Host: the client's "level loaded" (engine message 12) puts its slot into state 4 = waiting for an actor. A new server
    // has an empty slot 1 in that state for a moment, without a connection (+0x30 = its ENet peer).
    static uint64_t spawned_at[kSlots] = {};
    for (int i = 1; engine_hosting() && g_level_running && g_spawn_slot < 0 && i < g_players->size && i < kSlots; ++i) {
        uint8_t* p = (uint8_t*)g_players->array + i * 0x70;
        if (slot_state(i) != 4 || *(uint16_t*)(p + 0x64) != 0xFFFF || !*(void**)(p + 0x30)) continue;
        if (GetTickCount64() - spawned_at[i] < 5000) continue;
        spawned_at[i] = GetTickCount64();
        g_spawn_at = 0;
        g_spawn_slot = i;
    }
    int slot = g_spawn_slot;  // one at a time
    if (slot >= 0 && GetTickCount64() >= g_spawn_at && g_spawn_slot.compare_exchange_strong(slot, -1))
        engine_exec("@spawn_player " + std::to_string(slot) + (g_spawn_force.exchange(false) ? " force" : ""));
}

// Client: a new body starts with the gas mask off, also where the host wears one (levels that begin on the surface, a death out
// there). Then it puts the mask on with what the mask key calls. It stops once the mask was on: from there the player decides.
static void wear_mask_like_host(uint8_t* me, bool new_body) {
    static uint64_t next = 0, until = 0;
    const uint64_t now = GetTickCount64();
    if (new_body) next = now + 1000, until = now + 60000;  // a scene can refuse the key for a while
    if (now < next || now > until || g_held) return;
    next = now + 4000;  // longer than putting it on takes: the key takes it off again
    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    uint8_t* host = host_body();
    if (!host || memcmp(exe + 0x1E4BB0, "\x48\x83\xEC\x28\x48\x8B\x89\x70\x0B\x00\x00", 11) || memcmp(exe + 0x272C50, "\x48\x8B\x89\x70\x0B\x00\x00", 7)) return;
    auto wears = (uint64_t(__fastcall*)(uint8_t*))(exe + 0x1E4BB0);
    if ((uint32_t)wears(me)) until = 0;
    else if ((uint32_t)wears(host)) {
        LOG_INFO("engine: the host wears a gas mask, putting ours on");
        ((void(__fastcall*)(uint8_t*))(exe + 0x272C50))(me);
    }
}

// The weapon part of the HUD, *(HUD+0x190), keeps its player at +0x6D8. After a respawn that was still the dead body, and
// the client crashed at RVA 0x5231D4 when the host removed it. RVA 0x528A70 (weapon HUD, player, 1) starts it anew.
static void hud_new_player(uint8_t* player) {
    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    uint8_t* game = *(uint8_t**)(exe + 0xFBD7A8);
    uint8_t* hud = game ? *(uint8_t**)(game + 8) : nullptr;
    uint8_t* weapons = hud ? *(uint8_t**)(hud + 0x190) : nullptr;
    if (weapons && memcmp(exe + 0x528A70, "\x48\x89\x91\xD8\x06\x00\x00\x48\x85\xD2", 10) == 0)
        ((void(__fastcall*)(uint8_t*, uint8_t*, int))(exe + 0x528A70))(weapons, player, 1);
}
// The story went on at the place of the one ahead, and the other one is more than 60 m away since 6 seconds: they go there. Whoever only looks
// around far from the other one stays there. Not in a seat, in a scene or on the ground.
// shortcut: fixed 60 m for 6 s; make it a config key if a level needs players further apart.
static float apart2(const uint8_t* e, const float* at) {  // the square of the distance
    float d2 = 0;
    for (int i = 0; i < 3; ++i) d2 += powf(((const float*)(e + 0xF0))[i] - at[i], 2);
    return d2;
}
static void come_along(bool spot, int to) {  // to that player, if we are free to go. spot: into the lift that leaves with them, also while they jump in it, and lying
    bool excl;
    uint8_t* me = controlled();
    if (!me || (!spot && (g_steps[to].falls || we_lie())) || parent_of(me) || player_cam(&excl) == 5) return;
    LOG_INFO(std::string("engine: far behind the ") + (to ? "partner" : "host") + ", going there");
    go_to(to, spot);
    coop_notice(notice_text(NOTICE_BROUGHT));
}
static void bring(int side, bool spot, int to) {  // host
    const uint8_t m[] = {NOTICE_BROUGHT, spot, (uint8_t)to};
    if (side) engine_msg_send(13 /* MSG_WAIT */, m, sizeof(m), 1u << side);
    else come_along(spot, to);
}
static void left_behind() {  // every frame. The host decides for all: each on its own, they once changed places
    static uint64_t since[kSlots] = {}, told[kSlots] = {};
    const uint64_t now = GetTickCount64();
    const int lead = g_lead;
    const uint8_t* ahead = engine_hosting() && g_partner_here ? body_of(lead) : nullptr;
    for (int s = 0; s < kSlots; ++s) {
        const uint8_t* e = ahead && s != lead ? body_of(s) : nullptr;
        if (!e || *(float*)(e + 0x308) <= 0 || *(float*)(ahead + 0x308) <= 0 || apart2(e, (float*)(ahead + 0xF0)) < 3600) { since[s] = 0; continue; }
        if (!since[s]) since[s] = now;
        if (now - since[s] < 6000 || g_lead_at < since[s] || now - told[s] < 2000) continue;
        told[s] = now;
        bring(s, false, lead);
    }
}
static void gift_late();
static void game_tick() {  // every frame on the game thread: what walks or changes game objects
    if (g_level_running && engine_client_in_session()) kits_make();
    guns_sync();
    gift_late();
    if (g_bodies_at && GetTickCount64() >= g_bodies_at) {
        for (auto& b : g_bodies) if (!b.second) b.second = entity_by_id(b.first);
        g_bodies_at = 0;
    }
    for (int s = 1; s < kSlots; ++s) {
        if (g_kit_loose[s].empty() || !g_kit_loose_until[s] || GetTickCount64() <= g_kit_loose_until[s]) continue;  // copied in all games
        for (uint16_t id : g_kit_loose[s]) if (uint8_t* e = entity_by_id(id); e && !parent_of(e)) remove_entity(e);
        g_kit_loose[s].clear(), g_kit_loose_until[s] = 0;
    }
    // Client: a new body, the first one or after a death, appears on the host's spot.
    static uint8_t* last_ctl = nullptr;
    static uint16_t last_id = 0;
    uint8_t* ctl = controlled();
    int local = *(int32_t*)((uint8_t*)GetModuleHandleA(nullptr) + 0xFD5028);  // net_core local slot index
    const bool new_body = ctl && ctl != last_ctl && local > 0 && engine_client_in_session();
    if (ctl && local > 0 && engine_client_in_session()) wear_mask_like_host(ctl, new_body);
    if (new_body) {
        if (last_ctl && entity_by_id(last_id) == last_ctl && is_player(last_ctl)) old_body_lets_go(last_ctl, ctl);
        engine_exec("@tohost");
        hud_new_player(ctl);
        // It is where the host is, and that may be too low to stand: the partner was stuck in the tunnel at a checkpoint of l21. The script that has the host crouch
        // there (`actions/player/crouch`, RVA 0x1E5A50) ran before this body came, and it takes the key away.
        if (uint8_t* host = host_body(); host && (host[0x1348] | host[0x134C]) & 0x10) ctl[0x134C] |= 0x10;
    }
    if (ctl) last_ctl = ctl, last_id = *(uint16_t*)(ctl + 0x108);
    left_behind();
    // Client: dead here and alive at the host's, by a hit that only this game knew of. The body would lie there for ever.
    static uint64_t dead_here = 0;
    if (!ctl || !engine_client_in_session() || *(float*)(ctl + 0x308) > 0) dead_here = 0;
    else if (!dead_here) dead_here = GetTickCount64();
    else if (GetTickCount64() - dead_here > 2000) dead_here = GetTickCount64(), engine_msg_send(6 /* MSG_DIED */, ctl + 0x108, 2);
    // Host: a guest whose body died (health float entity+0x308 <= 0) sends both back to the last checkpoint, as in the story played alone
    // (dllmain asks engine_who_died). Except when that checkpoint is a trap for the partner: who dies twice in a row within 15 s of
    // play gets a new body 5 s later instead, or both would go round for ever.
    // The old body goes 2 s after the new one has come: with it a script of its own per player and 30 items.
    static uint64_t dead_since[kSlots] = {}, old_until[kSlots] = {};
    static uint16_t old_body[kSlots] = {}, body_now[kSlots] = {};
    static uint32_t body_from[kSlots] = {};  // game clock when that body came, 0 once its death is counted
    static int quick[kSlots] = {};           // deaths in a row that came at once
    static int of_level = 0;  // ids come again after a reload: the partner's next dead body, whose things we were about to copy, was removed as the old one
    if (of_level != g_level_starts) of_level = g_level_starts, memset(old_body, 0, sizeof(old_body)), memset(dead_since, 0, sizeof(dead_since)), memset(body_now, 0, sizeof(body_now));
    int failed = 0;
    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    bool server = g_players && g_mp_flag && *g_mp_flag && *(int32_t*)(exe + 0xFD5028) == 0;  // net_core local idx 0
    for (int s = 1; server && s < g_players->size && s < kSlots; ++s) {
        uint16_t& id = *(uint16_t*)((uint8_t*)g_players->array + s * 0x70 + 0x64);
        uint8_t* e = id != 0xFFFF ? entity_by_id(id) : nullptr;
        if (e && slot_state(s) == 6) {  // that player left: so does its body
            LOG_INFO("engine: slot " + std::to_string(s) + " left, removing body " + std::to_string(id));
            g_kit[s] = kit_of(e);
            remove_entity(e);
            id = 0xFFFF;
            continue;
        }
        if (!e || id == old_body[s] || *(float*)(e + 0x308) <= 0) old_until[s] = GetTickCount64() + 2000;
        else if (old_body[s] && GetTickCount64() > old_until[s]) {
            uint8_t* old = entity_by_id(old_body[s]);
            if (is_player(old) && *(float*)(old + 0x308) <= 0) {
                LOG_INFO("engine: removing the old body " + std::to_string(old_body[s]));
                remove_entity(old);
            }
            old_body[s] = 0;
        }
        if (const int died = g_partner_died[s].exchange(0); died && e && *(float*)(e + 0x308) > 0 && (died == 1 || died == (0x10000 | id))) partner_dies(e);
        if (e && id != body_now[s]) body_now[s] = id, body_from[s] = game_clock();
        if (!e || *(float*)(e + 0x308) > 0) { dead_since[s] = 0; continue; }
        if (!dead_since[s]) dead_since[s] = GetTickCount64();
        if (const uint32_t from = std::exchange(body_from[s], 0)) quick[s] = game_clock() - from < 15000 ? quick[s] + 1 : 0;
        if (quick[s] < 2 || seat_of_both(controlled())) failed = s;  // a new body gets a seat at l17's gun only when the checkpoint loads
        else if (GetTickCount64() - dead_since[s] > 5000) {
            dead_since[s] = 0;
            LOG_INFO("engine: slot " + std::to_string(s) + " body " + std::to_string(id) + " is dead, respawning");
            if (uint8_t* old = old_body[s] ? entity_by_id(old_body[s]) : nullptr; is_player(old)) remove_entity(old);  // it died twice in a moment
            old_body[s] = id;
            engine_exec("@respawn " + std::to_string(s));
        }
    }
    g_partner_dead = failed;
}

// RVA 0x6A7D70 (server, list {data, u16 capacity, u16 count}, ...) makes the copies of a spawn event from the end of its list and gives
// up at the first source that this game does not have: a body without hands, torch and map. Only that one thing may be missing.
constexpr uintptr_t kChargerClass = 0xB0EDB8;
static void charger_on(uint8_t* thing, uint16_t bone);
using spawn_copies_t = uint64_t(__fastcall*)(void*, uint8_t*, void*, void*, uint64_t, uint64_t, uint64_t, uint64_t);
static spawn_copies_t g_spawn_copies_orig = nullptr;
static uint64_t __fastcall spawn_copies_hook(void* server, uint8_t* list, void* a, void* b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    struct Copy { uint16_t from, id, parent; } * l = *(Copy**)list;
    uint16_t& n = *(uint16_t*)(list + 0xA);
    kits_make();  // even without our own player: guests who arrive together get their bodies in the same second
    // The other player's mask hangs on the head here (masks_update), its charger on the hand while it pumps (show_charger). Copied like that they would
    // never get into the new body's inventory.
    for (int i = 0; i < n; ++i) {
        uint8_t* s = l[i].from != 0xFFFF ? entity_by_id(l[i].from) : nullptr;
        if (!s || !is_player(parent_of(s))) continue;
        if (class_of(s) == 0xAFAA90) mask_on_head(s, false);
        if (class_of(s) == kChargerClass) charger_on(s, 0xFFFF);
    }
    std::set<uint16_t> gone;
    int kept = n;
    for (int i = n; i-- > 0;) {  // a thing stands after what hangs on it
        if (l[i].from == 0xFFFF || (entity_by_id(l[i].from) && !gone.count(l[i].parent))) { l[--kept] = l[i]; continue; }
        gone.insert(l[i].id);
        char s[100];
        snprintf(s, sizeof(s), "engine: no copy %X of %X, it is not here", l[i].id, l[i].from);
        LOG_WARN(s);
    }
    memmove(l, l + kept, (n - kept) * sizeof(Copy));
    n = (uint16_t)(n - kept);
    return g_spawn_copies_orig(server, list, a, b, c, d, e, f);
}

static uint64_t __fastcall spp_hook(uint32_t pid, void* props) {
    // only the incoming-connection call site: return address bytes = imul r12d, r15d, 70h
    if (*(uint32_t*)_ReturnAddress() == 0x70E76B45) {
        if (pid >= g_players->size) {
            LOG_INFO("engine: new player slot " + std::to_string(pid) + " (players " + std::to_string(g_players->size) + ")");
            g_resize(g_players, pid + 1);
        }
    }
    return g_spp_orig(pid, props);
}

// RVA 0x20D3A0 (int f(obj, id, _, use_player, flag)): with use_player != 0 it scales a value by a property of the
// controlled entity *(g_level+0x38). It tests that entity for null but then dereferences it anyway, so it crashes at
// RVA 0x20D44C while there is no controlled entity: the joining client during the qsave load of l19_defence
// (verified 13:59), and MP-mode loads of l02 in session 3. Without an entity, call it with use_player = 0.
using noplayer_t = int(__fastcall*)(void*, int, void*, int, char);
static noplayer_t g_noplayer_orig = nullptr;
static int __fastcall noplayer_hook(void* obj, int id, void* a3, int use_player, char flag) {
    uint8_t* lvl = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD820);  // shortcut: fixed RVA
    if (use_player && (!lvl || !*(void**)(lvl + 0x38))) use_player = 0;
    return g_noplayer_orig(obj, id, a3, use_player, flag);
}

// RVA 0x4307C0 (entity* f(block, mp)): "the player" for 49 script blocks. With the MP flag on it takes the player from
// the block's own owner entity (vtbl+0xD20), which a single-player level's script doesn't have, and the blocks use the
// null result unchecked (l00_intro's end of the opening scene killed the host at RVA 0x411CE2). Fall back to what it
// does in single player: the player this instance controls.
using block_player_t = void*(__fastcall*)(void*, int);
static block_player_t g_block_player_orig = nullptr;
static uint8_t* script_player(uint8_t* graph);
static void* __fastcall block_player_hook(void* block, int mp) {
    if (uint8_t* e = script_player((uint8_t*)block)) return e;
    void* p = g_block_player_orig(block, mp);
    return p || !mp ? p : g_block_player_orig(block, 0);
}

// Triggers "use", "on use", "hit" and "die" ask RVA 0x40EDF0 / 0x732BC0 (bool f(trigger, handle* who)) whether this one
// sets them off. A script that wants "the player" means the host's, so on the host another player's body passes for it:
// doors and levers then work for the client too (its use key already arrives here, FINDINGS 7.6).
using who_t = bool(__fastcall*)(void*, void**);
static who_t g_use_who_orig = nullptr, g_who_orig = nullptr;
static void** who_player(void** who, void** self) {
    if (!who || !*who || !engine_hosting()) return who;
    uint8_t *t = *(uint8_t**)*who, *me = controlled();  // a handle points to entity + 0xA0
    for (int i = 1; t && me && i < (int)g_players->size; ++i)
        if (slot_state(i) == 5 && *(uint16_t*)((uint8_t*)g_players->array + i * 0x70 + 0x64) == *(uint16_t*)(t + 0x68)) {
            *self = *(void**)(me + 0xA0);
            return *self ? self : who;
        }
    return who;
}
static bool script_start(uint8_t* graph, int player);
static bool too_late(uint8_t* graph, int player);
static void use_begins(uint8_t* graph);
static void used_by(uint8_t* graph, int side);
static bool either_player(uint8_t* graph);
static void prey_update(uint8_t* only = nullptr, int side = 0);
static bool is_player(uint8_t* e);
static int who_side(void** who, void** as) { return as == who ? 0 : side_of(*(uint8_t**)*who - 0xA0); }  // host: as = what who_player made of it
static bool who_ask(who_t f, void* trigger, void** who, void* caller) {
    void *self, *owner = nullptr;
    void** as = who_player(who, &self);
    uint8_t* graph = *(uint8_t**)((uint8_t*)trigger + 0x10);
    // Also asked for the hand on the screen. The two calls that mean "used now" return here ("use", "on use"):
    const auto from = (uint8_t*)caller - (uint8_t*)GetModuleHandleA(nullptr);
    if ((from == 0x40EA80 || from == 0x40FAEB) && ((uint8_t*)trigger)[0x60] == 1) {
        uint8_t* e = who && *who && *(uint8_t**)*who ? *(uint8_t**)*who - 0xA0 : nullptr;
        const int player = engine_hosting() ? who_side(who, as) : is_player(e) ? side_of(e) : 0;
        if (too_late(graph, player)) return false;
        use_begins(graph);
        if (!script_start(graph, player)) return false;
        if (is_player(e)) used_by(graph, side_of(e));
        if (engine_hosting() && either_player(graph)) prey_update(graph, player);
    }
    if (f(trigger, as) || (as != who && f(trigger, who))) return true;
    // To a script that belongs to somebody "the player" is that one, but its door is still there for everybody.
    uint8_t* e = script_player(graph);
    if (e) owner = *(void**)(e + 0xA0);
    uint8_t* by = who && *who ? *(uint8_t**)*who : nullptr;  // null: that entity is gone
    return owner && by && is_player(by - 0xA0) && f(trigger, &owner);
}
static bool __fastcall use_who_hook(void* trigger, void** who) { return who_ask(g_use_who_orig, trigger, who, _ReturnAddress()); }
static int g_hit_by = -1;  // game thread, host: which player last hit or killed what a script listens to. The mark on the screen for it ("show hitmark": l08, l17, l24) is only for that one
static bool __fastcall who_hook(void* trigger, void** who) {
    const bool r = who_ask(g_who_orig, trigger, who, _ReturnAddress());
    if (const uintptr_t c = class_of((uint8_t*)trigger); r && (c == 0xBBCE10 || c == 0xBBD030)) {  // triggers "hit" and "die"
        uint8_t* e = who && *who && *(uint8_t**)*who ? *(uint8_t**)*who - 0xA0 : nullptr;
        if (is_player(e)) g_hit_by = side_of(e);
    }
    return r;
}

// RVA 0x1E3110 (player, hit {+0 handle of who did it, +0x14 damage}, _): what a hit does to a player, in both games. The
// partner's bullets, knife and explosions do nothing; one's own grenade still hurts.
using player_hit_t = uint64_t(__fastcall*)(uint8_t*, uint8_t***, uint64_t);
static player_hit_t g_player_hit_orig = nullptr;
static uint64_t __fastcall player_hit_hook(uint8_t* e, uint8_t*** hit, uint64_t x) {
    if (unhurt(e)) return 0;
    uint8_t* from = *hit && **hit ? **hit - 0xA0 : nullptr;
    if (from == e || !is_player(from)) return g_player_hit_orig(e, hit, x);
    static int logged = 0;
    if (logged++ < 20) LOG_INFO("engine: a hit by the other player does nothing (" + std::to_string(*(float*)((uint8_t*)hit + 0x14)) + ")");
    return 0;
}

// RVA 0x3C7C90 and 0x3C7BF0 ({who shoots}, _, entity): may a bullet hit this? Not the one who shoots, nor what hangs on them. A player's bullets fly
// through the other player as well, who would only stop them: in the last scene of l36 both stand on the same spot, and the partner couldn't hit the Dark One.
using may_hit_t = bool(__fastcall*)(uint8_t**, void*, uint8_t*);
static may_hit_t g_may_hit_orig[2];
template <int N> static bool __fastcall may_hit_hook(uint8_t** who, void* x, uint8_t* e) {
    const bool through = e && is_player(*who) && (is_player(e) || (is_player(parent_of(e)) && !is_creature(e)));
    static int logged = 0;
    if (through && is_player(e) && e != *who && logged++ < 5) LOG_INFO("engine: a shot flies through the other player");
    return !through && g_may_hit_orig[N](who, x, e);
}

// What the monsters and soldiers of a one-player story do only to, or only because of, the level's own player:
// RVA 0x2FF500 (monster, handle** shooter, bone, _): a shot into its weak spot while it attacks counts more.
using hit_scale_t = float(__fastcall*)(uint8_t*, void**, uint16_t, void*);
static hit_scale_t g_hit_scale_orig = nullptr;
static float __fastcall hit_scale_hook(uint8_t* e, void** who, uint16_t bone, void* x) {
    void* self;
    return g_hit_scale_orig(e, who_player(who, &self), bone, x);
}
// RVA 0x3B2730: the weight of a target. Everybody else gets 1.2 times the player's, so monsters went for the host first.
using foe_weight_t = float(__fastcall*)(void*, void**, void*, void*, float*);
static foe_weight_t g_foe_weight_orig = nullptr;
static float __fastcall foe_weight_hook(void* m, void** who, void* x, void* y, float* at) {
    void* self;
    return g_foe_weight_orig(m, who_player(who, &self), x, y, at);
}
// RVA 0x3C5F8A: people hear a bullet fly past if it is the player's. It has the shooter + 0xA0 in rdx and goes on with a jne.
static bool __fastcall any_player(uint8_t* h) { return is_player(h - 0xA0) && (engine_hosting() || h - 0xA0 == controlled()); }
static bool install_any_player(uint8_t* exe) {
    uint8_t* stub = near_page(exe);
    uint8_t code[] = {0x48, 0x83, 0xEC, 0x28, 0x48, 0x89, 0xD1, 0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xD0,  // sub rsp,28h; mov rcx,rdx; mov rax,any_player; call rax
                      0x3C, 0x01, 0x48, 0x8D, 0x64, 0x24, 0x28, 0xC3};                                           // cmp al,1; lea rsp,[rsp+28h]; ret
    if (!stub) return false;
    const void* f = (const void*)&any_player;
    memcpy(code + 9, &f, 8);
    memcpy(stub, code, sizeof(code));
    uint8_t now[19] = {0xE8, 0, 0, 0, 0, 0x0F, 0x1F, 0x84, 0, 0, 0, 0, 0, 0x66, 0x0F, 0x1F, 0x44, 0, 0};  // call stub; nops
    const int32_t rel = (int32_t)(stub - (exe + 0x3C5F8A + 5));
    memcpy(now + 1, &rel, 4);
    // was: lea rax,[rdx-0A0h]; test rax,rax; je; cmp rdx,<the level's player + 0xA0>
    return code_patch(exe + 0x3C5F8A, "\x48\x8D\x82\x60\xFF\xFF\xFF\x48\x85\xC0\x0F\x84\x35\x01\x00\x00\x48\x3B\xD1", now, sizeof(now));
}

// RVA 0x25C410 (network inventory, item, .., quiet): takes a thing in and, if it is a gun and not quiet, draws it. The partner's own new body
// drew guns that way before it had hands, and nobody put them away again: up to three were drawn until the first switch. slots_back draws the
// one that was in hand.
using take_in_t = uint64_t(__fastcall*)(uint8_t*, uint8_t*, uint8_t, uint8_t, uint8_t, uint8_t, uint64_t, uint8_t);
static take_in_t g_take_in_orig = nullptr;
static uint64_t __fastcall take_in_hook(uint8_t* inv, uint8_t* item, uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint64_t f, uint8_t quiet) {
    uint8_t* body = *(uint8_t**)(*(uint8_t**)(inv + 0x28) + 8);
    bool others = false;
    for (int s = 0; s < kSlots; ++s) others |= s != my_side() && body && body_of(s) == body;
    if (local_slot() >= 1 && is_player(body) && !others) quiet = 1;
    return g_take_in_orig(inv, item, a, b, c, d, f, quiet);
}

// RVA 0x25E5F0 (player + 0xB50): makes the inventory of the player a game controls. It leaves out fields that the story's
// loading function (0x4E1AA0) sets. One of them says "the hands are taken": it held whatever was in that memory before, and
// after some respawns the player could not take an enemy from behind any more.
using inventory_new_t = uint64_t(__fastcall*)(uint8_t*);
static inventory_new_t g_inventory_new_orig = nullptr;
static uint64_t __fastcall inventory_new_hook(uint8_t* holder) {
    const uint64_t r = g_inventory_new_orig(holder);
    if (uint8_t* inv = *(uint8_t**)(holder + 0x20)) {
        inv[0x890] = inv[0x8B0] = 0;
        *(uint32_t*)(inv + 0x8AC) = 0;
        for (int i = 0; i < 12; i++) ((float*)(inv + 0x8C0))[i] = i % 5 ? 0.f : 1.f;  // 3x4 unit matrix
    }
    return r;
}
// RVA 0x6D4F10 (entity, hit, died): in multiplayer every hit goes through the network's event queue first, also on the host,
// and loses the flag "scripted" there (hit+0x36, 4). Only a scripted hit gets past the lowest health a scripted fight allows
// (entity+0x418), so whoever a player grabbed from behind stood there with 0.1 health and the scene never went on. The host
// carries out such a hit at once, like single player; the death that follows is sent as before.
// The queue also rounds the damage to steps of 100/65535: a scripted blow of 1.0 left the watchman behind l09's door with 0.0005
// of its health, and the scene did not go on. Rounded up, what is deadly stays deadly.
// And it takes its time: the beams of l14 and l24 strike down whom the script protects for 12 ms, and the partner died of it now
// and then. What the protection spares (RVA 0x21EB60) is taken off before the hit starts its way.
using hit_send_t = uint32_t(__fastcall*)(uint8_t*, uint8_t*, uint32_t);
static hit_send_t g_hit_send_orig = nullptr;
constexpr uint16_t kHandedOn = 0x1000;  // ours, the engine has no such flag: what is left of a hit out of the queue
static uint32_t __fastcall hit_send_hook(uint8_t* e, uint8_t* hit, uint32_t died) {
    if (died && goes_down(e, hit)) return 0;
    if (!died && (*(uint16_t*)(hit + 0x36) & kHandedOn)) return 0;  // counts here at once, both games have it
    // A knock on a thing (type 2) carries no damage, and the queue drops what carries none. Each game tells its own scripts, without the push: the fire under
    // the pot in l16 and l22 goes out when a player bumps into it. Who plays alone has no queue, and there a knock pushes things.
    if (!died && g_mp_flag && *g_mp_flag && e && hit[0x32] == 2 && *(float*)(hit + 0x14) < 0.05f && !is_creature(e)) {
        *(float*)(hit + 0x18) = 0;
        return 0;
    }
    // Soldiers fire in both games, and the client sent the host what its copies had hit as well: a tenth more damage for both
    // players. Creatures that are not networked, like rats, only bite in their own game.
    uint8_t** by = *(uint8_t***)hit;
    uint8_t* who = by && *by ? *by - 0xA0 : nullptr;
    if (who && !(*(uint16_t*)(hit + 0x36) & 8) && engine_client_in_session() && is_creature(who) && !is_player(who) && (who[0x10C] & 8)) {
        *(uint16_t*)(hit + 0x36) |= 0x20;
        return 0;
    }
    const bool here = !died && engine_hosting() && (*(uint16_t*)(hit + 0x36) & 4) && is_creature(e) && *(float*)(e + 0x418) >= 0 && (!is_player(e) || e == controlled());
    if (here) return 0;
    float& damage = *(float*)(hit + 0x14);
    const float was = damage, health = !died && engine_hosting() && is_creature(e) ? *(float*)(e + 0x308) : -1, lowest = health > 0 ? *(float*)(e + 0x418) : -1;
    // RVA 0x21EB60: bit 0 of +0x420 = the lowest health holds against scripted hits too, bit 1 = not against type 2 (falls, impacts)
    const bool spared = lowest >= 0 && ((e[0x420] & 1) || !(*(uint16_t*)(hit + 0x36) & 0x104)) && !((e[0x420] & 2) && hit[0x32] == 2);
    if (lowest >= 0 && health >= lowest && health - was < lowest && spared)
        damage = floorf((health - lowest) * 655.35f) / 655.35f;
    else {
        if (lowest >= 0 && health <= was) *(float*)(e + 0x418) = -1;  // the queue forgets that a hit is scripted, and the partner lived on
        if (was > 0 && was < 99) damage = ceilf(was * 655.35f) / 655.35f;
    }
    // Falls and knocks have nobody who did it. The gate drops these, so no fall ever hurt. With 0x100 it lets the own player's pass, with 4 on the host
    // everybody else's (the partner's game tells its own). Neither flag is sent along.
    uint16_t& flags = *(uint16_t*)(hit + 0x36);
    const uint16_t pass = died || !e || who || (flags & 0x16C) ? 0 : e == controlled() ? 0x100 : engine_hosting() && !is_player(e) ? 4 : 0;
    flags |= pass;
    const uint32_t r = g_hit_send_orig(e, hit, died);
    flags &= ~pass;
    damage = was;
    return r;
}

// RVA 0x220DB0 (thing, hit on it): what is left of a bullet goes on to what the thing hangs on, after armour 0.01. In single player nothing under 0.05
// hurts or is told to the scripts (RVA 0x224360, 0x2413B0). A hit out of the queue (8) always counts, and handed that on: one bullet on the armour of l17's
// trolley counted for the plate, the stand and the trolley, so with two players the trolley was shot to pieces three times as fast.
using hand_on_t = void(__fastcall*)(uint8_t*, uint8_t*);
static hand_on_t g_hand_on_orig = nullptr;
static void __fastcall hand_on_hook(uint8_t* e, uint8_t* hit) {
    uint16_t& flags = *(uint16_t*)(hit + 0x36);
    const uint16_t was = flags;
    if (was & 8) flags = (uint16_t)((was & ~8) | kHandedOn);
    g_hand_on_orig(e, hit);
    flags = was;
}

// RVA 0x2966B0 (gun, how many shots the host's is ahead): the trigger of a soldier's or the other player's copy, pulled every
// frame. A soldier's gun fires bursts with pauses of 2 to 5 s, and the copy made its own, at other times: while it waited it
// did not fire what the host's soldier fired, and forgot it from 5 shots on. The partner saw and heard 39 to 74 % of the shots.
// So the burst is what is missing, without a pause before it, and then the gun waits for the next call: there is none while the
// copy is busy with something else, and a gun that had no bursts went on and on. A copy that was not updated for a while takes
// over the count only.
using trigger_t = uint32_t(__fastcall*)(uint8_t*, uint8_t);
static trigger_t g_trigger_orig = nullptr;
static uint32_t __fastcall trigger_hook(uint8_t* gun, uint8_t behind) {
    static uint64_t seen[0x10000];
    uint64_t& last = seen[*(uint16_t*)(gun + 0x108)];
    const uint64_t now = GetTickCount64(), gap = now - last;
    if (gap > 5000 || (gap > 1000 && behind > 2)) behind = 0;
    last = now;
    if (behind) {
        uint32_t* burst = (uint32_t*)(gun + 0xBD0);  // length, fired, shortest, longest, pause from, to, next one at
        burst[0] = behind;
        burst[1] = burst[6] = 0;
        burst[2] = burst[3] = 1;
        burst[4] = burst[5] = 60000;  // guns_sync takes it off a gun that our player picked up
        // A soldier's copy whose reload was cut short stays empty. Who fires has rounds, so it gets a full magazine (RVA 0x2AB530: how
        // many). A player's rounds are told.
        uint32_t step;
        if (!px<uint32_t>(gun, 0xED0) && !is_player(parent_of(gun)))
            px<void>(gun, 0x1350, ((uint32_t(__fastcall*)(uint8_t*, uint32_t*))((uint8_t*)GetModuleHandleA(nullptr) + 0x2AB530))(gun, &step), 0);
    }
    return g_trigger_orig(gun, behind > 4 ? 4 : behind);
}
// RVA 0x22A0D0 (creature, gun, thrown thing): it has fired or thrown something, and who listens to it hears that (creature+0x7A8, their number at
// +0x7B2). The blocks "triggers/player/is fire" of the level's scripts listen to the host's player: sleeping soldiers, bats and gunners who
// wait for the first shot did not notice the partner's. A player's own scripts go on hearing that player only.
using fired_t = void(__fastcall*)(uint8_t*, void*, void*);
static fired_t g_fired_orig = nullptr;
static bool hurts(uint8_t* trigger);
static bool opens_blow(uint8_t* trigger, uint8_t* blow, uint32_t out = 0x20);
static bool in_harm(uint8_t* g, uint8_t* body);
static void stirs(uint8_t* g, int who);
static void __fastcall fired_hook(uint8_t* e, void* gun, void* thrown) {
    uint8_t* me = controlled();
    if (!engine_hosting() || !me || !is_player(e)) return g_fired_orig(e, gun, thrown);
    std::vector<uint8_t*> ears;
    for (int i = 0; i < *(uint16_t*)(me + 0x7B2); ++i) {
        uint8_t* ear = (*(uint8_t***)(me + 0x7A8))[i];  // block+0x68; block+0x10 = its script, script+0x58 = whose
        const bool shot = *(uint8_t**)ear == (uint8_t*)GetModuleHandleA(nullptr) + 0xBC1F88;
        uint8_t* g = shot ? *(uint8_t**)(ear - 0x58) : nullptr;
        if (e != me && (!shot || is_player(*(uint8_t**)(g + 0x58)))) continue;
        if (shot && g_partner_here && hurts(ear - 0x68)) {  // lightning: for who shoots in there, see struck
            if (!in_harm(g, e)) continue;
            stirs(g, side_of(e));
        }
        ears.push_back(ear);
    }
    const bool all = e == me && ears.size() == *(uint16_t*)(me + 0x7B2);
    if (e != me || all) g_fired_orig(e, gun, thrown);
    if (all || ears.empty()) return;
    alignas(8) static uint8_t stand_in[0x7B8];  // the engine's function reads only the list
    *(uint8_t***)(stand_in + 0x7A8) = ears.data();
    *(uint16_t*)(stand_in + 0x7B2) = (uint16_t)ears.size();
    g_fired_orig(stand_in, gun, thrown);
}
// RVA 0x513930 (brain, _, message, _): what a soldier's copy does with its gun. Second dword of the message: bit 7 = the soldier
// reloads, bits 12 to 14 = the count of his shots (entity+0xE20). The last shot before a reload arrives with both, and the
// engine reloaded and forgot the shot: every second one of a double-barrelled gun. Now it is fired first.
using arms_t = uint64_t(__fastcall*)(uint8_t*, uint64_t, uint32_t*, uint64_t);
static arms_t g_arms_orig = nullptr;
static thread_local uint8_t* g_armed = nullptr;  // the last brain it ran for
static uint64_t __fastcall arms_hook(uint8_t* brain, uint64_t b, uint32_t* msg, uint64_t d) {
    static uint64_t since[0x10000];
    uint8_t* e = ((uint8_t*(__fastcall*)(uint8_t*))((uint8_t*)GetModuleHandleA(nullptr) + 0x3B9D00))(brain);
    g_armed = brain;
    if (!e) return g_arms_orig(brain, b, msg, d);
    uint64_t& late = since[*(uint16_t*)(e + 0x108)];
    const uint64_t now = GetTickCount64();
    const uint32_t was = msg[1];
    if (!(was & 0x80) || brain[0x2292] || !((was >> 12 ^ e[0xE20]) & 7)) late = 0;
    else if (!late) late = now;
    if (late && now - late < 500) msg[1] &= ~0x80u;
    const uint64_t r = g_arms_orig(brain, b, msg, d);
    msg[1] = was;
    return r;
}
// Client: with_enemy changes a brain for a moment, and creatures think on other threads. One that lost its enemy in the middle of a thought crashed the
// game (RVA 0x2F961A), so only one of the two at a time. Whoever does not get it within 2 ms goes on without.
static std::atomic<uint8_t> g_brain_busy[0x10000];  // by creature
static thread_local uint8_t* t_thinks = nullptr;    // the brain that thinks on this thread
struct BrainTurn {
    std::atomic<uint8_t>* busy = nullptr;
    explicit BrainTurn(uint8_t* brain) {
        uint8_t* e = brain && brain != t_thinks && engine_client_in_session() ? *(uint8_t**)(brain + 8) : nullptr;
        if (!e) return;
        std::atomic<uint8_t>& b = g_brain_busy[*(uint16_t*)(e + 0x108)];
        for (const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(2); b.exchange(1); SwitchToThread())
            if (std::chrono::steady_clock::now() > until) return;
        busy = &b;
    }
    ~BrainTurn() { if (busy) *busy = 0; }
};
// RVA 0x2F14E0 (brain, ms, message, _, _): a creature thinks, with a message on the client only. The planner at work takes it, and
// just 4 of the 18 planners of people call arms_hook, none with a message that names the enemy (bit 9, every 150 ms, id in the upper
// half): a soldier who went on firing while he did something else was silent for the partner. (Lowest bits 2: another kind of message.)
using think_t = uint64_t(__fastcall*)(uint8_t*, uint32_t, uint32_t*, void*, void*);
static think_t g_think_orig = nullptr;
static uint64_t g_foe_told[0x10000];  // by creature: when the host last named its enemy
static uint64_t __fastcall think_hook(uint8_t* brain, uint32_t ms, uint32_t* msg, void* a, void* b) {
    BrainTurn turn(brain);
    struct Thinks { uint8_t* was; ~Thinks() { t_thinks = was; } } thinks{std::exchange(t_thinks, brain)};
    g_armed = nullptr;
    const uint64_t r = g_think_orig(brain, ms, msg, a, b);
    const uint8_t* e = msg ? *(uint8_t**)(brain + 8) : nullptr;
    if (!e) return r;
    uint64_t& told = g_foe_told[*(uint16_t*)(e + 0x108)];
    if (msg[1] & 0x200) told = GetTickCount64();
    void* arms = (*(void***)brain)[0x518 / 8];
    if (arms != (uint8_t*)GetModuleHandleA(nullptr) + 0x513930) return r;
    uint32_t& state = *(uint32_t*)(brain + 0x9F4);  // 0x400: he sees his enemy, and his shots scatter less and less (RVA 0x266430)
    state = GetTickCount64() - told < 1000 ? state | 0x400 : state & ~0x400u;
    if (g_armed != brain && (msg[1] & 3) != 2) ((arms_t)arms)(brain, ms, msg, 0);
    return r;
}
// The copy of a soldier has no enemy (brain+0xA60, +0x9F8 bit 0x40: he sees him), only the one the host names, for its looks
// (+0x1130). It borrows that one while f runs.
template <class F> static void with_enemy(uint8_t* e, F f) {
    uint8_t* brain = e ? *(uint8_t**)(e + 0xA38) : nullptr;
    BrainTurn turn(brain);
    const bool lend = brain && (turn.busy || brain == t_thinks) && engine_client_in_session() && !*(void**)(brain + 0xA60) && *(void**)(brain + 0x1130) &&
                      GetTickCount64() - g_foe_told[*(uint16_t*)(e + 0x108)] < 1000;
    if (!lend) return f();
    uint32_t* state = (uint32_t*)(brain + 0x9F8);
    const uint32_t was = *state;
    *(void**)(brain + 0xA60) = *(void**)(brain + 0x1130);
    *state |= 0x40;
    f();
    *(void**)(brain + 0xA60) = nullptr;
    *state = was;
}
// RVA 0x261700 (soldier, where from, direction, up): a shot starts at his eyes and goes to his enemy. Without one it flew where the
// animation held the gun, up to 45 degrees off.
using shot_from_t = void(__fastcall*)(uint8_t*, float*, float*, float*);
static shot_from_t g_shot_from_orig = nullptr;
static void __fastcall shot_from_hook(uint8_t* e, float* at, float* dir, float* up) {
    with_enemy(e, [&] { g_shot_from_orig(e, at, dir, up); });
}

// The soldier who mans a mounted gun (+0x4D0), null if it is free or a player has it (+0x840).
static uint8_t* gunner_of(uint8_t* gun) {
    uint8_t** man = gun[0x840] ? nullptr : *(uint8_t***)(gun + 0x4D0);
    return man && *man ? *man - 0xA0 : nullptr;
}
// RVA 0x360FD0: how a soldier at a mounted gun aims, every frame. It reads *(g_level+0x38)+0xF0
// without a null check (crash RVA 0x361292): on the host between net start and the slot-0 link, on the client until
// its body spawns (verified 13:53 and 14:03). Skip the update while there is no controlled entity.
using track_t = void(__fastcall*)(uint8_t*);
static track_t g_track_orig = nullptr;
static void __fastcall track_hook(uint8_t* gun) {
    uint8_t *lvl = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD820), *man = gunner_of(gun);  // shortcut: fixed RVA
    if (lvl && *(void**)(lvl + 0x38)) with_enemy(man, [&] { g_track_orig(gun); });
    if (man && !gun[0x726] && engine_client_in_session()) px(gun + 0x5F0, 0x48);  // the save caught it firing: stop, see gun_starts_hook
}
// RVA 0x3605E0 (gun+0x5F0): a mounted gun begins to fire. A soldier's bursts and pauses are random, so the client's copy only aims, and
// its shots come from the host (bullet_hook).
using gun_starts_t = uint64_t(__fastcall*)(uint8_t*);
static gun_starts_t g_gun_starts_orig = nullptr;
static uint64_t __fastcall gun_starts_hook(uint8_t* item) {
    return engine_client_in_session() && gunner_of(item - 0x5F0) ? 0 : g_gun_starts_orig(item);
}
// RVA 0x35F430 (gun, order, handle of the target): "lock on target" of a script, meant for the soldier at a mounted gun. Scripts go on with it when he is dead, and
// the game does not ask who sits there: gun 455 of l16_frontline fired by itself under the hands of a player. With +0x844 = 0 (nobody there) it drops the order.
using gun_order_t = void(__fastcall*)(uint8_t*, void*, void*);
static gun_order_t g_gun_order_orig = nullptr;
static void __fastcall gun_order_hook(uint8_t* gun, void* order, void* target) {
    uint32_t& mode = *(uint32_t*)(gun + 0x844);
    const uint32_t was = mode;
    if (gun[0x840]) mode = 0;
    g_gun_order_orig(gun, order, target);
    if (gun[0x840]) mode = was;
}

// RVA 0x526AA0 binds the weapon HUD's slots (array at hud+0x108, 0xB8 bytes each, count u16 at +0x112) to ammo items.
// When the inventory has no ammo item it logs "!No ammo item. Save level, bleat !!!" and leaves the slot's ammo-type
// index (+0xA8) unset. The HUD draw (RVA 0x525F60) then indexes the weapon-type record's ammo table (record =
// *(g_level+0x2A500) + type * 0x178, table at +0x98; type 23 of 26 seen) with it and crashed at RVA 0x5260D5 when the
// client's cloned body fired in l19_defence (verified 14:05). Reset the index to 0 first so a failed bind stays safe.
using ammo_bind_t = void(__fastcall*)(uint8_t*, void*, void*);
static ammo_bind_t g_ammo_bind_orig = nullptr;
static void __fastcall ammo_bind_hook(uint8_t* hud, void* a2, void* a3) {
    for (unsigned i = 0; i < *(uint16_t*)(hud + 0x112); ++i)
        *(int32_t*)(*(uint8_t**)(hud + 0x108) + i * 0xB8 + 0xA8) = 0;
    g_ammo_bind_orig(hud, a2, a3);
}

// RVA 0x2E8737 (a throwing knife leaves the hand) and 0x348C47 (dynamite) ask whether a player holds the thing (vtbl+0x708) and then start it at that
// player's first-person hands. Only a game's own player has a model of them, so the other one's knife was a crash (AV 0x3955A9). It leaves the hand of
// the other player as it leaves a soldier's.
static uint8_t* __fastcall thrower_with_hands(uint8_t* e) { return e == controlled() ? e : nullptr; }
// Dynamite makes the thrower's body play the throw (vtbl+0x10C0), a knife just left a body that stood still.
static uint8_t* __fastcall knife_thrower(uint8_t* e) {
    if (is_player(e)) ((void(__fastcall*)(void*))(*(void***)e)[0x10C0 / 8])(e);
    return thrower_with_hands(e);
}
static bool install_throws(uint8_t* exe) {
    uint8_t* stub = near_page(exe);
    if (!stub) return false;
    bool ok = true;
    for (auto [at, f] : {std::pair{0x2E8737, &knife_thrower}, std::pair{0x348C47, &thrower_with_hands}}) {  // was: call [rax+708h]
        uint8_t code[] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0}, now[] = {0xE8, 0, 0, 0, 0, 0x90};  // mov rax,f; jmp rax
        const int32_t rel = (int32_t)(stub - (exe + at + 5));
        memcpy(code + 2, &f, 8);
        memcpy(stub, code, sizeof(code));
        memcpy(now + 1, &rel, 4);
        ok &= code_patch(exe + at, "\xFF\x90\x08\x07\x00\x00", now, sizeof(now));
        stub += 16;
    }
    return ok;
}

// RVA 0x24E3D0 (flying part, contact, ...): knives, arrows and sticky bombs stay in what they hit (byte +0x50 of their kind, +0x110). Nothing hits a player in the
// player's own game, so a knife hung on the partner here and lay somewhere behind it there. From players they drop off, like a grenade. The engine
// throws those back with 0.3 of their speed: a knife is too fast for that, it flew past its thrower.
using flight_hit_t = uint64_t(__fastcall*)(uint8_t*, uint8_t*, void*, void*, void*);
static flight_hit_t g_flight_hit_orig = nullptr;
static uint64_t __fastcall flight_hit_hook(uint8_t* flight, uint8_t* contact, void* a3, void* a4, void* a5) {
    uint8_t* record = *(uint8_t**)(*(uint8_t**)(contact + 0x50) + 0x300) + 0x30 * *(uint32_t*)(contact + 0x58);
    uint8_t *hit = **(uint8_t***)record, *who = hit && *(uint8_t***)(hit + 0x10) ? **(uint8_t***)(hit + 0x10) : nullptr;
    uint8_t& stays = (*(uint8_t**)(flight + 0x110))[0x50];
    const uint8_t was = stays;
    const bool player = who && is_player(who - 0xA0);
    if (player) stays = 0;
    const uint64_t r = g_flight_hit_orig(flight, contact, a3, a4, a5);
    stays = was;
    if (uint8_t* body = player && was ? *(uint8_t**)(*(uint8_t**)(flight + 0xA8) + 0x318) : nullptr) {  // vtbl+0x48 its speed, +0x40 sets it
        const float* v = px<const float*>(body, 0x48);
        alignas(16) float slow[4] = {v[0] * 0.1f, v[1] * 0.1f, v[2] * 0.1f};
        px<void>(body, 0x40, slow);
    }
    return r;
}

// RVA 0x2AEAF0 (weapon ammo count, -1 = no weapon) looks the ammo item up with inventory vtbl+0xD0 and dereferences
// it without a check. A cloned body has no ammo items (same root cause as the HUD guard above), and the client crashed
// there at RVA 0x2AEBF7 right after a respawned body arrived (verified 15:53).
// shortcut: SEH around the whole call returns -1 on any fault inside; upgrade by giving cloned bodies ammo items.
using ammo_count_t = int(__fastcall*)(void*);
static ammo_count_t g_ammo_count_orig = nullptr;
static int __fastcall ammo_count_hook(void* w) {
    __try { return g_ammo_count_orig(w); } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// RVA 0x74C570: timed "remove this entity" callback (runs again later while game time < entity+0x204, then destroys
// it with RVA 0x6A9030 or the net destroy RVA 0x6BA440). After a respawn the client crashed in it at RVA 0x74C6CB on a
// freed corpse (verified 16:03): the corpse was already gone while its timer was still queued. Run it only for
// entities still in g_server's table (pointer compare only, so a freed one is never read).
using remove_cb_t = void(__fastcall*)(uint8_t*);
static remove_cb_t g_remove_cb_orig = nullptr;
static void __fastcall remove_cb_hook(uint8_t* e) {
    uint8_t* server = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD850);  // shortcut: fixed RVA
    for (int i = 0; server && i < *(uint16_t*)(server + 0x1A); ++i)
        if (*(uint8_t**)(*(uint8_t**)(server + 0x10) + i * 16 + 8) == e) { g_remove_cb_orig(e); return; }
    LOG_INFO("engine: skipped removal timer of a freed entity");
}

// RVA 0x2F7A10 / 0x2F7A40 (slots +0x378 / +0x388 of an NPC's mind): tell its current task (+0x8D8) to drop its path. On the
// joining client an NPC has no task before its first update, and the host's 'actions/npc[Q]/play cover path' can come
// earlier than that: crash at RVA 0x2F7A21 in l28_driving after a level change (verified). No task, nothing to drop.
using drop_path_t = uint64_t(__fastcall*)(uint8_t*, uint64_t, uint64_t, uint64_t);
static drop_path_t g_drop_path_orig[2] = {};
template <int i> static uint64_t __fastcall drop_path_hook(uint8_t* mind, uint64_t x, uint64_t y, uint64_t z) {
    return *(void**)(mind + 0x8D8) ? g_drop_path_orig[i](mind, x, y, z) : 0;
}

using lookup_t = void*(__fastcall*)(void*, void***);
static lookup_t g_lookup_orig = nullptr;
static void* __fastcall lookup_hook(void* net_core, void*** handle) {
    uint8_t* slot = (uint8_t*)g_lookup_orig(net_core, handle);
    // Only while networked (net_core.host is a real ENet host, not null / 1 = local-only marker): plain SP code relies
    // on slot 0 coming back for the player (guarding it crashed SP save loads at RVA 0x3175A). Not keyed on the MP
    // flag: the joining client crashed while its flag was 0 (SP branch returns slot 0, which has no actor).
    uintptr_t host = *(uintptr_t*)net_core;
    if (!slot || !g_actor_of || host <= 1) return slot;
    void** h = *g_actor_of(slot, 1);
    if (h && *h) return slot;
    static int logged = 0;
    if (logged++ < 5) {
        char b[160];
        snprintf(b, sizeof(b), "engine: lookup guard: slot %d id 0x%X has no actor (entity id 0x%X)",
                 (int)((slot - (uint8_t*)g_players->array) / 0x70), *(uint16_t*)(slot + 0x64),
                 handle && *handle && **handle ? *(uint16_t*)((uint8_t*)**handle + 0x68) : 0xFFFFu);
        LOG_WARN(b);
    }
    return nullptr;
}

// Actor aim update (RVA 0x399DD0, only caller RVA 0x399A30): runs per frame on an actor that has a weapon (+0xB70).
// Used to find the single-player actor, since *(g_level+0x38) is null in SP gameplay (verified 08:40).
using aim_t = uint64_t(__fastcall*)(uint8_t*);
static aim_t g_aim_orig = nullptr;
static uint64_t __fastcall aim_hook(uint8_t* actor) {
    for (auto& a : g_seen_actors) {
        if (a == actor) break;
        if (!a) {
            a = actor;
            char b[96];
            snprintf(b, sizeof(b), "engine: aim actor %p id 0x%X '%s'", actor, *(uint16_t*)(actor + 0xA0 + 0x68), entity_name(actor));
            LOG_INFO(b);
            break;
        }
    }
    return g_aim_orig(actor);
}

static bool install_player_slot_fix() {
    auto spp = find("48 89 5C 24 18 48 89 6C 24 20 56 57 41 55 41 56 41 57 48 83 EC 60 48 8B F2 44 8B F1 E8");
    auto rs = find("48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 20 0F B7 41 08 8B F2");
    auto nc = find("80 3D ? ? ? ? 00 74 07 C6 05 ? ? ? ? 00 48 8D 0D ? ? ? ? E8");  // lea rcx,[net_core] at +16
    if (!spp || !rs || !nc) { LOG_ERROR("engine: player-slot fix patterns not found"); return false; }
    g_players = (PlayersVec*)(*nc + 23 + *(int32_t*)(*nc + 19) + 0x18);
    g_resize = (resize_t)*rs;
    if (MH_CreateHook((LPVOID)*spp, (LPVOID)&spp_hook, (LPVOID*)&g_spp_orig) != MH_OK || MH_EnableHook((LPVOID)*spp) != MH_OK) {
        LOG_ERROR("engine: send_props_pack hook failed");
        return false;
    }
    LOG_INFO("engine: player-slot fix installed");

    // net_core player lookup by entity (RVA 0x6B78F0): in MP mode it returns the slot whose actor id (+0x64) equals
    // the entity's id (+0x68). Slots without an actor hold 0xFFFF, so any entity without an id (0xFFFF) matched them
    // and callers dereferenced a null actor (client crash at RVA 0x39A2FD, aim-target code). An id-0xFFFF guard alone
    // didn't stop it, so: return "no player" whenever the found slot's actor doesn't resolve (callers handle null).
    if (auto ao = find("40 53 48 83 EC 20 48 8B D9 85 D2 0F 84 ? ? ? ? 44 0F B7 41 64 B8 FF FF 00 00 66 41 3B C0"))
        g_actor_of = (actor_of_t)*ao;
    if (auto lk = find("80 3D ? ? ? ? 00 4C 8B D2 4C 8B C9 74 4D 48 8B 02 48 85 C0 0F 84"); lk && g_actor_of) {
        if (MH_CreateHook((LPVOID)*lk, (LPVOID)&lookup_hook, (LPVOID*)&g_lookup_orig) == MH_OK && MH_EnableHook((LPVOID)*lk) == MH_OK)
            LOG_INFO("engine: player lookup guard installed");
    } else LOG_ERROR("engine: player lookup pattern not found");
    auto np = find("40 55 41 56 41 57 48 83 EC 30 45 33 F6 0F 29 74 24 20 F3 0F 10 35 ? ? ? ? 8B EA 4C 8B F9 45 85 C9");
    if (np && MH_CreateHook((LPVOID)*np, (LPVOID)&noplayer_hook, (LPVOID*)&g_noplayer_orig) == MH_OK &&
        MH_EnableHook((LPVOID)*np) == MH_OK)
        LOG_INFO("engine: no-player guard installed");
    else LOG_ERROR("engine: no-player guard pattern not found");
    AddVectoredExceptionHandler(0, av_veh);  // diagnostics only, see av_veh
    auto ac = find("40 53 56 57 48 83 EC 20 48 8B B9 88 00 00 00 48 8B F1 48 85 FF 0F 84 ? ? ? ? 48 81 C1 80 01");
    if (ac && MH_CreateHook((LPVOID)*ac, (LPVOID)&ammo_count_hook, (LPVOID*)&g_ammo_count_orig) == MH_OK &&
        MH_EnableHook((LPVOID)*ac) == MH_OK)
        LOG_INFO("engine: ammo count guard installed");
    else LOG_ERROR("engine: ammo count guard pattern not found");
    auto dp = find("C7 81 E0 09 00 00 00 00 00 00 48 8B 89 D8 08 00 00 48 8B 01 48 FF A0 A0 00 00 00"),
         dp2 = find("C7 81 E0 09 00 00 00 00 00 00 48 8B 89 D8 08 00 00 48 8B 01 48 FF A0 C8 00 00 00");
    if (!dp || !dp2 || MH_CreateHook((LPVOID)*dp, (LPVOID)&drop_path_hook<0>, (LPVOID*)&g_drop_path_orig[0]) != MH_OK || MH_EnableHook((LPVOID)*dp) != MH_OK ||
        MH_CreateHook((LPVOID)*dp2, (LPVOID)&drop_path_hook<1>, (LPVOID*)&g_drop_path_orig[1]) != MH_OK || MH_EnableHook((LPVOID)*dp2) != MH_OK)
        LOG_ERROR("engine: path guard failed");
    auto rc = find("40 53 48 83 EC 30 8B 05 ? ? ? ? 48 8B D9 39 81 04 02 00 00 76 48 E8");
    if (rc && MH_CreateHook((LPVOID)*rc, (LPVOID)&remove_cb_hook, (LPVOID*)&g_remove_cb_orig) == MH_OK &&
        MH_EnableHook((LPVOID)*rc) == MH_OK)
        LOG_INFO("engine: removal timer guard installed");
    else LOG_ERROR("engine: removal timer guard pattern not found");
    auto tr = find("40 57 48 81 EC A0 00 00 00 83 B9 44 08 00 00 00 48 8B F9 0F 84 ? ? ? ? 48 8B 81 D0 04 00 00");
    if (tr && MH_CreateHook((LPVOID)*tr, (LPVOID)&track_hook, (LPVOID*)&g_track_orig) == MH_OK &&
        MH_EnableHook((LPVOID)*tr) == MH_OK)
        LOG_INFO("engine: player-tracker guard installed");
    else LOG_ERROR("engine: player-tracker guard pattern not found");
    auto bp = find("40 53 57 41 56 48 83 EC 20 33 DB 89 5C 24 48 48 85 C9 74 06 48 8B 79 58 EB 02 33 FF 85 D2");
    if (bp && MH_CreateHook((LPVOID)*bp, (LPVOID)&block_player_hook, (LPVOID*)&g_block_player_orig) == MH_OK &&
        MH_EnableHook((LPVOID)*bp) == MH_OK)
        LOG_INFO("engine: script-block player fallback installed");
    else LOG_ERROR("engine: script-block player pattern not found");
    auto ab = find("40 55 41 54 41 55 48 83 EC 40 0F B7 81 12 01 00 00 33 ED 48 89 51 10 4C 8B E9 4D 8B A0 70 0B 00 00");
    if (ab && MH_CreateHook((LPVOID)*ab, (LPVOID)&ammo_bind_hook, (LPVOID*)&g_ammo_bind_orig) == MH_OK &&
        MH_EnableHook((LPVOID)*ab) == MH_OK)
        LOG_INFO("engine: ammo HUD guard installed");
    else LOG_ERROR("engine: ammo HUD guard pattern not found");
    if (auto la = find("40 53 48 83 EC 20 48 8B D9 E8 ? ? ? ? 81 63 68 FF FF FD FF 81 4B 68 00 00 05 00"))
        g_link_actor = (link_actor_t)*la;
    LOG_INFO(std::string("engine: link_actor ") + (g_link_actor ? "found" : "NOT FOUND"));
    auto aim = find("40 55 57 48 8D AC 24 A8 FC FF FF 48 81 EC 58 04 00 00 48 8B F9 48 8B 0D ? ? ? ? 48 8B 01 FF 90 D8 01 00 00");
    if (!aim || MH_CreateHook((LPVOID)*aim, (LPVOID)&aim_hook, (LPVOID*)&g_aim_orig) != MH_OK || MH_EnableHook((LPVOID)*aim) != MH_OK)
        LOG_ERROR("engine: aim hook failed");
    return true;
}

bool engine_set_bind_port(uint16_t port) {
    auto at = find("44 89 4C 24 20 53 57 48 83 EC 58 48 8B F9 B9 E0 2A 00 00 FF 15");
    if (!at || MH_CreateHook((LPVOID)*at, (LPVOID)&host_create_hook, (LPVOID*)&g_host_create_orig) != MH_OK ||
        MH_EnableHook((LPVOID)*at) != MH_OK) {
        LOG_ERROR("engine: enet_host_create hook failed");
        return false;
    }
    g_bind_port = port;
    if (port) LOG_INFO("engine: ENet bind port -> " + std::to_string(port));
    return true;
}

// Diagnostics: count net frames (RVA 0x6BB150, called by the main loop with &net_core).
static std::atomic<uint64_t> g_netframes{0};
using netframe_t = void(__fastcall*)(void*);
static netframe_t g_netframe_orig = nullptr;
// "fps_limit" in the ini, 0 = none. The game's own r_vsync does nothing in a window: two copies on one PC kept its graphics card at 99 %.
static uint32_t g_fps_limit = 0;
void engine_set_fps_limit(uint32_t fps) { g_fps_limit = fps; }
static void frame_limit() {
    static std::chrono::steady_clock::time_point next;
    const auto now = std::chrono::steady_clock::now();
    if (next > now) std::this_thread::sleep_until(next);
    next = (std::max)(next, now) + std::chrono::microseconds(1000000 / g_fps_limit);
}
// The engine counts 200 ms of a frame at most (RVA 0x694590), so in a longer one our game clock falls behind the other game's: by how much, all in all
static uint32_t g_clock_lost = 0;
static void __fastcall netframe_hook(void* nc) {
    ++g_netframes;
    if (g_fps_limit) frame_limit();
    static std::chrono::steady_clock::time_point then;
    static uint32_t clock = 0;
    const auto now = std::chrono::steady_clock::now();
    const int ran = (int)(game_clock() - std::exchange(clock, game_clock()));
    const int late = (int)std::chrono::duration_cast<std::chrono::milliseconds>(now - std::exchange(then, now)).count() - ran;
    if (ran && abs(late) > 50) g_clock_lost += late;  // 0: a pause, for both. The frame may have been long before we got here, then the next one takes some of it back
    // While a level loads the engine looks at the net (RVA 0x6B5D00), at "press any key" the host's does not: the partner heard nothing any more, and after some minutes they were out.
    if (loader_state() == 2 && *(uintptr_t*)nc > 1 && g_mp_flag && !*g_mp_flag) ((void(__fastcall*)(void*))((uint8_t*)GetModuleHandleA(nullptr) + 0x6B5D00))(nc);
    // Network events (spawns) run 66 ms of game time after they were queued: net_core+0x108 { u16 seq; u32 time (+8);
    // void* data (+0x10) } x u16 count (+0x112), RVA 0x6B2490. A held game's clock stands still, so make them due now.
    for (int i = 0; g_held && g_net_time && i < *(uint16_t*)((uint8_t*)nc + 0x112); ++i) {
        uint32_t& t = *(uint32_t*)(*(uint8_t**)((uint8_t*)nc + 0x108) + i * 24 + 8);
        t = (std::min)(t, *g_net_time);
    }
    g_netframe_orig(nc);
}
// Diagnostics: log ENet events from enet_host_service (RVA 0x9410E0, called by RVA 0x6B5D00).
// ENetEvent { u32 type; ENetPeer* peer; u8 channel; u32 data; ENetPacket* packet; }
// ENetPacket { size_t refCount; u32 flags; u8* data; size_t dataLength; ... }
using service_t = int(__fastcall*)(void*, uint8_t*, uint32_t);
static service_t g_service_orig = nullptr;
static std::atomic<int> g_events_logged{0};
static std::atomic<uint64_t> g_service_calls{0};
// Client: the host's ENet disconnect (event type 2). The client keeps players=2 and its body after that (its level
// runs on alone), so this is the only sign that the host left. The process restarts afterwards, so never reset.
// Diagnostics: enet_peer_send(peer, channel, packet) (RVA 0x93DB60, resolved from its call in RVA 0x6B1D60).
using peer_send_t = int(__fastcall*)(void*, uint8_t, uint8_t*);
static peer_send_t g_peer_send_orig = nullptr;
static std::atomic<int> g_sends_logged{0};
static std::atomic<uint64_t> g_sends{0};

// Our own message channel on the engine's ENet connection (hybrid netcode, FINDINGS 1.4). The engine queues
// every received packet without looking at the channel (RVA 0x6B5D00), so our packets go on
// channel 0 with a magic prefix and service_hook removes them before the engine sees them.
// Packet = kMsgMagic (4 bytes) + u8 type + payload. Reliable. Peers = the ones the engine itself sends to.
// shortcut: no message before the engine's first send to a peer; fine, the engine sends every net frame.
static const uint8_t kMsgMagic[4] = {0xFE, 'M', 'C', '1'};
struct ActKey { uint16_t owner, count, index, pad; uint32_t cls; };  // a script block; cls = vtable RVA
enum : uint8_t { MSG_PING = 1, MSG_PONG = 2, MSG_ACT = 3, MSG_LEVEL = 4, MSG_STATE = 5, MSG_DIED = 6, MSG_REPLAY = 7, MSG_BYE = 8, MSG_KEY = 9, MSG_GUNS = 10,
                 MSG_OWN = 11, MSG_LINK = 12, MSG_WAIT = 13, MSG_GIVE = 14, MSG_SHOT = 15, MSG_MOTION = 16, MSG_POSE = 17, MSG_FALL = 18, MSG_ROUNDS = 19,
                 MSG_RIDE = 20, MSG_DIE = 21, MSG_BURN = 22, MSG_PUT = 23, MSG_TAKE = 24, MSG_RAIL = 25, MSG_HANDS = 26, MSG_LOOT = 27, MSG_CLIMB = 28, MSG_STILL = 29, MSG_DOWN = 30, MSG_NAME = 31, MSG_CHAT = 32, MSG_NEXT = 33,
                 MSG_FROM = 34,  // the host passes on what a guest told: u8 its slot, u8 the type, then that message
                 MSG_KIT = 35 };
// A guest is connected to the host only. What it tells about its own body and what it does goes on to the other guests: this at once, a key when the host
// has said what it does (key_run_remote), and what falls as the host's own (falls_update).
static bool goes_on(uint8_t type) {
    for (uint8_t t : {MSG_ACT, MSG_GUNS, MSG_SHOT, MSG_ROUNDS, MSG_RIDE, MSG_BURN, MSG_PUT, MSG_TAKE, MSG_HANDS, MSG_CLIMB, MSG_NAME, MSG_CHAT}) if (t == type) return true;
    return false;
}
#pragma pack(push, 1)
struct Give { uint16_t what, times; uint8_t flag; uint64_t item; };  // MSG_GIVE, see give_hook; 0 times: a gun is sold
struct Shot { uint16_t gun, left; float at[3], dir[3], spread; };  // MSG_SHOT, see bullet_hook; at, dir: in the axes of what the gun stands on (gun_base); left = rounds
struct Motion { uint16_t who; uint32_t name; float at; };  // MSG_MOTION, see motions_update
struct Ride { uint16_t on, sits; float at[5]; };  // MSG_RIDE, see ride_tell; on = 0xFFFF: nothing; sits: hangs on it; at[3], at[4]: a mounted gun's height and side
struct Put { uint16_t what, on; float at[16]; };  // MSG_PUT, and the name of a bone, see put_tell; on = 0xFFFF: nothing
struct Take { uint16_t what; uint8_t by, flag, both; };  // MSG_TAKE, see take_hook and take_command. both: 1 a copy for the other player, 2 it melts into what each has
struct Rail { uint16_t who, motion, part; float at, speed; };  // MSG_RAIL: the sender's game clock (u32), then these; see rails_update. part + 0x8000: speed is the person in step with it
struct Hands { uint32_t clock; uint16_t on; float neck[3]; int16_t view[4]; struct { int16_t hand[3], elbow[3], turn[4]; int8_t finger[15][3]; } arm[2]; };  // MSG_HANDS, see hands_tell
#pragma pack(pop)
constexpr uint32_t kAll = ~0u;
struct Out { std::vector<uint8_t> m; uint32_t to; };  // to: a bit for each slot
static std::vector<Out> g_msg_out;                   // queued by engine_msg_send, sent from peer_send_hook
static void* g_msg_peers[kSlots] = {};               // only touched on the net thread (send/service hooks)
static std::atomic<uint64_t> g_msg_tx{0}, g_msg_rx{0};
static std::atomic<uint64_t> g_engine_send_ms{0};  // last engine enet_peer_send (GetTickCount64)
struct ActLogged { uint32_t at, keep_ms; uint8_t body[13]; uint16_t moved; uint32_t to; };  // at = game clock; the creature it moves or 0xFFFF; for whom
static std::vector<ActLogged> g_act_log;             // host: each script block's last action in this level (g_msg_mtx)
static std::atomic<bool> g_own_resend{false};         // host: tell a joining client which scripts belong to whom
static std::vector<std::pair<uint16_t, uint16_t>> g_rounds_in;  // MSG_ROUNDS {thing, how many} received, not applied yet (g_msg_mtx)
static uint32_t game_clock() { return *(uint32_t*)((uint8_t*)GetModuleHandleA(nullptr) + 0xFC1124); }  // ms, stands still in a pause
static std::atomic<uint32_t> g_clock_ahead{0};  // client: the host's game clock minus ours, from its last ping

static std::vector<std::string> g_act_pending;       // client: received "@act ..." commands not run yet (g_msg_mtx)
static std::vector<std::vector<uint8_t>> g_guns_in;  // MSG_GUNS received, not applied yet (g_msg_mtx)
static std::vector<std::vector<uint8_t>> g_kits_in;  // MSG_KIT, the same, see kits_make
static std::vector<Motion> g_motions_in;             // MSG_MOTION, the same
struct Lag { Rail told; uint32_t clock; float left; bool fresh; };
static std::unordered_map<uint32_t, Lag> g_rails;    // MSG_RAIL, the last about each motion (g_msg_mtx)
static const int kNoLead = -0x40000000;
static int g_rail_lead = kNoLead;                    // the sender's clock minus ours, more by the messages that were quick (g_msg_mtx)
static std::vector<std::vector<uint8_t>> g_poses_in; // MSG_POSE, the same
static uint32_t g_own_resend_to = 0;                 // host: to whom
static std::vector<std::pair<int, std::vector<uint8_t>>> g_falls_in;  // MSG_FALL, the same, with the player whose game it comes from
static std::vector<std::pair<uint16_t, std::string>> g_dies_in;  // MSG_DIE {creature, its death motion}, the same
static std::vector<std::pair<Put, std::string>> g_puts_in;  // MSG_PUT, the same
struct Other {                                       // another player, by slot
    Ride ride = {0xFFFF};                            // the last MSG_RIDE and when it came (g_msg_mtx)
    uint64_t ride_ms = 0;
    std::vector<Hands> hands;                        // MSG_HANDS, not looked at yet (g_msg_mtx)
    std::string name;                                // MSG_NAME, with every ping (g_msg_mtx)
    std::atomic<uint32_t> hands_off{0};              // the short one, with nothing but the clock: from then on the hands do nothing any more
    std::atomic<uint16_t> climb_on{0xFFFF};          // MSG_CLIMB: the ladder this one is on, 10 times a second
    std::atomic<uint64_t> climb_at{0};
};
static Other g_others[kSlots];
static std::vector<ChatLine> g_chat;                 // for the UI (g_msg_mtx)
static bool in_the_air(int side) { return g_steps[side].falls || GetTickCount64() - g_others[side].climb_at < 400; }  // falls, or hangs on a ladder
static std::atomic<uint64_t> g_helped_at{0};         // host: when MSG_DOWN came, sent as long as a guest helps somebody up
static std::vector<Mine> g_loot_in;                  // MSG_LOOT, the same
static std::vector<uint8_t> g_stills_in;             // MSG_STILL or from the .kit, the same
static bool g_stills_anew = false;
// ENet allocator callbacks the engine's ENet uses (enet_malloc/enet_free, set at RVA 0xFE6D20/0xFE6D28).
// shortcut: fixed RVAs of this exe build, like g_level; upgrade to a pattern if another build must work.
using enet_malloc_t = void*(__cdecl*)(size_t);
using enet_free_t = void(__cdecl*)(void*);
static enet_malloc_t enet_malloc_fn() { return *(enet_malloc_t*)((uint8_t*)GetModuleHandleA(nullptr) + 0xFE6D20); }
static enet_free_t enet_free_fn() { return *(enet_free_t*)((uint8_t*)GetModuleHandleA(nullptr) + 0xFE6D28); }

// enet_packet_destroy, as the engine does it after copying a packet (RVA 0x6B5D00):
// ENetPacket { size_t refCount; u32 flags; u8* data; size_t dataLength; void(*freeCallback)(ENetPacket*); void* userData; }
static void msg_packet_destroy(uint8_t* pkt) {
    if (auto cb = *(void(__cdecl**)(uint8_t*))(pkt + 32)) cb(pkt);
    if (!(*(uint32_t*)(pkt + 8) & 4)) enet_free_fn()(*(void**)(pkt + 16));  // 4 = ENET_PACKET_FLAG_NO_ALLOCATE
    enet_free_fn()(pkt);
}

static void guns_received(std::vector<std::vector<uint8_t>>& out) { std::lock_guard<std::mutex> lk(g_msg_mtx); out.swap(g_guns_in); }
static void kits_received(std::vector<std::vector<uint8_t>>& out) { std::lock_guard<std::mutex> lk(g_msg_mtx); out.swap(g_kits_in); }

static bool msg_lasting(const std::vector<uint8_t>& m) {  // sent reliably. The others come again and again
    const uint8_t t = m[4] == MSG_FROM ? m[6] : m[4];
    return !(t == MSG_SHOT || (t >= MSG_MOTION && t <= MSG_FALL) || t == MSG_RIDE || t == MSG_RAIL || t == MSG_HANDS || t == MSG_CLIMB || t == MSG_DOWN);
}
// enet_packet_create + enet_peer_send on channel 0. Reliable (flag 1): ENet sends reliable data first and then drops every
// unreliable packet of the same channel that was queued before it. So ours go before the engine's world update (peer_send_hook);
// after it, each of them cost one, and a 60 Hz stream froze the client's world.
static bool msg_send_raw(void* peer, const std::vector<uint8_t>& m) {
    auto* pkt = (uint8_t*)enet_malloc_fn()(48);
    if (!pkt) return false;
    memset(pkt, 0, 48);
    auto* data = (uint8_t*)enet_malloc_fn()(m.size());
    if (!data) { enet_free_fn()(pkt); return false; }
    memcpy(data, m.data(), m.size());
    *(uint32_t*)(pkt + 8) = msg_lasting(m) ? 1 : 2;
    *(uint8_t**)(pkt + 16) = data;
    *(size_t*)(pkt + 24) = m.size();
    if (g_peer_send_orig(peer, 0, pkt) < 0) { msg_packet_destroy(pkt); return false; }  // refCount 0: still ours
    ++g_msg_tx;
    return true;
}

// ENetPeer { ENetListNode dispatchList; ENetHost* host; ... }: a peer of an ENet host that was destroyed (local
// "disconnect") must not be used. net_core+0 = the current ENetHost*.
static bool msg_peer_live(void* p) {
    void* host = g_players ? *(void**)((uint8_t*)g_players - 0x18) : nullptr;
    return p && host && (uintptr_t)host != 1 && *(void**)((uint8_t*)p + 16) == host;
}
static void msg_send_to(std::vector<uint8_t> m, uint32_t to) {
    for (void*& p : g_msg_peers) {
        if (p && !msg_peer_live(p)) { LOG_INFO("coopmsg: dropping a peer of an old ENet host"); p = nullptr; }
        if (!p) continue;
        std::unique_lock<std::mutex> lk(g_msg_mtx);
        const int slot = guest_slot(p);
        if (to != kAll && (slot < 0 || !(to >> slot & 1))) continue;
        const uint8_t own = m[4] == MSG_STATE ? m[5] : 0;
        if (m[4] == MSG_STATE && !g_hold_off) for (const Guest& g : g_guests) if (g.peer && g.peer != p) m[5] = slower(m[5], g.state);  // a guest waits for the other guests too, as long as the host does
        lk.unlock();
        msg_send_raw(p, m);
        if (m[4] == MSG_STATE) m[5] = own;
    }
}
static void msg_forget_peers() {
    for (void*& p : g_msg_peers) p = nullptr;
    lan_ping_to(0), g_ping_ms = -1;
}
static bool msg_peer_known(void* peer) { return std::find(std::begin(g_msg_peers), std::end(g_msg_peers), peer) != std::end(g_msg_peers); }
static uint64_t g_next_ping = 0;

static std::vector<uint8_t> msg_make(uint8_t type, const void* data, size_t len) {
    std::vector<uint8_t> m(kMsgMagic, kMsgMagic + 4);
    m.push_back(type);
    m.insert(m.end(), (const uint8_t*)data, (const uint8_t*)data + len);
    return m;
}

// Lobby and LAN list offer only games that fit together, a typed address leads to any. Builds before protocol 6 don't tell theirs.
static void other_version(uint32_t to) {
    static uint64_t said = 0;
    if (said && GetTickCount64() - said < 10000) return;
    said = GetTickCount64();
    LOG_WARN("coopmsg ping of another version of the mod");
    coop_notice(tr("The other player has another version of the mod. Both need the same one.", "У другого игрока другая версия мода. Нужна одна и та же."));
    if (engine_hosting()) engine_msg_send(MSG_BYE, "", 0, to);
    else coop_run("@leave");
}
static bool act_goes_on(const uint8_t* act);
static void msg_handle(int from, uint8_t type, const uint8_t* body, size_t n) {  // from: the slot of the player who sent it
    ++g_msg_rx;
    static int logged = 0;
    const uint32_t back = from > 0 ? 1u << from : kAll;
    Other& other = g_others[from];
    if (from > 0 && g_guests_here > 1 && engine_hosting() && goes_on(type)) {
        std::vector<uint8_t> on = {(uint8_t)from, type};
        if (type != MSG_ACT) on.insert(on.end(), body, body + n);
        else for (size_t i = 0; i + 13 <= n; i += 13)  // not what it looks at or asks the host to do
            if (act_goes_on(body + i)) on.insert(on.end(), body + i, body + i + 13);
        if (on.size() > 2) engine_msg_send(MSG_FROM, on.data(), on.size(), ~back);
    }
    if (type == MSG_FROM) {
        if (!engine_hosting() && n >= 2 && body[0] > 0 && body[0] < kSlots && body[0] != local_slot() && (goes_on(body[1]) || body[1] == MSG_KEY)) msg_handle(body[0], body[1], body + 2, n - 2);
    } else if (type == MSG_PING && n >= 4) {
        if (n < 12 || *(const uint32_t*)(body + 8) != kCoopProtocol) return other_version(back);
        uint32_t seq = *(const uint32_t*)body;
        if (logged++ < 20) LOG_INFO("coopmsg ping seq=" + std::to_string(seq) + " -> pong");
        msg_send_to(msg_make(MSG_PONG, &seq, 4), back);  // at once, not with the engine's next send
        if (local_slot() > 0) g_clock_ahead = *(const uint32_t*)(body + 4) - game_clock();
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        g_guests[from].ping = n >= 16 ? *(const int*)(body + 12) : -1;
    } else if (type == MSG_PONG && n >= 4) {
        g_ping_ms = (int)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_ping_at.load()).count();
        if (logged++ < 20) LOG_INFO("coopmsg pong seq=" + std::to_string(*(const uint32_t*)body) + " after " + std::to_string(g_ping_ms) + " ms");
    } else if (type == MSG_NAME) {
        const std::string name((const char*)body, n);
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        if (lan_name_ok(name)) other.name = name;
    } else if (type == MSG_NEXT && local_slot() >= 1) {
        const std::string level((const char*)body, n);
        if (level.rfind("2033\\", 0) == 0 && ui_level_known(level.substr(5))) engine_exec("@ahead " + level);
    } else if (type == MSG_CHAT) {
        const std::string line((const char*)body, n);
        LOG_INFO("chat: a line of " + std::to_string(n) + " bytes from player " + std::to_string(from + 1));  // not what it says: players send their logs around
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        if (n && lan_text_ok(line, kChatBytes) && g_chat.size() < 32) g_chat.push_back({false, line, from, other.name});
    } else if (type == MSG_BYE && !engine_hosting()) {
        if (ui_end_video().empty()) coop_notice(tr("The host ended the session.", "Хост завершил сессию."));  // else the story is over for both
        coop_run("@leave");
    } else if (type == MSG_DOWN) {
        if (engine_hosting()) g_helped_at = GetTickCount64();
        else if (n == sizeof(Down)) g_down = *(const Down*)body, g_rules_told = true;
    } else if (type == MSG_WAIT && !engine_hosting()) {  // {which, 1 = to the very spot, to whom}
        if (n > 2 && body[0] == NOTICE_BROUGHT) engine_exec((body[1] ? "@come spot " : "@come ") + std::to_string(body[2]));
        else coop_notice(notice_text(n && body[0] < kNoticeCount ? body[0] : 0));
    } else if (type == MSG_DIED && !engine_hosting()) {  // from the host: who died, 1 + the slot; 0 nobody, its player goes back
        if (n >= 1) g_host_reloads = GetTickCount64(), coop_notice(body[0] ? died_text(body[0] == 1 + local_slot()) : tr("The host goes back to the last checkpoint.", "Хост возвращается к последней контрольной точке."));
    } else if (type == MSG_DIED) {  // from the client
        LOG_INFO("coopmsg partner died");
        if (from > 0) g_partner_died[from] = n >= 2 ? 0x10000 | *(const uint16_t*)body : 1;
    } else if (type == MSG_STATE && n >= 1 && engine_hosting()) {
        bool anew;
        {
            std::lock_guard<std::mutex> lk(g_msg_mtx);
            Guest& g = g_guests[from];
            const Guest was = g;
            g.state = body[0], g.camera = n >= 2 ? body[1] >> 1 : 0, g.chokes = n >= 2 && body[1] & 1;
            if (g.state != was.state) LOG_INFO("coopmsg partner state " + std::to_string(g.state) + " of slot " + std::to_string(from));
            anew = g.state != was.state || g.chokes != was.chokes;
        }
        if (anew) guests_count();
    } else if (type == MSG_STATE && n >= 1) {
        if (g_partner.exchange(body[0]) != body[0]) LOG_INFO("coopmsg partner state " + std::to_string(body[0]));
        g_players_told = n >= 4 ? body[2] : 2, g_places_told = n >= 4 ? body[3] : 2;
    } else if (type == MSG_LEVEL) {  // host: its new level is up and hosted
        LOG_INFO(std::string("coopmsg level ready") + (g_level_follow ? "" : " (not following)"));
        g_level_told = GetTickCount64();
        if (g_level_follow) g_level_ready = true;
    } else if (type == MSG_MOTION && n % sizeof(Motion) == 0) {
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        g_motions_in.assign((const Motion*)body, (const Motion*)(body + n));
    } else if (type == MSG_POSE) {
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        if (g_poses_in.size() < 64) g_poses_in.emplace_back(body, body + n);
    } else if (type == MSG_FALL) {
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        if (g_falls_in.size() < 64 * kSlots) g_falls_in.push_back({from, {body, body + n}});
    } else if (type == MSG_DIE && n >= 2 && n < 100 && local_slot() > 0) {
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        if (g_dies_in.size() < 64) g_dies_in.emplace_back(*(const uint16_t*)body, std::string((const char*)body + 2, n - 2));
    } else if (type == MSG_PUT && n >= sizeof(Put) && n < sizeof(Put) + 100) {
        Put p;
        memcpy(&p, body, sizeof(p));
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        if (g_puts_in.size() < 64) g_puts_in.emplace_back(p, std::string((const char*)body + sizeof(p), n - sizeof(p)));
    } else if (type == MSG_RAIL && n >= 4) {
        const uint32_t clock = *(const uint32_t*)body;
        const int lead = (int)(clock - game_clock());
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        g_rail_lead = lead > g_rail_lead || lead < g_rail_lead - 500 ? lead : g_rail_lead + (lead - g_rail_lead) / 8;  // a long frame holds up a clock
        for (const uint8_t* p = body + 4; p + sizeof(Rail) <= body + n; p += sizeof(Rail)) {
            const Rail& r = *(const Rail*)p;
            g_rails[r.who | r.part << 16] = {r, clock, 0, true};
        }
    } else if (type == MSG_RIDE && n >= sizeof(Ride)) {
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        memcpy(&other.ride, body, sizeof(Ride)), other.ride_ms = GetTickCount64();
    } else if (type == MSG_LOOT && !engine_hosting()) {
        std::lock_guard<std::mutex> lk(g_msg_mtx);  // kept while our level still loads
        for (auto* m = (const Mine*)body; n >= sizeof(Mine); n -= sizeof(Mine), ++m)
            if (m->what == 0xFFFF) g_loot_in.clear();
            else if (g_loot_in.size() < 0x10000) g_loot_in.push_back(*m);
    } else if (type == MSG_KIT && !engine_hosting()) {
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        if (g_kits_in.size() < 64) g_kits_in.emplace_back(body, body + n);
    } else if (type == MSG_STILL && !engine_hosting()) {
        stills_begin({body, body + n});
    } else if (type == MSG_CLIMB && n >= 2) {
        other.climb_on = *(const uint16_t*)body, other.climb_at = GetTickCount64();
    } else if (type == MSG_HANDS && n == 4) {
        other.hands_off = *(const uint32_t*)body;
    } else if (type == MSG_HANDS && n >= sizeof(Hands)) {
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        Hands h;
        memcpy(&h, body, sizeof(h));
        if (other.hands.size() < 64 && std::isfinite(h.neck[0] + h.neck[1] + h.neck[2])) other.hands.push_back(h);
    } else if (type == MSG_ROUNDS && n >= 4) {
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        for (; n >= 4 && g_rounds_in.size() < 4096; n -= 4, body += 4) g_rounds_in.emplace_back(*(const uint16_t*)body, *(const uint16_t*)(body + 2));
    } else if (type == MSG_GUNS && n % 11 == 5) {
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        if (g_guns_in.size() < 64) g_guns_in.emplace_back(body, body + n);
    } else if ((type == MSG_ACT || type == MSG_KEY || type == MSG_OWN || type == MSG_LINK) && g_level_follow) {
        // following a level change: these belong to the host's new level; the rejoin replays them
    } else if ((type == MSG_KEY && n >= 14) || ((type == MSG_OWN || type == MSG_LINK) && n >= 12)) {
        // {ActKey; u8 action; u8 1 = pressed, 2 = released}, {ActKey, index = the owner}, {ActKey, pad = an offset in the block}
        char b[80];
        const unsigned owner = *(const uint16_t*)body, count = *(const uint16_t*)(body + 2), index = *(const uint16_t*)(body + 4),
                       pad = *(const uint16_t*)(body + 6), cls = *(const uint32_t*)(body + 8);
        if (type == MSG_KEY) snprintf(b, sizeof(b), "@key_press %X %u %u %X %X %u %d", owner, count, index, cls, body[12], body[13], from);
        else if (type == MSG_OWN) snprintf(b, sizeof(b), "@own %X %u %X %d", owner, count, cls, (int16_t)index);
        else snprintf(b, sizeof(b), "@link %X %u %u %X %X %d", owner, count, index, cls, pad, from);
        if (engine_hosting()) { engine_exec(b); return; }
        std::lock_guard<std::mutex> lk(g_msg_mtx);  // in order with the actions that follow it
        if (g_act_pending.size() < 4096) g_act_pending.push_back(b);
    } else if (type == MSG_SHOT && n >= sizeof(Shot)) {
        char b[96];
        auto* q = (const uint8_t*)body;
        snprintf(b, sizeof(b), "@shot %X %X ", *(const uint16_t*)q, *(const uint16_t*)(q + 2));
        std::string c = b;
        for (size_t i = 4; i < sizeof(Shot); i += 4) { snprintf(b, sizeof(b), "%08X ", *(const uint32_t*)(q + i)); c += b; }
        c += std::to_string(from);
        if (engine_hosting()) { engine_exec(c); return; }
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        if (g_act_pending.size() < 256) g_act_pending.push_back(c);  // more: we are loading
    } else if (type == MSG_BURN && n >= 2) {
        char b[16];
        snprintf(b, sizeof(b), "@burn %X", *(const uint16_t*)body);
        if (engine_hosting()) { engine_exec(b); return; }
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        if (g_act_pending.size() < 4096) g_act_pending.push_back(b);
    } else if (type == MSG_GIVE && n >= sizeof(Give) && engine_hosting()) {
        const Give* g = (const Give*)body;
        char b[64];
        snprintf(b, sizeof(b), "@give %X %u %u %llX %d", g->what, g->times, g->flag, (unsigned long long)g->item, from);
        engine_exec(b);
    } else if (type == MSG_TAKE && n >= sizeof(Take)) {
        const Take* t = (const Take*)body;
        char b[64];
        snprintf(b, sizeof(b), "@take %X %u %u %u %d", t->what, t->by, t->flag, t->both, from);
        engine_exec(b);
    } else if (type == MSG_ACT || type == MSG_REPLAY) {  // {u8 slot code; ActKey} each, in a replay + u32 age in ms; only the host sends these
        // They arrive while our level still loads: engine_tick runs them once we are in session.
        const bool host = engine_hosting();  // the partner has only its own body's scripts to report, see act_tell
        if (host && type != MSG_ACT) return;
        std::vector<std::string> told;
        std::unique_lock<std::mutex> lk(g_msg_mtx);
        const size_t each = type == MSG_ACT ? 13 : 17;
        if (type == MSG_REPLAY) {
            LOG_INFO("coopmsg replay of " + std::to_string(n / each) + " actions, " + std::to_string(g_act_pending.size()) + " older ones dropped");
            g_act_pending.clear();
        }
        for (; n >= each; n -= each, body += each) {
            char b[80];
            snprintf(b, sizeof(b), "@act %u %X %u %u %X %u", body[0], *(const uint16_t*)(body + 1), *(const uint16_t*)(body + 3),
                     *(const uint16_t*)(body + 5), *(const uint32_t*)(body + 9), type == MSG_REPLAY ? *(const uint32_t*)(body + 13) : 0);
            const uint16_t on = *(const uint16_t*)(body + 7);
            if (on) snprintf(b + strlen(b), sizeof(b) - strlen(b), " 0 %X %d", on, from);
            if (host && on) told.push_back(b);
            else if (!host && g_act_pending.size() < 4096) g_act_pending.push_back(b);
        }
        lk.unlock();
        for (auto& b : told) engine_exec(b);
    } else if (logged++ < 20) {
        LOG_INFO("coopmsg unknown type=" + std::to_string(type) + " len=" + std::to_string(n));
    }
}

// Called where the engine sends or receives: its lock at net_core+0x188 is taken there. Sends queued messages, plus a ping every 5 s.
static void msg_flush() {
    // Nobody to send to
    if (std::none_of(std::begin(g_msg_peers), std::end(g_msg_peers), msg_peer_live)) {
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        if (!g_partner_here) g_msg_out.clear();
        return;
    }
    std::vector<Out> out, later;
    {
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        uint32_t waiting = 0;  // guests to whom the engine has sent nothing yet: their world comes first, then all that has gathered here
        for (int s = 1; s < kSlots; ++s) if (g_guests[s].peer && !msg_peer_known(g_guests[s].peer)) waiting |= 1u << s;
        for (const Out& o : g_msg_out) if (o.to & waiting && msg_lasting(o.m)) later.push_back({o.m, o.to & waiting});
        out = std::exchange(g_msg_out, std::move(later));
    }
    for (auto& o : out) msg_send_to(std::move(o.m), o.to);
    static uint32_t seq = 0;
    uint64_t now = GetTickCount64();
    if (now >= g_next_ping) {
        g_next_ping = now + 5000;
        g_ping_at = std::chrono::steady_clock::now();
        const uint32_t ping[] = {++seq, game_clock(), kCoopProtocol, (uint32_t)lan_ping()};
        msg_send_to(msg_make(MSG_PING, ping, sizeof(ping)), kAll);
        const std::string name = lan_player_name();
        msg_send_to(msg_make(MSG_NAME, name.data(), name.size()), kAll);
    }
}

// Host, right before the quick save for a joining client is written: that world holds what the scripts did so far, so older
// actions must not reach the client. What it lacks comes with the replay, see act_replay_ms.
static std::vector<ActKey> level_acts();
static bool cam_track_over(const ActLogged& l);
static void act_replay_make() {
    const std::vector<ActKey> lasting = level_acts();
    std::vector<ActLogged> log;
    { std::lock_guard<std::mutex> lk(g_msg_mtx); log = g_act_log; }
    log.erase(std::remove_if(log.begin(), log.end(), cam_track_over), log.end());
    const uint32_t to = joiners();
    std::lock_guard<std::mutex> lk(g_msg_mtx);
    for (Out& o : g_msg_out) if (o.m[4] == MSG_ACT || o.m[4] == MSG_REPLAY) o.to &= ~to;  // who already plays needs them
    std::erase_if(g_msg_out, [](const Out& o) { return !o.to; });
    for (int s = 1; s < kSlots; ++s) {
        if (!(to >> s & 1)) continue;
        std::vector<uint8_t> replay = msg_make(MSG_REPLAY, nullptr, 0);
        for (auto& a : log) {
            uint32_t age = game_clock() - a.at;
            if (age > a.keep_ms || !(a.to >> s & 1)) continue;
            replay.insert(replay.end(), a.body, a.body + sizeof(a.body));
            replay.insert(replay.end(), (uint8_t*)&age, (uint8_t*)&age + 4);
        }
        for (auto& k : lasting) {
            if (std::any_of(log.begin(), log.end(), [&](auto& a) { return a.body[0] == 1 && !memcmp(a.body + 1, &k, sizeof(k)); })) continue;
            const uint32_t age = 1;  // not 0, that is an action of right now
            replay.push_back(1);
            replay.insert(replay.end(), (const uint8_t*)&k, (const uint8_t*)(&k + 1));
            replay.insert(replay.end(), (const uint8_t*)&age, (const uint8_t*)&age + 4);
        }
        g_msg_out.insert(g_msg_out.begin(), Out{std::move(replay), 1u << s});
    }
    g_own_resend_to = to, g_own_resend = true;
}

bool engine_msg_send(uint8_t type, const void* data, size_t len, uint32_t to) {
    std::lock_guard<std::mutex> lk(g_msg_mtx);
    if (g_msg_out.size() > 4096) return false;  // nobody takes them: drop instead of growing
    // Actions come in bursts: put them into one.
    if (Out* last = type == MSG_ACT && !g_msg_out.empty() ? &g_msg_out.back() : nullptr; last && last->m[4] == MSG_ACT && last->to == to && last->m.size() < 1000)
        last->m.insert(last->m.end(), (const uint8_t*)data, (const uint8_t*)data + len);
    else g_msg_out.push_back({msg_make(type, data, len), to});
    return true;
}

// ENet drops a peer that has not acknowledged a packet for 5 s, at the latest 20 s (constants in RVA 0x93E8xx). A game does
// not answer while it loads a level, so give it two minutes then. Not always: a crashed partner's body should go soon.
static void peer_timeouts(uint32_t fast, uint32_t slow) {
    auto* exe = (uint8_t*)GetModuleHandleA(nullptr);
    auto *max = (uint32_t*)(exe + 0x93E949), *min = (uint32_t*)(exe + 0x93E96E);
    static const bool ok = [&] {
        DWORD old;
        return *max == 20000 && *min == 5000 && VirtualProtect(max, 0x30, PAGE_EXECUTE_READWRITE, &old);
    }();
    if (ok && *min != fast) { *min = fast; *max = slow; }
}

// Host: a game connects. Everybody gets the number they had before, known by their address, else one that nobody has had yet. -1 = all are taken.
static int guest_comes(void* peer, void** lost) {
    const uint32_t ip = *(uint32_t*)((uint8_t*)peer + 0x24);  // ENetPeer::address
    const uint16_t port = *(uint16_t*)((uint8_t*)peer + 0x28);
    const uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_msg_mtx);
    int slot = -1, best = 5;
    for (int s = 1; s < g_max_players; ++s) {
        const Guest& g = g_guests[s];
        // From the address of somebody who is here it is them again, after a crash. A household has one address for all: another port counts as somebody else as long as there is
        // room, and in a full game as long as the one who is in says something (in a pause only every 5 s)
        const int rank = g.ip == ip && (g.port == port || !g.peer) ? g.port != port : g.ip == ip && now - g.heard > 7000 ? 4 : g.peer ? 5 : g.ip ? 3 : 2;
        if (rank < best) best = rank, slot = s;
    }
    if (slot < 0) return -1;
    *lost = g_guests[slot].peer;
    g_guests[slot] = {.peer = peer, .ip = ip, .port = port, .state = LOADING, .heard = now};
    return slot;
}
// RVA 0x6B4866, host: the engine gives a new peer the first free slot. Ours says which one, see guest_comes.
static uint32_t __fastcall slot_for(void* peer) {
    int slot;
    { std::lock_guard<std::mutex> lk(g_msg_mtx); slot = guest_slot(peer); }
    if (slot < 0) for (slot = 1; slot < g_players->size && slot_state(slot);) ++slot;  // it came right before a new level: it will come again
    uint8_t* p = slot < g_players->size ? (uint8_t*)g_players->array + slot * 0x70 : nullptr;
    if (uint8_t* old = p ? entity_by_id(*(uint16_t*)(p + 0x64)) : nullptr; is_player(old)) {
        g_kit[slot] = kit_of(old);
        remove_entity(old);
    }
    if (p) *(uint32_t*)(p + 0x68) &= 0xFFF8FFFF;
    return (uint32_t)slot;
}
static bool install_slot_choice(uint8_t* exe) {
    const uint8_t was[] = {0x45, 0x8B, 0x7D, 0x08, 0x41, 0x0F, 0xB7, 0x45, 0x22, 0x41, 0xFF, 0xC7, 0x44, 0x3B, 0xF8, 0x73, 0x56, 0x4D, 0x8B, 0x06, 0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00};
    uint8_t now[] = {0x48, 0x8B, 0x4C, 0x1E, 0x08,                                // mov rcx,[rsi+rbx+8]: the peer
                     0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xD0,              // mov rax, slot_for; call rax
                     0x44, 0x8B, 0xF8, 0xEB, 0x51, 0x90, 0x90, 0x90, 0x90};       // mov r15d,eax; jmp 0x6B48CD
    static_assert(sizeof(was) == sizeof(now));
    const void* f = (void*)&slot_for;
    memcpy(now + 7, &f, 8);
    return code_patch(exe + 0x6B4866, was, now, sizeof(now));
}

static int __fastcall service_hook(void* host, uint8_t* ev, uint32_t timeout) {
    ++g_service_calls;
    if (g_partner == LOADING || !g_level_running) peer_timeouts(kLoadLimitMs, kLoadLimitMs); else peer_timeouts(10000, 20000);
    static int states[kSlots] = {};
    for (int i = 0; i < kSlots; ++i)
        if (int st = slot_state(i); st != states[i]) {
            LOG_INFO("net: slot " + std::to_string(i) + " state " + std::to_string(states[i]) + " -> " + std::to_string(st));
            states[i] = st;
        }
    // The engine stops sending to a peer it has no player slot for (host after re-hosting a level: "players 2 -> 1"),
    // and then nothing would carry our messages. Flush here too, but only while the engine's send path is idle.
    if (GetTickCount64() - g_engine_send_ms > 200) msg_flush();
    static std::array<uint8_t, 32> later{};  // an event for the next call
    if (ev && *(uint32_t*)later.data()) { memcpy(ev, later.data(), later.size()), later = {}; return 1; }
    for (;;) {
        int r = g_service_orig(host, ev, timeout);
        if (r <= 0 || !ev) return r;
        uint32_t type = *(uint32_t*)ev;
        void* peer = *(void**)(ev + 8);
        if (type == 1) {
            // 4A starts a connection with a round trip of 50 ms (ENet itself with 500), so a slower line looks congested from the
            // first packet on. The throttle fell to 0: at 120 ms the world (440 KB) took 25 s, one packet per round trip, and 31 of
            // 32 unreliable packets were thrown away. Start open and never step down.
            *(uint32_t*)((uint8_t*)peer + 0x8C) = 32;  // packetThrottle
            *(uint32_t*)((uint8_t*)peer + 0xA0) = 0;   // packetThrottleDeceleration
        }
        if (type == 1 && !engine_hosting()) {
            const uint32_t ip = *(uint32_t*)((uint8_t*)peer + 0x24);  // ENetPeer::address, 240.0.0.<n> = over Steam
            lan_ping_to((uint8_t)ip == 240 ? 0 : ip);
        }
        if (type == 1 && local_slot() == 0 && !engine_hosting()) {  // the host answers us
            g_partner = LOADING, g_partner_here = true;
            std::lock_guard<std::mutex> lk(g_msg_mtx);
            g_kits_in.clear();  // of the level before
        }
        else if (type == 1 && local_slot() == 0) {
            if (!g_level_running) {  // our next level still loads, and its start counts everybody who is in as gone
                LOG_INFO("net: not yet, our level still loads");
                ((void(__fastcall*)(void*, uint32_t))((uint8_t*)GetModuleHandleA(nullptr) + 0x93D380))(peer, kLoads);  // enet_peer_disconnect_now
                continue;
            }
            void* lost = nullptr;
            const int slot = guest_comes(peer, &lost);
            if (slot < 0) {
                LOG_INFO("net: a player too many is turned away");
                ((void(__fastcall*)(void*, uint32_t))((uint8_t*)GetModuleHandleA(nullptr) + 0x93D380))(peer, kFull);  // enet_peer_disconnect_now
                continue;
            }
            guests_count();
            LOG_INFO("net: slot " + std::to_string(slot) + (lost ? " again, its old connection has not timed out yet" : ""));
            if (lost) {  // the engine hears first that the old one is gone. What still comes from there belongs to no slot
                if (*(uint16_t*)((uint8_t*)lost + 0x28) != *(uint16_t*)((uint8_t*)peer + 0x28))  // another port: if that game still lives, it hears that its place is taken. From the same one it could end the new connection
                    ((void(__fastcall*)(void*, uint32_t))((uint8_t*)GetModuleHandleA(nullptr) + 0x93D380))(lost, kFull);  // enet_peer_disconnect_now
                memcpy(later.data(), ev, later.size());
                *(uint32_t*)ev = 2, *(void**)(ev + 8) = lost, *(uint32_t*)(ev + 20) = 0, *(void**)(ev + 24) = nullptr;
                for (void*& p : g_msg_peers) if (p == lost) p = nullptr;
                return 1;
            }
        }
        if (type == 2) {
            if (const uint32_t why = *(uint32_t*)(ev + 20); why == kFull || why == kLoads) g_refused = why == kFull ? 1 : 2;
            bool guest = false;
            {
                std::lock_guard<std::mutex> lk(g_msg_mtx);
                if (const int s = guest_slot(peer); s > 0) g_guests[s].peer = nullptr, guest = true;
                for (Guest& g : g_guests)
                    if (peer && g.was == peer && (g.was = nullptr, !g_called_back) && g_expect > 0) --g_expect;  // left while the level loads: nobody waits for them
            }
            if (guest) guests_count();
            if (guest && g_partner_here) g_expect = g_guests_here.load();  // the others don't wait for who has left
            if (!engine_hosting()) g_partner_here = false;
            if (local_slot() >= 1) {
                g_host_gone = true;
                hold(true);  // before the engine takes the event and the next frame runs, see want_hold
            }
            for (void*& p : g_msg_peers) if (p == peer) p = nullptr;
        }
        uint8_t* pkt = *(uint8_t**)(ev + 24);
        size_t len = (type == 3 && pkt) ? *(size_t*)(pkt + 24) : 0;
        uint8_t* data = len ? *(uint8_t**)(pkt + 16) : nullptr;
        int from = 0;
        if (type == 3 && engine_hosting()) { std::lock_guard<std::mutex> lk(g_msg_mtx); if (from = guest_slot(peer); from > 0) g_guests[from].heard = GetTickCount64(); }
        if (data && len >= 5 && memcmp(data, kMsgMagic, 4) == 0) {  // ours: handle, free, service again
            if (from >= 0) msg_handle(from, data[4], data + 5, len - 5);  // else it is of the level before
            msg_packet_destroy(pkt);
            continue;
        }
        if (type == 3 && g_level_follow) { msg_packet_destroy(pkt); continue; }  // host's next level: not for us
        uint8_t first = data ? *data : 0;
        // Message 5: "connect to that other guest". The engine's guests talk to each other directly, but only about their settings. Ours have the host for everything
        // (MSG_FROM), so nobody needs an open port and each connection of a guest is the host's.
        if (data && first == 5 && !engine_hosting()) { msg_packet_destroy(pkt); continue; }
        if (type == 3 && engine_hosting() && !guest_may_send(data, len, from)) {
            static int told = 0;
            if (told++ < 50) LOG_WARN("net: message " + std::to_string(first) + " (" + std::to_string(len) + " bytes) of slot " + std::to_string(from) + " dropped, no guest sends that");
            msg_packet_destroy(pkt);
            continue;
        }
        if (type != 3 || len > 4096 || g_events_logged++ < 150)
            LOG_INFO("enet event type=" + std::to_string(type) + " ch=" + std::to_string(ev[16]) +
                     " len=" + std::to_string(len) + " msg=" + std::to_string(first));
        return r;
    }
}

struct Sent { uint16_t none = 0xFFFF; uint8_t slot, size = 4; uint32_t clock; };  // looks like one more thing in a state of the world

static int __fastcall peer_send_hook(void* peer, uint8_t ch, uint8_t* pkt) {
    ++g_sends;
    if (void** place = std::find(std::begin(g_msg_peers), std::end(g_msg_peers), nullptr); !msg_peer_known(peer) && place != std::end(g_msg_peers))
        *place = peer, g_next_ping = 0;  // it needs our clock at once
    size_t len = pkt ? *(size_t*)(pkt + 24) : 0;
    uint8_t first = (len && *(uint8_t**)(pkt + 16)) ? **(uint8_t**)(pkt + 16) : 0;
    if (len > 4096 || g_sends_logged++ < 60)
        LOG_INFO("enet send ch=" + std::to_string(ch) + " len=" + std::to_string(len) + " msg=" + std::to_string(first));
    g_engine_send_ms = GetTickCount64();
    // A job sends the engine's events first (reliable) and the state of its world last. Ours follow the events they may refer to.
    const uint32_t flags = pkt ? *(uint32_t*)(pkt + 8) : 1;
    if (!(flags & 1)) msg_flush();
    // All that is reliable goes on channel 0, and the state of the world has channel 1 for itself (a connection has 4, and the receiver reads them all alike). There it doesn't wait until
    // something lost has been repeated. The engine puts what it tells others about a new player on channel 1, and its ENet (1.3.4) can jam a channel that carries both kinds: with three
    // players one guest's world stood still until the next level (FINDINGS 1.2). At the end of the state goes the clock it was made at, see read_state_hook. Older versions of the mod skip
    // that: no thing has the id FFFF.
    ch = flags & 3 ? 0 : 1;
    if (ch) {
        const Sent s = {.slot = (uint8_t)local_slot(), .clock = game_clock()};
        auto* more = len && !first && !(flags & 4) ? (uint8_t*)enet_malloc_fn()(len + sizeof(s)) : nullptr;
        if (more) {
            memcpy(more, *(void**)(pkt + 16), len), memcpy(more + len, &s, sizeof(s));
            enet_free_fn()(*(void**)(pkt + 16));
            *(uint8_t**)(pkt + 16) = more, *(size_t*)(pkt + 24) = len + sizeof(s);
        }
    }
    if (g_level_follow && local_slot() >= 1) { msg_packet_destroy(pkt); return 0; }  // our old level's state: keep it from the host
    return g_peer_send_orig(peer, ch, pkt);
}

// RVA 0x6B1990 (net, reader, place, age) reads one body from a state of the world and gives it the time "our clock - age". The engine's age is half the round trip,
// counted from when the packet came. The clock at the packet's end (peer_send_hook) gives a steadier one, see steady.h.
using read_state_t = void(__fastcall*)(void*, uint8_t**, float*, uint32_t);
static read_state_t g_read_state_orig = nullptr;
static void __fastcall read_state_hook(void* nc, uint8_t** reader, float* place, uint32_t age) {
    static struct { SteadyClock steady; uint32_t clock, at; int read; } from[4];  // by the sender's slot
    const uint8_t* r = *reader;  // +0x18 the bytes, +0x20 how many are read, +0x24 how many there are
    const int read = *(const int*)(r + 0x20), size = *(const int*)(r + 0x24);
    Sent s = {.none = 0};
    if (size >= (int)sizeof(s)) memcpy(&s, *(uint8_t* const*)(r + 0x18) + size - sizeof(s), sizeof(s));
    if (s.none == 0xFFFF && s.size == 4 && s.slot < std::size(from)) {
        auto& f = from[s.slot];
        if (s.clock != f.clock || read <= f.read) f.at = f.steady.stamp(s.clock, game_clock(), g_clock_lost);  // the first body of this packet
        f.clock = s.clock, f.read = read;
        age = game_clock() - f.at;
    }
    g_read_state_orig(nc, reader, place, age);
}

// Diagnostics: net send job (RVA 0x6B4D00, queued every net frame). Gate: time global RVA 0xFC1124 >= [net_core+0xC].
using send_job_t = void(__fastcall*)(uint8_t*);
static send_job_t g_send_job_orig = nullptr;
static std::atomic<uint64_t> g_send_jobs{0};
static std::atomic<uint32_t> g_last_next_send{0};
static void __fastcall send_job_hook(uint8_t* nc) {
    ++g_send_jobs;
    // paused: the game clock stands still and would never reach the next send time, but the joining client needs data
    static uint64_t next = 0;
    if (g_held && GetTickCount64() >= next) { next = GetTickCount64() + 50; *(uint32_t*)(nc + 0xC) = 0; }
    g_last_next_send = *(uint32_t*)(nc + 0xC);
    const uint64_t before = g_engine_send_ms;
    g_send_job_orig(nc);
    if (g_engine_send_ms == before) return;
    EnterCriticalSection((CRITICAL_SECTION*)(nc + 0x188));  // a job that sent events only
    msg_flush();
    LeaveCriticalSection((CRITICAL_SECTION*)(nc + 0x188));
}

// Bot input: fake XInput pad 0 (metro.exe imports XInputGetState = xinput1_3 ordinal 2; keyboard/mouse are DirectInput8,
// which needs focus). After the first "@pad" the pad stays "connected" (idle) so the game doesn't see it come and go.
struct FakePad { uint32_t packet; uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry; };
static std::mutex g_pad_mutex;
static FakePad g_pad{};
static bool g_pad_on = false;
static uint64_t g_pad_until = 0;
using xgs_t = DWORD(WINAPI*)(DWORD, void*);
static xgs_t g_xgs_orig = nullptr;
// "@aim <id hex> <ms>": look at entity <id> with the right stick. Error = angle between the camera's direction and the
// direction from the camera to the target, sideways and up/down; stick right makes the sideways one shrink.
static unsigned g_aim_id = 0xFFFF;
static float g_aim_err = 0;
static void aim_step() {
    uint8_t* t = entity_by_id(g_aim_id);
    if (!controlled() || !t) { g_pad.rx = g_pad.ry = 0; return; }
    const float* cam = (const float*)((uint8_t*)GetModuleHandleA(nullptr) + 0xFC1170);  // position, direction
    const float fx = cam[4], fz = cam[6], *p = (const float*)(t + 0xF0);
    const float mid = *(const float*)(t + 0x38) - p[1];  // of its box; a little above is the chest of a living one, also of one who sits
    const float dx = p[0] - cam[0], dy = p[1] + (unit_enemy(t) < 0 ? 0 : mid * 1.35f) - cam[1], dz = p[2] - cam[2];
    const float err = atan2f(fx * dz - fz * dx, fx * dx + fz * dz);
    const float up = atan2f(dy, hypotf(dx, dz)) - asinf((std::max)(-1.f, (std::min)(1.f, cam[5])));
    g_aim_err = (std::max)(fabsf(err), fabsf(up));
    auto stick = [](float e, float least) { return (int16_t)(fabsf(e) < 0.01f ? 0 : (e > 0 ? 1 : -1) * (std::min)(32000.f, least + fabsf(e) * 60000)); };
    g_pad.rx = stick(-err, 13000);
    g_pad.ry = stick(up, 18000);
}

static DWORD WINAPI xgs_hook(DWORD user, void* state) {
    if (user == 0 && g_pad_on && state) {
        std::lock_guard<std::mutex> lock(g_pad_mutex);
        if (GetTickCount64() >= g_pad_until) {
            if (g_aim_id != 0xFFFF) {
                char b[96];
                snprintf(b, sizeof(b), "engine: aim %X done, error %.2f rad", g_aim_id, g_aim_err);
                LOG_INFO(b);
                g_aim_id = 0xFFFF;
            }
            g_pad.buttons = 0; g_pad.lx = g_pad.ly = g_pad.rx = g_pad.ry = 0; g_pad.lt = g_pad.rt = 0;
        } else if (g_aim_id != 0xFFFF) aim_step();
        ++g_pad.packet;
        memcpy(state, &g_pad, sizeof(g_pad));
        return ERROR_SUCCESS;
    }
    return g_xgs_orig(user, state);
}
static void aim_command(unsigned id, unsigned ms) {
    pad_command("0 0 0 " + std::to_string(ms));  // hooks XInput if needed; idle pad for <ms>
    std::lock_guard<std::mutex> lock(g_pad_mutex);
    g_aim_id = id;
}
static void pad_command(const std::string& args) {  // "<buttons hex> <lx> <ly> <ms> [rx ry lt rt]" (sticks -32768..32767), or "off": the real one again
    if (args == "off") { g_pad_on = false; return; }
    if (!g_xgs_orig) {
        HMODULE x = LoadLibraryA("xinput1_3.dll");
        LPVOID f = x ? (LPVOID)GetProcAddress(x, (LPCSTR)2) : nullptr;
        if (!f || MH_CreateHook(f, (LPVOID)&xgs_hook, (LPVOID*)&g_xgs_orig) != MH_OK || MH_EnableHook(f) != MH_OK) {
            LOG_ERROR("engine: XInputGetState hook failed");
            return;
        }
    }
    unsigned b = 0; int lx = 0, ly = 0, ms = 0, rx = 0, ry = 0, lt = 0, rt = 0;  // optional: right stick, triggers 0..255
    sscanf_s(args.c_str(), "%x %d %d %d %d %d %d %d", &b, &lx, &ly, &ms, &rx, &ry, &lt, &rt);
    std::lock_guard<std::mutex> lock(g_pad_mutex);
    g_pad.buttons = (uint16_t)b; g_pad.lx = (int16_t)lx; g_pad.ly = (int16_t)ly; g_pad.rx = (int16_t)rx; g_pad.ry = (int16_t)ry;
    g_pad.lt = (uint8_t)lt; g_pad.rt = (uint8_t)rt;
    g_pad_until = GetTickCount64() + ms;
    g_pad_on = true;
    LOG_INFO("engine: pad buttons=0x" + args);
}

// Diagnostics: hardware write-watchpoint (DR0) on one address in every other thread; logs the first writers' RVAs.
static uintptr_t g_watch_addr = 0;
static std::atomic<int> g_watch_hits{0};
static void av_unwind(char* b, size_t cap, CONTEXT w, uintptr_t base);
static LONG CALLBACK watch_veh(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(e->ContextRecord->Dr6 & 1))
        return EXCEPTION_CONTINUE_SEARCH;
    if (g_watch_hits++ < 8) {
        uintptr_t base = (uintptr_t)GetModuleHandleA(nullptr);
        char buf[700];
        sprintf_s(buf, "watch: write to %p by rip RVA 0x%llX (value now %u) tid %lu", (void*)g_watch_addr,
                  (unsigned long long)(e->ContextRecord->Rip - base), *(uint32_t*)g_watch_addr, GetCurrentThreadId());
        LOG_INFO(buf);
        av_unwind(buf, sizeof(buf), *e->ContextRecord, base);
        LOG_INFO(buf);
    }
    e->ContextRecord->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}
// Crash diagnostics: log the first access violations (first chance, so handled ones show up too) with registers and the
// unwound call stack as metro.exe RVAs.
// (own functions: MSVC allows no __try next to C++ objects)
static const char* image_name(DWORD64 img) {  // from its export table, which needs no lock
    if (!img) return "?";
    __try {
        auto& d = ((IMAGE_NT_HEADERS*)(img + ((IMAGE_DOS_HEADER*)img)->e_lfanew))->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (d.Size) return (const char*)(img + ((IMAGE_EXPORT_DIRECTORY*)(img + d.VirtualAddress))->Name);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return "?";
}
static void av_unwind(char* b, size_t cap, CONTEXT w, uintptr_t base) {
    int len = snprintf(b, cap, "engine: stack (rvas):");
    __try {
        for (int i = 0; i < 28 && w.Rip && len < 640; ++i) {
            DWORD64 img = 0, frame = 0;
            void* hd = nullptr;
            auto* f = RtlLookupFunctionEntry(w.Rip, &img, nullptr);
            if (w.Rip - base < 0x1600000) len += snprintf(b + len, cap - len, " %llX", (unsigned long long)(w.Rip - base));
            else len += snprintf(b + len, cap - len, " %.24s+%llX", image_name(img), (unsigned long long)(w.Rip - img));
            if (f) RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, w.Rip, f, &w, &hd, &frame, nullptr);
            else { w.Rip = *(DWORD64*)w.Rsp; w.Rsp += 8; }  // leaf, or a call to a garbage address
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
static LONG CALLBACK av_veh(EXCEPTION_POINTERS* e) {
    static std::atomic<int> n{0};
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || n++ >= 40) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t base = (uintptr_t)GetModuleHandleA(nullptr);
    auto* c = e->ContextRecord;
    char b[700];
    snprintf(b, sizeof(b), "engine: AV rva %llX addr %llX rcx=%llX rdx=%llX rbx=%llX rdi=%llX rsi=%llX", (unsigned long long)(c->Rip - base),
             (unsigned long long)e->ExceptionRecord->ExceptionInformation[1], (unsigned long long)c->Rcx, (unsigned long long)c->Rdx,
             (unsigned long long)c->Rbx, (unsigned long long)c->Rdi, (unsigned long long)c->Rsi);
    LOG_INFO(b);
    av_unwind(b, sizeof(b), *c, base);
    LOG_INFO(b);
    return EXCEPTION_CONTINUE_SEARCH;
}

static void watch_write(uintptr_t addr) {
    g_watch_addr = addr;
    g_watch_hits = 0;
    AddVectoredExceptionHandler(1, watch_veh);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te{sizeof(te)};
    int n = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
        HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, te.th32ThreadID);
        if (!t) continue;
        SuspendThread(t);
        CONTEXT c{}; c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (GetThreadContext(t, &c)) {
            c.Dr0 = addr;
            c.Dr7 = (c.Dr7 & ~0xF0003ull) | 1 | (1ull << 16) | (3ull << 18);  // L0, RW0=write, LEN0=4 bytes
            if (SetThreadContext(t, &c)) ++n;
        }
        ResumeThread(t);
        CloseHandle(t);
    }
    CloseHandle(snap);
    LOG_INFO("watch: DR0 set on " + std::to_string(n) + " threads");
}
void engine_watch_write(uintptr_t addr) { std::thread(watch_write, addr).join(); }  // a thread of its own: the caller is watched too

static void engine_watch_net_time() { if (g_net_time) engine_watch_write((uintptr_t)g_net_time); }

// Script actions (FINDINGS 7.1). An entity's script is one or more graphs (vtable RVA 0xE2EA28): +8 blocks[],
// +0x12 count (u16), +0x58 owner entity; block+0x10 = its graph. The factory RVA 0x752D50(graph, stream, version) creates a
// block: it reads a u32 clsid, finds the class in the sorted registry (RVA 0x6C8BF0: {u32 clsid; pad; factory*} x count u16
// @+10) and calls factory->vtbl[0]. Factory: +8 clsid, +0x10 interned name ("actions/player/hide subj"). Graphs are also
// cloned from loaded templates without the factory. For "actions/" classes we patch vtable slots +0x170 (activate; RVA
// 0x6D040 for actor actions, which runs vtbl+0x198 on each target) and +0x178 (deactivate) with one detour.
// A block is the same one on both machines if the owner's entity id, the graph's size, the block's index in it and its
// class match. The order in which blocks are created is not: a client creates them from the host's quick save.
using graph_fn_t = void(__fastcall*)(uint8_t*);
static graph_fn_t g_graph_start_orig = nullptr, g_graph_clear_orig = nullptr, g_graph_free_orig = nullptr;
using act_slot_t = uint64_t(__fastcall*)(uint8_t*, uint64_t, uint64_t, uint64_t);
static std::mutex g_act_mtx;
static std::unordered_set<uint8_t*> g_graphs;                 // live graphs: started, not destroyed yet
static std::atomic<uint64_t> g_graphs_started{0};
static std::unordered_map<std::string, std::vector<std::pair<uint8_t*, uint8_t*>>> g_listen;  // signal -> graph and trigger that hear it, see chain_rule (g_act_mtx)
static std::vector<uint8_t*> g_listen_new;                    // graphs that are not in there yet (g_act_mtx)
static std::unordered_map<uint8_t*, std::string> g_block_name;  // class (vtable) -> registered name
static std::unordered_map<uintptr_t, act_slot_t> g_act_orig;  // &vtable slot -> original function
static std::atomic<int> g_act_logged{0};
void engine_log_acts_again() { g_act_logged = 0; }

static bool act_key(uint8_t* a, ActKey* k) {
    __try {
        uint8_t* g = *(uint8_t**)(a + 0x10);
        uint8_t* o = g ? *(uint8_t**)(g + 0x58) : nullptr;
        if (!o) return false;
        k->count = *(uint16_t*)(g + 0x12);
        k->index = 0;
        while (k->index < k->count && (*(uint8_t***)(g + 8))[k->index] != a) ++k->index;
        k->owner = *(uint16_t*)(o + 0x108);
        k->pad = 0;
        k->cls = (uint32_t)(*(uintptr_t*)a - (uintptr_t)GetModuleHandleA(nullptr));
        return k->index < k->count;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static uint8_t* act_find_in(uint8_t* g, const ActKey& k) {
    __try {
        uint8_t* o = *(uint8_t**)(g + 0x58);
        if (!o || *(uint16_t*)(g + 0x12) != k.count || *(uint16_t*)(o + 0x108) != k.owner) return nullptr;
        uint8_t* a = (*(uint8_t***)(g + 8))[k.index];
        return a && *(uintptr_t*)a - (uintptr_t)GetModuleHandleA(nullptr) == k.cls ? a : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
static bool is_player(uint8_t* e) { return e && *(uint8_t**)e == (uint8_t*)GetModuleHandleA(nullptr) + 0xA81F08; }
static bool carried_by_player(uint8_t* e) {  // the player itself, or what hangs on it
    for (int i = 0; e && i < 8; ++i) {
        if (is_player(e)) return true;
        uint8_t* h = *(uint8_t**)(e + 0x118);  // parent
        e = h && *(uint8_t**)h ? *(uint8_t**)h - 0xA0 : nullptr;
    }
    return false;
}
// Script triggers about "the player" (has target, gas mask, ammo, ...) wait in lists on the player's body and enter them
// when they start. A client's scripts start before it has a body, and the new body after a death has empty lists: no prompt
// at a case and no way to open it. The player's own scripts start with the body, before the level knows it as its player.
// "input" and "ladder" wait in lists of the level instead and must not enter them twice.
static std::unordered_set<uint8_t*> g_player_triggers;  // their vtables (g_act_mtx)
static void body_told_again(uint8_t* me);
static void player_triggers_follow() {  // client, every frame, game thread
    static uint8_t* last = nullptr;  // only compared, except when it still is an entity
    static uint16_t last_id = 0xFFFF;
    uint8_t* me = g_client_world && local_slot() >= 1 && has_body() ? controlled() : nullptr;
    if (!me || (me == last && *(uint16_t*)(me + 0x108) == last_id)) return;
    std::vector<uint8_t*> blocks;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (uint8_t* g : g_graphs) {
            if (uint8_t* o = *(uint8_t**)(g + 0x58); is_player(o) && o != me) continue;
            for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i)
                if (uint8_t* b = (*(uint8_t***)(g + 8))[i]; b && g_player_triggers.count(*(uint8_t**)b) && b[0x60] == 1) blocks.push_back(b);
        }
    }
    auto call = [](uint8_t* b, int slot) { ((void(__fastcall*)(uint8_t*))(*(void***)b)[slot / 8])(b); };
    uint8_t** ctl = (uint8_t**)(*(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD820) + 0x38);
    if (last && entity_by_id(last_id) == last) {
        *ctl = last;
        for (uint8_t* b : blocks) call(b, 0x38);
        *ctl = me;
    }
    // The first +0x30 can make the engine notice that "the player" exists now, and then it enters the trigger by itself as
    // well. +0x38 takes out all of its entries ("object is close": one), so in the end it is in the list once.
    for (uint8_t* b : blocks) { call(b, 0x30); call(b, 0x38); call(b, 0x38); call(b, 0x30); }
    LOG_INFO("engine: " + std::to_string(blocks.size()) + " script triggers wait for our player now");
    body_told_again(me);
    last = me;
    last_id = *(uint16_t*)(me + 0x108);
}
static void act_patch_all();
static void graph_forget(uint8_t* g);
static void __fastcall graph_start_hook(uint8_t* g) {  // RVA 0x752C20: a loaded or cloned graph links and starts its blocks
    static bool once = (act_patch_all(), true);
    (void)once;
    { std::lock_guard<std::mutex> lk(g_act_mtx); g_graphs.insert(g), g_listen_new.push_back(g); }
    g_graph_start_orig(g);
    ++g_graphs_started;
}
static void __fastcall graph_clear_hook(uint8_t* g) {  // RVA 0x752AD0: stops and frees the blocks, before the destructor
    graph_forget(g);
    g_graph_clear_orig(g);
}
static void __fastcall graph_free_hook(uint8_t* g) {  // RVA 0x5A8A0: destructor
    graph_forget(g);
    g_graph_free_orig(g);
}
static std::string act_str(const std::string& name, const ActKey& k) {
    char b[64];
    uint8_t* me = controlled();
    snprintf(b, sizeof(b), me && *(uint16_t*)(me + 0x108) == k.owner ? "' of me %u/%u" : "' of %X %u/%u",
             me && *(uint16_t*)(me + 0x108) == k.owner ? k.index : k.owner,
             me && *(uint16_t*)(me + 0x108) == k.owner ? k.count : k.index, k.count);
    return "'" + name + b;
}

static std::string interned_text(uint8_t* o) { return o ? (const char*)o + 0x14 : ""; }  // hash u32 at +0x10, text at +0x14

// The host runs the story, the client runs the host's actions and not its own: its copy of the scripts lags behind,
// stops at signals that only the host's NPCs give, and rolls its own dice. These stay with the host altogether:
static bool act_host_only(const std::string& n) {
    for (const char* p : {"actions/engine/quick", "actions/engine/pause", "actions/engine/show ", "actions/engine/disable save",
                          "actions/engine/console", "actions/engine/achievement", "actions/engine/check achievement", "actions/net"})
        if (n.rfind(p, 0) == 0) return true;
    return false;
}
// What a player's own scripts do to that player's screen, sound, menus and saves only.
static bool act_own_screen(const std::string& n) {
    for (const char* p : {"actions/player/", "actions/hud/", "actions/ui/", "actions/music/", "actions/engine/show ", "actions/engine/disable save",
                          "actions/engine/set background music", "actions/engine/play hud", "actions/engine/wipe hud", "actions/engine/move2camera"})
        if (n.rfind(p, 0) == 0) return true;
    return false;
}
// What a script does to a player's life
static bool act_on_life(const std::string& n) {
    for (const char* p : {"actions/entity/hit", "actions/entity/death protection", "actions/npc[Q]/make"}) if (n.rfind(p, 0) == 0) return true;
    return false;
}
// For how long (ms of game time) a joining client still has to be told about an action. The quick save it loads holds the
// world, but no running animations, effects and sounds, and nothing that was done to its own body, a fresh copy of ours.
static uint32_t act_replay_ms(const std::string& n, bool mine) {
    auto is = [&](std::initializer_list<const char*> l) { for (const char* p : l) if (n.rfind(p, 0) == 0) return true; return false; };
    // in the save already, and wrong if done twice (some of it told again in another way, see body_told_again)
    if (is({"actions/engine/signal", "actions/toggle", "actions/activate", "actions/entity/hit", "actions/entity/explode",
            "actions/player/data", "actions/player/points", "actions/player/purge", "actions/player/savepos",
            "actions/player/map text", "actions/player/way point", "actions/player/friend mode", "actions/entity/turn light", "station/"})) return 0;
    // A door that was opened long ago still stands open. Hidden bones and swapped models are in no save: scripts set them again
    // after loading one, but in our game only.
    if (is({"actions/entity/play[P]/motion control", "actions/entity/show bone", "actions/engine/swap model"})) return UINT32_MAX;
    if (is({"actions/entity/play[P]/motion", "actions/entity/attach", "actions/entity/detach", "actions/npc[Q]/play cover path"})) return 120000;
    if (is({"actions/entity/play[P]/", "actions/engine/play", "actions/hud/", "actions/ui/", "actions/player/play hud"})) return 3000;
    return mine || is({"actions/player/"}) ? UINT32_MAX : 3000;
}
// Slots with an action's code: +0x170 activate, +0x178 deactivate. The block's inputs call +0x188 / +0x190, which mostly
// just queue a call of the first two, but in a few classes run the action right there. Sent as an index into this list.
static const int kActSlots[] = {0x178, 0x170, 0x188, 0x190};
static const char* const kActSlotName[] = {"off ", "on ", "on* ", "off* ", "fwd ", "pause ", "bwd ", "stop ", "faster ", "slower ", "rot on ", "rot off ", "toggle ",
                                          "+ npc ", "- npc ", "hold ", "let go ", "on: ", "off: ", "sees ", "sees no more "};
// Inputs of their own: "motion control" (doors, gates, lifts, handcars), turning the head at "attach camera", the other way
// round at "toggle" (lamps with a switch, flickering ones) and a soldier at a mounted gun or handcar ("... mode"). RVAs of the
// functions (block) behind them and their first bytes; the codes go on from kActSlots.
static const struct { int rva; const char* head; } kActFns[] = {
    {0x6D7E0, "\x48\x83\xEC\x38"}, {0x6D830, "\x48\x83\xEC\x38"}, {0x6D880, "\x48\x83\xEC\x38"}, {0x6D8D0, "\x48\x83\xEC\x38"},
    {0x6D920, "\xF3\x0F\x10\x81"}, {0x6D960, "\xF3\x0F\x10\x81"}, {0x3F212C, "\x48\x89\x5C\x24"}, {0x3F21DC, "\x48\x89\x5C\x24"},
    {0x700340, "\x40\x53\x48\x83"}, {0x595CA0, "\x48\x83\xEC\x28"}, {0x595D30, "\x48\x83\xEC\x28"}};
static act_slot_t g_act_fn_orig[std::size(kActFns)] = {};
static const uint8_t kActTurn = 10;                      // "rot on", + 1 = off
static const uint8_t kActNpc = 13;                       // "+ npc", + 1 = "- npc". The client runs its own calls as well: the second one does nothing
static const uint8_t kActHold = 4 + std::size(kActFns);  // + 1 = let go, see hold_hook
static const uint8_t kActKeys = kActHold + 2;            // a trigger is on, + 1 = off, see keys_detour and uses_tell
static const uint8_t kActSeen = kActKeys + 2;            // the partner looks at what a script waits for, + 1 = no more, see look_told
static const uint8_t kActAt = 5;                         // the bits of a code from here on: 1 + whose player "the player" of the script is this time, 0 = in each game its own
static_assert(std::size(kActSlotName) <= 1 << kActAt);
static uint8_t* g_act_from_host = nullptr;  // game thread: the block act_run_local runs; blocks it starts in turn are not it
static uint32_t g_act_age_ms = 0;           // ... and how long ago the host ran it (replay for a late joiner)
static std::unordered_map<uint8_t*, std::pair<uint64_t, int>> g_act_last;      // client: block -> {when, slot} (g_act_mtx)
// Client: our player's scripts run here, on the host's copy of our body and on the host's own player, and each of them
// gives us the same action at nearly the same time. True for the first one only.
static bool act_first(uint8_t* a, int slot) {
    std::lock_guard<std::mutex> lk(g_act_mtx);
    auto& l = g_act_last[a];
    uint64_t now = GetTickCount64();
    if (l.second == slot && now - l.first < 400) return false;
    l = {now, slot};
    return true;
}

// RVA 0x5EAD0 (motions, out number, name, history): many motions are groups of variants, and the engine throws dice for one. Each
// game threw its own, so people idled, flinched and fell differently on the two screens. Now the creature, the group and the time
// decide, the same in both games, and no variant comes again before the others had their turn. The history lies in the body's
// skeleton (+0x8C), which knows its entity (+0x48). A group (RVA 0x5E9E0): +0x10 variants {name, weight}, +0x1A count. A name has
// its hash at +0x10; the order of the variants differs between two processes.
struct Variant { uint8_t* name; float weight; };
using variant_t = uint16_t*(__fastcall*)(uint8_t*, uint16_t*, uint8_t**, uint32_t*);
static variant_t g_variant_orig = nullptr;
static uint32_t mix(uint32_t a, uint32_t b) {
    a = (a ^ b ^ b >> 16) * 0x9E3779B1u;
    a = (a ^ a >> 15) * 0x85EBCA77u;
    return a ^ a >> 13;
}
static uint32_t variant_clock() { return game_clock() + (local_slot() > 0 ? g_clock_ahead.load() : 0); }  // the host's
// v: the hash and the weight of each variant. Gives their numbers, the one to take first.
static std::vector<int> variant_order(const std::vector<std::pair<uint32_t, float>>& v, uint32_t who, uint32_t turn) {
    const uint32_t n = (uint32_t)v.size();
    bool even = true;
    for (auto& [hash, weight] : v) even = even && fabsf(weight - v[0].second) < 1e-4f;
    std::vector<std::pair<float, int>> order;
    for (auto& [hash, weight] : v) {  // the lowest of -ln(random)/weight is a fair weighted choice
        const uint32_t r = mix(mix(who, even ? turn / n : turn), hash);
        order.push_back({even ? (float)(r >> 8) : -logf(((r >> 8) + 1) / 16777217.f) / (std::max)(weight, 1e-6f), (int)order.size()});
    }
    std::sort(order.begin(), order.end());
    if (even) std::rotate(order.begin(), order.begin() + turn % n, order.end());
    std::vector<int> out;
    for (auto& o : order) out.push_back(o.second);
    return out;
}
static uint32_t variant_turn(uint32_t who, uint32_t group) {  // a count that is the same in both games: of 8 s of the clock and of the picks in them
    static std::mutex mtx;
    static std::unordered_map<uint64_t, std::pair<uint32_t, uint32_t>> last;
    const uint32_t t = variant_clock() >> 13;
    std::lock_guard<std::mutex> lk(mtx);
    if (last.size() > 8192) last.clear();
    auto& l = last[(uint64_t)who << 32 | group];
    l = {t, l.first == t ? l.second + 1 : 0};
    return t * 4 + l.second;
}
static uint16_t* __fastcall variant_hook(uint8_t* motions, uint16_t* out, uint8_t** name, uint32_t* history) {
    auto* exe = (uint8_t*)GetModuleHandleA(nullptr);
    uint8_t* skel = (uint8_t*)history - 0x8C;
    if (!g_mp_flag || !*g_mp_flag || !history || !name || !*name || *(uint8_t**)skel != exe + 0xE4A7E8) return g_variant_orig(motions, out, name, history);
    uint8_t **h = *(uint8_t***)(skel + 0x48), *e = h && *h ? *h - 0xA0 : nullptr, *groups = *(uint8_t**)(motions + 0x9C0);
    const int count = *(uint16_t*)(motions + 0x9CA);
    uint8_t* g = e && count && is_creature(e) ? ((uint8_t*(__fastcall*)(void*, void*))(exe + 0x5E9E0))(motions + 0x9C0, name) : nullptr;
    const int n = g && g != groups + 32 * count ? *(uint16_t*)(g + 0x1A) : 0;
    if (n < 2) return g_variant_orig(motions, out, name, history);
    const uint32_t id = *(uint16_t*)(e + 0x108), group = *(uint32_t*)(*name + 0x10);
    const Variant* v = *(Variant**)(g + 0x10);
    std::vector<std::pair<uint32_t, float>> all;
    for (int i = 0; i < n; ++i) all.push_back({v[i].name ? *(uint32_t*)(v[i].name + 0x10) : 0, v[i].weight});
    ((void(__fastcall*)(void*, uint16_t*, const void*, void*))(exe + 0x5ED50))(motions, out, &v[variant_order(all, mix(id, group), variant_turn(id, group))[0]].name, nullptr);
    return out;
}
// The same for sounds: a shout, a line or a tune is often a group of recordings (name +0x20, u16 count +0x32), of equal weight (RVA 0x8BABF0) or
// not (0x8BAA00, 0x18 bytes each, +0x14 = where its share of the total +0x38 begins). Picked is a random one of those whose bits in the history
// are clear, so all the others are marked as used. Only for what a thing or a creature plays (0x74A990) and says (0x75F610): steps and the ambience
// are each game's own.
static thread_local uint8_t* t_plays = nullptr;
using says_t = uint64_t(__fastcall*)(void*, uint8_t***, uint64_t, uint64_t);
static says_t g_says_orig = nullptr;
static uint64_t __fastcall says_hook(void* voice, uint8_t*** who, uint64_t a3, uint64_t a4) {
    uint8_t* was = t_plays;
    t_plays = who && *who && **who ? **who - 0xA0 : nullptr;
    const uint64_t r = g_says_orig(voice, who, a3, a4);
    t_plays = was;
    return r;
}
using plays_t = uint64_t(__fastcall*)(uint8_t*, void*, void*, void*, uint32_t);
static plays_t g_plays_orig = nullptr;
static uint64_t __fastcall plays_hook(uint8_t* e, void* sound, void* started, void* ended, uint32_t a5) {
    uint8_t* was = t_plays;
    t_plays = e;
    const uint64_t r = g_plays_orig(e, sound, started, ended, a5);
    t_plays = was;
    return r;
}
using recording_t = uint64_t(__fastcall*)(uint8_t*, uint32_t*, void*, void*);
static recording_t g_recording_orig[2] = {};
template <int Weighted> static uint64_t __fastcall recording_hook(uint8_t* g, uint32_t* history, void* a3, void* a4) {
    const int n = *(uint16_t*)(g + 0x32);
    uint8_t* name = *(uint8_t**)(g + 0x20);
    if (t_plays && g_mp_flag && *g_mp_flag && name && n > 1 && n < 32) {
        const uint8_t* v = *(uint8_t**)(g + 0x28);
        auto begins = [&](int i) { return i < n ? *(float*)(v + i * 0x18 + 0x14) : *(float*)(g + 0x38); };
        std::vector<std::pair<uint32_t, float>> all;
        for (int i = 0; i < n; ++i) all.push_back({i, Weighted ? begins(i + 1) - begins(i) : 1.f});
        const uint32_t id = *(uint16_t*)(t_plays + 0x108), group = *(uint32_t*)(name + 0x10), bits = (1u << n) - 1;
        *history = (*history | bits) & ~(1u << variant_order(all, mix(id, group), variant_turn(id, group))[0]);
    }
    return g_recording_orig[Weighted](g, history, a3, a4);
}
// The animation graph throws dice of its own (RVA 0x7D9BA0) where a node has several children: for a death, a turn, a first step. The
// node: +0x10 children, +0x1A count, +0x20 = the motion must fit the place, +0x30 weights, +0x59 = throw dice. Without dice it takes the
// heaviest one, or the heaviest that fits, so it gets a copy of the node with weights in our order: a new one every 8 s, for the dead
// always the same. Counting the picks as above would not do: a graph enters such a node more or less often than the other game's.
// "slot": nobody passes a ninth argument, but the function keeps a variable of its own in its place, which would be one of ours.
using dice_t = uint64_t(__fastcall*)(uint8_t*, uint32_t*, void**, void*, void*, uint8_t***, uint32_t, void*, uint64_t);
static dice_t g_dice_orig = nullptr;
static uint64_t __fastcall dice_hook(uint8_t* node, uint32_t* used, void** child, void* matrix, void* place, uint8_t*** who, uint32_t now, void* ctx, uint64_t slot) {
    uint8_t *h = who && *who ? **who : nullptr, *e = h ? h - 0xA0 : nullptr;
    const int n = *(uint16_t*)(node + 0x1A);
    if (!g_mp_flag || !*g_mp_flag || n < 2 || !node[0x59] || !e || !is_creature(e)) return g_dice_orig(node, used, child, matrix, place, who, now, ctx, slot);
    std::vector<std::pair<uint32_t, float>> all;
    for (int i = 0; i < n; ++i) all.push_back({i, (*(float**)(node + 0x30))[i]});
    std::vector<float> weights(n);
    float weight = (float)n;
    for (int i : variant_order(all, mix(*(uint16_t*)(e + 0x108), n), *(float*)(e + 0x308) <= 0 ? 0 : variant_clock() >> 13)) weights[i] = weight--;
    alignas(16) uint8_t copy[0x60];
    memcpy(copy, node, sizeof(copy));
    *(float**)(copy + 0x30) = weights.data();
    copy[0x59] = 0;
    return g_dice_orig(copy, used, child, matrix, place, who, now, ctx, slot);
}

// An action that an animation event fires (a mug put down, a step sound). Each game's animation system finds its own
// frame to change into the next motion, so an NPC on the client runs 0.1 to 1.7 s behind or ahead of the host's: the mug
// was let go in mid-air. The client does these when its own copy of the animation gets there. The host's message only
// makes sure that they happen: kAnimWaitMs of game time later, if the animation has not done it by then.
static const uint32_t kAnimWaitMs = 3000;
struct AnimAct {
    ActKey k;
    unsigned code;
    uint32_t at;
    std::string host_args;   // empty = our animation did it
    uint32_t done = 0;       // when it was done here; what follows still has its time to come
    struct Then { ActKey k; uint32_t after; std::string args; };
    std::vector<Then> then;  // see anim_follows
};
static std::vector<AnimAct> g_anim_acts;  // client (g_act_mtx)
static std::unordered_map<int, uint8_t*> g_moved_by;  // game thread: thing -> the block that moved it last, see goes_round
struct UseSide { uint8_t *graph, *zone; uint64_t until; };
static std::vector<UseSide> g_use_sides;  // game thread: zones that speak of the partner now, see use_event_hook
struct Order { uint8_t told = 0xFF; uint32_t at = 0; };  // the number that the host told last, and when we gave an order ourselves, see unit_count_hook
static std::unordered_map<uint8_t*, Order> g_orders;     // client: by unit
static std::mutex g_orders_mtx;
static void act_log_clear() {  // a level loads; ids come again
    { std::lock_guard<std::mutex> lk(g_msg_mtx); g_act_log.clear(), g_rounds_in.clear(); }
    { std::lock_guard<std::mutex> lk(g_orders_mtx); g_orders.clear(); }
    g_moved_by.clear();
    g_use_sides.clear();
    g_lead = 0;
    std::lock_guard<std::mutex> lk(g_act_mtx);
    for (auto& t : g_trail) t.clear();
    g_anim_acts.clear();
}
static bool pin_does(uint8_t** pin, unsigned code);
static bool anim_tied(uint8_t* a, const std::string& name, unsigned code) {
    if (name.rfind("actions/entity/", 0) != 0) return false;
    __try {
        uint8_t* g = *(uint8_t**)(a + 0x10);
        for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i) {
            uint8_t* t = (*(uint8_t***)(g + 8))[i];
            if (!t || *(uint8_t**)t != (uint8_t*)GetModuleHandleA(nullptr) + 0xE41F18) continue;  // triggers/event/anim, fixed RVA
            uint8_t*** links = *(uint8_t****)(t + 0x30);  // what it fires: link+0 = the block; count u16 at +0x3A
            for (int j = 0; j < *(uint16_t*)(t + 0x3A); ++j)
                if (links[j][0] == a && pin_does(links[j], code)) return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}
// One side has reached this action: the host (its message, host_args) or our animation (null). True = the other one hadn't.
static bool anim_act(const ActKey& k, unsigned code, const std::string* host_args) {
    std::lock_guard<std::mutex> lk(g_act_mtx);
    uint32_t now = game_clock();
    for (size_t i = 0; i < g_anim_acts.size(); ++i) {
        AnimAct& w = g_anim_acts[i];
        if (w.host_args.empty() && now - w.at > kAnimWaitMs) { g_anim_acts.erase(g_anim_acts.begin() + i--); continue; }
        if (w.done || w.code != code || memcmp(&w.k, &k, sizeof(k)) != 0) continue;
        if (w.host_args.empty() == !host_args) { w.at = now; return true; }  // the same side again
        if (host_args) g_anim_acts.erase(g_anim_acts.begin() + i);
        else w.done = now;
        return false;
    }
    g_anim_acts.push_back({k, code, now, host_args ? *host_args : ""});
    return true;
}

// Diagnostics: ids of the entities an actor action works on (target links at block+0x68), " -> 80B F206".
static int act_target_id(uint8_t* a, uint32_t i, size_t at = 0x68) {  // -1 = no more; at = the container
    using target_t = void*(__fastcall*)(uint8_t**, uint8_t*, uint32_t, uint32_t, uint32_t);
    __try {
        uint8_t* h = nullptr;  // handle: +0 entity+0xA0, +8 reference count
        ((target_t)((uint8_t*)GetModuleHandleA(nullptr) + 0x735B30))(&h, a + at, i, 0, 0);
        if (!h) return -1;
        int id = *(uint8_t**)h ? *(uint16_t*)(*(uint8_t**)h + 0x68) : 0xFFFE;
        _InterlockedDecrement((long*)(h + 8));  // the reference we got; the entity holds its own
        return id;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
static std::string act_targets(uint8_t* a, act_slot_t f) {
    std::string out;
    for (int rva : {0x6D040, 0x6D090, 0x708CD0, 0x405600, 0x7017F0, 0x7017A0}) {  // the functions that use these links
        if ((uint8_t*)f != (uint8_t*)GetModuleHandleA(nullptr) + rva) continue;
        for (int i = 0, id; i < 6 && (id = act_target_id(a, i)) >= 0; ++i) {
            char b[16];
            snprintf(b, sizeof(b), i ? " %X" : " -> %X", id);
            out += b;
        }
    }
    return out;
}
// A script's motion for a person or monster is in the save of a joining client (its name at entity+0x840). Started again by the replay
// it stopped at its end instead of looping. See motions_update for the point it is at.
static uint8_t* moves_creature(const std::string& name, uint8_t* a) {
    if (name.rfind("actions/entity/play[P]/motion", 0) != 0 || name == "actions/entity/play[P]/motion control") return nullptr;
    const int id = act_target_id(a, 0);
    uint8_t* e = id >= 0 ? entity_by_id(id) : nullptr;
    return e && !is_player(e) && is_creature(e) ? e : nullptr;
}
// ---- Scripts that take hold of a player (FINDINGS 7.8): doors to push open, wheels, switches, shops, diaries ----
// The player who starts such a script owns it. Its "personal" blocks (hands, camera, keys, menus, hints, the player's own
// place) run in the owner's game only, all others on the host and mirrored as usual. When the owner is the client, the links
// between the two kinds lead through the network: the host's call of a personal block goes to the client, and what a personal
// block sets off comes back. A link is a pointer to a "pin" {block, function (block)} in an output container
// {+0x10 pins[], +0x1A count u16} of the block it starts from; we put pins of our own there.
enum : uint8_t { LINK_NONE, LINK_GATE, LINK_IN, LINK_OUT };
struct Link {  // starts like a pin; the engine also asks the blocks behind all pins things, so it has to be the real one
    uint8_t* block;
    uint8_t* code;    // calls link_run(this)
    uint8_t* src;     // the block it starts from
    uint8_t** pin;    // the engine's pin
    uint8_t*** at;    // where the pointer to that one was
    uint16_t off;     // of the container in src
    uint8_t kind;
    bool personal;    // it leads to a personal block (or, at a mounted gun, to any): run here as well
};
struct Asked { uint8_t* block; uint16_t pin; uint64_t at; };
struct Owned {
    int owner;        // the player's side
    uint8_t held;     // it has the owner's hands (1) or camera (2) now, or the owner is at a mounted gun (4)
    int body;         // a client's, on the host
    int ghost;        // the client died or left (1 + keys "pressed" since), see ghost_update
    uint64_t gone;    // since when
    bool lost;        // the script told the client's player that it is dead
    uint64_t busy;    // when one of them was called or answered last
    uint64_t used;    // when the owner set it off last
    std::vector<Asked> asked;  // host: the calls of the client's personal blocks that it has not answered
    std::unordered_set<uint8_t*> personal;
    std::vector<Link> links;
    uint8_t* code;    // of all links
};
static std::unordered_map<uint8_t*, Owned> g_owned;  // by graph (g_act_mtx)
static std::atomic<size_t> g_owned_n{0};
// "disable save" left on would have cost the host every checkpoint after the partner's death in a trap.
static const std::initializer_list<const char*> kLasting = {"actions/ai/melee/lock attack", "actions/npc[Q]/make/immortal", "actions/npc[Q]/make/invulnerable",
                                                            "actions/entity/death protection", "actions/engine/disable save"};
// What a script remembers: a field of a locker, counter, and/or block or delay, or (size 0) whether a trigger is on
struct Kept { uint8_t* block; uint8_t at, size; uint32_t was; };
struct Attack {
    uint16_t id;                       // of its monster or trap, which can be gone a moment before the graph
    std::vector<Kept> state;           // before the grab
    std::unordered_set<uint8_t*> on;   // actions that last until they are switched off (kLasting)
    uint64_t begun;                    // the last grab
    uint64_t died;                     // the partner died since: not as it was
};
static std::unordered_map<uint8_t*, Attack> g_attacks;  // host: the graphs of kind SCRIPT_ATTACK (g_act_mtx)
static std::unordered_map<uint8_t*, std::vector<Kept>> g_before;  // used things as they were, by graph, see use_begins (g_act_mtx)
// Scripts of monsters that hit, push or follow "the player" without holding them: that is whom the monster is after.
struct Prey { uint16_t id; uint8_t** who; uint64_t until; bool thing; };  // its monster; handle of a guest's body, null = the host; not to be changed before;
                                                                      // or a thing, see script_effect: whoever came to it last
static std::unordered_map<uint8_t*, Prey> g_prey;  // host, by graph (g_act_mtx)
static uint8_t* g_link_from = nullptr;               // game thread, host: the personal block whose result the client reported
static int g_signal_owner = -1;                      // game thread: whose script sends a signal right now
static uint8_t* g_signal_only = nullptr;             // game thread: only this body's scripts hear what is sent right now
static std::vector<uint8_t*> g_level_acts;           // see body_told_again (g_act_mtx)

static int script_owner(uint8_t* graph, uint8_t* block = nullptr, bool* personal = nullptr) {  // -1 = nobody's
    if (!g_owned_n) return -1;
    std::lock_guard<std::mutex> lk(g_act_mtx);
    auto it = g_owned.find(graph);
    if (it == g_owned.end()) return -1;
    if (personal) *personal = it->second.personal.count(block) != 0;
    return it->second.owner;
}
static int prey_who(uint8_t* graph) {  // whose player, -1 not such a script
    std::lock_guard<std::mutex> lk(g_act_mtx);
    auto it = g_prey.find(graph);
    uint8_t** h = it == g_prey.end() ? nullptr : it->second.who;
    return it == g_prey.end() ? -1 : h ? side_of(*h ? *h - 0xA0 : nullptr) : 0;
}
static uint8_t* script_player(uint8_t* graph) {  // the other player's body, if the script is theirs
    if (!graph) return nullptr;  // its level still loads
    if (uint8_t* e = *(uint8_t**)(graph + 0x58); is_player(e)) return e == controlled() ? nullptr : e;
    int o = script_owner(graph);
    if (o < 0) o = (std::max)(prey_who(graph), my_side());  // only the host knows of prey
    return o == my_side() ? nullptr : body_of(o);
}
static bool starts_with(const std::string& s, std::initializer_list<const char*> heads) {
    return std::any_of(heads.begin(), heads.end(), [&](const char* h) { return s.rfind(h, 0) == 0; });
}
static const std::string& block_name(uint8_t* b) {  // g_act_mtx held
    static const std::string none;
    auto it = b ? g_block_name.find(*(uint8_t**)b) : g_block_name.end();
    return it == g_block_name.end() ? none : it->second;
}
// The output containers of a block, asked from the engine: its second vtable (block+8) lists them in slot 2 to a callback
// {object, function (object, container, name)}. Pins with the function RVA 0x2F350 (a bare "ret") are no links but name a
// block that the source works with.
using Outputs = std::vector<std::pair<uint8_t*, const char*>>;
static uint64_t __fastcall output_add(Outputs* v, uint8_t* c, const char* name) { v->push_back({c, name}); return 0; }
static Outputs block_outputs(uint8_t* b) {
    Outputs v;
    void* to[2] = {&v, (void*)&output_add};
    (*(void(__fastcall***)(uint8_t*, void**))(b + 8))[2](b + 8, to);
    return v;
}
static uint8_t*** pins_of(uint8_t* container, int* n) { *n = *(uint16_t*)(container + 0x1A); return *(uint8_t****)(container + 0x10); }
static bool pin_is_ref(uint8_t** pin) { return pin[1] == (uint8_t*)GetModuleHandleA(nullptr) + 0x2F350; }
// Does this pin lead to the input with this code? The drezina in l30 is started by a signal, the animation only stops it.
static bool pin_does(uint8_t** pin, unsigned code) {
    auto* exe = (uint8_t*)GetModuleHandleA(nullptr);
    if ((size_t)(pin[1] - exe) > 0x4000000) pin = ((Link*)pin)->pin;  // one of ours
    const size_t f = pin[1] - exe;  // fixed RVAs: each jumps to a slot of the block, "on*" and "off*" queue "on" and "off"
    if (code == 1 || code == 2) return f == 0x6ED9C || f == 0x6EE5C;
    if (code == 0 || code == 3) return f == 0x6EE50 || f == 0x46734;
    return code < kActHold && f == (size_t)kActFns[code - 4].rva;
}
// Blocks "entities/..." find their entity through the list at +0x30, whose slot 1 does the lookup: 1 = the player,
// 2 = the player's hands, knife, torch, ...
static int ref_kind(uint8_t* b) {  // g_act_mtx held
    if (block_name(b).rfind("entities/", 0) != 0) return 0;
    switch ((*(uint8_t***)(b + 0x30))[1] - (uint8_t*)GetModuleHandleA(nullptr)) {
    case 0x733AB0: return 1;
    case 0x420524: case 0x420658: case 0x420768: case 0x420878: case 0x420988: return 2;
    }
    return 0;
}
static int aims_at(uint8_t* b, bool striker = true) {  // g_act_mtx held. What the block works on: 1 = the player, 2 = something else, 3 = both
    int r = 0;
    for (auto& [c, name] : block_outputs(b)) {
        if (!striker && strcmp(name, "initiator") == 0) continue;  // the player can also be the one who deals the blow
        int n;
        uint8_t*** pins = pins_of(c, &n);
        for (int i = 0; i < n; ++i) if (pins[i] && pin_is_ref(pins[i])) r |= ref_kind(pins[i][0]) == 1 ? 1 : 2;
    }
    return r;
}
// Some things ask on which side of them the player stands: a metal door opens from one and says "closed" on the other, and others can be used
// from inside a zone only. A trigger "zone/player" switches their "use" triggers on "Enter" and back on "Leave". It is about each game's own
// player, whoever's script it is.
static bool is_use(uint8_t* b) { return starts_with(block_name(b), {"triggers/entity/use", "triggers/entity/on use"}); }
static std::vector<uint8_t*> zone_uses(uint8_t* b) {  // g_act_mtx held. Those "use" triggers, also behind an "and" (the crane in l33)
    std::vector<uint8_t*> v;
    if (!b || class_of(b) != 0xBBB090) return v;
    int n, leaves;
    uint8_t*** pins = pins_of(b + 0x20, &n);
    pins_of(b + 0x70, &leaves);
    for (int i = 0; leaves && i < n; ++i) {
        if (!pins[i] || pin_is_ref(pins[i])) continue;
        if (is_use(pins[i][0])) v.push_back(pins[i][0]);
        else if (block_name(pins[i][0]).rfind("logic/BOOL OPS", 0) == 0)
            for (auto& [c, name] : block_outputs(pins[i][0])) {
                int m;
                uint8_t*** then = pins_of(c, &m);
                for (int j = 0; j < m; ++j) if (then[j] && !pin_is_ref(then[j]) && is_use(then[j][0])) v.push_back(then[j][0]);
            }
    }
    return v;
}
// A zone in the script of a used thing that changes only the world: the barman comes to whoever stands at the bar, a trader talks to whoever
// looks in. Not the steam at the wheel in l05, which slows and hurts the player.
static bool block_personal(uint8_t* b, bool attack);
static bool world_zone(uint8_t* b) {  // g_act_mtx held
    if (!b || class_of(b) != 0xBBB090 || !zone_uses(b).empty()) return false;
    for (size_t c : {0x20, 0x70}) {
        int n;
        uint8_t*** pins = pins_of(b + c, &n);
        for (int i = 0; i < n; ++i)
            if (pins[i] && !pin_is_ref(pins[i]) && class_of(pins[i][0]) != 0xBBB090 && block_personal(pins[i][0], false)) return false;
    }
    return true;
}
static const char* const kGunMode = "station/kulemet/kulemet mode";  // the player's hands are at a mounted gun
static bool block_personal(uint8_t* b, bool attack) {  // g_act_mtx held
    const std::string& n = block_name(b);
    if (!zone_uses(b).empty() || world_zone(b) || (class_of(b) == 0xBBB090 && opens_blow(b, nullptr))) return false;  // the steam at the wheel of l05 burns either
    if (attack && starts_with(n, {"triggers/zone/player", "triggers/player/object is close"})) return false;  // the host sees that itself
    if (starts_with(n, {"actions/player/restrictor obstacle", "actions/ui/add_diary", "actions/player/data/"})) return false;  // for both, the story's
    if (n == "actions/player/gasmask hit") return false;  // the host takes the health of things
    if (n == kGunMode) return true;
    if (starts_with(n, {"actions/player/", "actions/hud/", "actions/ui/", "actions/music/", "actions/engine/show ", "actions/engine/set background music",
                        "actions/engine/play hud", "actions/engine/wipe hud", "actions/engine/move2camera", "triggers/player/", "triggers/menu/",
                        "triggers/zone/player", "actions/play color cube", "trade/", "checker/gamepad"})) return true;
    if (!starts_with(n, {"actions/", "triggers/event/anim"})) return false;
    const bool body = starts_with(n, {"actions/entity/attach", "actions/entity/detach", "actions/entity/move[M]", "actions/entity/play[P]/"});
    for (auto& [c, name] : block_outputs(b)) {
        int cnt;
        uint8_t*** pins = pins_of(c, &cnt);
        for (int i = 0; i < cnt; ++i)
            if (int k = pins[i] && pin_is_ref(pins[i]) ? ref_kind(pins[i][0]) : 0) if (k == 2 || body) return true;
    }
    return false;
}
static bool script_holds(const std::string& n) {
    return n == "actions/player/attach camera" || n == "actions/player/civil mode" || n == "actions/player/subj show" || n == "actions/ui/show_diary";
}
// ATTACK: a monster grabs the player or a trap closes. It belongs to the player that the monster is after (attack_update) or
// who walks into the trap (zone_who_hook). Nosalises, arachnids and watchmen start theirs with "start script".
// BODY: one of a player's own (gas, water, deaths, hints, takedowns), see act_tell. Not the music, that is the level's mood.
enum { SCRIPT_PLAIN, SCRIPT_OWNED, SCRIPT_ATTACK, SCRIPT_SCENE, SCRIPT_BODY };
static std::unordered_map<uint8_t*, int> g_kind, g_effect;  // by graph (g_act_mtx)
static std::unordered_map<uint8_t*, int> g_user;            // the same: whose player used its trigger last
struct ToldKey { uint8_t *block, was; };  // was: what the partner was told, 2 = nothing yet
static std::unordered_map<uint8_t*, std::vector<ToldKey>> g_told;  // by graph (g_act_mtx), see uses_tell
static void used_by(uint8_t* graph, int side) {
    std::lock_guard<std::mutex> lk(g_act_mtx);
    g_user[graph] = side;
}
static int script_kind(uint8_t* g) {
    uint8_t* e = *(uint8_t**)(g + 0x58);
    if (!e || (carried_by_player(e) && !is_player(e))) return SCRIPT_PLAIN;
    std::lock_guard<std::mutex> lk(g_act_mtx);
    if (auto it = g_kind.find(g); it != g_kind.end()) return it->second;
    bool holds = false, use = false, attack = false, music = false, gun = false;
    for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i) {
        const std::string& n = block_name((*(uint8_t***)(g + 8))[i]);
        music |= n.rfind("actions/music/", 0) == 0;
        holds |= script_holds(n);
        use |= starts_with(n, {"triggers/entity/use[", "triggers/entity/on use"});
        attack |= n == "scripts/triggers/start script";
        gun |= n == kGunMode;
    }
    holds |= gun && use;  // one that a player can take. The turret on the trolley of l17 seats both, like every scene
    if (is_player(e)) return g_kind[g] = music ? SCRIPT_PLAIN : SCRIPT_BODY;
    const std::string name = entity_name(e + 0xA0);
    attack |= starts_with(name, {"m_lib", "mr_lib", "demon_end_0", "demon_square", "harpy_car", "harpy_new", "harpy_zabor", "roof_harpy", "lurker_hole",
                                 "l19_lurker_hole", "trap_fall", "anom_", "ameba_death", "npc_killer", "npc_soldier_"}) || name == "demon_end";
    // Story scenes that a player starts: both take part
    const bool scene = starts_with(name, {"end_scene", "final_scene", "vs_final", "vs_door_scene", "vs_hunter", "vs_han_role", "vs_initialize", "vs_trolley_hiding"});
    return g_kind[g] = !holds ? SCRIPT_PLAIN : use && !scene ? SCRIPT_OWNED : attack && !use ? SCRIPT_ATTACK : SCRIPT_SCENE;
}
// The block "kulemet mode" of the gun this player sits at, if that gun seats both: the turret of l17
static uint8_t* seat_of_both(uint8_t* e) {
    uint8_t* gun = e ? parent_of(e) : nullptr;
    uint8_t** h = gun && class_of(gun) == kMountedGun && gun[0x840] && *(uint32_t*)(gun + 0x4A0) == 0x51 ? *(uint8_t***)(gun + 0x4B8) : nullptr;
    uint8_t* mode = h && *h ? *h - 0x88 : nullptr;
    return mode && script_kind(*(uint8_t**)(mode + 0x10)) == SCRIPT_SCENE ? mode : nullptr;
}
// Client: the turret of l17 seats both, and the game saves as soon as they sit there. Who comes back to that checkpoint has a new body, which no script put on the gun. It is hung there as
// the host's is, and takes the gun as with the script's "kulemet mode" (vtbl+0xE88: the first player found on it). The stages of that, weapon away 0x81 and hands on the gun 0x82, are over in the save.
static bool turret_seat(uint8_t* me, uint8_t* host, uint8_t* gun) {
    uint8_t* mode = seat_of_both(host);
    if (!mode) return false;
    sit_with(me, host, gun);
    detach(host);
    gun[0x4B3] = 0;
    ((void(__fastcall*)(uint8_t*, uint8_t*, uint8_t))(*(void***)gun)[0xE88 / 8])(gun, mode, 1);
    *(uint32_t*)(gun + 0x4A0) = 0x51;
    LOG_INFO("engine: ride: at our own turret");
    return true;
}
// A personal block gets called. g_act_mtx held; +0x20 = activate, +0x30 = deactivate, in triggers +0x40 and +0x50
static void own_note(Owned& o, uint8_t* b, size_t pin) {
    const std::string& n = block_name(b);
    const uint8_t bit = n == "actions/player/civil mode" ? 1 : n == "actions/player/attach camera" ? 2 : 0;
    if (pin == 0x20) o.held |= bit;
    if (pin == 0x30) o.held &= ~bit;
    if (pin == 0x20 && starts_with(n, {"actions/entity/attach", "actions/entity/detach"}) && class_of(*(uint8_t**)(*(uint8_t**)(b + 0x10) + 0x58)) == kMountedGun)
        o.held = n == "actions/entity/attach" ? o.held | 4 : o.held & ~4;
    if (my_side() || (pin > 0x50 && pin != 0xC8)) return;  // +0xC8 = "is somebody in the zone"
    o.asked.erase(std::remove_if(o.asked.begin(), o.asked.end(), [&](Asked& a) { return a.block == b; }), o.asked.end());
    o.busy = GetTickCount64();
    o.asked.push_back({b, (uint16_t)pin, o.busy});
}
static void link_send(uint8_t* b, size_t off, int to) {  // to the owner of the script, or to the host
    ActKey k;
    if (!act_key(b, &k)) return;
    k.pad = (uint16_t)off;
    engine_msg_send(MSG_LINK, &k, sizeof(k), to ? 1u << to : kAll);
    char h[16];
    snprintf(h, sizeof(h), " +%X", k.pad);
    std::lock_guard<std::mutex> lk(g_act_mtx);
    if (g_act_logged++ < 20000) LOG_INFO("link to the partner: " + act_str(block_name(b), k) + h);
}
static void __fastcall link_run(Link* l) {
    uint8_t* b = l->block;
    switch (l->kind) {
    case LINK_IN: {
        const size_t off = (uint8_t*)l->pin - b;
        bool ghost;
        int owner;
        { std::lock_guard<std::mutex> lk(g_act_mtx); Owned& o = g_owned[*(uint8_t**)(b + 0x10)]; own_note(o, b, off); ghost = o.ghost != 0, owner = o.owner; }
        if (!ghost || off == 0x30 || off == 0x50) link_send(b, off, owner);  // a new body only has to be let go
        return;
    }
    case LINK_GATE: if (g_link_from != l->src) return; break;
    case LINK_OUT: link_send(l->src, l->off, 0); if (!l->personal) return; break;
    default: return;
    }
    ((void(__fastcall*)(uint8_t*))l->pin[1])(b);
}
static void links_in(Owned& o) {  // g_act_mtx held
    if (o.links.empty()) return;
    const size_t each = 24;  // mov rcx, link; mov rax, link_run; jmp rax
    o.code = (uint8_t*)VirtualAlloc(nullptr, o.links.size() * each, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!o.code) { o.links.clear(); return; }
    uint8_t* c = o.code;
    for (Link& l : o.links) {
        Link* self = &l;
        void* run = (void*)&link_run;
        memcpy(c, "\x48\xB9", 2); memcpy(c + 2, &self, 8);
        memcpy(c + 10, "\x48\xB8", 2); memcpy(c + 12, &run, 8);
        memcpy(c + 20, "\xFF\xE0", 2);
        l.code = c;
        c += each;
        *l.at = (uint8_t**)&l;
    }
}
static void links_out(Owned& o) {  // g_act_mtx held
    for (Link& l : o.links) *l.at = l.pin;
    if (o.code) VirtualFree(o.code, 0, MEM_RELEASE);
}
// Host: whom a takedown of the partner protects from dying before its end (the block of that script, the guard's id).
static std::vector<std::pair<uint8_t*, uint16_t>> g_guarded;  // g_act_mtx
static std::unordered_map<uint8_t*, uint32_t> g_partner_sees;  // host: triggers whose thing a guest looks at, a bit for each, see look_told (g_act_mtx)
static std::unordered_map<uint8_t*, int> g_looked;   // host, by graph: whose player looked last, see turns_to (g_act_mtx)
struct Visit { uint8_t came; uint64_t at, waits; bool untold, left; };  // see zone_visit. came: who was there since it was set off, a bit for each player; at: when that was; waits: since when; left: its lift has gone; untold: end_waits
struct EndWait { uint8_t* trigger; int by; uint64_t since; uint32_t clock; float at[3]; bool told; };  // see end_waits. by: who is there
struct Fired { uint8_t* trigger; int by; uint64_t at; };                                     // see wall_waits
struct Wall { uint8_t *block, *trigger; int side; ActKey k; uint64_t tell; };                // see wall_waits. side: in whose game it is still open; tell: when to say so, 0 = done
static std::unordered_map<uint8_t*, uint8_t> g_rule;   // see story_rule. These are the host's, by trigger or block (g_act_mtx)
static std::unordered_map<uint8_t*, bool> g_hurts;     // see hurts
static std::unordered_map<uint8_t*, std::array<uint64_t, 2 * kSlots>> g_struck;  // when each player last walked into a zone with a blow, and (+ kSlots) out of it as the last one, see struck
static std::unordered_map<uint8_t*, std::set<uint8_t*>> g_own_place;  // both games, by graph: such triggers and all that they lead to, see own_place
static std::unordered_map<uint8_t*, Visit> g_visits;
static std::vector<EndWait> g_ends;
static Fired g_fired = {}, g_rode = {};  // g_rode: the last zone of a ride that was set off
static std::vector<Wall> g_walls;
struct Wagon { uint8_t* zone; int in, out; bool here; };  // see wagons_note. The platforms that "Enter" and "Leave" lead to, -1 = none; here: our player is in there
static std::vector<Wagon> g_wagons;                       // both games: of the script that put us on a platform last (g_act_mtx)
static void graph_forget(uint8_t* g) {  // it gets destroyed; its blocks still exist
    std::lock_guard<std::mutex> lk(g_act_mtx);
    const auto of = [g](uint8_t* b) { return b && *(uint8_t**)(b + 0x10) == g; };
    std::erase_if(g_rule, [&](auto& r) { return of(r.first); });
    std::erase_if(g_hurts, [&](auto& h) { return of(h.first); });
    std::erase_if(g_struck, [&](auto& z) { return of(z.first); });
    std::erase_if(g_visits, [&](auto& v) { return of(v.first); });
    std::erase_if(g_walls, [&](Wall& w) { return of(w.block) || of(w.trigger); });
    std::erase_if(g_wagons, [&](Wagon& w) { return of(w.zone); });
    std::erase_if(g_ends, [&](EndWait& w) { return of(w.trigger); });
    if (of(g_fired.trigger)) g_fired = {};
    if (of(g_rode.trigger)) g_rode = {};
    std::erase(g_listen_new, g);
    for (auto& [signal, l] : g_listen) if (std::erase_if(l, [g](auto& t) { return t.first == g; })) g_rule.clear();
    std::erase_if(g_guarded, [&](auto& p) { return *(uint8_t**)(p.first + 0x10) == g; });
    std::erase_if(g_partner_sees, [&](auto& s) { return of(s.first); });
    g_looked.erase(g);
    g_graphs.erase(g);
    g_level_acts.erase(std::remove_if(g_level_acts.begin(), g_level_acts.end(), [&](uint8_t* b) { return *(uint8_t**)(b + 0x10) == g; }), g_level_acts.end());
    g_kind.erase(g);
    g_user.erase(g);
    g_told.erase(g);
    g_effect.erase(g);
    g_own_place.erase(g);
    g_attacks.erase(g);
    g_before.erase(g);
    g_prey.erase(g);
    auto it = g_owned.find(g);
    if (it == g_owned.end()) return;
    links_out(it->second);
    g_owned.erase(it);
    g_owned_n = g_owned.size();
}
// In single player a death loads the last save. So the script of a monster never goes on after one: its locks stay shut, and
// the next grab would hold a player for good (seen: a pack stood around the partner and none attacked). After a death of
// the partner each such script goes back to what it was before the grab.
static int attack_runs(uint8_t* g) {  // -1 = not the script of a monster's attack
    // Its attacks are in the unit (entity+0xA38): +0x1A70 array of 72 bytes each, u16 +0x1A7A how many; in each +0x14 flags
    // (4 = runs), +0x40 the handle of its script
    __try {
        uint8_t* e = *(uint8_t**)(g + 0x58);
        if (!e || !is_creature(e)) return -1;  // a falling floor
        uint8_t* unit = *(uint8_t**)(e + 0xA38);
        if (!unit || (*(uint8_t***)unit)[0x78 / 8] != (uint8_t*)GetModuleHandleA(nullptr) + 0x3B8EB0) return -1;  // a soldier: has no such list
        uint8_t* a = *(uint8_t**)(unit + 0x1A70);
        for (int i = *(uint16_t*)(unit + 0x1A7A); i-- > 0; a += 72)
            if (uint8_t** h = *(uint8_t***)(a + 0x40); h && *h == g) return *(uint32_t*)(a + 0x14) >> 2 & 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return -1;
}
static bool trigger_on(uint8_t* b) { return b[0x60] == 1 || b[0x60] == 2; }  // on, switching on
static std::vector<Kept> script_state(uint8_t* g, bool personal) {  // g_act_mtx held
    std::vector<Kept> v;
    for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i) {
        uint8_t* b = (*(uint8_t***)(g + 8))[i];
        const std::string& n = block_name(b);
        if (n.rfind("logic/lockers", 0) == 0) v.push_back({b, 0x52, 2, *(uint16_t*)(b + 0x52)});  // bit 0 = locked
        else if (n.rfind("logic/counter", 0) == 0) v.push_back({b, 0x20, 4, *(uint32_t*)(b + 0x20)});
        else if (n == "logic/BOOL OPS[O]/and-2[A]" || n == "logic/BOOL OPS[O]/or-2") v.push_back({b, 0xC0, 2, *(uint16_t*)(b + 0xC0)});
        else if (n == "logic/delay[D]") v.push_back({b, 0x30, 1, b[0x30]});  // may be started
        else if (n.rfind("triggers/", 0) == 0 && (personal || !block_personal(b, true))) v.push_back({b, 0, 0, trigger_on(b)});
    }
    return v;
}
static void script_put_back(uint8_t* g, const std::vector<Kept>& state, std::vector<std::pair<uint8_t*, int>> calls) {  // game thread
    for (const Kept& k : state)
        if (k.size == 1) calls.push_back({k.block, 0x190});  // stop
        else if (!k.size && trigger_on(k.block) != (k.was != 0)) calls.push_back({k.block, k.was ? 0x178 : 0x180});  // activate, deactivate
    for (auto& [b, slot] : calls) ((void(__fastcall*)(uint8_t*))(*(void***)b)[slot / 8])(b);
    for (const Kept& k : state) memcpy(k.block + k.at, &k.was, k.size);
    LOG_INFO("engine: script of " + std::to_string(*(uint16_t*)(*(uint8_t**)(g + 0x58) + 0x108)) + " '" + entity_name(*(uint8_t**)(g + 0x58) + 0xA0) +
             "' is as before the partner's death (" + std::to_string(calls.size()) + " calls)");
}
// Both press E in the same moment: the thing is the first one's for a second. Its script needs a frame or more to get hold of a player. When the
// second one took it over in between, it waited for good for an answer from the wrong game, and a mounted gun was dead for both.
static bool too_late(uint8_t* g, int player) {
    std::lock_guard<std::mutex> lk(g_act_mtx);
    auto it = g_owned.find(g);
    const bool late = it != g_owned.end() && it->second.owner != player && GetTickCount64() - it->second.used < 1000;
    if (late) LOG_INFO("engine: the other player was first");
    return late;
}
// The same for a used thing that never lets go of the partner who is gone: l09's door after a lost fight, l33's crane without somebody at the
// controls. In single player that is the end of the game, here nobody could use it again. Each game notes its own copy just before a use.
static void use_begins(uint8_t* g) {
    if (script_kind(g) != SCRIPT_OWNED) return;
    std::lock_guard<std::mutex> lk(g_act_mtx);
    if (auto it = g_owned.find(g); it == g_owned.end() || !it->second.held) g_before[g] = script_state(g, true);
}
static std::vector<Kept> before_use(uint8_t* g) {  // g_act_mtx held
    auto it = g_before.find(g);
    std::vector<Kept> state = it != g_before.end() ? it->second : std::vector<Kept>();
    for (Kept& k : state) if (k.at == 0xC0) k.was |= *(uint16_t*)(k.block + 0xC0);  // what the story has reached since stays
    return state;
}
static void use_undone(uint8_t* g) {  // game thread
    std::vector<Kept> state;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        state = before_use(g);
        g_before.erase(g);
    }
    if (!state.empty()) script_put_back(g, state, {});
}
// While the host writes a checkpoint, or its world for a joiner (before = true, then false):
// - The scripts of the partner have the engine's pins again. A save keeps the pins, but none of ours: after loading it, nothing that the
//   partner had used by then did anything any more.
// - In a checkpoint, what the partner is using right now, a gun or a shop, has its state from before the use. It would be in use for good,
//   as whoever loads it finds the partner beside the host.
static void swap_used(bool before, bool joins) {  // game thread
    static std::vector<Kept> kept;
    std::lock_guard<std::mutex> lk(g_act_mtx);
    for (auto& [g, o] : g_owned) for (Link& l : o.links) *l.at = before ? l.pin : (uint8_t**)&l;
    if (before) {
        kept.clear();
        for (auto& [g, o] : g_owned)
            if (!joins && o.owner > 0 && o.held) for (const Kept& k : before_use(g)) kept.push_back(k.size ? k : Kept{k.block, 0x60, 1, k.was});
        if (!kept.empty()) LOG_INFO("engine: what the partner is using is saved as before the use");
    }
    for (Kept& k : kept) {
        uint32_t now = 0;
        memcpy(&now, k.block + k.at, k.size), memcpy(k.block + k.at, &k.was, k.size);
        k.was = now;
    }
}
static void attack_keep(uint8_t* g, bool begins = false) {  // g_act_mtx held
    auto it = g_attacks.find(g);
    if (it == g_attacks.end() || it->second.died) return;
    const uint64_t now = GetTickCount64();
    if (begins) it->second.begun = now;
    else if (attack_runs(g) == 1 || now - it->second.begun < 20000) return;  // in the middle of a grab, or just after one
    it->second.state = script_state(g, false);
}
static void attack_restore(uint8_t* g) {  // game thread
    std::vector<std::pair<uint8_t*, int>> calls;
    std::vector<Kept> state;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        auto it = g_attacks.find(g);
        if (it == g_attacks.end() || !it->second.died) return;
        it->second.died = 0;
        state = it->second.state;
        for (uint8_t* b : it->second.on) calls.push_back({b, 0x178});  // deactivate
    }
    script_put_back(g, state, calls);
}
static void own_set(uint8_t* g, int owner);
static void own_send(uint8_t* g, int owner, uint32_t to = kAll);
// RVA 0x730530 (trigger): the "start script" of an attack
static graph_fn_t g_attack_start_orig = nullptr;
static void __fastcall attack_start_hook(uint8_t* trigger) {
    uint8_t* g = *(uint8_t**)(trigger + 0x10);
    if (engine_hosting()) {
        bool ghost;
        {
            std::lock_guard<std::mutex> lk(g_act_mtx);
            auto it = g_owned.find(g);
            ghost = it != g_owned.end() && it->second.ghost;
        }
        if (ghost) { own_set(g, -1); own_send(g, -1); }  // the next victim is somebody else
        attack_restore(g);
        std::lock_guard<std::mutex> lk(g_act_mtx);
        attack_keep(g, true);
    }
    g_attack_start_orig(trigger);
}
static void attacks_partner_dies(int side) {  // host, just before the scripts that wait for his death hear of it
    std::lock_guard<std::mutex> lk(g_act_mtx);
    for (auto& [g, a] : g_attacks) {
        auto it = g_owned.find(g);
        if (it == g_owned.end() || it->second.owner != side) continue;
        if (attack_runs(g) >= 0) attack_keep(g);
        a.died = GetTickCount64();
    }
}
// RVA 0x27D230, vtbl+0x1C0 (player, hit): a hit kills a player
using die_t = uint64_t(__fastcall*)(uint8_t*, void*);
static die_t g_die_orig = nullptr;
static uint64_t __fastcall die_hook(uint8_t* e, void* hit) {
    if (engine_hosting() && g_partner_here && e != controlled() && body_of(side_of(e)) == e) attacks_partner_dies(side_of(e));
    return g_die_orig(e, hit);
}
// Host: a script killed the partner in its own game (a grab, gas). Our scripts that wait for his death hear of it as after a
// hit (RVA 0x21ECB0): list of handlers at +0x3A0, vtbl+0x188 (handler, handle** who).
static void partner_dies(uint8_t* e) {
    attacks_partner_dies(side_of(e));
    *(float*)(e + 0x308) = -1;
    void* nobody = nullptr;
    for (int i = 0; i < *(uint16_t*)(e + 0x3AA); ++i) {
        uint8_t* t = (*(uint8_t***)(e + 0x3A0))[i];
        ((void(__fastcall*)(uint8_t*, void**))(*(void***)t)[0x188 / 8])(t, &nobody);
    }
}
// "The player" is somebody else now: RVA 0x7351A0 (list) looks the entities up again, see player_list_hook. Triggers that
// wait for something to happen to him ("hit", "dies", "is close") wait at his body: out of the list there and into the new one.
static void player_changes(uint8_t* g, bool waiters, bool close) {  // game thread
    std::vector<uint8_t*> players, waiting;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        uint8_t** blocks = *(uint8_t***)(g + 8);
        for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i) {
            if (blocks[i] && ref_kind(blocks[i]) == 1) players.push_back(blocks[i]);
            if (!waiters || !blocks[i] || blocks[i][0x60] != 1 || block_name(blocks[i]).rfind("triggers/", 0) != 0 || block_personal(blocks[i], true)) continue;
            const bool closeness = block_name(blocks[i]) == "triggers/player/object is close";
            bool his = closeness && close;
            for (auto& [c, name] : block_outputs(blocks[i])) {
                if (closeness && strcmp(name, "object") != 0) continue;  // the player can also be what a monster waits for
                int cnt;
                uint8_t*** pins = pins_of(c, &cnt);
                for (int j = 0; j < cnt; ++j) his |= pins[j] && pin_is_ref(pins[j]) && ref_kind(pins[j][0]) == 1;
            }
            if (his) waiting.push_back(blocks[i]);
        }
    }
    auto call = [](uint8_t* b, int slot) { ((void(__fastcall*)(uint8_t*))(*(void***)b)[slot / 8])(b); };
    for (uint8_t* b : waiting) call(b, 0x38);
    for (uint8_t* b : players) ((void(__fastcall*)(uint8_t*))((uint8_t*)GetModuleHandleA(nullptr) + 0x7351A0))(b + 0x30);
    for (uint8_t* b : waiting) call(b, 0x30);
}
static void own_set(uint8_t* g, int owner) {  // game thread; -1 = nobody's
    const int my = my_side();
    size_t personal = 0, links = 0;
    // Its gunner is gone (RVA 0x355530 does the same when the block goes), or it would take nobody any more
    if (uint8_t* gun = *(uint8_t**)(g + 0x58); class_of(gun) == kMountedGun && gun[0x4B3] && owner != my) gun[0x4B3] = 0, *(uint32_t*)(gun + 0x4A0) = 0;
    const bool attack = script_kind(g) == SCRIPT_ATTACK, moved = !my && (std::max)(script_owner(g), 0) != (std::max)(owner, 0);
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        if (auto it = g_owned.find(g); it != g_owned.end()) { links_out(it->second); g_owned.erase(it); }
        const int n = *(uint16_t*)(g + 0x12);
        uint8_t** blocks = *(uint8_t***)(g + 8);
        if (!my && owner >= 0) attack_keep(g);
        if (owner >= 0) {
            Owned& o = g_owned[g];
            o.owner = owner;
            uint8_t* p = owner && !my ? body_of(owner) : nullptr;
            o.body = p ? *(uint16_t*)(p + 0x108) : -1;
            o.busy = o.used = GetTickCount64();
            for (int i = 0; i < n; ++i) if (blocks[i] && block_personal(blocks[i], attack)) o.personal.insert(blocks[i]);
            for (int i = 0; i < n && (my || owner); ++i) {  // the host's own script stays as it is on the host
                if (!blocks[i]) continue;
                const bool from = o.personal.count(blocks[i]) != 0, ahead = my && block_name(blocks[i]) == kGunMode;  // see ran_ahead
                for (auto& [c, name] : block_outputs(blocks[i])) {
                    int cnt;
                    uint8_t*** pins = pins_of(c, &cnt);
                    bool first = true;
                    for (int j = 0; j < cnt; ++j) {
                        if (!pins[j] || pin_is_ref(pins[j])) continue;
                        const bool to = o.personal.count(pins[j][0]) != 0;
                        int kind = -1;  // stays the engine's
                        if (!my) kind = from ? to ? LINK_NONE : LINK_GATE : to ? LINK_IN : -1;
                        else if (owner != my) kind = from || to ? LINK_NONE : -1;
                        else if (from) kind = first ? LINK_OUT : to || ahead ? -1 : LINK_NONE;
                        else if (to) kind = LINK_NONE;
                        first = false;
                        if (kind < 0) continue;
                        o.links.push_back({pins[j][0], nullptr, blocks[i], pins[j], &pins[j], (uint16_t)(c - blocks[i]), (uint8_t)kind, to || ahead});
                    }
                }
            }
            links_in(o);
            personal = o.personal.size(), links = o.links.size();
        }
        g_owned_n = g_owned.size();
    }
    player_changes(g, attack && moved, true);
    char b[160];
    snprintf(b, sizeof(b), "engine: script of %X '%s' belongs to %s (%zu personal blocks, %zu links)", *(uint16_t*)(*(uint8_t**)(g + 0x58) + 0x108),
             entity_name(*(uint8_t**)(g + 0x58) + 0xA0), owner < 0 ? "nobody" : !owner ? "the host" : owner == 1 ? "the client" : "another client", personal, links);
    LOG_INFO(b);
}
static void own_send(uint8_t* g, int owner, uint32_t to) {  // host
    ActKey k;
    if (!act_key(**(uint8_t***)(g + 8), &k)) return;
    k.index = (uint16_t)owner;
    engine_msg_send(MSG_OWN, &k, sizeof(k), to);
}
// Host: a player sets off this script. False = not now. Alone as well: a partner who joins in the middle must not get the
// host's camera or bare hands.
static uint8_t* other_body();
static bool takes_view(uint8_t* g) {
    std::lock_guard<std::mutex> lk(g_act_mtx);
    for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i) if (block_name((*(uint8_t***)(g + 8))[i]) == "actions/player/attach camera") return true;
    return false;
}
static bool script_start(uint8_t* g, int player) {
    const bool host = engine_hosting();
    if (!host && !engine_client_in_session()) return true;
    const int kind = script_kind(g);
    if (kind == SCRIPT_SCENE && player && takes_view(g)) {
        // It moves both players: not while the host is somewhere else. The partner's game asks itself first, a little stricter: its copy of
        // the trigger works on its own and would be used up when the host comes. Hunter's box in l01 takes no view: who opens it has its
        // loot, and an empty box can't be used again, so a refusal would stop the story.
        uint8_t *me = controlled(), *other = body_of(host ? player : 0);
        float d2 = me && other ? 0 : 1e9f;
        for (int i = 0; me && other && i < 3; ++i) { float d = *(float*)(me + 0xF0 + 4 * i) - *(float*)(other + 0xF0 + 4 * i); d2 += d * d; }
        if (d2 < (host ? 100 : 81)) return true;
        if (host) notice(player, NOTICE_SCENE);
        else coop_notice(notice_text(NOTICE_SCENE));
        return false;
    }
    if (!host || kind == SCRIPT_PLAIN || kind == SCRIPT_BODY || kind == SCRIPT_SCENE) return true;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        auto it = g_owned.find(g);
        if (it != g_owned.end() && it->second.owner == player && !it->second.ghost) { it->second.used = GetTickCount64(); return true; }
        if (it != g_owned.end() && (it->second.held || it->second.ghost)) return false;  // the other player is at it
        // In the middle of a grab, too: a demon's script protects its prey from its own first blow and takes hold a quarter of a second later. When the demon
        // turned to the other player in between, the protection was for one and the blow for the other.
        if (auto a = g_attacks.find(g); it != g_owned.end() && a != g_attacks.end() && std::any_of(a->second.on.begin(), a->second.on.end(), [](uint8_t* b) {
            return starts_with(block_name(b), {"actions/entity/death protection", "actions/engine/disable save"}); })) return false;
        // A trap takes a moment to grab the first one who walked in
        if (it != g_owned.end() && kind == SCRIPT_ATTACK && unit_enemy(*(uint8_t**)(g + 0x58)) < 0 && GetTickCount64() - it->second.busy < 3000) return false;
    }
    own_set(g, player);
    own_send(g, player);
    return true;
}
// RVA 0x3B7060 (unit, state message), client: the upper half of the second dword is the number of a jump or motion, or with
// bit 9 the id of the creature's enemy. The game sets an enemy it knows and skips the rest, but it took the id of an unknown
// one (the partner's old body, just removed) for the number of a jump: crash at RVA 0x2F7C0F.
static uint64_t(__fastcall* g_unit_state_orig)(uint8_t*, uint32_t*) = nullptr;
// RVA 0x3B6C20 (unit, state message), host: the message's writer. Bit 7 of the second dword says that a script's motion loops, but
// for people the game then uses it for "is shooting" (RVA 0x513850): on the client they stood still at the end of the motion. Bit 15
// is free and carries it.
static uint64_t(__fastcall* g_unit_tell_orig)(uint8_t*, uint32_t*) = nullptr;
static bool script_motion(const uint32_t* msg) { return (msg[0] >> 13 & 0xFF) == 0x59; }
static uint64_t __fastcall unit_tell_hook(uint8_t* unit, uint32_t* msg) {
    const uint64_t r = g_unit_tell_orig(unit, msg);
    if (script_motion(msg)) msg[1] = (msg[1] & ~0x8000u) | (msg[1] & 0x80) << 8;
    return r;
}
// It also plays the host's motion whenever its number (first dword, bits 21-25, unit+0xA39; jumps +0xA3A) is a new one. The
// enemy our player just takes from behind moves as our own script says: the host is a moment late and still tells the motion
// before, and the scene then waited for the end of its own for good.
// Command 0x4B, "be in this body state" (names at unit+0x858 now, +0x860 wanted), only says what is wanted, and carrying it out (RVA
// 0x2F9340) is a part of the creature's thinking, which the client does not do: Bourbon held his hand up for half a minute.
// Where the message names no state the game takes "idle" or "move" by the creature's speed, also for somebody wounded, scared or at
// a mounted gun. MSG_POSE brings the host's state, see state_take.
static bool other_state(uint8_t* e);
static bool ours_holds(uint8_t* e) {  // a trigger of our player's own script holds it, see hold_hook
    uint8_t* me = controlled();
    for (uint16_t i = 0; me && is_creature(e) && i < *(uint16_t*)(e + 0x70A); ++i) {
        uint8_t* g = *(uint8_t**)((*(uint8_t***)(e + 0x700))[i] + 0x10);
        if (g && *(uint8_t**)(g + 0x58) == me) return true;
    }
    return false;
}
// RVA 0x2F1060 (unit) counts its orders in unit+0xA39. On the client the script actions that the host passes on give orders too, and the host's next message is often still from before them: its
// number was not the client's, so the old motion began again or the body went idle, and a frame or two later the new motion faded in from there. Such a message says nothing new.
static void(__fastcall* g_unit_count_orig)(uint8_t*) = nullptr;
static void __fastcall unit_count_hook(uint8_t* unit) {
    if (local_slot() >= 1) {
        std::lock_guard<std::mutex> lk(g_orders_mtx);
        g_orders[unit].at = game_clock();
    }
    g_unit_count_orig(unit);
}
static bool before_own_order(uint8_t* unit, uint8_t number, bool tells = false) {
    std::lock_guard<std::mutex> lk(g_orders_mtx);
    Order& o = g_orders[unit];
    const bool old = o.told == number && game_clock() - o.at < 1000;
    if (tells) o.told = number;
    return old;
}
static uint64_t __fastcall unit_state_hook(uint8_t* unit, uint32_t* msg) {
    if (msg[1] & 0x200) return 1;
    uint8_t* e = *(uint8_t**)(unit + 8);
    if (before_own_order(unit, msg[0] >> 21 & 0x1F, true) || ours_holds(e)) {
        unit[0xA39] = msg[0] >> 21 & 0x1F;
        unit[0xA3A] = msg[1] >> 2 & 0x1F;
        return 1;
    }
    uint32_t as[2] = {msg[0], msg[1]};
    if (script_motion(msg)) as[1] = (msg[1] & ~0x80u) | (msg[1] >> 8 & 0x80);
    const uint64_t r = g_unit_state_orig(unit, as);
    if ((msg[0] >> 13 & 0xFF) == 0x4B && *(void**)(unit + 0x858) != *(void**)(unit + 0x860))
        ((void(__fastcall*)(uint8_t*))((uint8_t*)GetModuleHandleA(nullptr) + 0x2F9340))(unit);
    return r || other_state(e);
}
// Scripts of things and zones that do nothing but make an effect mean whoever comes by or uses them. What only the walker feels (insects
// and drops on the visor, a shake) runs in each game for its own player. The rest runs on the host for either one: webs, tin cans and glass
// underfoot, lianas that strike, rope traps, the floor and walls of the dream in l36 that come up in front of the player, deadly pits. Not
// where something only vanishes behind the player: that is the story's, see story_rule.
enum { EFFECT_NO, EFFECT_WALKER, EFFECT_WORLD };
static const std::initializer_list<const char*> kDeadly = {"player_fall", "player_dead_by_", "lur_hole"};  // signals: they end the host's game
static bool moves_itself(uint8_t* b) {  // g_act_mtx held. RVA 0xBC9538: the block for the script's own thing
    for (auto& [c, name] : block_outputs(b)) {
        int n;
        uint8_t*** pins = pins_of(c, &n);
        if (strcmp(name, "target") == 0) return n == 1 && pins[0] && *(uint8_t**)pins[0][0] == (uint8_t*)GetModuleHandleA(nullptr) + 0xBC9538;
    }
    return false;
}
static const char* block_text(uint8_t* b, int at);
static int script_effect(uint8_t* g) {
    uint8_t* e = g ? *(uint8_t**)(g + 0x58) : nullptr;
    if (!e || is_creature(e) || carried_by_player(e) || script_kind(g) != SCRIPT_PLAIN) return EFFECT_NO;
    std::lock_guard<std::mutex> lk(g_act_mtx);
    if (auto it = g_effect.find(g); it != g_effect.end()) return it->second;
    int& r = g_effect[g] = EFFECT_NO;
    const bool trap = starts_with(entity_name(e + 0xA0), {"vs_trap", "trap_dummy_use", "alarm_bell"});
    bool comes = false, used = false, felt = false, world = false, shows = false, gone = false, leaves = false, hits = false;
    for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i) {
        uint8_t* b = (*(uint8_t***)(g + 8))[i];
        const std::string& n = block_name(b);
        comes |= starts_with(n, {"triggers/zone/player", "triggers/player/object is close"});
        if (int k; n.rfind("triggers/zone/player", 0) == 0) pins_of(b + 0x70, &k), leaves |= k > 0;
        used |= starts_with(n, {"triggers/entity/use", "triggers/entity/on use"});
        if (starts_with(n, {"trade/", "triggers/player/is milestone"})) return r;  // milestone = the lighter burns, see asks_host
        if (n.rfind("actions/", 0) != 0 || trap) continue;
        const bool sound = n.rfind("actions/entity/play[P]/sound", 0) == 0;
        if (starts_with(n, {"actions/engine/play hud particles", "actions/player/play camera-effect", "actions/player/gasmask hit"}) ||
            (sound && aims_at(b) < 2 && !*(int*)(b + 0xB4))) felt = true;  // a sound at the player that creatures don't hear (ai_sound_type)
        else if (n.rfind("actions/entity/destroy", 0) == 0) gone = true;
        else if (n == "actions/engine/signal[S]" ? !starts_with(block_text(b, 0x38), {"ach_", "web_burn"}) && !starts_with(block_text(b, 0x38), kDeadly) :
                 n == "actions/entity/move[M]" ? !moves_itself(b) : n == "actions/entity/play[P]/motion control" ||
                 !starts_with(n, {"actions/entity/play[P]/", "actions/ext/play_particles", "actions/entity/turn light", "actions/entity/set dao value", "actions/entity/hit", "actions/physics/p-force"})) return r;
        else world = true, hits |= n.rfind("actions/entity/hit", 0) == 0 && aims_at(b, false) & 1, shows |= sound || starts_with(n, {"actions/entity/play[P]/motion", "actions/entity/play[P]/particles", "actions/ext/play_particles"});
    }
    if (leaves && hits) return r;  // l15's kill zone hits until the player leaves, see struck
    if (comes || used) r = trap || shows || (world && !gone) ? EFFECT_WORLD : !felt || world ? EFFECT_NO : used ? EFFECT_WORLD : EFFECT_WALKER;
    return r;
}
static std::vector<uint8_t**> gun_pins(uint8_t* b, const char* output) {  // g_act_mtx held. What "kulemet mode" sets off with one of its outputs
    std::vector<uint8_t**> v;
    if (!b || block_name(b) != kGunMode) return v;
    for (auto& [c, name] : block_outputs(b)) {
        int n;
        uint8_t*** pins = pins_of(c, &n);
        for (int i = 0; strcmp(name, output) == 0 && i < n; ++i) if (pins[i] && !pin_is_ref(pins[i])) v.push_back(pins[i]);
    }
    return v;
}
// Places where only whoever is there sees, hears or feels something: light and colours of indoors and outdoors (l19, l22, l24, l33), snow on the visor,
// slow steps on a climb (l22), the gun put away (l19), a ghost close by (l14). "Enter" and "Leave" lead to nothing else there, and nothing but a signal
// leads to that. Each game does it for its own player.
// The same at a gun that seats both (the turret of l17): barrel, hands, shaking and sound follow whoever fires, and the stand under it turns with the keys of whoever sits there.
static bool own_place(uint8_t* b) {
    uint8_t *g = *(uint8_t**)(b + 0x10), *e = g ? *(uint8_t**)(g + 0x58) : nullptr;
    const int kind = e ? script_kind(g) : 0;
    if (!e || is_player(e) || carried_by_player(e) || (kind != SCRIPT_PLAIN && kind != SCRIPT_SCENE)) return false;
    std::lock_guard<std::mutex> lk(g_act_mtx);
    if (auto it = g_own_place.find(g); it != g_own_place.end()) return it->second.count(b) != 0;
    const auto leads = [](uint8_t* from, auto&& to) {
        for (auto& [c, name] : block_outputs(from)) {
            int n;
            uint8_t*** pins = pins_of(c, &n);
            for (int i = 0; i < n; ++i) if (pins[i] && !pin_is_ref(pins[i])) to(pins[i]);
        }
    };
    const std::vector<uint8_t*> blocks(*(uint8_t***)(g + 8), *(uint8_t***)(g + 8) + *(uint16_t*)(g + 0x12));
    std::vector<std::vector<uint8_t*>> zones;  // the trigger first
    for (uint8_t* t : blocks) {
        int enters = 0, leaves = 0;
        if (t && class_of(t) == 0xBBB090) pins_of(t + 0x20, &enters), pins_of(t + 0x70, &leaves);
        if (!enters || !leaves) continue;
        std::vector<uint8_t*> all = {t};
        bool felt = true;
        for (size_t i = 0; felt && i < all.size(); ++i)
            leads(all[i], [&](uint8_t** pin) {
                felt &= starts_with(block_name(pin[0]), {"logic/lockers", "logic/random", "logic/delay", "actions/engine/set environment", "actions/play color cube", "actions/player/luminocity",
                                                         "actions/engine/play hud particles", "actions/player/play camera-effect", "actions/player/movement", "actions/player/civil mode"}) ||
                        (block_name(pin[0]).rfind("actions/entity/play[P]/sound", 0) == 0 && aims_at(pin[0]) & 1);
                if (std::find(all.begin(), all.end(), pin[0]) == all.end()) all.push_back(pin[0]);
            });
        if (felt) zones.push_back(all);
    }
    std::set<uint8_t*> led;  // to which something leads: the others never run, if they are no triggers
    for (uint8_t* t : blocks) if (t) leads(t, [&](uint8_t** pin) { led.insert(pin[0]); });
    std::set<uint8_t*>& own = g_own_place[g];
    for (size_t was = SIZE_MAX; was != zones.size();) {  // what else leads there takes a zone out, and that one perhaps the next
        was = zones.size();
        own.clear();
        for (auto& all : zones) own.insert(all.begin(), all.end());
        for (uint8_t* t : blocks)
            if (t && !own.count(t) && (block_name(t).rfind("triggers/", 0) != 0 ? led.count(t) != 0 : block_name(t).rfind("triggers/engine/signal", 0) != 0))
                leads(t, [&](uint8_t** pin) { std::erase_if(zones, [&](auto& all) { return std::find(all.begin(), all.end(), pin[0]) != all.end(); }); });
    }
    const auto behind = [&](uint8_t* from) {
        std::vector<uint8_t*> all = {from};
        for (size_t i = 0; i < all.size(); ++i) leads(all[i], [&](uint8_t** pin) { if (std::find(all.begin(), all.end(), pin[0]) == all.end()) all.push_back(pin[0]); });
        return all;
    };
    bool gun = false;
    for (uint8_t* t : blocks)
        for (const char* output : {"fire_start", "fire_end", "on_shot", "empty_click"})
            for (uint8_t** pin : gun_pins(t, output))
                if (kind == SCRIPT_SCENE) {  // not a soldier's gun: the host fires that one
                    gun = true;
                    for (uint8_t* c : behind(pin[0])) own.insert(c);
                }
    for (uint8_t* t : blocks) {
        if (!gun || !t || block_name(t) != "triggers/player/input") continue;
        const std::vector<uint8_t*> all = behind(t);
        if (all.size() > 1 && std::all_of(all.begin(), all.end(), [](uint8_t* c) { return starts_with(block_name(c), {"triggers/player/input", "logic/lockers", "station/kulemet/station stand mode", "actions/entity/play[P]/sound"}); }))
            own.insert(all.begin(), all.end());
    }
    return own.count(b) != 0;
}
static bool only_felt(const std::string& name, uint8_t* a) {  // if something vanishes there, the host does it
    const int effect = script_effect(*(uint8_t**)(a + 0x10));
    return effect == EFFECT_NO ? own_place(a) : effect == EFFECT_WALKER && name.rfind("actions/entity/destroy", 0) != 0;
}
// Webs that bar the way (web_obst_start_...) burn when the player stands there with the lighter lit and faces them, and of that only the
// player's own game knows. What the partner's copy of such a script wants to do then, it asks the host to do (kAsks for an entity).
static const uint16_t kAsks = 0xFFFF;
static bool act_goes_on(const uint8_t* act) { return *act < kActSeen && *(const uint16_t*)(act + 7) != kAsks; }  // a record of MSG_ACT
static bool asks_host(uint8_t* g) {
    uint8_t* e = g ? *(uint8_t**)(g + 0x58) : nullptr;
    return e && !is_player(e) && starts_with(entity_name(e + 0xA0), {"web_obst"});
}
// The plain script of an enemy or an animal, or one of those: whichever player comes will do. Not where it begins a grab or a scene: those
// take the player the monster is after, or the host.
static bool either_player(uint8_t* g) {
    uint8_t *of = g ? *(uint8_t**)(g + 0x58) : nullptr, *me = controlled();
    if (!me || !of || is_player(of)) return false;
    if (!is_creature(of)) return script_effect(g) == EFFECT_WORLD;
    return script_kind(g) == SCRIPT_PLAIN &&
        (*(uint8_t**)of == (uint8_t*)GetModuleHandleA(nullptr) + 0xA8AB40 ||  // rats and bats, the harmless ones too
         ((uint32_t(__fastcall*)(uint8_t*, uint8_t*))(*(void***)of)[0x318 / 8])(of, me));  // no enemy of ours: the story's, the host decides
}
static int nearest(uint8_t* of) {  // host: whose player is nearest to this
    uint8_t* me = of ? controlled() : nullptr;
    int side = 0;
    float d = me ? apart2(me, (float*)(of + 0xF0)) : 0;
    for (int s = 1; me && s < kSlots; ++s)
        if (const uint8_t* p = body_of(s); lives(p) && apart2(p, (float*)(of + 0xF0)) < d) side = s, d = apart2(p, (float*)(of + 0xF0));
    return side;
}
// Is this living player in a zone that the trigger "zone/player" watches ("target", +0x98)? The zone (vtbl+0x670 of the entity: null if it
// is none) keeps who is in it at +0x278, 16 bytes each, count u16 +0x282, a new one last: with "before" only those who were there earlier.
static bool in_its_zone(uint8_t* trigger, uint8_t* body, void* before = nullptr) {
    if (!body || *(float*)(body + 0x308) <= 0) return false;
    for (int i = 0, id; (id = act_target_id(trigger, i, 0x98)) >= 0; ++i)
        if (uint8_t* e = entity_by_id(id))
            if (uint8_t* z = ((uint8_t*(__fastcall*)(uint8_t*))(*(void***)e)[0x670 / 8])(e))
                for (int j = 0; j < *(uint16_t*)(z + 0x282); ++j) {
                    void* in = *(void**)(*(uint8_t**)(z + 0x278) + j * 16);
                    if (in == before) break;
                    if (in == *(void**)(body + 0xA0)) return true;
                }
    return false;
}
// The story hears whichever player comes first: people speak or walk on, enemies wake, a checkpoint, the next task. What a trigger sets off
// tells which ones those are: followed through logic, signals and the ends of actions, not through triggers that are only switched on. The
// host's alone are where somebody may die or be hurt later on, and what switches a deadly zone on at once, with that zone: the radio room of
// l36 turns the shaft of the tower into a deadly fall, and the other one may still be on the way up in there.
enum : uint8_t { RULE_HOST, RULE_STORY, RULE_END, RULE_RIDE, RULE_DEATH };  // END: the way out of a level, RIDE: a lift or a train: both have to be there. DEATH: see kills
constexpr uintptr_t kPlatformAttach = 0xB9F6D8;  // the class of "actions/player/platform_attach"
static const char kSignal[] = "actions/engine/signal[S]", kWall[] = "actions/player/restrictor obstacle", kBlow[] = "actions/entity/hit[H]";
static uint8_t chain_rule(uint8_t* from, bool arms = true);
// Whoever walks into this zone is dead: ghosts, a railcar, an abyss. The story shows it to both, and both go back to the checkpoint. Not where leaving
// again saves them, not through a gate that the zone only opens for later, and not if another zone switches it on at once.
static bool kills(uint8_t* zone) {  // g_act_mtx held
    const uint8_t *exe = (uint8_t*)GetModuleHandleA(nullptr), *g = *(uint8_t**)(zone + 0x10);
    int n;
    uint8_t*** pins = pins_of(zone + 0x70, &n);
    for (int i = 0; i < n; ++i) if (pins[i] && block_name(pins[i][0]).rfind("logic/delay", 0) == 0) return false;
    for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i) {
        uint8_t* t = (*(uint8_t***)(g + 8))[i];
        if (!t || t == zone || class_of(t) != 0xBBB090) continue;
        pins = pins_of(t + 0x20, &n);
        for (int j = 0; j < n; ++j) if (pins[j] && pins[j][0] == zone && pin_does(pins[j], 0)) return false;
    }
    std::vector<std::pair<uint8_t*, int>> todo = {{zone, 0}};
    const auto add = [&](uint8_t* b, int steps) { if (std::none_of(todo.begin(), todo.end(), [&](auto& t) { return t.first == b; })) todo.push_back({b, steps}); };
    for (size_t i = 0; i < todo.size(); ++i) {
        const auto [b, steps] = todo[i];
        if (block_name(b) == kSignal) {
            const std::string text = block_text(b, 0x38);
            if (starts_with(text, kDeadly) || text == "death_from_ghost") return true;
            if (auto it = g_listen.find(text); it != g_listen.end()) for (auto& [of, t] : it->second) add(t, steps);
        }
        if (steps == 5) continue;
        for (auto& [c, name] : block_outputs(b)) {
            if (b == zone && c != zone + 0x20) continue;
            pins = pins_of(c, &n);
            for (int j = 0; j < n; ++j) {
                uint8_t* to = pins[j] && !pin_is_ref(pins[j]) ? pins[j][0] : nullptr;
                const std::string& what = block_name(to);
                if (what.rfind("logic/lockers", 0) == 0 ? pins[j][1] == exe + 0x49C65C : what.rfind("logic/delay", 0) == 0 || (what.rfind("actions/", 0) == 0 && !pin_does(pins[j], 0))) add(to, steps + 1);
            }
        }
    }
    return false;
}
static bool shuts(uint8_t** pin) {  // "lock" of a locker, "1-" to "3-" of an "and" of two or three
    const unsigned cls = class_of(pin[0]);
    const ptrdiff_t at = (uint8_t*)pin - pin[0];
    return pin[1] == (uint8_t*)GetModuleHandleA(nullptr) + 0x49C750 || (cls == 0xBD4A58 && (at == 0x60 || at == 0x70)) || (cls == 0xBD50D8 && at >= 0x70 && at <= 0x90);
}
static uint8_t chain_rule(uint8_t* from, bool arms) {  // g_act_mtx held
    if (arms && class_of(from) == 0xBBB090 && kills(from)) return RULE_DEATH;
    struct At { uint8_t* b; int steps; bool later; };
    std::vector<At> todo = {{from, 0, false}};
    std::set<std::pair<uint8_t*, bool>> seen;  // later or at once
    bool end = false, moves = false, ride = false, trap = false;
    for (size_t i = 0; i < todo.size(); ++i) {
        const At a = todo[i];
        const std::string& n = block_name(a.b);
        if (n == kSignal) {
            const std::string text = block_text(a.b, 0x38);
            if (starts_with(text, kDeadly)) return RULE_HOST;
            end |= a.steps <= 6 && (text == "nextlevel" || text == "new_next_level");
            if (auto it = g_listen.find(text); it != g_listen.end()) for (auto& [g, t] : it->second) if (seen.insert({t, a.later}).second) todo.push_back({t, a.steps, a.later});
        }
        if (n == "actions/engine/show death menu") return RULE_HOST;
        moves |= a.steps <= 6 && starts_with(n, {"actions/player/attach camera", "actions/player/lock camera"});
        ride |= a.steps <= 6 && !a.later && n == "actions/player/platform_attach";
        if (n == kBlow && !a.later && aims_at(a.b, false) & 1) return RULE_HOST;
        if (a.steps == 9) continue;
        for (auto& [c, name] : block_outputs(a.b)) {
            if (a.b == from && c != from + 0x20) continue;  // "Enter", or "in" of "object is close"
            int count;
            uint8_t*** pins = pins_of(c, &count);
            const bool later = a.later || n.rfind("logic/delay", 0) == 0 || (n.rfind("actions/", 0) == 0 && strcmp(name, "start") != 0);
            for (int j = 0; j < count; ++j) {
                uint8_t* to = pins[j] && !pin_is_ref(pins[j]) ? pins[j][0] : nullptr;
                const std::string& what = block_name(to);
                // the input that stops an action (slot 0x178) switches a trigger on
                if (arms && !later && to != from && what.rfind("triggers/zone/player", 0) == 0 && pin_does(pins[j], 0) && !opens_blow(to, nullptr)) {
                    const uint8_t next = chain_rule(to, false);
                    trap |= next == RULE_HOST, ride |= next == RULE_RIDE;  // the last train of l33 asks who is in which wagon when its doors shut
                }
                // Nor does anything come of what shuts a gate (the last scenes of l03, l09 and l36 shut a deadly one when they begin). A zone that locks says which side
                // the player is on: the collapses of l19.
                if (a.b != from && to && shuts(pins[j])) continue;
                if (!what.empty() && what.rfind("triggers/", 0) != 0 && !(what.rfind("actions/", 0) == 0 && pin_does(pins[j], 0)) && !seen.count({to, false}) && seen.insert({to, later}).second)
                    todo.push_back({to, a.steps + 1, later});
            }
        }
    }
    return ride ? RULE_RIDE : end && !moves ? RULE_END : trap ? RULE_HOST : RULE_STORY;
}
static uint8_t story_rule(uint8_t* trigger) {
    uint8_t *g = *(uint8_t**)(trigger + 0x10), *of = *(uint8_t**)(g + 0x58);
    const int kind = script_kind(g);
    if (!of || carried_by_player(of) || (kind != SCRIPT_PLAIN && kind != SCRIPT_SCENE) || script_effect(g) != EFFECT_NO || asks_host(g) || own_place(trigger)) return RULE_HOST;
    std::lock_guard<std::mutex> lk(g_act_mtx);
    for (uint8_t* n : std::exchange(g_listen_new, {}))
        for (int i = 0; !is_player(*(uint8_t**)(n + 0x58)) && i < *(uint16_t*)(n + 0x12); ++i)
            if (uint8_t* b = (*(uint8_t***)(n + 8))[i]; block_name(b).rfind("triggers/engine/signal", 0) == 0) g_listen[block_text(b, 0x70)].push_back({n, b}), g_rule.clear();
    if (auto it = g_rule.find(trigger); it != g_rule.end()) return it->second;
    return g_rule[trigger] = zone_uses(trigger).empty() ? chain_rule(trigger) : RULE_HOST;  // see zone_uses: about each game's own player
}
// A zone that hurts, or that opens the gate in front of a blow: rocks and claws (l24), a bomb (l32), lightning (l12), a closing gate (l14), forbidden ground (l00). It opens
// for the first of the two and closes behind the last, and the blow, with what it does to the picture and the body, is for each who stands in there, see struck.
static bool opens_blow(uint8_t* trigger, uint8_t* blow, uint32_t out) {  // null: any blow at the player; also any other action. out: 0x20 "Enter", 0x70 "Leave"
    std::vector<uint8_t*> from = {trigger};
    for (size_t i = 0; i < from.size(); ++i)
        for (auto& [c, name] : block_outputs(from[i])) {
            if (!i && class_of(trigger) == 0xBBB090 && c != trigger + out) continue;
            int n;
            uint8_t*** pins = pins_of(c, &n);
            for (int j = 0; j < n; ++j) {
                uint8_t* to = pins[j] && !pin_is_ref(pins[j]) ? pins[j][0] : nullptr;
                const std::string& what = block_name(to);
                if (blow ? to == blow : what == kBlow && aims_at(to, false) & 1) return true;
                if (what.rfind("logic/", 0) == 0 && std::find(from.begin(), from.end(), to) == from.end()) from.push_back(to);
            }
        }
    return false;
}
static bool hurts(uint8_t* trigger) {  // the same, but not for grabs, players, and scripts that take whoever came last, see prey_update
    uint8_t *g = *(uint8_t**)(trigger + 0x10), *e = *(uint8_t**)(g + 0x58);
    if (!e || is_player(e) || either_player(g) || script_kind(g) == SCRIPT_ATTACK || script_effect(g) != EFFECT_NO) return false;
    std::lock_guard<std::mutex> lk(g_act_mtx);
    if (auto it = g_hurts.find(trigger); it != g_hurts.end()) return it->second;
    return g_hurts[trigger] = opens_blow(trigger, nullptr);
}
static bool in_harm(uint8_t* g, uint8_t* body) {  // does this player stand in a zone of that script where a blow can come?
    for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i)
        if (uint8_t* t = (*(uint8_t***)(g + 8))[i]; t && class_of(t) == 0xBBB090 && hurts(t) && in_its_zone(t, body)) return true;
    return false;
}
// Game thread: the last script whose lightning strikes who moves or shoots, and who did.
static struct { uint8_t* graph; uint64_t at[kSlots]; } g_stirred = {};
static void stirs(uint8_t* g, int who) {
    if (g_stirred.graph != g) g_stirred = {g};
    g_stirred.at[who] = GetTickCount64();
}
static int struck(uint8_t* b) {  // whom a blow is for, or what comes with one: a bit for each player, 1 = us, 0 nobody any more, -1 it does not come from a zone
    uint8_t* g = *(uint8_t**)(b + 0x10);
    const uint64_t now = GetTickCount64();
    int who = -1, came = 0;  // who stands in such a zone; whoever has just walked into one set it off
    uint64_t left[kSlots] = {};
    if (!g_partner_here) return who;
    { std::lock_guard<std::mutex> lk(g_act_mtx); if (starts_with(block_name(b), {"actions/entity/", "actions/physics/"}) && !(aims_at(b, false) & 1)) return who; }
    for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i) {
        uint8_t* t = (*(uint8_t***)(g + 8))[i];
        if (!t || class_of(t) != 0xBBB090 || !hurts(t)) continue;
        std::lock_guard<std::mutex> lk(g_act_mtx);
        if (!opens_blow(t, b)) continue;
        int leaves, in = 0, there = 0;
        pins_of(t + 0x70, &leaves);
        if (auto it = g_struck.find(t); it != g_struck.end())
            for (int s = 0; s < kSlots; ++s) {
                in |= now - it->second[s] < 300 ? 1 << s : 0;
                if (const uint64_t out = it->second[kSlots + s]; now - out < 1000) left[s] = std::max(left[s], out);
            }
        if (leaves) {
            for (int s = 0; s < kSlots; ++s) there |= in_its_zone(t, body_of(s)) ? 1 << s : 0;
            who = there | (who < 0 ? 0 : who);
        }
        came |= !in ? 0 : leaves ? there : in;
    }
    if (came) who = came;
    if (const auto last = std::max_element(left, left + kSlots); who == 0 && *last && std::count(left, left + kSlots, *last) == 1) who = 1 << (last - left);  // out again a moment ago: in single player the blow would find the player anywhere
    if (who > 0 && who & (who - 1) && g_stirred.graph == g) {
        int stirred = 0;
        for (int s = 0; s < kSlots; ++s) stirred |= now - g_stirred.at[s] < 3000 ? 1 << s : 0;
        if (stirred & who) return stirred & who;
    }
    return who;
}
// RVA 0x4A3C6C ("triggers/entity/velocity" + 0x88, m/s): does it fire? +0x58 the limit, +0x5C what it said last. It asks the host's player only. The lightning of
// l12 strikes whoever moves or shoots while it is over them: each player counts there, and elsewhere the fastest one.
using stir_t = void(__fastcall*)(uint8_t*, float);
static stir_t g_stir_orig = nullptr;
static float g_copy_speed[kSlots] = {};  // m/s, the other players' copies (speed_hook). Their movers stand still, the network moves the body
static void __fastcall stir_hook(uint8_t* ear, float speed) {
    uint8_t *b = ear - 0x88, *g = *(uint8_t**)(b + 0x10), *of = *(uint8_t**)(g + 0x58);
    if (engine_hosting() && g_partner_here && partner_entity() && of && !is_player(of) && [&] { std::lock_guard<std::mutex> lk(g_act_mtx); return aims_at(b) & 1; }()) {
        const bool blow = hurts(b);
        float most = 0;
        for (int s = 0; s < kSlots; ++s) {
            uint8_t* e = body_of(s);
            const float v = !e || (blow && !in_harm(g, e)) ? 0 : s ? g_copy_speed[s] : speed;
            if (blow && v > *(float*)(ear + 0x58)) stirs(g, s);
            most = std::max(most, v);
        }
        speed = most;
    }
    g_stir_orig(ear, speed);
}
// RVA 0x407874 (trigger "zone/player", handle** who): is it the player who entered (asked at RVA 0x49C202) or left? For traps the partner
// counts too, and for monsters "entered" is the first of the two and "left" the last. So it is for things where something goes on as long
// as somebody is inside; else it happens to each who comes.
static who_t g_zone_who_orig = nullptr;
static bool shared_zone(uint8_t* trigger) {  // of a used thing: either player's, and the thing is then about the one who comes
    if (script_kind(*(uint8_t**)(trigger + 0x10)) != SCRIPT_OWNED) return false;
    std::lock_guard<std::mutex> lk(g_act_mtx);
    return world_zone(trigger);
}
static void trails_update() {  // host, every frame
    std::lock_guard<std::mutex> lk(g_act_mtx);
    for (int i = 0; i < kSlots; ++i)
        if (const uint8_t* e = body_of(i); e && (g_trail[i].empty() || apart2(e, g_trail[i].back().at) > 25)) {
            const float* p = (const float*)(e + 0xF0);
            g_trail[i].push_back({{p[0], p[1], p[2]}, GetTickCount64()});
        }
}
static bool was_near(int who, const uint8_t* e, float m, uint64_t from, uint64_t to = UINT64_MAX) {  // was that player so near to it in that time? (g_act_mtx held)
    const auto& t = g_trail[who];
    for (size_t i = 0; i < t.size() && t[i].when <= to; ++i)
        if ((i + 1 == t.size() || t[i + 1].when >= from) && apart2(e, t[i].at) < m * m) return true;
    return false;
}
static void notice(int side, int n) {  // host: one of kNotices, on that player's screen
    const uint8_t b = (uint8_t)n;
    if (side) engine_msg_send(MSG_WAIT, &b, 1, 1u << side);
    else coop_notice(notice_text(n));
}
// A trigger of the story was set off. Whoever did it is ahead, if it can happen only once (+0x90 has counted down to 0; -1 is weather, sounds and the like) and none
// of the others has been at that place since it waits. So nobody is called back to what they have passed, see left_behind.
static void end_over(uint8_t* trigger) { std::erase_if(g_ends, [&](EndWait& w) { return w.trigger == trigger; }); }  // g_act_mtx held
static void story_goes_on(uint8_t* trigger, int by) {
    const uint8_t* who = body_of(by);
    const uint64_t now = GetTickCount64();
    const bool ride = class_of(trigger) == 0xBBB090 && story_rule(trigger) == RULE_RIDE;
    bool ahead;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        Visit& v = g_visits[trigger];
        v.came = 1 << by, v.at = now, v.untold = false, g_fired = {trigger, by, now};
        if (ride) g_rode = g_fired;
        end_over(trigger);
        ahead = who && (class_of(trigger) != 0xBBB090 || *(int*)(trigger + 0x90) >= 0);
        for (int s = 0; ahead && s < kSlots; ++s) ahead = s == by || !was_near(s, who, 20, v.waits);
    }
    if (ahead) g_lead_at = now;
    if (ahead && g_lead.exchange(by) != by) LOG_INFO(std::string("story: the ") + (by ? "partner" : "host") + " is ahead now");
    if (static int logged = 0; logged++ < 2000) {
        ActKey k = {};
        act_key(trigger, &k);
        const int what = act_target_id(trigger, 0, class_of(trigger) == 0xBBB090 ? 0x98 : 0x68);
        uint8_t* e = what >= 0 ? entity_by_id(what) : nullptr;
        LOG_INFO(std::string("story: the ") + (by ? "partner" : "host") + " sets off " + act_str(e ? entity_name(e + 0xA0) : "?", k));
    }
}
// At the way out of a level: near enough. In a lift or a train: in one of its zones (the last train of l32 has one in each wagon), or the doors shut in front of them. Or it carries them
// already: they go from wagon to wagon.
static bool there(uint8_t* trigger, uint8_t* body, const float* at) {
    if (in_its_zone(trigger, body)) return true;
    if (story_rule(trigger) != RULE_RIDE) return at && apart2(body, at) <= 100;
    int on = -1;
    if (body != controlled()) {
        const Other& o = g_others[side_of(body)];
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        if (GetTickCount64() - o.ride_ms < 500) on = o.ride.on;
    } else if (uint8_t* p = platform_of(body)) on = *(uint16_t*)(p + 0x108);
    uint8_t* g = *(uint8_t**)(trigger + 0x10);
    for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i)
        if (uint8_t* b = (*(uint8_t***)(g + 8))[i]; class_of(b) == kPlatformAttach ? on >= 0 && act_target_id(b, 0) == on : class_of(b) == 0xBBB090 && story_rule(b) == RULE_RIDE && in_its_zone(b, body)) return true;
    return false;
}
static int away(uint8_t* trigger, int by, const float* at) {  // a bit for each other player who is not there
    int m = 0;
    for (int s = 0; s < kSlots; ++s) if (uint8_t* e = s == by ? nullptr : body_of(s); e && !there(trigger, e, at)) m |= 1 << s;
    return m;
}
// The way out of a level, a lift or a train waits until all are there, 20 s at most, so that whoever still looks around can come by themselves.
static bool end_waits(uint8_t* trigger, int by) {
    uint8_t* who = body_of(by);
    if (!who || !away(trigger, by, (float*)(who + 0xF0))) return false;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        if (std::any_of(g_ends.begin(), g_ends.end(), [&](EndWait& w) { return w.trigger == trigger; })) return true;
        g_ends.push_back({trigger, by, GetTickCount64(), game_clock()});
        g_visits[trigger].untold = true;
        memcpy(g_ends.back().at, who + 0xF0, 12);
    }
    LOG_INFO(std::string("story: the ") + (by ? "partner" : "host") + " is at the way out or on a ride, waiting for the other one" + (g_guests_here > 1 ? "s" : ""));
    return true;
}
static void end_update() {  // host, every frame
    std::vector<EndWait> waits;
    EndWait say = {};  // who hears that it waits; not if the other one is right behind, and once for all that wait (two zones in one place at the end of l22)
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        waits = g_ends;
        for (EndWait& w : g_ends)
            if (!w.told && GetTickCount64() - w.since > 700) {
                if (std::none_of(g_ends.begin(), g_ends.end(), [](EndWait& o) { return o.told; })) say = w;
                w.told = true;
            }
    }
    if (say.trigger)
        for (int s = 0, come = away(say.trigger, say.by, say.at); s < kSlots; ++s) if (body_of(s)) notice(s, come >> s & 1 ? NOTICE_END_COME : NOTICE_END);
    uint8_t* me = controlled();
    for (EndWait& w : waits) {
        const bool ride = story_rule(w.trigger) == RULE_RIDE;  // whoever gets out again takes it back
        const auto out = [&](uint8_t* e) { return !e || (ride ? !there(w.trigger, e, nullptr) : apart2(e, w.at) > 100); };
        if (out(body_of(w.by)))  // it waits on with another one who is there
            for (int s = 0; s < kSlots; ++s) if (s != w.by && !out(body_of(s))) {
                w.by = s;
                std::lock_guard<std::mutex> lk(g_act_mtx);
                for (EndWait& o : g_ends) if (o.trigger == w.trigger) o.by = s;
                break;
            }
        uint8_t* who = body_of(w.by);
        const int come = away(w.trigger, w.by, w.at);
        bool others = false;
        for (int s = 0; s < kSlots; ++s) others |= s != w.by && body_of(s);
        const bool gone = who && others && out(who);
        if (who && !gone && come && game_clock() - w.clock < 20000) continue;  // not while somebody has the menu open
        bool back = false;  // the way they came. Beyond the way out there may be no floor, so whoever walks on ends the wait
        {
            std::lock_guard<std::mutex> lk(g_act_mtx);
            back = !who || (gone && (ride || was_near(w.by, who, 8, 0, w.since)));
            if (!back && g_down.load().who >= 0) continue;  // somebody lies on the ground: help first
            end_over(w.trigger);
        }
        void* h = me ? *(void**)(me + 0xA0) : nullptr;
        if (back || !h || w.trigger[0x60] != 1 || !g_zone_who_orig(w.trigger, &h)) continue;
        story_goes_on(w.trigger, w.by);
        ((void(__fastcall*)(uint8_t*))((uint8_t*)GetModuleHandleA(nullptr) + 0x735D60))(w.trigger + 0x20);
        return;  // that may have ended other waits: they come in the next frame
    }
}
// A zone of the story: one visit of each player makes one event, first in, last out. Where nothing waits for "Leave" the first may be long
// gone when the other one comes; within a minute that is still the same visit (some ways can be walked only once, and the script with them).
// Switched on again it begins anew, see zone_wait_hook, and the engine tells it at once who stands in there already.
static uint8_t* g_asked_zone = nullptr;  // game thread: a script asks this one now whether "the player" is in there
static bool zone_visit(uint8_t* trigger, void** who, void** as, bool enters, uint8_t rule) {
    const int by = who_side(who, as);
    { std::lock_guard<std::mutex> lk(g_act_mtx); if (auto it = g_visits.find(trigger); it != g_visits.end() && it->second.left) rule = RULE_STORY; }
    const bool end = rule == RULE_END || rule == RULE_RIDE;
    if (g_asked_zone == trigger) {
        if (!g_zone_who_orig(trigger, as)) return false;
        std::lock_guard<std::mutex> lk(g_act_mtx);
        if (enters) g_visits[trigger].came |= 1 << by, g_visits[trigger].untold = false;
        end_over(trigger);  // answered: it goes on now
        return true;
    }
    int leaves;
    pins_of(trigger + 0x70, &leaves);
    if (!enters) {  // The question counts down what fires only so many times (+0x90). A jumping body comes, goes and comes: the way out was used up while it waited.
        std::lock_guard<std::mutex> lk(g_act_mtx);
        if (auto it = g_visits.find(trigger); it != g_visits.end() && it->second.untold) return false;
    }
    int in = -1;  // another one who is in there
    for (int s = 0; in < 0 && s < kSlots; ++s) if (s != by && in_its_zone(trigger, body_of(s), *who)) in = s;
    const bool other_in = in >= 0;
    if (enters) {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        Visit& v = g_visits[trigger];
        const bool same = (other_in && (!end || v.came & ~(1 << by))) || (!leaves && v.came && !(v.came & 1 << by) && GetTickCount64() - v.at < 60000);
        if (same) v.came |= 1 << by;
        if (same) return false;
    }
    // A lift goes only with all in it: whoever steps out stops it, and it waits for them again. Not who goes on to another wagon, or whom it carries.
    const bool out = !enters && other_in && rule == RULE_RIDE && !there(trigger, body_of(by), nullptr);
    if ((enters ? end && *(int*)(trigger + 0x90) && end_waits(trigger, by) : other_in && !out) || !g_zone_who_orig(trigger, as)) return false;
    if (enters) story_goes_on(trigger, by);
    if (out && *(int*)(trigger + 0x90)) {
        { std::lock_guard<std::mutex> lk(g_act_mtx); g_visits[trigger].came = 0; }
        end_waits(trigger, in);
    }
    return true;
}
static bool __fastcall zone_who_hook(void* trigger, void** who) {
    if (!engine_hosting() || !who || !*who || !is_player(*(uint8_t**)*who ? *(uint8_t**)*who - 0xA0 : nullptr)) return g_zone_who_orig(trigger, who);
    void* self;
    void** as = who_player(who, &self);
    uint8_t* graph = *(uint8_t**)((uint8_t*)trigger + 0x10);
    if (!g_partner_here) return g_zone_who_orig(trigger, who);
    const int by = who_side(who, as);
    if (const bool shared = shared_zone((uint8_t*)trigger), blow = hurts((uint8_t*)trigger); shared || blow || either_player(graph)) {
        int leaves;
        pins_of((uint8_t*)trigger + 0x70, &leaves);
        const bool enters = (uint8_t*)_ReturnAddress() == (uint8_t*)GetModuleHandleA(nullptr) + 0x49C202;
        if (g_asked_zone != trigger && (!enters || leaves || is_creature(*(uint8_t**)(graph + 0x58))))
            for (int s = 0; s < kSlots; ++s) if (s != by && in_its_zone((uint8_t*)trigger, body_of(s), *who)) return false;
        bool yes = g_zone_who_orig(trigger, as);
        for (int s = 1; !yes && s < kSlots; ++s) {  // a trigger that names "the player" itself may mean a guest by now
            uint8_t* p = body_of(s);
            void* him = p ? *(void**)(p + 0xA0) : nullptr;
            yes = him && g_zone_who_orig(trigger, &him);
        }
        if (!yes) return false;
        if (shared && enters) script_start(graph, by);
        if (blow) { std::lock_guard<std::mutex> lk(g_act_mtx); g_struck[(uint8_t*)trigger][(enters ? 0 : kSlots) + by] = GetTickCount64(); }
        if (!shared && !blow) prey_update(graph, by);
        return true;
    }
    if (asks_host(graph)) {
        if (!g_zone_who_orig(trigger, who)) return false;
        prey_update(graph, 0);
        return true;
    }
    if (script_kind(graph) != SCRIPT_ATTACK) {
        const bool enters = (uint8_t*)_ReturnAddress() == (uint8_t*)GetModuleHandleA(nullptr) + 0x49C202;
        const uint8_t rule = story_rule((uint8_t*)trigger);
        // Each who walks in dies, but not the partner where it turns deadly only now (+0x61: it hears of those who are inside already).
        if (rule == RULE_DEATH) {
            const bool his = as != who && !((uint8_t*)trigger)[0x61] && g_asked_zone != trigger && g_zone_who_orig(trigger, as);
            if (his && enters) LOG_INFO("story: the partner walks into death at " + std::string(entity_name(*(uint8_t**)(graph + 0x58) + 0xA0)));
            return his || g_zone_who_orig(trigger, who);
        }
        return rule == RULE_HOST ? g_zone_who_orig(trigger, who) : zone_visit((uint8_t*)trigger, who, as, enters, rule);
    }
    if (!script_start(graph, by)) return false;
    return g_zone_who_orig(trigger, as) || (as != who && g_zone_who_orig(trigger, who));
}
// RVA 0x732310 (trigger): its input "check". RVA 0x732600 (trigger): it begins to wait, and hears of those who are in there already if a script switched it on (+0x61).
using zone_fn_t = void(__fastcall*)(uint8_t*);
static zone_fn_t g_zone_check_orig = nullptr, g_zone_wait_orig = nullptr;
static void __fastcall zone_check_hook(uint8_t* trigger) {
    uint8_t* was = std::exchange(g_asked_zone, trigger);
    g_zone_check_orig(trigger);
    g_asked_zone = was;
}
static void __fastcall zone_wait_hook(uint8_t* trigger) {
    { std::lock_guard<std::mutex> lk(g_act_mtx); g_visits[trigger] = {0, 0, GetTickCount64()}; }
    g_zone_wait_orig(trigger);
}
// RVA 0x4D3120 (task): each frame, a person who leads the player (actions/ai/lead) looks how far behind the one is whom they lead (+0x58, a link): that is
// whichever player is nearer to them, and the host again when the partner has left the game: without somebody to lead they stop for good. RVA 0x34A50 sets a link.
using guide_t = uint64_t(__fastcall*)(uint8_t*);
static guide_t g_guide_orig = nullptr;
static uint8_t* guest_for_brains(int side);
static uint64_t __fastcall guide_hook(uint8_t* task) {
    uint8_t **led = *(uint8_t***)(task + 0x58), *me = engine_hosting() ? controlled() : nullptr;
    uint8_t* who = led ? *led : nullptr;
    bool here = false, ours = me && who == me + 0xA0;
    for (int s = 1; me && s < kSlots; ++s) if (uint8_t* p = guest_for_brains(s)) here = true, ours |= who == p + 0xA0;
    if (me && (who ? here && ours : *(uint16_t*)(task + 0x60) != 0xFFFF)) {  // somebody who is gone: every script leads a player, so it was a guest
        const float* at = (float*)(*(uint8_t**)(**(uint8_t***)(task + 8) + 8) + 0xF0);
        uint8_t* to = me;
        for (int s = 1; s < kSlots; ++s) if (uint8_t* p = guest_for_brains(s); lives(p) && apart2(p, at) < apart2(to, at)) to = p;
        if (who != to + 0xA0) ((void(__fastcall*)(uint8_t*, uint8_t*))((uint8_t*)GetModuleHandleA(nullptr) + 0x34A50))(task + 0x58, to + 0xA0);
    }
    return g_guide_orig(task);
}
// RVA 0x488054 (trigger "zone/generic", handle** who): this one fires for anybody, so nobody asks who it was. Most rope traps have it, and
// the blow and the shake are for whoever walks into the rope.
static who_t g_zone_any_orig = nullptr;
static bool __fastcall zone_any_hook(void* trigger, void** who) {
    if (!g_zone_any_orig(trigger, who)) return false;
    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    if (*(uint8_t**)trigger != exe + 0xBBA358 || (uint8_t*)_ReturnAddress() != exe + 0x49C202 || !engine_hosting() || !g_partner_here) return true;
    if (!who || !*who || !is_player(*(uint8_t**)*who ? *(uint8_t**)*who - 0xA0 : nullptr)) return true;
    void* self;
    if (uint8_t* graph = *(uint8_t**)((uint8_t*)trigger + 0x10); script_effect(graph) == EFFECT_WORLD) prey_update(graph, who_side(who, who_player(who, &self)));
    return true;
}
// Others wait until the player looks at the thing ("has target": "appear" +0x20, "lost" +0xB0, what is seen +0x118): dead stalkers and a rat in l16, l17.
// Where the view switches a key trigger too (lockers, buttons), the key press does it, see key_run_remote.
static std::vector<uint8_t*> view_uses(uint8_t* b) {  // g_act_mtx held
    std::vector<uint8_t*> v;
    if (!b || class_of(b) != 0xBC7CE0) return v;
    int n;
    uint8_t*** pins = pins_of(b + 0x20, &n);
    for (int i = 0; i < n; ++i) {
        if (!pins[i] || pin_is_ref(pins[i])) continue;
        if (block_name(pins[i][0]).rfind("triggers/player/input", 0) == 0) return {};
        if (is_use(pins[i][0])) v.push_back(pins[i][0]);
    }
    return v;
}
static bool on_its_side(uint8_t* zone, int player) {  // a guest used the thing, so that game sees it
    if (class_of(zone) == 0xBC7CE0) return player || (*(void***)(zone + 0x118) && **(void***)(zone + 0x118));
    return in_its_zone(zone, body_of(player));
}
// The host's zones say where the host stands (see zone_uses), but it also decides what the partner's use key does. So for that moment they say
// where the partner stands.
static void use_side(uint8_t* zone, int player) {
    if (zone[0x60] != 1) return;
    const bool inside = on_its_side(zone, player);
    LOG_INFO("engine: '" + std::string(entity_name(*(uint8_t**)(*(uint8_t**)(zone + 0x10) + 0x58) + 0xA0)) + "' hears that the " + (player ? "partner is " : "host is ") + (inside ? "in" : "not in") + " its zone");
    uint8_t* out = zone + (inside ? 0x20 : class_of(zone) == 0xBC7CE0 ? 0xB0 : 0x70);
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (auto uses : {zone_uses, view_uses}) for (uint8_t* use : uses(zone)) use[0x63] |= 3;  // on and off at once, not with the next frame
    }
    ((void(__fastcall*)(uint8_t*))((uint8_t*)GetModuleHandleA(nullptr) + 0x735D60))(out);
}
static void use_sides_back(bool all) {  // game thread, every frame
    for (size_t i = 0; i < g_use_sides.size(); ++i) {
        const UseSide u = g_use_sides[i];
        if (!all && GetTickCount64() < u.until) continue;
        g_use_sides.erase(g_use_sides.begin() + i--);
        { std::lock_guard<std::mutex> lk(g_act_mtx); if (!g_graphs.count(u.graph)) continue; }
        use_side(u.zone, 0);
    }
}
static std::vector<uint8_t*> use_zones(int target) {  // of all scripts that wait for a use of this thing
    std::vector<std::pair<uint8_t*, uint8_t*>> all;  // {zone trigger, "use" trigger}
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (uint8_t* g : g_graphs)
            for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i) {
                uint8_t* z = (*(uint8_t***)(g + 8))[i];
                for (auto uses : {zone_uses, view_uses}) for (uint8_t* use : uses(z)) all.push_back({z, use});
            }
    }
    std::vector<uint8_t*> v;
    for (auto& [z, use] : all) {
        bool of = false;
        for (int i = 0, id; !of && (id = act_target_id(use, i, 0x90)) >= 0; ++i) of = id == target;
        if (of && std::find(v.begin(), v.end(), z) == v.end()) v.push_back(z);
    }
    return v;
}
// Loot. The engine has each thing of a level once: what one player took, the other one never got. Now each takes their own. When a player first takes a thing, the
// host makes a copy of it for each other one, in the same place or in the same corpse or box. From then on each of them is one player's, and each
// game hides what is not for its own player. What a player has carried exists once: left behind, it lies there for all.
struct Loot { uint8_t* e; uint8_t side, seen; uint64_t since; };  // e: null until it was there; side, seen: as in Mine
static std::unordered_map<uint16_t, Loot> g_loot;  // game thread; only the host's has things of nobody
static std::atomic<uint8_t> g_loot_for[0x10000];   // the same for all threads: 1 + whose it is, 0 = everybody's
static std::vector<Mine> loot_list(bool all) {
    std::vector<Mine> v;
    for (auto& [id, l] : g_loot) if (all || l.side != kNobody) v.push_back({id, l.side, l.seen});
    return v;
}
static std::vector<Mine> g_loot_start;  // a world was loaded and this came with it (g_msg_mtx)
static bool g_loot_anew = false;
static void loot_begin(std::vector<Mine> with) {  // loader thread
    std::lock_guard<std::mutex> lk(g_msg_mtx);
    g_loot_start = std::move(with), g_loot_anew = true;
}
static void loot_take_over(const std::vector<Mine>& list) {
    for (auto& m : list) g_loot[m.what] = {nullptr, m.side, m.seen, GetTickCount64()}, g_loot_for[m.what] = (uint8_t)(m.side + 1);  // nobody's: 0
}
static int loot_side(uint16_t id) {
    auto l = g_loot.find(id);
    return l == g_loot.end() || (l->second.e && l->second.e != entity_by_id(id)) ? -1 : l->second.side;
}
static void loot_split(uint8_t* e, int side) {  // host, before the use of the thing is queued: so the copy is made first
    uint8_t *item = item_of(e), *in = parent_of(e);
    const uint16_t id = *(uint16_t*)(e + 0x108);
    if (!item || loot_side(id) >= 0) return;
    const uintptr_t c = class_of(e);  // arrows, claymores, sticky grenades and knives that somebody has put there: once
    if ((*(uint32_t*)(e + 0x10C) & 0x10000) && !(in && *(uint16_t*)(e + 0x120) == 0xFFFF) && (c == 0xA67B78 || c == 0xAE66E0 || c == 0xAE0558 || c == 0xAED058)) return;
    const uint8_t seen = *(uint32_t*)(e + 0x10C) & 2;
    std::vector<Mine> m = {{id, (uint8_t)side, seen}};
    for (int s = 0; s < kSlots; ++s) {
        const uint16_t copy = s != side && body_of(s) ? thing_copy(e, in ? *(uint16_t*)(in + 0x108) : 0xFFFF) : 0xFFFF;
        if (copy == 0xFFFF) continue;
        m.push_back({copy, (uint8_t)s, seen});
        char b[160];
        snprintf(b, sizeof(b), "engine: %X '%s' is for the %s, its copy %X for the %s", id, entity_name(e + 0xA0), side ? "partner" : "host", copy, !s ? "host" : side ? "other partner" : "partner");
        LOG_INFO(b);
    }
    if (m.size() == 1) return;
    loot_take_over(m);
    engine_msg_send(MSG_LOOT, m.data(), m.size() * sizeof(Mine));
}
// RVA 0x6A85C0 (server, &source, &where it goes in, &made, ..., id, no_bone), both games: copies one thing. The topmost thing of a copy loses the bone it hung on, and
// lay unseen in the middle of its box. Not if it goes where its source is. In the pocket of a dead man the copy would be put to its source, one thing with twice
// the number. It hangs on a bone instead (0).
using copy_one_t = void(__fastcall*)(void*, uint8_t***, uint8_t***, void*, void*, void*, uint8_t, uint16_t, uint8_t);
static copy_one_t g_copy_one_orig = nullptr;
static void __fastcall copy_one_hook(void* server, uint8_t*** what, uint8_t*** in, void* made, void* a, void* b, uint8_t c, uint16_t id, uint8_t no_bone) {
    uint8_t *e = *what && **what ? **what - 0xA0 : nullptr, *to = *in && **in ? **in - 0xA0 : nullptr;
    const bool stays = e && to && !is_player(to) && parent_of(e) == to, pocket = stays && is_creature(to) && *(uint16_t*)(e + 0x120) == 0xFFFF;
    if (pocket) *(uint16_t*)(e + 0x120) = 0;
    g_copy_one_orig(server, what, in, made, a, b, c, id, stays ? 0 : no_bone);
    if (pocket) *(uint16_t*)(e + 0x120) = 0xFFFF;
}
static void loot_update() {  // every frame, game thread
    const bool host = engine_hosting();
    std::vector<Mine> in;
    {
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        if (g_loot_anew) {
            for (auto& [id, l] : g_loot) g_loot_for[id] = 0;
            g_loot.clear(), loot_take_over(g_loot_start), g_loot_anew = false;
        }
        if (!host && engine_client_in_session()) in.swap(g_loot_in);
    }
    for (auto& m : in) {  // one by one: an id that is free again may come back in the same batch
        loot_take_over({m});
        if (m.side == kNobody) g_loot.erase(m.what);
    }
    std::vector<Mine> over;
    for (int s = 0; host && s < kSlots; ++s) {
        uint8_t* body = body_of(s);
        for (int i = 0; body && i < *(uint16_t*)(body + 0x15A); ++i) {
            uint8_t* e = entity_child(body, i);
            if (!e || !item_of(e)) continue;
            const uint16_t id = *(uint16_t*)(e + 0x108);
            if (loot_side(id) >= 0 && loot_side(id) != kNobody) over.push_back({id, kNobody, 0});
            g_loot[id] = {e, kNobody}, g_loot_for[id] = 0;
        }
    }
    const uint64_t now = GetTickCount64();
    static uint32_t clock = 0;
    const bool paused = std::exchange(clock, game_clock()) == game_clock();  // copies come by the game clock
    for (auto it = g_loot.begin(); it != g_loot.end();) {
        Loot& l = it->second;
        if (paused) l.since = now;
        uint8_t *e = entity_by_id(it->first), *item = e ? item_of(e) : nullptr;
        if (host && (l.e ? e != l.e : !item && now > l.since + 5000)) {  // gone; ids are used again
            if (l.side != kNobody) over.push_back({it->first, kNobody, 0});
            g_loot_for[it->first] = 0;
            it = g_loot.erase(it);
            continue;
        }
        ++it;
        if (!item) continue;
        l.e = e;
        if (l.side == kNobody || is_player(parent_of(e))) continue;
        const uint32_t flags = *(uint32_t*)(e + 0x10C);
        const bool ours = l.side == my_side(), seen = ours && l.seen;
        // Hide it as before the engine hangs it on somebody: nothing to bump into either. Show it: the host's save has ours hidden.
        if (seen ? !(flags & 0x202) : flags & (ours ? 2 : 3)) ((void(__fastcall*)(uint8_t*))(*(void***)e)[(seen ? 0xA38 : 0xA20) / 8])(e);
    }
    if (!over.empty()) engine_msg_send(MSG_LOOT, over.data(), over.size() * sizeof(Mine));
}
// RVA 0x246FF0, for claymores 0x3505E0 (thing, player, hint, &full, ...): may this player have it? Every sort of thing asks here: for the prompt, for what a box offers
// and before it is used. "Full" shows its picture without a key.
using may_take_t = uint64_t(__fastcall*)(uint8_t*, uint8_t*, uint64_t, uint32_t*, uint32_t, uint32_t);
static may_take_t g_may_take_orig[2] = {};
template <int i> static uint64_t __fastcall may_take_hook(uint8_t* e, uint8_t* who, uint64_t hint, uint32_t* full, uint32_t a, uint32_t b) {
    const int l = g_loot_for[*(uint16_t*)(e + 0x108)];
    if (!l || !is_player(who) || l - 1 == side_of(who)) return g_may_take_orig[i](e, who, hint, full, a, b);
    *full = 0;
    return 0;
}
// RVA 0x6ACB70 (net core, event {+2 user, +4 target, +6 how}), host: somebody uses something. Its triggers hear of it some frames later.
using use_event_t = uint64_t(__fastcall*)(void*, uint8_t*);
static use_event_t g_use_event_orig = nullptr;
static uint64_t __fastcall use_event_hook(void* net, uint8_t* ev) {
    const uint16_t who = *(uint16_t*)(ev + 2), what = *(uint16_t*)(ev + 4);
    int side = -1;  // whose player; not if ours is alone
    if (engine_hosting() && controlled() && partner_entity())
        for (int s = 0; side < 0 && s < kSlots; ++s) if (const uint8_t* e = body_of(s); e && *(uint16_t*)(e + 0x108) == who) side = s;
    if (side < 1) use_sides_back(true);
    else {
        {  // A guest lets go of a mounted gun. In our game nobody is at it, so it would say no.
            std::lock_guard<std::mutex> lk(g_act_mtx);
            for (auto& [g, o] : g_owned)
                if (o.owner == side && (o.held & 4) && *(uint16_t*)(*(uint8_t**)(g + 0x58) + 0x108) == what) return 1;
        }
        for (uint8_t* z : use_zones(what))
            if (on_its_side(z, side) != on_its_side(z, 0)) {
                use_side(z, side);
                g_use_sides.push_back({*(uint8_t**)(z + 0x10), z, GetTickCount64() + 500});
            }
    }
    const uint64_t r = g_use_event_orig(net, ev);
    if (uint8_t* e = (uint32_t)r && side >= 0 && ((1 << (ev[6] & 15)) & 0b11101) ? entity_by_id(what) : nullptr) loot_split(e, side);
    return r;
}
static bool leads_on(uint8_t* a);
// "player/has target" and "entity/look at" wait for a look: beggars beg, people greet, things fall. Either player's counts, but not where it
// brings up a hand or a key, that one also through logic blocks: those are each player's own.
static bool look_shared(uint8_t* b) {  // g_act_mtx held
    if (!b || (class_of(b) != 0xBC7CE0 && class_of(b) != 0xBC3000)) return false;
    std::vector<uint8_t*> from = {b};
    for (size_t i = 0; i < from.size(); ++i)
        for (auto& [c, name] : block_outputs(from[i])) {
            int n;
            uint8_t*** pins = pins_of(c, &n);
            for (int k = 0; k < n; ++k) {
                uint8_t* to = pins[k] && !pin_is_ref(pins[k]) ? pins[k][0] : nullptr;
                const std::string& what = block_name(to);
                if (what == "triggers/player/input" || (!i && is_use(to))) return false;
                if (what.rfind("logic/", 0) == 0 && std::find(from.begin(), from.end(), to) == from.end()) from.push_back(to);
            }
        }
    return true;
}
// A script's triggers for the use key, in scenes for any key, that are about the story and not about where each player is or looks. And those
// that either player's look sets off.
static std::vector<ToldKey> told_keys(uint8_t* g, bool scene) {  // g_act_mtx held
    std::vector<ToldKey> v;
    std::vector<uint8_t*> own;                        // what a zone or the view switches, through logic blocks
    std::vector<std::pair<uint8_t*, uint8_t*>> from;  // these blocks, and the trigger each began with
    for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i) {
        uint8_t* b = (*(uint8_t***)(g + 8))[i];
        const std::string& n = block_name(b);
        if (is_use(b) || (scene && n == "triggers/player/input" && leads_on(b))) v.push_back({b, 2});
        for (uint8_t* use : zone_uses(b)) own.push_back(use);
        if (starts_with(n, {"triggers/player/has target", "triggers/player/object is close"})) from.push_back({b, b});
    }
    for (size_t i = 0; i < from.size(); ++i)
        for (const auto at = from[i]; auto& [c, name] : block_outputs(at.first)) {
            int n;
            uint8_t*** pins = pins_of(c, &n);
            for (int k = 0; k < n; ++k) {
                uint8_t* to = pins[k] && !pin_is_ref(pins[k]) ? pins[k][0] : nullptr;
                if (!to) continue;
                if (auto was = std::find_if(from.begin(), from.end(), [&](auto& f) { return f.first == to; }); was != from.end()) {
                    if (was->second == to) own.push_back(to);
                    continue;
                }
                if (block_name(to).rfind("logic/", 0) == 0) { from.push_back({to, at.second}); continue; }
                own.push_back(to);  // the view that brings the hand up is each player's own, but the story lets it begin
                if (is_use(to) && std::none_of(v.begin(), v.end(), [&](ToldKey& t) { return t.block == at.second; })) v.push_back({at.second, 2});
            }
        }
    std::erase_if(v, [&](ToldKey& t) { return std::find(own.begin(), own.end(), t.block) != own.end(); });
    for (int i = 0; !scene && i < *(uint16_t*)(g + 0x12); ++i)
        if (uint8_t* b = (*(uint8_t***)(g + 8))[i]; look_shared(b) && std::none_of(v.begin(), v.end(), [&](ToldKey& t) { return t.block == b; })) v.push_back({b, 2});
    return v;
}
static bool told_key(uint8_t* b) {
    std::lock_guard<std::mutex> lk(g_act_mtx);
    auto it = g_told.find(*(uint8_t**)(b + 0x10));
    return it != g_told.end() && std::any_of(it->second.begin(), it->second.end(), [&](ToldKey& t) { return t.block == b; });
}
// The "use" trigger of a thing rests while its scene holds a player, and often a block of that player's own switches it on again ("left the
// shop"), whose links work in one game only: the partner could open every shop once. Others come on when an animation ends, which the
// host's next one cuts off over there: the partner could not open l00's last door. So the host says which ones are on.
static void uses_tell() {  // host, every frame
    static uint64_t next = 0;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        static uint32_t had = 0;
        uint32_t have = 0;
        for (int s = 1; s < kSlots; ++s) have |= body_of(s) ? 1u << s : 0;
        std::erase_if(g_partner_sees, [&](auto& s) { return !(s.second &= have) || s.first[0x60] != 1 || !*(void**)(s.first + 0x118); });
        if (const uint32_t before = std::exchange(had, have); !g_partner_here || !have || have & ~before) g_told.clear();  // a new body: that game has not heard yet
        if (!g_partner_here || !have) return;
    }
    if (GetTickCount64() < next) return;
    next = GetTickCount64() + 250;
    std::vector<uint8_t*> fresh, change;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (uint8_t* g : g_graphs) if (!g_told.count(g)) fresh.push_back(g);
    }
    for (uint8_t* g : fresh) {
        const int kind = script_kind(g);
        std::vector<ToldKey> keys;
        if (kind != SCRIPT_BODY && kind != SCRIPT_ATTACK) { std::lock_guard<std::mutex> lk(g_act_mtx); keys = told_keys(g, kind == SCRIPT_SCENE); }
        if (kind == SCRIPT_SCENE) std::erase_if(keys, [](ToldKey& t) { return own_place(t.block); });
        std::lock_guard<std::mutex> lk(g_act_mtx);
        g_told[g] = std::move(keys);
    }
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (auto& [g, keys] : g_told)
            for (ToldKey& t : keys)
                if (t.block[0x60] <= 1 && t.was != t.block[0x60]) t.was = t.block[0x60], change.push_back(t.block);  // 2, 3 = with the next frame
    }
    for (uint8_t* b : change) {
        uint8_t body[1 + sizeof(ActKey)] = {(uint8_t)(kActKeys + !b[0x60])};
        if (!carried_by_player(*(uint8_t**)(*(uint8_t**)(b + 0x10) + 0x58)) && act_key(b, (ActKey*)(body + 1))) engine_msg_send(MSG_ACT, body, sizeof(body));
    }
}
// RVA 0x37B6A0 (web, 1 = nobody's doing): it catches fire. A web asks the first player inside it whether the lighter burns (player+0xF9E, RVA
// 0x379F00), and each game knows only its own player's.
using web_burns_t = void(__fastcall*)(uint8_t*, uint32_t);
static web_burns_t g_web_burns_orig = nullptr;
static void __fastcall web_burns_hook(uint8_t* web, uint32_t nobodys) {
    if (const uint16_t id = *(uint16_t*)(web + 0x108); !web[0x776] && (g_client_world || g_partner_here)) engine_msg_send(MSG_BURN, &id, 2);
    g_web_burns_orig(web, nobodys);
}
static void burn_command(const std::string& args) {
    uint8_t* web = entity_by_id((int)strtoul(args.c_str(), nullptr, 16));
    const bool ok = web && class_of(web) == 0xA7D7A0 && g_web_burns_orig;
    LOG_INFO("engine: the other player burns the web " + args + (ok ? web[0x776] ? " (burns already)" : "" : " (not here)"));
    if (ok) g_web_burns_orig(web, 1);
}
static std::vector<std::pair<std::string, uint64_t>> g_own_wait;  // "@own" arguments, until when; game thread
static uint8_t* block_by_key(const ActKey& k) {
    std::lock_guard<std::mutex> lk(g_act_mtx);
    for (uint8_t* g : g_graphs) if (uint8_t* b = act_find_in(g, k)) return b;
    return nullptr;
}
// RVA 0x41F0CC (trigger "player/has target", handle** thing): the player looks at it; RVA 0x41F13C (trigger): no more. RVA 0x411F84 (trigger
// "entity/look at"): seen, that is all. Each game knows only where its own player looks, and of the world's scripts only the host's do
// anything: no beggar asked the partner for money. So the partner's game says what the partner sees, and if the host's trigger waits for
// that, it fires there.
using seen_t = void(__fastcall*)(uint8_t*, void**);
using look_t = void(__fastcall*)(uint8_t*);
static seen_t g_seen_orig = nullptr;
static look_t g_lost_orig = nullptr, g_look_orig = nullptr;
static void look_tell(uint8_t* b, uint8_t code, uint16_t what = 1) {
    uint8_t body[1 + sizeof(ActKey)] = {code}, *g = *(uint8_t**)(b + 0x10);
    auto* k = (ActKey*)(body + 1);
    if (carried_by_player(*(uint8_t**)(g + 0x58))) return;
    if (engine_hosting() && code == kActSeen) {
        { std::lock_guard<std::mutex> lk(g_act_mtx); g_looked[g] = 0; }
        if (either_player(g)) prey_update(g, 0);
    }
    if (!my_side() || !what || !act_key(b, k)) return;
    k->pad = what;
    engine_msg_send(MSG_ACT, body, sizeof(body));
}
static void __fastcall seen_hook(uint8_t* b, void** thing) {
    uint8_t* e = thing && *thing ? *(uint8_t**)*thing : nullptr;
    look_tell(b, kActSeen, e ? *(uint16_t*)(e - 0xA0 + 0x108) : 0);
    g_seen_orig(b, thing);
}
static void __fastcall lost_hook(uint8_t* b) {  // every frame until it is done
    look_tell(b, kActSeen + 1);
    { std::lock_guard<std::mutex> lk(g_act_mtx); if (g_partner_sees.count(b)) return; }
    g_lost_orig(b);
}
static void __fastcall look_hook(uint8_t* b) {
    if (b[0x60] == 1) look_tell(b, kActSeen);
    g_look_orig(b);
}
static void look_told(unsigned code, const ActKey& k, unsigned what, int from) {  // host, game thread
    uint8_t *b = my_side() ? nullptr : block_by_key(k), *g = b ? *(uint8_t**)(b + 0x10) : nullptr, *e = entity_by_id(what);
    if (!b) return;
    const int kind = script_kind(g);
    std::string name;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        if (code > kActSeen) {  // the engine finds with the next frame that we don't look either
            if (auto it = g_partner_sees.find(b); it != g_partner_sees.end() && !(it->second &= ~(1u << from))) g_partner_sees.erase(it);
            return;
        }
        if (b[0x60] != 1 || (kind != SCRIPT_PLAIN && kind != SCRIPT_OWNED) || !look_shared(b)) return;
        name = block_name(b);
    }
    const bool stays = class_of(b) == 0xBC7CE0;
    void *thing = e ? *(void**)(e + 0xA0) : nullptr, *ours = stays ? *(void**)(b + 0x118) : nullptr;
    if (ours && !*(void**)ours) ours = nullptr;  // that one is gone
    if (stays && (!thing || b[0x120] || (ours && ours != thing))) return;  // locked, or we look at another one
    LOG_INFO(std::string("act the partner ") + kActSlotName[code] + act_str(name, k));
    { std::lock_guard<std::mutex> lk(g_act_mtx); g_looked[g] = from; }
    if (either_player(g)) prey_update(g, from);
    if (!stays) { g_look_orig(b); return; }
    { std::lock_guard<std::mutex> lk(g_act_mtx); g_partner_sees[b] |= 1u << from; }
    if (!ours) g_seen_orig(b, &thing);
}
static void own_command(const std::string& args) {  // client
    unsigned v[3] = {};
    int owner = -1;
    if (sscanf_s(args.c_str(), "%x %u %x %d", &v[0], &v[1], &v[2], &owner) != 4) return;
    uint8_t* b = block_by_key({(uint16_t)v[0], (uint16_t)v[1], 0, 0, v[2]});
    if (!b) return g_own_wait.push_back({args, GetTickCount64() + 5000});
    uint8_t* g = *(uint8_t**)(b + 0x10);
    own_set(g, owner);
    if (owner == -2) use_undone(g);
}
static void own_wait_run() {  // client, every frame: a monster comes later than the news about it
    auto wait = std::move(g_own_wait);
    g_own_wait.clear();
    for (auto& [args, until] : wait) {
        const size_t n = g_own_wait.size();
        if (GetTickCount64() > until) { LOG_WARN("engine: no script here for @own " + args); continue; }
        own_command(args);
        if (g_own_wait.size() > n) g_own_wait.back().second = until;
    }
}
// Host: the client's personal block b has set off its links at +off.
static void link_result(uint8_t* b, size_t off, bool ghost) {
    std::vector<std::pair<uint8_t*, size_t>> let_go;
    int owner;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        auto it = g_owned.find(*(uint8_t**)(b + 0x10));
        if (it == g_owned.end()) return;
        Owned& o = it->second;
        owner = o.owner;
        if (!starts_with(block_name(b), {"triggers/"}))  // those stay on until they are switched off
            o.asked.erase(std::remove_if(o.asked.begin(), o.asked.end(), [&](Asked& a) { return a.block == b; }), o.asked.end());
        for (auto& l : o.links) {  // the client has run these by itself
            if (l.src != b || l.off != off || !l.personal) continue;
            const size_t pin = (uint8_t*)l.pin - l.block;
            own_note(o, l.block, pin);
            if (ghost && (pin == 0x30 || pin == 0x50)) let_go.push_back({l.block, pin});
        }
    }
    for (auto& [block, pin] : let_go) link_send(block, pin, owner);
    g_link_from = b;
    ((void(__fastcall*)(uint8_t*))((uint8_t*)GetModuleHandleA(nullptr) + 0x735D60))(b + off);
    g_link_from = nullptr;
}
// Host, every frame: a player who dies or leaves in the middle of such a script can't finish it, and the door or wheel would
// stay as it is for good. We answer for the personal blocks then, each a moment after its call, until the script has let go.
static void ghost_update(bool joins) {  // joins: right before the world is written for a joiner
    if (!g_owned_n || my_side()) return;
    const auto body = [](int side) { const uint8_t* p = body_of(side); return lives(p) ? *(uint16_t*)(p + 0x108) : -1; };
    const uint64_t now = GetTickCount64();
    std::vector<std::pair<uint8_t*, bool>> done;  // and whether it still holds the one who is gone
    std::vector<std::pair<uint8_t*, size_t>> run;
    auto steers = [](const Asked& a) {  // it waits for the keys walk, fire or aim
        const int key = block_name(a.block) == "triggers/player/input" && a.pin == 0x40 ? *(int*)(a.block + 0xD0) : 0;
        return (key >= 1 && key <= 4) || key == 0x1D || key == 0x1E;
    };
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (auto& [g, o] : g_owned) {
            if (o.owner < 1 || (!o.ghost && o.body == body(o.owner))) continue;
            if (!o.ghost) {
                o.ghost = 1;
                o.gone = now;
                if (o.held & 4)  // as if the partner had let go of the gun: that puts the hands away
                    for (uint8_t* b : o.personal) if (block_name(b) == kGunMode) run.push_back({b, 0xE8});
                LOG_INFO("engine: the partner is gone, the script goes on alone: " + std::string(entity_name(*(uint8_t**)(g + 0x58) + 0xA0)));
            }
            // The scene of a player who dies in a trap never lets go of them: in the story the level is loaded again then. So it is
            // over when attack_update puts the script back.
            // shortcut: 100 key presses (30 s) at most, more if a script needs a longer fight
            auto trap = g_attacks.find(g);
            const bool died = trap != g_attacks.end() && trap->second.died;
            const bool never = o.held && (o.lost || std::any_of(o.asked.begin(), o.asked.end(), steers));  // no answer of ours ends it
            if (died ? now - trap->second.died > 3000 : never ? joins || now - o.gone > 3000 : now - o.busy > (o.held ? 60000u : 1000u) || o.ghost > 100) {
                done.push_back({g, o.held != 0});
                continue;
            }
            for (size_t i = 0; i < o.asked.size(); ++i) {
                Asked& a = o.asked[i];
                if (now - a.at < 300 || steers(a)) continue;
                const std::string& n = block_name(a.block);
                const bool off = a.pin == 0x30, key = n == "triggers/player/input" && a.pin == 0x40;
                // Shops: only event 44, "left the shop". A zone without its player: "Leave". Nobody pays.
                const bool answers = n != kGunMode && (key || off || a.pin == 0x20 || a.pin == 0xC8 ||
                                     (n == "triggers/menu/menu event" && a.pin == 0x40 && *(uint32_t*)(a.block + 0xC0) == 0x44));
                for (auto& [c, name] : block_outputs(a.block))
                    if (answers && (key ? !strcmp(name, "Begin") : strcmp(name, "Enter") && strcmp(name, "success") && (strncmp(name, "de", 2) == 0) == off))
                        run.push_back({a.block, c - a.block});
                a.at = now;
                if (key) ++o.ghost;
                else o.asked.erase(o.asked.begin() + i--);
            }
            if (!run.empty()) break;  // it may change g_owned
        }
    }
    for (auto& [b, off] : run) link_result(b, off, true);
    for (auto& [g, held] : done) {
        own_set(g, -1);
        own_send(g, held ? -2 : -1);  // -2 = put it back as well
        if (held) use_undone(g);
    }
}
static bool names_player(uint8_t* g) {  // the script of a creature that does something with "the player"
    uint8_t* e = *(uint8_t**)(g + 0x58);
    if (!e || is_player(e) || !is_creature(e)) return false;
    std::lock_guard<std::mutex> lk(g_act_mtx);
    for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i)
        if (uint8_t* b = (*(uint8_t***)(g + 8))[i]; b && ref_kind(b) == 1) return true;
    return false;
}
static void prey_update(uint8_t* only, int side) {  // host, every frame; or: that player just came near in this script
    uint8_t *me = controlled(), *guests[kSlots] = {}, **him[kSlots] = {};  // who lives, their handles
    if (!me) return;
    for (int s = 1; s < kSlots; ++s) if (uint8_t* p = body_of(s); lives(p)) guests[s] = p, him[s] = *(uint8_t***)(p + 0xA0);
    std::vector<uint8_t*> change;
    const uint64_t now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        if (uint8_t* e = only && !g_prey.count(only) ? *(uint8_t**)(only + 0x58) : nullptr; e && !is_creature(e)) g_prey[only] = {*(uint16_t*)(e + 0x108), nullptr, 0, true};
        for (auto& [g, y] : g_prey) {
            uint8_t* e = *(uint8_t**)(g + 0x58);
            const bool valid = std::find(him, him + kSlots, y.who) != him + kSlots;
            if (only ? g != only : y.thing ? g_partner_here || !y.who : valid && now < y.until) continue;
            if (entity_by_id(y.id) != e || (!y.thing && *(float*)(e + 0x308) <= 0 && valid)) continue;
            const bool any = y.thing || ((uint32_t(__fastcall*)(uint8_t*, uint8_t*))(*(void***)e)[0x318 / 8])(e, me);  // not a friend: those mean the host
            int to = 0;
            if (only) to = any ? side : 0, y.until = now + 3000;  // whoever came near gets the blow, also when it comes a little later
            else if (any) {
                const int foe = unit_enemy(e);
                const auto far2 = [&](uint8_t* p, uint8_t** h) { return apart2(p, (float*)(e + 0xF0)) * (h == y.who ? 1 : 2.25f); };
                float d = far2(me, nullptr);
                for (int s = 1; s < kSlots && foe != *(uint16_t*)(me + 0x108); ++s) {
                    if (!guests[s]) continue;
                    if (foe == *(uint16_t*)(guests[s] + 0x108)) { to = s; break; }
                    if (const float his = far2(guests[s], him[s]); his < d) to = s, d = his;  // the nearer one, not to and fro
                }
            }
            if (uint8_t** who = him[to]; who != y.who) y.who = who, change.push_back(g);
        }
    }
    for (uint8_t* g : change) player_changes(g, true, false);  // "is close" waits for all, see close_either
}
// Lianas (class 0xA62978, each frame RVA 0x311270) strike at the level's player. So each game had strikes of its own, and the host, whose
// word counts, had none at the partner. Now they watch the nearer player, in both games.
static uint8_t* __fastcall liana_player(uint8_t* liana) {
    uint8_t *me = controlled(), *to = me;
    for (int s = 0; me && s < kSlots; ++s)
        if (uint8_t* e = s == my_side() ? nullptr : body_of(s); lives(e) && apart2(e, (float*)(liana + 0xF0)) < apart2(to, (float*)(liana + 0xF0))) to = e;
    return to;
}
static bool install_liana(uint8_t* exe) {
    uint8_t *at = exe + 0x311282, *stub = near_page(exe);
    uint8_t code[] = {0x48, 0x89, 0xD9, 0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};   // mov rcx,rbx; mov rax,liana_player; jmp rax
    uint8_t now[] = {0xE8, 0, 0, 0, 0, 0x48, 0x89, 0xC5, 0x0F, 0x1F, 0x00};                  // call stub; mov rbp,rax; nop
    if (!stub) return false;
    const void* f = (const void*)&liana_player;
    const int32_t rel = (int32_t)(stub - (at + 5));
    memcpy(code + 5, &f, 8);
    memcpy(now + 1, &rel, 4);
    memcpy(stub, code, sizeof(code));
    return code_patch(at, "\x48\x8B\x05\x97\xC5\xCA\x00\x48\x8B\x68\x38", now, sizeof(now));  // mov rax,[g_level]; mov rbp,[rax+38h]
}
// Host, every frame: the grab of a monster belongs to the player it is after. The other one stays free and can help.
static void attack_update() {
    if (!engine_hosting()) return;
    std::vector<uint8_t*> quiet;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (auto& [g, a] : g_attacks) {
            if (!a.died || GetTickCount64() - a.died <= 3000 || entity_by_id(a.id) != *(uint8_t**)(g + 0x58)) continue;
            if (auto it = g_owned.find(g); attack_runs(g) != 1 && (it == g_owned.end() || !it->second.ghost)) quiet.push_back(g);
        }
    }
    for (uint8_t* g : quiet) attack_restore(g);
    if (!g_partner_here) return prey_update();  // all of them are the host's again
    static uint64_t seen = 0;
    if (const uint64_t now = g_graphs_started; now != seen) {
        seen = now;
        std::vector<uint8_t*> all;
        { std::lock_guard<std::mutex> lk(g_act_mtx); all.assign(g_graphs.begin(), g_graphs.end()); }
        for (uint8_t* g : all) {
            const int kind = script_kind(g);
            if (kind != SCRIPT_ATTACK && (kind != SCRIPT_PLAIN || prey_who(g) >= 0 || !names_player(g))) continue;
            std::lock_guard<std::mutex> lk(g_act_mtx);
            (kind == SCRIPT_ATTACK ? g_attacks[g].id : g_prey[g].id) = *(uint16_t*)(*(uint8_t**)(g + 0x58) + 0x108);
        }
    }
    prey_update();
    if (g_own_resend.exchange(false)) {
        std::vector<std::pair<uint8_t*, int>> all;
        { std::lock_guard<std::mutex> lk(g_act_mtx); for (auto& [g, o] : g_owned) all.push_back({g, o.owner}); }
        const uint32_t to = g_own_resend_to;
        for (auto& [g, owner] : all) own_send(g, owner, to);
        auto loot = loot_list(false);
        loot.insert(loot.begin(), Mine{0xFFFF});  // what was told before is of another world
        engine_msg_send(MSG_LOOT, loot.data(), loot.size() * sizeof(Mine), to);
        const auto still = stills();
        engine_msg_send(MSG_STILL, still.data(), still.size(), to);
    }
    if (!controlled() || !partner_entity()) return;
    std::vector<std::pair<uint8_t*, int>> change;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (auto& [g, a] : g_attacks) {
            if (entity_by_id(a.id) != *(uint8_t**)(g + 0x58)) continue;
            const int enemy = unit_enemy(*(uint8_t**)(g + 0x58));
            int want = -1;
            for (int s = 0; enemy >= 0 && s < kSlots; ++s) if (const uint8_t* e = body_of(s); e && enemy == *(uint16_t*)(e + 0x108)) want = s;
            auto it = g_owned.find(g);
            if (want >= 0 && (it == g_owned.end() || it->second.owner != want)) change.push_back({g, want});
        }
    }
    for (auto& [g, want] : change) script_start(g, want);
}
static bool pin_call(uint8_t** pin) { __try { ((void(__fastcall*)(uint8_t*))pin[1])(pin[0]); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
// The other game calls a personal block of ours (we are the client), or tells what one of its own has set off (the host).
static void link_command(const std::string& args) {
    unsigned v[6] = {};  // the last: from which player
    if (sscanf_s(args.c_str(), "%x %u %u %x %x %u", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return;
    uint8_t* b = block_by_key({(uint16_t)v[0], (uint16_t)v[1], (uint16_t)v[2], 0, v[3]});
    const size_t off = v[4];
    bool ok = false, ran = true;
    std::string name;
    if (b) {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        name = block_name(b);
        auto it = g_owned.find(*(uint8_t**)(b + 0x10));
        ok = it != g_owned.end() && it->second.owner == (my_side() ? my_side() : (int)v[5]) && it->second.personal.count(b);
        if (ok && !my_side()) {
            Outputs c = block_outputs(b);
            ok = !it->second.ghost && std::any_of(c.begin(), c.end(), [&](auto& o) { return o.first == b + off; });
        }
    }
    if (ok && my_side()) {
        uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
        uint8_t** pin = (uint8_t**)(b + off);
        ok = off >= 0x10 && off < 0x300 && off % 8 == 0 && pin[0] == b && pin[1] > exe + 0x1000 && pin[1] < exe + 0xA20000;
        if (ok) ran = pin_call(pin);
    } else if (ok) link_result(b, off, false);
    if (g_act_logged++ < 20000 || !ok) LOG_INFO("link from the partner: '" + name + "' " + args + (!ok ? " (not ours, ignored)" : ran ? "" : " FAILED"));
}
// Brains think on other threads. For them a guest's body goes by its handle {entity + 0xA0 or null, reference count}, which
// stays readable when the body goes: one of the references is ours.
static std::atomic<uint8_t**> g_guest_handle[kSlots] = {};
static uint8_t* guest_for_brains(int side) {
    uint8_t **h = g_guest_handle[side], *o = h ? *h : nullptr;
    return o ? o - 0xA0 : nullptr;
}
// RVA 0x733AB0 (list, handle** out): the entity behind "entities/player"
using player_list_t = uint8_t**(__fastcall*)(uint8_t*, uint8_t**);
static player_list_t g_player_list_orig = nullptr;
static uint8_t* g_player_is = nullptr;  // game thread: whom it means now, see act_run_local
static uint8_t** __fastcall player_list_hook(uint8_t* list, uint8_t** out) {
    uint8_t* e = g_player_is ? g_player_is : script_player(*(uint8_t**)(list - 0x30 + 0x10));
    uint8_t* h = e ? *(uint8_t**)(e + 0xA0) : nullptr;  // {entity + 0xA0, reference count}
    if (!h) return g_player_list_orig(list, out);
    _InterlockedIncrement((long*)(h + 8));
    *out = h;
    return out;
}
// RVA 0x4A3BEC (handle** out, list): whom a trigger means when its script names no player: the level's own. In the script of a
// monster that is after the partner it is the partner, who then gets close to it or into the zone that ends its flight (demons).
using default_player_t = uint8_t**(__fastcall*)(uint8_t**, uint8_t*);
static default_player_t g_default_player_orig = nullptr;
static uint8_t** __fastcall default_player_hook(uint8_t** out, uint8_t* list) {
    int at = 0;  // where the asking trigger keeps the list
    bool prey = false, zone = false;
    switch ((uint8_t*)_ReturnAddress() - (uint8_t*)GetModuleHandleA(nullptr)) {
    case 0x407935: zone = true, at = 0xD8; break;                    // "zone/player" is asked once whether the player is in there
    case 0x40DE44: prey = true; [[fallthrough]];                     // "player/object is close" is asked once ("check"),
    case 0x40DCF8: at = 0xC0; break;                                 // begins to wait (in the script of a monster at both: close_start_hook)
    case 0x40991C: case 0x409A70: case 0x409BDD: at = 0x100; break;  // "zone spec/player_npc"
    }
    g_default_player_orig(out, list);
    if (!at || !*out || *(uint8_t**)*out != controlled() + 0xA0 || !engine_hosting()) return out;
    if (zone) { std::lock_guard<std::mutex> lk(g_act_mtx); if (!zone_uses(list - at).empty()) return out; }
    uint8_t* g = *(uint8_t**)(list - at + 0x10);
    const auto inside = [&] { for (int s = 1; s < kSlots; ++s) if (in_its_zone(list - at, body_of(s))) return s; return 0; };
    int side = 0;
    if (zone && shared_zone(list - at)) side = inside();
    else if ((side = script_owner(g)) < 1 && !(prey && (side = prey_who(g)) > 0)) {
        side = zone ? inside() : 0;
        if (side && !either_player(g) && story_rule(list - at) == RULE_HOST) side = 0;
        if (prey && !either_player(g) && story_rule(list - at) != RULE_HOST) side = nearest(entity_by_id((uint16_t)act_target_id(list - at, 0)));
    }
    uint8_t *e = side ? body_of(side) : nullptr, *h = e ? *(uint8_t**)(e + 0xA0) : nullptr;
    if (!h) return out;
    _InterlockedIncrement((long*)(h + 8));
    _InterlockedDecrement((long*)(*out + 8));  // never the last one, the level holds its player
    *out = h;
    return out;
}
// RVA 0x40DD6C ("object is close", handle** object) stops waiting. The script may have changed hands since: off the lists of both.
using close_t = uint64_t(__fastcall*)(uint8_t*, void**);
static close_t g_close_start_orig = nullptr, g_close_stop_orig = nullptr;
static bool close_list(uint8_t* body, uint8_t* trigger, void** object, bool on) {
    return ((uint32_t(__fastcall*)(uint8_t*, uint8_t*, void**))((uint8_t*)GetModuleHandleA(nullptr) + (on ? 0x222290 : 0x222380)))(body, trigger + 0x88, object) != 0;
}
static uint64_t __fastcall close_stop_hook(uint8_t* trigger, void** object) {
    const uint64_t r = g_close_stop_orig(trigger, object);
    for (int s = 0; engine_hosting() && s < kSlots; ++s)
        for (uint8_t* b : {body_of(s), guest_for_brains(s)}) if (b) close_list(b, trigger, object, false);
    return r;
}
// RVA 0x40DCC4: it begins to wait for the player, in the script of a monster or of the story for both.
static bool close_either(uint8_t* trigger, void** object) {
    return *object && *(void**)*object && (either_player(*(uint8_t**)(trigger + 0x10)) || story_rule(trigger) != RULE_HOST);
}
static uint64_t __fastcall close_start_hook(uint8_t* trigger, void** object) {
    { std::lock_guard<std::mutex> lk(g_act_mtx); g_visits[trigger] = {0, 0, GetTickCount64()}; }
    const uint64_t r = g_close_start_orig(trigger, object);
    if (!engine_hosting() || !partner_entity() || !close_either(trigger, object)) return r;
    // it may as well wait at the monster ("target") until the player ("object") comes: then it is on none of these lists
    bool on = false;
    for (int s = 0; s < kSlots; ++s) if (uint8_t* b = body_of(s)) on |= close_list(b, trigger, object, false);
    for (int s = 0; on && s < kSlots; ++s) if (uint8_t* b = body_of(s)) close_list(b, trigger, object, true);
    return r;
}
// RVA 0x40A298 and 0x40A324 ("health threshold", handle** whom): it begins and stops to hear the hits on a body. In a script of the level "the player" is
// any of them: the last stands of l00 and l36 end when somebody is badly hurt, who would die there otherwise.
static close_t g_health_start_orig = nullptr, g_health_stop_orig = nullptr;
static uint64_t __fastcall health_start_hook(uint8_t* trigger, void** whom) {
    uint8_t *g = *(uint8_t**)(trigger + 0x10), *of = *(uint8_t**)(g + 0x58);
    const int kind = engine_hosting() && partner_entity() && of && !is_player(of) && class_of(trigger) == 0xBBC148 && *whom && *(uint8_t**)*whom == controlled() + 0xA0 ? script_kind(g) : SCRIPT_BODY;
    for (int s = 1; (kind == SCRIPT_PLAIN || kind == SCRIPT_SCENE) && s < kSlots; ++s) if (uint8_t* p = body_of(s)) g_health_start_orig(trigger, (void**)(p + 0xA0));
    return g_health_start_orig(trigger, whom);  // the host's comes last: the trigger remembers one value
}
static uint64_t __fastcall health_stop_hook(uint8_t* trigger, void** whom) {
    for (int s = 1; engine_hosting() && s < kSlots; ++s) if (uint8_t* p = body_of(s)) g_health_stop_orig(trigger, (void**)(p + 0xA0));
    return g_health_stop_orig(trigger, whom);
}
// RVA 0x473E4C (trigger + 0x88, squares of its distance to a player before (-1 = none yet) and now): somebody came close or went away.
// Where all wait, only the first who comes and the last who goes count.
using close_fires_t = void(__fastcall*)(uint8_t*, float, float);
static close_fires_t g_close_fires_orig = nullptr;
static float* close_entry(uint8_t* body, uint8_t* listener) {  // {the distance, how near is close}; null = not there, or for several objects
    float* r = nullptr;
    for (int i = 0; i < *(uint16_t*)(body + 0x412); ++i)
        if (uint8_t* e = *(uint8_t**)(body + 0x408) + 24 * i; *(uint8_t**)e == listener) {
            if (r) return nullptr;
            r = (float*)(e + 16);
        }
    return r;
}
static void __fastcall close_fires_hook(uint8_t* listener, float before, float now) {
    uint8_t* me = controlled();
    const float *a = me && engine_hosting() ? close_entry(me, listener) : nullptr, *of[kSlots] = {a};
    int by = 0;
    bool others = false;
    for (int s = 1; a && s < kSlots; ++s) {
        uint8_t* p = guest_for_brains(s);
        const float* b = p ? close_entry(p, listener) : nullptr;
        if (!b) continue;
        others = true;
        if (!by && *b == now) by = s;
        if (lives(p)) of[s] = b;  // a dead one is near to nobody
        else if (by == s) return;
    }
    if (others) {
        for (int s = 0; s < kSlots; ++s) if (s != by && of[s] && *of[s] >= 0 && *of[s] < a[1]) return;
        if (now < a[1]) {
            uint8_t *t = listener - 0x88, *g = *(uint8_t**)(t + 0x10);
            if (either_player(g)) prey_update(g, by);
            else if (story_rule(t) != RULE_HOST) story_goes_on(t, by);
            else if (by) return;  // not known yet when it began to wait: the level was still loading
        }
    }
    g_close_fires_orig(listener, before, now);
}
// RVA 0x411D68 (trigger "player/torch" + 0x68, on): the player's torch was switched. In a level's script either light counts: on with the first, off with
// the last. Each player's own scripts hear their own.
using torch_told_t = void(__fastcall*)(uint8_t*, int);
static torch_told_t g_torch_told_orig = nullptr;
static bool torch_shines(uint8_t* player) {
    uint8_t *h = player ? *(uint8_t**)(player + 0x1760) : nullptr, *e = h && *(uint8_t**)h ? *(uint8_t**)h - 0xA0 : nullptr;
    uint8_t* torch = e ? ((uint8_t*(__fastcall*)(uint8_t*))(*(uint8_t***)e)[0x750 / 8])(e) : nullptr;  // null = it is none
    const uint32_t* light = torch ? *(uint32_t**)(torch + 0x480) : nullptr;
    return light && light[8] >> 6 & 1;
}
static bool torch_of_level(uint8_t* listener) { return !is_player(*(uint8_t**)(*(uint8_t**)(listener - 0x68 + 0x10) + 0x58)); }
static bool guests_torch() { for (int s = 1; s < kSlots; ++s) if (torch_shines(body_of(s))) return true; return false; }
static void __fastcall torch_told_hook(uint8_t* listener, int on) {
    g_torch_told_orig(listener, on || (engine_hosting() && torch_of_level(listener) && guests_torch()));
}
static void torches_update() {  // host, every frame: a guest's was switched, and ours is off. Who waits is in a list of the body, +0x13F8, count u16 +0x1402
    static bool was = false;
    uint8_t* me = controlled();
    const bool theirs = guests_torch();
    if (!me || theirs == was) return;
    was = theirs;
    if (torch_shines(me)) return;
    uint8_t** l = *(uint8_t***)(me + 0x13F8);
    for (uint8_t* listener : std::vector<uint8_t*>(l, l + *(uint16_t*)(me + 0x1402))) if (torch_of_level(listener)) g_torch_told_orig(listener, theirs);
}
static void guest_handle_follow(int side) {  // every frame, game thread
    uint8_t *p = engine_hosting() ? body_of(side) : nullptr, *old = guest_for_brains(side), *me = controlled();
    uint8_t** h = p ? *(uint8_t***)(p + 0xA0) : nullptr;
    if (h == g_guest_handle[side]) return;
    if (h) _InterlockedIncrement((long*)(h + 1));
    g_guest_handle[side] = h;  // the old one keeps its reference, a brain may be at it
    // Who waits is in a list of the body: +0x408, 24 bytes each {trigger + 0x88, object, ...}, count u16 +0x412. Off the body that goes, for a
    // script may be gone before it is. The new one gets the monsters that wait for the host.
    while (old && *(uint16_t*)(old + 0x412))
        if (uint8_t* e = *(uint8_t**)(old + 0x408); !close_list(old, *(uint8_t**)e - 0x88, (void**)(e + 8), false)) break;
    for (int i = 0; h && me && i < *(uint16_t*)(me + 0x412); ++i)
        if (uint8_t *e = *(uint8_t**)(me + 0x408) + 24 * i, *t = *(uint8_t**)e - 0x88; close_either(t, (void**)(e + 8))) close_list(p, t, (void**)(e + 8), true);
}
// Arachnids shun the light, but their brains (RVA 0x3AFAD0) ask only the level's own player whether its torch lights them, RVA 0x1E63C0,
// and then flee from that player, RVA 0x39DB80. On the host a guest's body has eyes and a torch as well: ask it too.
using torch_lights_t = uint32_t(__fastcall*)(uint8_t* player, uint8_t* creature, float nearest, float farthest, float reach, uint32_t* half);
using foe_told_t = uint64_t(__fastcall*)(uint8_t* memory, float* at, uint8_t* whom, uint8_t threat, uint8_t lock, float range);
static torch_lights_t g_torch_lights_orig = nullptr;
static foe_told_t g_foe_told_orig = nullptr;
static thread_local uint8_t* g_torch_of = nullptr;  // a guest's body while the brain at work here finds its creature in that light
static uint32_t __fastcall torch_lights_hook(uint8_t* player, uint8_t* creature, float nearest, float farthest, float reach, uint32_t* half) {
    g_torch_of = nullptr;
    const uint32_t lit = g_torch_lights_orig(player, creature, nearest, farthest, reach, half);
    for (int s = 1; !lit && s < kSlots; ++s) {
        uint8_t* p = guest_for_brains(s);
        if (p == player || !lives(p)) continue;
        uint32_t theirs = 0;
        if (!g_torch_of && g_torch_lights_orig(p, creature, nearest, farthest, reach, &theirs)) g_torch_of = p;
        *half |= theirs;
    }
    return lit ? lit : g_torch_of != nullptr;
}
// A monster's script says "set enemy: the player" (193 scripts in 18 levels). That is the host's own player, and RVA 0x39DB80 locks
// the monster onto them: it passed the partner by, however near. With two players it goes for the nearer one, and one it sees (RVA 0x95BF20)
// counts as three times nearer.
static float foe_rank(uint8_t* creature, uint8_t* player) {  // less = rather this one; the square of the distance
    if (*(float*)(player + 0x308) <= 0 || !player[0x321]) return INFINITY;  // dead or down
    uint8_t* sight = *(uint8_t**)(*(uint8_t**)(creature + 0xA38) + 0x50);
    const bool seen = sight && ((uint32_t(__fastcall*)(uint8_t*, uint8_t*))((uint8_t*)GetModuleHandleA(nullptr) + 0x95BF20))(sight, player + 0xA0);
    float d = 0;
    for (int i = 0; i < 3; ++i) d += powf(((float*)(creature + 0xF0))[i] - ((float*)(player + 0xF0))[i], 2);
    return seen ? d : 9 * d;
}
static uint64_t __fastcall foe_told_hook(uint8_t* memory, float* at, uint8_t* whom, uint8_t threat, uint8_t lock, float range) {
    const uint64_t from = (uint8_t*)_ReturnAddress() - (uint8_t*)GetModuleHandleA(nullptr);
    if (g_torch_of && from == 0x3B00EE) whom = g_torch_of, at = (float*)(whom + 0xF0);
    if (from == 0x3EE28B && whom == controlled())  // the script's block
        for (int s = 1; s < kSlots; ++s)
            if (uint8_t *p = guest_for_brains(s), *creature = *(uint8_t**)(memory + 8); p && foe_rank(creature, p) < foe_rank(creature, whom)) whom = p, at = (float*)(p + 0xF0);
    return g_foe_told_orig(memory, at, whom, threat, lock, range);
}
// RVA 0x56CAA0 (enemy manager): a brain chooses its enemy, a few times a second. +0x38 creature, +0x40 memory, +0x68 the lock
using foe_choice_t = uint64_t(__fastcall*)(uint8_t*);
static foe_choice_t g_foe_choice_orig = nullptr;
static uint64_t __fastcall foe_choice_hook(uint8_t* m) {
    uint8_t **h = *(uint8_t***)(m + 0x68), *foe = h && *h ? *h - 0xA0 : nullptr, *creature = *(uint8_t**)(m + 0x38), *all[kSlots] = {engine_hosting() && is_player(foe) ? controlled() : nullptr};
    for (int s = 1; all[0] && s < kSlots; ++s) all[s] = guest_for_brains(s);
    if (foe && std::find(all, all + kSlots, foe) != all + kSlots && *(void**)(*(uint8_t**)(foe + 0xA38) + 0x1208) != *(void**)(creature + 0xA0)) {  // not while its attack holds them
        uint8_t* to = nullptr;
        float best = foe_rank(creature, foe);
        for (uint8_t* other : all)
            if (const float rank = other && other != foe ? foe_rank(creature, other) * 2.25f : INFINITY; rank < best) to = other, best = rank;
        if (to) g_foe_told_orig(*(uint8_t**)(m + 0x40), (float*)(to + 0xF0), to, 0, 1, -1);
    }
    return g_foe_choice_orig(m);
}
// RVA 0x421CA8 (list, handle** out): whom "the player" has in front of him, asked from his "has target" triggers. In a script
// of the other player's: whom that player's game named last.
static player_list_t g_target_list_orig = nullptr;
static uint16_t g_told_target = 0;  // game thread
static uint8_t** __fastcall target_list_hook(uint8_t* list, uint8_t** out) {
    uint8_t *graph = *(uint8_t**)(list - 0x30 + 0x10), *of = graph ? *(uint8_t**)(graph + 0x58) : nullptr;
    if (!is_player(of) || of == controlled()) return g_target_list_orig(list, out);
    uint8_t* e = g_told_target ? entity_by_id(g_told_target) : nullptr;
    *out = e ? *(uint8_t**)(e + 0xA0) : nullptr;
    if (*out) _InterlockedIncrement((long*)(*out + 8));
    return out;
}
static void act_tell_about(uint8_t* e, uint8_t code, ActKey k) {
    k.pad = *(uint16_t*)(e + 0x108);
    uint8_t body[1 + sizeof(k)] = {code};
    memcpy(body + 1, &k, sizeof(k));
    engine_msg_send(MSG_ACT, body, sizeof(body));
}
// The scripts of a player's own body run in that player's game only. What they do to somebody else (a guard knocked out from
// behind) or, the partner's, to the player's life (fire, radiation) has to happen in the other game too: there the same block
// of its copy of this body's script runs. Engine actions stay out: "move2camera" would use that game's own camera.
static void act_tell(const std::string& name, uint8_t code, ActKey k, uint8_t* a) {
    if (name.rfind("actions/engine/", 0) == 0) return;
    uint8_t* e = nullptr;
    for (auto& [c, what] : block_outputs(a))
        if (int id = strcmp(what, "target") ? -1 : act_target_id(a, 0, c - a); id >= 0) e = entity_by_id(id);
    if (!e || !is_creature(e)) return;
    if (is_player(e) && (!my_side() || !act_on_life(name))) return;
    act_tell_about(e, code, k);
}
// RVA 0x3E90C0 / 0x3E9120 (trigger "zombie", creature): enters the creature's list / leaves it. A creature that dies while
// one waits there does not fall down, the script still plays the end of the scene with it. The other game's copy of a
// player's own script has to take hold of the creature as well: otherwise the body drops there at once, and when that is the
// host's game, the partner's scene never ends. The scripts of the world run on the host, so the partner's game hears of theirs.
using hold_t = uint64_t(__fastcall*)(uint8_t*, uint8_t*);
static hold_t g_hold_orig[2] = {};
static bool others_own_script(uint8_t* block) {
    uint8_t *g = *(uint8_t**)(block + 0x10), *of = g ? *(uint8_t**)(g + 0x58) : nullptr;
    return is_player(of) && of != controlled();
}
template <int off>
static uint64_t __fastcall hold_hook(uint8_t* trigger, uint8_t* e) {
    ActKey k;
    uint8_t *me = controlled(), *g = *(uint8_t**)(trigger + 0x10);
    uint8_t* of = g ? *(uint8_t**)(g + 0x58) : nullptr;
    if (me && of && is_creature(e) && (of == me || (engine_hosting() && g_partner_here && !is_player(of)))) {
        uint8_t** in = *(uint8_t***)(e + 0x700);
        // "leaves" is called for every such trigger whenever the player looks somewhere else, waiting or not
        if ((!off || std::find(in, in + *(uint16_t*)(e + 0x70A), trigger) != in + *(uint16_t*)(e + 0x70A)) && act_key(trigger, &k))
            act_tell_about(e, kActHold + off, k);
    }
    return g_hold_orig[off](trigger, e);
}
// RVA 0x4737CC (trigger): what it waited for has happened (also used by "die" and others). Not for a copy: that script runs in the other game.
static uint64_t(__fastcall* g_trigger_fired_orig)(uint8_t*) = nullptr;
static uint64_t __fastcall trigger_fired_hook(uint8_t* t) { return others_own_script(t) ? 0 : g_trigger_fired_orig(t); }
// RVA 0x6951C0 (level, handle** what, handle** to, times, flag, u32 1 = the bag a dead player leaves): gives somebody a copy
// of an entity, like the things bought in a shop. Only the server makes entities: the partner paid and got nothing. Its
// game asks the host now. The slot of a new gun and the like is noted on the one in the shop (item+0xAA..0xB1).
using give_t = uint64_t(__fastcall*)(uint8_t*, uint8_t***, uint8_t***, uint32_t, uint32_t, uint32_t);
static give_t g_give_orig = nullptr;
static uint64_t __fastcall give_hook(uint8_t* level, uint8_t*** what, uint8_t*** to, uint32_t times, uint32_t flag, uint32_t bag) {
    uint8_t* e = *what && **what ? **what - 0xA0 : nullptr;
    if (my_side() && !bag && e && *to && **to && **to - 0xA0 == controlled()) {
        uint8_t* item = item_of(e);
        const Give g = {*(uint16_t*)(e + 0x108), (uint16_t)times, (uint8_t)flag, item ? *(uint64_t*)(item + 0xAA) : 0};
        engine_msg_send(MSG_GIVE, &g, sizeof(g));
        if (item && gun_slot(item[0xAA])) g_bought = {entity_name(e + 0xA0), item[0xAA], GetTickCount64()};  // ours comes with the slot of its type
        LOG_INFO(std::string("engine: asked the host for ") + std::to_string(times) + " '" + entity_name(e + 0xA0) + "'");
    }
    return g_give_orig(level, what, to, times, flag, bag);
}
// RVA 0x6A9710 (server object, handle** what, 0): removes an entity. The gun shop calls it (RVA 0x546BA0, 0x549FF0) for a gun
// that is sold or traded in and waits until its slot is empty.
using remove_t = uint64_t(__fastcall*)(void*, uint8_t***, uint32_t);
static remove_t g_remove_orig = nullptr;
static uint64_t __fastcall remove_hook(void* server, uint8_t*** what, uint32_t now) {
    const size_t from = (uint8_t*)_ReturnAddress() - (uint8_t*)GetModuleHandleA(nullptr);
    if (from > 0x546BA0 && from < 0x54A180 && my_side() && *what && **what) {
        const Give g = {*(uint16_t*)(**what + 0x68), 0, 0, 0};
        engine_msg_send(MSG_GIVE, &g, sizeof(g));
        LOG_INFO(std::string("engine: sold '") + entity_name(**what) + "'");
    }
    return g_remove_orig(server, what, now);
}
// Host: in both games. The engine's way is an event, and events wait while the host's game is paused. With nobody there to tell it goes at
// once: a partner who left and came back during the host's pause menu still got its old body with the world, but not the event. The host
// gave the ids of the old body's things away again, the partner's game took such a thing for its own player and crashed.
static void remove_entity(uint8_t* e) {
    std::vector<uint16_t> guarded;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (auto& [b, id] : g_guarded) if (*(uint8_t**)(*(uint8_t**)(b + 0x10) + 0x58) == e) guarded.push_back(id);
    }
    for (uint16_t id : guarded)  // a player who left or died in the middle of a takedown: as "death protection" ends
        if (uint8_t* c = entity_by_id(id); is_creature(c)) ((void(__fastcall*)(uint8_t*, float, float, uint32_t, uint32_t))(*(void***)c)[0xE40 / 8])(c, -1, -1, 0, 0);
    if (g_remove_orig) g_remove_orig(*(void**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD850), (uint8_t***)(e + 0xA0), !g_partner_here);
}
static void give_command(const std::string& args) {  // host
    unsigned what = 0, times = 0, flag = 0, from = 0;
    unsigned long long now = 0;
    sscanf(args.c_str(), "%x %u %u %llx %u", &what, &times, &flag, &now, &from);
    uint8_t *e = entity_by_id(what), *to = from > 0 && from < kSlots ? body_of(from) : nullptr, *item = e ? item_of(e) : nullptr;
    const bool ok = e && to && *(void**)(e + 0xA0) && *(void**)(to + 0xA0) && my_side() == 0 && times <= 100;
    LOG_INFO("engine: for the partner: " + std::to_string(times) + " '" + (e ? entity_name(e + 0xA0) : "") + "'" + (ok ? "" : " (not possible)"));
    if (!ok) return;
    if (!times) {
        if (parent_of(e) == to) remove_entity(e);
        return;
    }
    const uint64_t was = item ? *(uint64_t*)(item + 0xAA) : 0;
    if (item) *(uint64_t*)(item + 0xAA) = now;
    g_give_orig(*(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD820), (uint8_t***)(e + 0xA0), (uint8_t***)(to + 0xA0), times, flag, 0);
    if (item) *(uint64_t*)(item + 0xAA) = was;
}
// "trade/take item" (RVA 0x5A86F0: block, handle** thing) hands the player a thing, "trade/get player gold" (0x5A8C70: block) takes coins. Both mean the level's own
// player and run in both games: the one gun of the story hung on the host in one game and on the partner in the other, and a beggar took coins from both.
// Now it is the owner of the script or whoever used its trigger last; that game does it and tells the other.
static int trade_side(uint8_t* block) {  // whose player, -1 nobody used it: the story
    uint8_t* g = *(uint8_t**)(block + 0x10);
    if (const int o = script_owner(g); o >= 0) return o;
    std::lock_guard<std::mutex> lk(g_act_mtx);
    auto it = g_user.find(g);
    return it == g_user.end() ? -1 : it->second;
}
static int other_side() {  // the one to go to: for a guest the host, for the host the guest who is ahead, else the first one
    if (my_side()) return 0;
    if (g_lead > 0 && body_of(g_lead)) return g_lead;
    for (int s = 1; s < kSlots; ++s) if (body_of(s)) return s;
    return 1;
}
static uint8_t* other_body() { return engine_hosting() || engine_client_in_session() ? body_of(other_side()) : nullptr; }
// Is there a piece of the level that does not move within 2 m below this point? PhysX 3.3.1: the scene is world+0xF8, its virtual functions 86 raycast, 97 and 98 lock and unlock for reading.
// A shape's own mark for such questions (its virtual function 19) holds its collision group: 5 is the volume of a zone, 10 that of a closed wall, a player is 6. Which groups meet: 18 by 18 bytes at RVA 0xF577E0.
static bool floor_below(const float* p) {
    uint8_t *world = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD8A0), *scene = world ? *(uint8_t**)(world + 0xF8) : nullptr;
    void** v = scene ? *(void***)scene : nullptr;
    if (!v || memcmp(v[86], "\x48\x8B\xC4\xF3\x0F\x11\x58\x20", 8) != 0) return true;  // another PhysX3_x64.dll: we can't tell
    struct Hits { void* const* table; uint8_t rest[248]; };  // PxRaycastBuffer without room for more than the first hit
    static void* const table[3] = {(void*)+[](void*, const void*, uint32_t) { return false; }, (void*)+[](void*) {}, (void*)+[](void*, uint32_t) {}};
    static void* const solid[3] = {(void*)+[](void*, const void*, void* shape, const void*, void*) {
        uint32_t mark[4];
        ((void*(__fastcall*)(void*, uint32_t*))(*(void***)shape)[19])(shape, mark);
        const uint32_t group = mark[0] & 0x7F;
        return group < 18 && group != 5 && group != 10 && ((uint8_t*)GetModuleHandleA(nullptr))[0xF577E0 + group * 18 + 6] ? 2 : 0;  // blocks, passes
    }, table[0], table[1]};
    void* const* filter = solid;
    Hits hits = {table};
    const float from[3] = {p[0], p[1] + 1, p[2]}, down[3] = {0, -1, 0};
    const uint16_t what = 4;                                                  // the distance
    const struct { uint32_t data[4]; uint16_t flags[4]; } still = {{}, {5}};  // static things, asks the filter
    ((void(__fastcall*)(void*, const char*, uint32_t))v[97])(scene, nullptr, 0);
    const bool hit = ((bool(__fastcall*)(void*, const float*, const float*, float, void*, const uint16_t*, const void*, void*, const void*))v[86])(scene, from, down, 3, &hits, &what, &still, &filter, nullptr);
    ((void(__fastcall*)(void*))v[98])(scene);
    return hit;
}
// RVA 0x4006F0 (block "move2cover", handle** what, matrix*): finds the place, 0 = none. That is how a demon lets go of its prey (l09, l21, l24): at the nearest point of the cover table to where it
// flies just then, first a point of the way and, if none is within 10 m, one where enemies appear. In l24 the points of the way are edges, from which a motion pulls the prey up, and in l21 20 m falls
// begin there. The demons of l21's square have the script of l09, whose points are on the ground. With two players about they fly near the wrong ones, and the partner fell to death. No floor and
// no climb: the other kind. Nothing near at all: back to where it took them, or they would hang in its claws for good.
using landing_t = uint64_t(__fastcall*)(uint8_t*, uint8_t***, float*);
static landing_t g_landing_orig = nullptr;
static bool climbs(uint8_t* g) {
    std::lock_guard<std::mutex> lk(g_act_mtx);
    for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i)
        if (uint8_t* b = (*(uint8_t***)(g + 8))[i]; block_name(b) == "triggers/event/anim" && !strcmp(block_text(b, 0xA0), "tag_move_player")) return true;
    return false;
}
static uint64_t __fastcall landing_hook(uint8_t* block, uint8_t*** what, float* m) {
    const uint64_t found = g_landing_orig(block, what, m);
    uint8_t* g = *(uint8_t**)(block + 0x10);
    const int owner = script_owner(g);
    const uint8_t* prey = owner < 0 ? nullptr : body_of(owner);
    if (!prey || !what || !*what || !**what || !starts_with(entity_name(**what), {"dummy_demon"})) return found;
    int others;
    pins_of(block + 0xA8, &others);  // "failed"
    if (found ? !others || floor_below(m + 12) || climbs(g) : others) return found;
    LOG_INFO(found ? "engine: no floor where the demon lets go, another place" : "engine: nowhere near to let go, back to where the demon took them");
    if (found) return 0;
    memcpy(m, prey + 0xC0, 64);
    m[3] = m[7] = m[11] = 0, m[15] = 1;
    return 1;
}
// Room for a copy of the thing on that player? With the network on, the engine tries no second slot for a gun. The play style "Survival" has two slots for them.
static bool gift_fits(uint8_t* e, uint8_t* to, uint32_t anyway = 1) {  // anyway: also what the script hasn't made "useful for player" yet
    uint8_t* item = item_of(e);
    if (!*(void**)(e + 0xA0) || !*(void**)(to + 0xA0)) return false;
    if (gun_slot(item[0xAA])) return guns_of(to).size() < (*((uint8_t*)GetModuleHandleA(nullptr) + 0xFD51EC) ? 2u : 3u);
    int why = 0;
    void* who = ((void*(__fastcall*)(void*))(*(void***)to)[0x6E0 / 8])(to);
    return who && ((int(__fastcall*)(void*, void*, uint32_t, int*, uint32_t, uint32_t))(*(void***)item)[0x88 / 8])(item, who, 0, &why, anyway, 0);
}
// Rounds, coins, filters, medkits and grenades melt into what a player has of that sort, and each game counts for its own player. A copy that melts in the host's
// game never reached the partner, so of these each game hangs the thing itself on its own player.
static bool melts(uint8_t* e, uint8_t* item) { return !gun_slot(item[0xAA]) && class_of(e) != 0xAFAA90 && count_of(e) >= 0; }
static void hang_on(uint8_t* e, uint8_t* item, uint8_t* who, uint32_t flag) {
    if (!*(void**)(e + 0xA0) || !*(void**)(who + 0xA0) || parent_of(e) == who) return;
    auto* exe = (uint8_t*)GetModuleHandleA(nullptr);
    item[0xAD] = 1;
    ((void(__fastcall*)(void*))(exe + 0x6D35D0))(e);
    ((void(__fastcall*)(void*, void*, uint32_t))(exe + 0x6D40F0))(e + 0xA0, who + 0xA0, flag);
}
static bool gift_copy(uint8_t* e, uint8_t* to, uint32_t flag) {  // host
    const bool fits = gift_fits(e, to);
    LOG_INFO("engine: '" + std::string(entity_name(e + 0xA0)) + (fits ? "' for the " : "': no room for a second one, ") + (to == controlled() ? "host" : "partner") + (fits ? " too" : ""));
    if (fits) g_give_orig(*(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD820), (uint8_t***)(e + 0xA0), (uint8_t***)(to + 0xA0), 1, flag, 0);
    return fits;
}
// l30 hands out a flamethrower. Whoever has three guns hangs one on the railcar first ("trade/purge slot", RVA 0x5A8450), but the script looks at the host's slots only.
// So the partner's game does that when the host's says so, and gets its flamethrower then.
static struct { uint16_t what; uint8_t flag; uint64_t until; } g_gift_late[kSlots];
static void gift_needs_room(uint8_t* graph, const Take& t, int side) {  // host
    std::lock_guard<std::mutex> lk(g_act_mtx);
    for (int i = 0; i < *(uint16_t*)(graph + 0x12); ++i) {
        uint8_t *b = (*(uint8_t***)(graph + 8))[i], body[1 + sizeof(ActKey)] = {1};
        if (block_name(b) != "trade/purge slot" || !act_key(b, (ActKey*)(body + 1))) continue;
        engine_msg_send(MSG_ACT, body, sizeof(body), 1u << side);
        g_gift_late[side] = {t.what, t.flag, GetTickCount64() + 3000};
        return;
    }
}
static void gift_late() {  // host, every frame
    for (int s = 1; s < kSlots; ++s) {
        auto& late = g_gift_late[s];
        uint8_t *e = late.until ? entity_by_id(late.what) : nullptr, *to = e ? body_of(s) : nullptr;
        if (!to || GetTickCount64() > late.until) { late.until = 0; continue; }
        if (!gift_fits(e, to)) continue;
        Take t = {late.what, kNobody, 0, gift_copy(e, to, late.flag)};
        engine_msg_send(MSG_TAKE, &t, sizeof(t), 1u << s);
        late.until = 0;
    }
}
static uint64_t(__fastcall* g_purge_orig)(uint8_t*, uint8_t***) = nullptr;
static uint64_t __fastcall purge_hook(uint8_t* b, uint8_t*** where) {
    if (!engine_client_in_session() || g_act_from_host == b) return g_purge_orig(b, where);
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        uint8_t* g = *(uint8_t**)(b + 0x10);
        for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i)
            if (block_name((*(uint8_t***)(g + 8))[i]) == "trade/take item") return 0;
    }
    return g_purge_orig(b, where);  // the story takes all guns away (l01, l36): each game from its own player
}
static uint64_t(__fastcall* g_take_orig)(uint8_t*, uint8_t***) = nullptr;
static uint64_t __fastcall take_hook(uint8_t* b, uint8_t*** what) {
    const int side = (std::max)(trade_side(b), 0);
    uint8_t *e = *what && **what ? **what - 0xA0 : nullptr, *item = e ? item_of(e) : nullptr, *other = side == my_side() ? other_body() : body_of(side);
    if (!other || !other_body()) return g_take_orig(b, what);
    uint8_t *g = *(uint8_t**)(b + 0x10), *of = *(uint8_t**)(g + 0x58);
    if (side != my_side())  // the other game does it, here only what comes of it: "finish" (with a player or gone already: that game was quicker) or "toomany"
        return ((uint64_t(__fastcall*)(void*))((uint8_t*)GetModuleHandleA(nullptr) + 0x735D60))(b + (!item || is_player(parent_of(e)) || gift_fits(e, other, b[0xCA]) ? 0x40 : 0x88));
    if (!item) return g_take_orig(b, what);
    // All players get it: what the story gives, a hidden box. A script that comes with the thing itself would come with the copy too, and copy that one. What
    // loot_split has shared out already is this player's. The grenade of a trap is not useful yet at the first press: nobody gets it then.
    const bool own = !of || of == e || parent_of(of) == e, not_yet = !gift_fits(e, controlled(), b[0xCA]) && gift_fits(e, controlled());
    Take t = {*(uint16_t*)(e + 0x108), (uint8_t)my_side(), b[0xC9], (uint8_t)(not_yet || loot_side(*(uint16_t*)(e + 0x108)) == my_side() ? 0 : melts(e, item) ? 2 : !own)};
    uint32_t got = 0;  // host: the guests who have a copy now
    for (int s = 1; engine_hosting() && t.both == 1 && s < kSlots; ++s)
        if (uint8_t* p = body_of(s); p && gift_copy(e, p, t.flag)) got |= 1u << s;
        else if (p && gun_slot(item[0xAA])) gift_needs_room(g, t, s);
    const uint64_t r = g_take_orig(b, what);
    uint8_t* server = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD850);  // +0xA8 what will be hung on somebody, 0x28 bytes each, count +0xB2
    bool took = false;
    for (int i = 0; i < *(uint16_t*)(server + 0xB2); ++i) took |= *(uint16_t*)(*(uint8_t**)(server + 0xA8) + i * 0x28 + 0x20) == t.what;
    if (!took) t.by = kNobody;  // no room for it here; the host may still want its own
    const auto tell = [&](uint32_t to) { if (to && (took || t.both)) engine_msg_send(MSG_TAKE, &t, sizeof(t), to); };
    if (engine_hosting() && t.both == 1) tell(got), t.both = 0, tell(~got);
    else tell(kAll);
    if (!took && t.both == 2 && *what && **what) hang_on(e, item, other, t.flag);  // so it is gone here as well
    return r;
}
static void take_command(const std::string& args) {  // the other game's player took it there
    unsigned v[5] = {};  // the last: from which player
    sscanf(args.c_str(), "%x %u %u %u %u", &v[0], &v[1], &v[2], &v[3], &v[4]);
    uint8_t *e = entity_by_id(v[0]), *item = e ? item_of(e) : nullptr, *me = controlled(), *by = v[1] < kSlots ? body_of(v[1]) : nullptr;
    LOG_INFO("engine: " + std::string(v[1] >= kSlots ? "nobody" : v[1] ? "the partner" : "the host") + " takes '" + (e ? entity_name(e + 0xA0) : "") + "'" +
             (!item || (v[1] < kSlots && !by) ? " (not possible)" : ""));
    if (!item || !me) return;
    for (int s = 1; engine_hosting() && v[3] == 1 && s < kSlots; ++s) if (uint8_t* p = s == (int)v[4] ? nullptr : body_of(s)) gift_copy(e, p, v[2]);  // for the other guests as well
    if (v[3] == 1 && by != me && (!engine_hosting() || gift_copy(e, me, v[2])) && gun_slot(item[0xAA])) g_gift_gun_at = GetTickCount64();
    if (v[3] == 2 && gift_fits(e, me)) by = me;
    if (by) hang_on(e, item, by, v[2]);
}
static uint64_t(__fastcall* g_gold_orig)(uint8_t*) = nullptr;
static uint64_t __fastcall gold_hook(uint8_t* b) {  // price +0xE8 (all there is, if +0xEC), outputs +0xA8 paid and +0x88 not enough
    const int side = (std::max)(trade_side(b), 0);
    uint8_t* other = other_body() && side != my_side() ? body_of(side) : nullptr;
    if (!other) return g_gold_orig(b);
    auto* exe = (uint8_t*)GetModuleHandleA(nullptr);  // the other one pays, over there: only the answer
    const uint32_t has = ((uint32_t(__fastcall*)(void*))(exe + 0x1E5730))(((void*(__fastcall*)(void*))(*(void***)other)[0x6E0 / 8])(other));
    if (b[0xEC]) *(uint32_t*)(b + 0xE8) = has;
    return ((uint64_t(__fastcall*)(void*))(exe + 0x735D60))(b + (has >= *(uint32_t*)(b + 0xE8) ? 0xA8 : 0x88));
}
static uint64_t(__fastcall* g_test_orig)(uint8_t*, void*) = nullptr;
static uint64_t __fastcall test_hook(uint8_t* b, void* thing) {  // "trade/test my weapon": is such a thing in the pockets of the level's own player?
    const int side = (std::max)(trade_side(b), 0);
    uint8_t *other = other_body() && side != my_side() ? body_of(side) : nullptr, **own = (uint8_t**)(*(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD820) + 0x38), *me = *own;
    if (other) *own = other;
    const uint64_t r = g_test_orig(b, thing);
    *own = me;
    return r;
}
// RVA 0x278F40: every gun makes its bullets here. A gun in somebody's hand fires in both games by itself, a mounted one
// (class vtable RVA 0xA75EF8, item at +0x5F0 with vtable RVA 0xA76E60) only where its gunner plays: it is not in the network, and
// when both sit at it each game turns and fires its own. The other game gets the shots, or the partner's would hit nobody. The host
// tells those of its soldiers as well.
static uint8_t* gun_base(uint8_t* gun) {  // what it stands on, all the way down: for the turret of l17 the trolley. Itself if it hangs on nothing
    while (uint8_t* on = parent_of(gun)) gun = on;
    return gun;
}
using bullet_t = uint64_t(__fastcall*)(uint8_t* item, const float* at, const float* dir, void* spread_state, float spread, void* kind, void* hit, uint8_t*** who,
                                       uint8_t*** gun, uint32_t, uint32_t, uint32_t);
static bullet_t g_bullet_orig = nullptr;
static uint64_t __fastcall bullet_hook(uint8_t* item, const float* at, const float* dir, void* ss, float spread, void* kind, void* hit, uint8_t*** who,
                                       uint8_t*** gun, uint32_t a, uint32_t b, uint32_t c) {
    uint8_t* by = *(uint8_t**)item == (uint8_t*)GetModuleHandleA(nullptr) + 0xA76E60 && my_side() >= 0 && *who && **who ? **who - 0xA0 : nullptr;
    if (by && (by == controlled() || (my_side() == 0 && !is_player(by)))) {
        Shot s = {*(uint16_t*)(item - 0x5F0 + 0x108), *(uint16_t*)(item - 0x5F0 + 0x718), {}, {}, spread};
        // As seen from what the gun stands on: until the shot is over there a trolley has gone two metres further, and those who chase it as well
        const float to[3] = {at[0] + dir[0], at[1] + dir[1], at[2] + dir[2]};
        const uint8_t* on = gun_base(item - 0x5F0);
        to_axes(on, at, s.at);
        to_axes(on, to, s.dir);
        for (int i = 0; i < 3; ++i) s.dir[i] -= s.at[i];
        engine_msg_send(MSG_SHOT, &s, sizeof(s));
        static int logged = 0;
        if (logged++ < 5) {
            char t[200];
            snprintf(t, sizeof(t), "engine: shot of mounted gun %X from RVA %zX, spread %.4f, %X %X %X", s.gun, (uint8_t*)_ReturnAddress() - (uint8_t*)GetModuleHandleA(nullptr), spread, a, b, c);
            LOG_INFO(t);
        }
    }
    return g_bullet_orig(item, at, dir, ss, spread, kind, hit, who, gun, a, b, c);
}
static void gun_heard(uint8_t* gun) {  // the sound of a shot is the script's. Where that belongs to each player alone (own_place), nobody tells us of it
    std::vector<uint8_t**> sounds;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (uint8_t* g : g_graphs)
            for (int i = 0; *(uint8_t**)(g + 0x58) == gun && i < *(uint16_t*)(g + 0x12); ++i)
                for (uint8_t** pin : gun_pins((*(uint8_t***)(g + 8))[i], "on_shot")) if (block_name(pin[0]).rfind("actions/entity/play[P]/sound", 0) == 0) sounds.push_back(pin);
    }
    for (uint8_t** pin : sounds) if (own_place(pin[0])) pin_call(pin);
}
static void shot_command(const std::string& args) {  // as the scripts' "one shot" does it, RVA 0x35FAF0
    unsigned id = 0, left = 0, from = 0;
    alignas(16) float v[2][4] = {};
    float spread = 0;
    auto* u = (unsigned*)v;
    if (sscanf(args.c_str(), "%x %x %x %x %x %x %x %x %x %u", &id, &left, u, u + 1, u + 2, u + 4, u + 5, u + 6, (unsigned*)&spread, &from) != 10) return;
    uint8_t *e = entity_by_id(id), *other = from < kSlots ? body_of(from) : nullptr, *exe = (uint8_t*)GetModuleHandleA(nullptr);
    if (!e || !other || !g_bullet_orig || *(uint8_t**)e != exe + 0xA75EF8 || !*(void**)(e + 0xA0) || !*(void**)(other + 0xA0)) return;
    const float at[3] = {v[0][0], v[0][1], v[0][2]}, to[3] = {at[0] + v[1][0], at[1] + v[1][1], at[2] + v[1][2]};
    from_axes(gun_base(e), at, v[0]);
    from_axes(gun_base(e), to, v[1]);
    for (int i = 0; i < 3; ++i) if (v[1][i] -= v[0][i]; !(fabsf(v[0][i] - ((float*)(e + 0xF0))[i]) < 20) || !(fabsf(v[1][i]) <= 1.01f)) return;  // not its muzzle
    uint8_t *item = e + 0x5F0, *kind = *(uint8_t**)(e + 0x1B8);
    alignas(16) uint8_t hit[0x100] = {};
    ((void(__fastcall*)(uint8_t*, void*))(*(void***)item)[0x58 / 8])(item, hit);
    for (int i = 0; i < *(int*)(kind + 0x254) && i < 16; ++i)
        g_bullet_orig(item, v[0], v[1], e + 0x760, spread, kind + 0x1A8, hit, (uint8_t***)(gunner_of(e) ? e + 0x4D0 : other + 0xA0), (uint8_t***)(e + 0xA0), e[0x6F3], 0, 1);
    gun_heard(e);
    if (e[0x840]) return;  // the turret of l17 seats both: what we see of it is ours
    for (int show : {0x27AB10, 0x27A3B0, 0x27AA60}) ((void(__fastcall*)(uint8_t*))(exe + show))(item);  // smoke, fire, light
    *(uint32_t*)(e + 0x718) = left;
    if (const uint32_t belt = *(uint32_t*)(e + 0x720); left < belt)  // the last rounds show, each is a bone
        px<void>(px<uint8_t*>(*(uint8_t**)(e + 0x100), 0x18), 8, (uint32_t)(*(uint16_t**)(e + 0x830))[belt - 1 - left], 0, 0);
    static int logged = 0;
    if (logged++ < 5) LOG_INFO("engine: the other game fires the mounted gun: " + args);
}
// RVA 0x72F6C0 (trigger): a signal has arrived. What the script of one player tells "the player" ("you are dead", "no gas
// here") is not for the other one.
using signal_t = void(__fastcall*)(uint8_t*);
static signal_t g_signal_orig = nullptr;
static void __fastcall signal_hook(uint8_t* t) {
    uint8_t* e = *(uint8_t**)(*(uint8_t**)(t + 0x10) + 0x58);
    if (g_signal_only && e != g_signal_only) return;
    if (g_signal_owner >= 0 && is_player(e) && side_of(e) != g_signal_owner) return;
    g_signal_orig(t);
}
// What the level's scripts set on "the player" for good goes with its body: a partner that joins or gets a new body after a
// death had its gun out in stations, no way point, no tasks on the map, and burned in fires that were out.
//  - Guns away (civil mode), how fast it may walk and signals that the player's own scripts keep in mind: g_level_acts has
//    the blocks that did it, in order, on both sides. The host sends its list with the replay.
//  - Way point, friend mode, tasks: the save puts them on the client's copy of the host's body. That copy is kept up to date.
//  - Being in a station: that copy hears the level's signals as well, see below.
//  - Camera tracks that loop (l19 looks from 20 cm higher for a whole scene, shaking rides): g_level_acts again.
static bool act_call(act_slot_t f, uint8_t* block);
static uint8_t* entity_child(uint8_t* e, int i);
static const char* block_text(uint8_t* b, int at) {
    uint8_t* s = *(uint8_t**)(b + at);
    return s ? (const char*)s + 0x14 : "";
}
static const char kCamTrack[] = "actions/player/play camera-effect";
// The track of such a block (name +0x88) if it runs and loops, see track_create_hook. RVA 0x6C2F10: running track by name.
static uint8_t* cam_track(uint8_t* b) {  // running now
    uint8_t *exe = (uint8_t*)GetModuleHandleA(nullptr), *pm = *(uint8_t**)(exe + 0xFBD7A8), *mgr = pm ? *(uint8_t**)(pm + 0x10) : nullptr;
    return mgr && *(void**)(b + 0x88) ? ((uint8_t*(__fastcall*)(uint8_t*, void*))(exe + 0x6C2F10))(mgr, b + 0x88) : nullptr;
}
static uint8_t* cam_loop(uint8_t* b) {
    uint8_t* t = cam_track(b);
    return t && *(uint16_t*)(*(uint8_t**)(t + 8) + 8) & 4 ? t : nullptr;
}
static uint8_t* block_by_key(const ActKey& k);
static bool cam_track_over(const ActLogged& l) {  // nothing for a joiner: over long ago, or a loop that level_acts tells
    ActKey k;
    memcpy(&k, l.body + 1, sizeof(k));
    uint8_t* b = block_by_key(k);
    return b && block_name(b) == kCamTrack && (!cam_track(b) || cam_loop(b));
}
static const char kScene[] = "camera_attach_scene_";  // "start" and "end"
static const char kMovement[] = "actions/player/movement";
static bool act_lasts(const std::string& n, uint8_t* a) {
    if (n != "actions/engine/signal[S]") return n == "actions/player/civil mode" || n == kMovement;
    return starts_with(block_text(a, 0x38), {"always_emerge", "no_way_back", "fire_zone_", "player_rain_", "heavy_player_rain_", "no_electro_anom", "gas_on", "gas_off", kScene});
}
static void level_act_note(const std::string& n, uint8_t* a, bool on) {
    auto topic = [&](uint8_t* b) {  // "gas_on" ends "gas_off", and any block of a camera track ends it
        if (n == kCamTrack) return std::string(block_text(b, 0x88));
        std::string s = block_text(b, 0x38);
        for (const char* end : {"_on", "_off", "_start", "_end"}) if (size_t k = strlen(end); s.size() > k && !s.compare(s.size() - k, k, end)) return s.substr(0, s.size() - k);
        return s;
    };
    std::lock_guard<std::mutex> lk(g_act_mtx);
    auto& l = g_level_acts;
    if (n == "actions/engine/signal[S]" || n == kCamTrack) l.erase(std::remove_if(l.begin(), l.end(), [&](uint8_t* b) { return block_name(b) == n && topic(b) == topic(a); }), l.end());
    auto it = std::find(l.begin(), l.end(), a);
    // civil modes are a stack in the engine: "off" ends the last one, whoever switched it on
    if (!on && it == l.end() && n == "actions/player/civil mode")
        for (size_t i = l.size(); i-- > 0 && it == l.end();) if (block_name(l[i]) == n) it = l.begin() + i;
    if (it != l.end()) l.erase(it);
    if (on) l.push_back(a);
}
// Host: for a joiner. After a save is loaded the list is empty, but the inventory (vtable RVA 0xB2D218) still has the blocks
// of its civil modes: 32 bytes each at +0x6B8, the block at +0x10, count u16 +0x6C2. The looping camera tracks run again too.
// Those that one of our own scripts may be playing are left out, the partner has its own; the station's script tells if it is.
static uint8_t* signal_trigger(uint8_t* body, const char* signal);
// The blocks that hold our camera. A loaded save hangs it up again without them: then they are found by the thing it hangs on (+0xF0 of the active camera, a link)
// and by the one it looks at (player+0xF78). Another block with the same thing shows the same picture. Which one did it is noted at +0x98 of the set, but not in a save.
static void scene_camera(std::vector<uint8_t*>& l) {
    uint8_t *me = controlled(), *cams = me ? *(uint8_t**)(me + 0x640) : nullptr;
    if (!cams) return;
    const auto id = [](uint8_t* link) { uint8_t** h = *(uint8_t***)link; return h && *h ? *(uint16_t*)(*h - 0xA0 + 0x108) : -1; };
    uint8_t* by = *(uint8_t**)(cams + 0x98);
    int on = id(*(uint8_t**)(cams + 0x38 + 8 * *(int*)(cams + 0x68)) + 0xF0), at = id(me + 0xF78);
    std::lock_guard<std::mutex> lk(g_act_mtx);
    for (uint8_t* g : g_graphs)
        for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i) {
            uint8_t* b = (*(uint8_t***)(g + 8))[i];
            const std::string& n = block_name(b);
            if (n == "actions/player/attach camera" && on >= 0 && (by ? b == by : act_target_id(b, 0, 0xC0) == on)) l.push_back(b), on = -1;
            if (n == "actions/player/lock camera" && at >= 0 && act_target_id(b, 0) == at) l.push_back(b), at = -1;
        }
}
static std::vector<ActKey> level_acts() {
    uint8_t *me = controlled(), *inv = me ? *(uint8_t**)(me + 0xB70) : nullptr;
    std::vector<uint8_t*> l;
    if (inv && *(uint8_t**)inv == (uint8_t*)GetModuleHandleA(nullptr) + 0xB2D218)
        for (int i = 0; i < *(uint16_t*)(inv + 0x6C2); ++i)
            if (uint8_t* b = *(uint8_t**)(*(uint8_t**)(inv + 0x6B8) + 32 * i + 0x10); b && *(uint8_t**)(b + 0x10)) {
                const int kind = script_kind(*(uint8_t**)(b + 0x10));
                if (kind == SCRIPT_PLAIN || kind == SCRIPT_SCENE) l.push_back(b);
            }
    const uint8_t* station = me ? signal_trigger(me, "civil_station_movement_off") : nullptr;
    std::vector<uint8_t*> graphs, cams, moves;
    std::set<uint8_t*> ours;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (uint8_t* b : g_level_acts) if (std::find(l.begin(), l.end(), b) == l.end() && (block_name(b) != kCamTrack || cam_loop(b))) l.push_back(b);
        graphs.assign(g_graphs.begin(), g_graphs.end());
        for (uint8_t* g : graphs)
            for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i)
                if (uint8_t* b = (*(uint8_t***)(g + 8))[i]; b && block_name(b) == kCamTrack && cam_loop(b)) cams.push_back(b);
                else if (b && block_name(b) == kMovement) moves.push_back(b);
        if (std::any_of(l.begin(), l.end(), [](uint8_t* b) { return block_name(b) == kMovement; })) moves.clear();
    }
    // Walking limits: the body has the values (7 floats) of the block that set them, at +0x98 there.
    auto sets_ours = [&](uint8_t* b) {
        for (int i = 0; i < 7; ++i) if (fabsf(*(float*)(b + 0x98 + 4 * i) - *(float*)(me + 0x16EC + 4 * i)) > 0.001f) return false;
        const int kind = script_kind(*(uint8_t**)(b + 0x10));
        return kind == SCRIPT_PLAIN || kind == SCRIPT_SCENE;
    };
    if (me) if (auto b = std::find_if(moves.begin(), moves.end(), sets_ours); b != moves.end()) l.push_back(*b);
    for (uint8_t* b : cams)
        if (uint8_t* g = *(uint8_t**)(b + 0x10); *(uint8_t**)(g + 0x58) == me && !(station && *(uint8_t**)(station + 0x10) == g && station[0x60] != 1)) ours.insert(cam_loop(b));
    for (uint8_t* b : cams)
        if (const int kind = script_kind(*(uint8_t**)(b + 0x10)); (kind == SCRIPT_PLAIN || kind == SCRIPT_SCENE) && !ours.count(cam_loop(b)) && std::find(l.begin(), l.end(), b) == l.end()) l.push_back(b);
    std::vector<uint8_t*> held;
    scene_camera(held);
    for (uint8_t* b : held) if (const int kind = script_kind(*(uint8_t**)(b + 0x10)); kind == SCRIPT_PLAIN || kind == SCRIPT_SCENE) l.push_back(b);
    std::vector<ActKey> keys;
    for (uint8_t* b : l) if (ActKey k; act_key(b, &k)) keys.push_back(k);
    return keys;
}
static uint8_t* signal_trigger(uint8_t* body, const char* signal) {  // in the player's own scripts
    std::lock_guard<std::mutex> lk(g_act_mtx);
    for (uint8_t* g : g_graphs)
        for (int i = 0; *(uint8_t**)(g + 0x58) == body && i < *(uint16_t*)(g + 0x12); ++i)
            if (uint8_t* b = (*(uint8_t***)(g + 8))[i]; b && block_name(b).rfind("triggers/engine/signal", 0) == 0 && !strcmp(block_text(b, 0x70), signal)) return b;
    return nullptr;
}
static void way_point_copy(uint8_t* from, uint8_t* to) {
    ((void(__fastcall*)(uint8_t*, uint8_t*))((uint8_t*)GetModuleHandleA(nullptr) + 0x2721C0))(to, from + 0x1090);
}
// The map in a player's hands (class vtable RVA 0xAF0178) has its tasks at +0x668, 0xD0 bytes each, count u16 +0x672.
static uint8_t* map_of(uint8_t* e) {
    for (int i = 0; e && i < *(uint16_t*)(e + 0x15A); ++i)
        if (uint8_t* c = entity_child(e, i); c && *(uint8_t**)c == (uint8_t*)GetModuleHandleA(nullptr) + 0xAF0178) return c;
    return nullptr;
}
static void task_add(uint8_t* map, void* task, uint8_t x, uint8_t y) { ((void(__fastcall*)(uint8_t*, void*, uint8_t, uint8_t))((uint8_t*)GetModuleHandleA(nullptr) + 0x33B940))(map, task, x, y); }
static void task_end(uint8_t* map, void* text) { ((void(__fastcall*)(uint8_t*, void*))((uint8_t*)GetModuleHandleA(nullptr) + 0x33BAF0))(map, text); }
static bool tasks_copy(uint8_t* from, uint8_t* to) {
    uint8_t *a = map_of(from), *b = map_of(to);
    if (!a || !b) return false;
    for (int n = *(uint16_t*)(b + 0x672); n > 0 && *(uint16_t*)(b + 0x672); --n) {
        void* text = *(void**)(*(uint8_t**)(b + 0x668) + 0xB0);
        task_end(b, &text);
    }
    for (int i = 0; i < *(uint16_t*)(a + 0x672); ++i) {
        uint8_t* t = *(uint8_t**)(a + 0x668) + 0xD0 * i;
        struct { void* text; uint32_t kind[2]; } task = {*(void**)(t + 0xB0), {*(uint32_t*)(t + 0xC0), *(uint32_t*)(t + 0xC4)}};
        task_add(b, &task, t[0xCC], t[0xCD]);
    }
    return true;
}
static uint64_t g_tasks_until = 0;  // client: the new body's map is still on its way
static void tasks_wait() {
    if (!g_tasks_until) return;
    uint8_t *me = controlled(), *h = host_body();
    const bool ok = me && h && tasks_copy(h, me);
    if (ok || GetTickCount64() > g_tasks_until) { g_tasks_until = 0; LOG_INFO(ok ? "engine: tasks on our map" : "engine: no map for the tasks"); }
}
// In a station the player's own script sets how fast it walks and looks from 20 cm higher, but not in a scene. It begins half a
// second after the signal, so the host's may start after the new body was told the rest (a level that begins in a station). What
// the level said about both comes after it.
static int g_station_left = 0;  // ms of game time, which stands still while the games wait for each other
static bool g_station_told = false;
static void station_wait() {
    static uint32_t clock = 0;
    const uint32_t step = game_clock() - clock;
    clock += step;
    if (g_station_left <= 0) return;
    if (step < 1000) g_station_left -= step;  // a jump of the clock is no waiting
    uint8_t *me = controlled(), *h = host_body(), *t = me ? signal_trigger(me, "camera_attach_scene_start") : nullptr;
    // The script of a player that is in a station waits for the way out of it.
    uint8_t *theirs = h ? signal_trigger(h, "civil_station_movement_off") : nullptr, *ours = me ? signal_trigger(me, "civil_station_movement_off") : nullptr;
    if (!g_station_told && theirs && ours && theirs[0x60] == 1 && ours[0x60] != 1 && g_signal_orig)
        if (uint8_t* on = signal_trigger(me, "civil_station_on")) { LOG_INFO("engine: our player is in a station"); g_station_told = true; g_signal_orig(on); }
    if (t && t[0x60] == 1) {
        uint8_t* limits = nullptr;
        bool scene = false;
        {
            std::lock_guard<std::mutex> lk(g_act_mtx);
            for (uint8_t* b : g_level_acts)
                if (const std::string& n = block_name(b); n == kMovement) limits = b;
                else scene |= n == "actions/engine/signal[S]" && !strcmp(block_text(b, 0x38), "camera_attach_scene_start");
        }
        if (scene && g_signal_orig) { LOG_INFO("engine: our player is in a scene"); g_signal_orig(t); }
        if ((g_act_from_host = limits)) act_call((act_slot_t)(*(void***)limits)[0x170 / 8], limits);
        g_act_from_host = nullptr;
        g_station_left = 0;
    }
}
static void station_moved(uint8_t* a, uint8_t* me) {  // the station's word on how fast to walk is newer than the level's
    const uint8_t* t = signal_trigger(me, "civil_station_movement_off");
    if (g_station_left > 0 || !t || *(uint8_t**)(t + 0x10) != *(uint8_t**)(a + 0x10)) return;
    std::lock_guard<std::mutex> lk(g_act_mtx);
    g_level_acts.erase(std::remove_if(g_level_acts.begin(), g_level_acts.end(), [](uint8_t* b) { return block_name(b) == kMovement; }), g_level_acts.end());
}
// "game start" comes once, as a level starts (RVA 0x698960). Our body comes later, so its own scripts missed what they do then: no protection
// from dying in one burst on easy and normal, no filter limits, no hints. The music goes by the script on the host's copy.
static void own_scripts_begin(uint8_t* me) {
    const auto kind = [](uint8_t* b) { return b ? *(uintptr_t*)b - (uintptr_t)GetModuleHandleA(nullptr) : 0; };
    uint8_t* h = host_body();
    std::vector<std::pair<uint8_t*, uint8_t*>> mine;  // our script, the same one of the host's copy (as many blocks)
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (uint8_t* g : g_graphs) {
            if (*(uint8_t**)(g + 0x58) != me) continue;
            auto t = std::find_if(g_graphs.begin(), g_graphs.end(), [&](uint8_t* t) { return h && *(uint8_t**)(t + 0x58) == h && *(uint16_t*)(t + 0x12) == *(uint16_t*)(g + 0x12); });
            mine.push_back({g, t == g_graphs.end() ? nullptr : *t});
        }
    }
    int starts = 0;
    bool air = true;
    for (auto [g, theirs] : mine) {
        if (script_kind(g) != SCRIPT_BODY) continue;
        uint8_t* no_mask = nullptr;
        bool off = false;
        for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i) {
            uint8_t *b = (*(uint8_t***)(g + 8))[i], *t = theirs ? (*(uint8_t***)(theirs + 8))[i] : nullptr;
            if (kind(b) == 0xE41568) {
                act_call((act_slot_t)(*(void***)b)[0x170 / 8], b);
                ++starts;
            } else if (kind(b) == 0xBC25F8 && *(int*)(b + 0x78) == -1) {
                *(int*)(b + 0x7C) = -1;  // "out of filters?" before the first news of the player's air: the engine never sets this, by chance it was 0 = yes
            } else if (kind(b) == 0xBC05B0 && kind(t) == kind(b) && b[0x60] == 1 && t[0x60] == 0) {
                // Whether bad air counts goes from level to level with the story's player, signals switch it: two triggers wait for "mask on" and
                // "mask off" or they don't. Those of a fresh body always do.
                off |= act_call((act_slot_t)(*(void***)b)[0x180 / 8], b);
            } else if (kind(b) == 0xBD4A58) {
                no_mask = b;  // "no mask" and "in bad air": the choking starts
            }
        }
        if (off && no_mask) air = !act_call((act_slot_t)(*(void***)no_mask)[0x190 / 8], no_mask);  // its first input: no
    }
    LOG_INFO("engine: " + std::to_string(starts) + " starts in our player's own scripts" + (air ? "" : ", bad air doesn't count"));
}
static void body_told_again(uint8_t* me) {  // client, game thread
    own_scripts_begin(me);
    if (uint8_t* h = host_body()) {
        me[0x1351] = h[0x1351];  // friend mode
        way_point_copy(h, me);
    }
    std::vector<uint8_t*> acts;
    { std::lock_guard<std::mutex> lk(g_act_mtx); acts = g_level_acts; }
    g_signal_only = me;
    for (uint8_t* b : acts) {
        if (block_name(b) == kCamTrack && cam_loop(b)) continue;
        g_act_from_host = b;
        act_call((act_slot_t)(*(void***)b)[0x170 / 8], b);
        g_act_from_host = nullptr;
    }
    g_signal_only = nullptr;
    g_tasks_until = GetTickCount64() + 15000;
    g_station_left = 15000;
    g_station_told = false;
}
// RVA 0x3D3320, vtbl+0x168(level, event, entity): a page of the game's own menus (shop, diary) tells the scripts what the
// player did there.
typedef uint64_t(__fastcall* menu_event_t)(void* level, uint32_t event, void* who);
static menu_event_t g_menu_event_orig = nullptr;
static uint64_t __fastcall menu_event_hook(void* level, uint32_t event, void* who) {
    char b[40];
    snprintf(b, sizeof(b), "engine: menu event %X", event);
    LOG_INFO(b);
    return g_menu_event_orig(level, event, who);
}

// What a script does to its prey alone, blows on the screen and pushes: whose it is, -1 = all see it, kFell + side = it is a guest who fell
// into the pit.
constexpr int kFell = 0x100;
static int prey_only(const std::string& name, uint8_t* a) {
    uint8_t* g = *(uint8_t**)(a + 0x10);
    const int who = g_partner_here ? prey_who(g) : -1;
    if (who < 0) return -1;
    if (name == "actions/engine/signal[S]") {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        return who > 0 && g_prey[g].thing && starts_with(block_text(a, 0x38), kDeadly) ? kFell + who : -1;
    }
    if (name == "actions/player/gasmask hit") return who ? -1 : 0;  // only the host takes health, a mask's too
    if (name == kCamTrack || name == "actions/engine/play hud particles") {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        if (Prey& y = g_prey[g]; y.thing) return GetTickCount64() < y.until || asks_host(g) ? who : -1;  // later it is no more about who came
        const char* t = name == kCamTrack ? block_text(a, 0x88) : "hit";
        return strstr(t, "hit") || strstr(t, "bib_jump") || strstr(t, "nosach_uw") ? who : -1;  // a landing or a roar shakes both
    }
    if (name != "actions/physics/p-force" && name != "actions/entity/hit[H]") return -1;
    const int id = act_target_id(a, 0);
    if (id < 0 || !is_player(entity_by_id((uint16_t)id))) return -1;
    return name == "actions/entity/hit[H]" && who ? -1 : who;  // the partner flinches in its own game, but only the host takes health
}
// A motion whose end starts it again: the spiders in the webs, 160 times a second in l12. Each game goes round by itself as long as nothing
// else has moved the thing since.
static int moves_thing(uint8_t code, const std::string& name, uint8_t* a) {  // the only one it moves, or -1
    if (code != 2 || name != "actions/entity/play[P]/motion") return -1;
    const int id = act_target_id(a, 0);
    return id < 0 || act_target_id(a, 1) >= 0 || moves_creature(name, a) ? -1 : id;
}
static bool goes_round(uint8_t* a, int thing) {
    if (auto it = g_moved_by.find(thing); thing < 0 || it == g_moved_by.end() || it->second != a) return false;
    for (auto& [c, name] : block_outputs(a)) {
        int n;
        uint8_t*** pins = pins_of(c, &n);
        for (int i = 0; i < n; ++i) if (pins[i] && pins[i][0] == a && pin_does(pins[i], 2)) return true;
    }
    return false;
}
static bool leads_on(uint8_t* a) {  // something waits for its end
    for (auto& [c, name] : block_outputs(a)) {
        int cnt;
        uint8_t*** pins = pins_of(c, &cnt);
        for (int i = 0; i < cnt; ++i) if (pins[i] && !pin_is_ref(pins[i])) return true;
    }
    return false;
}
// People who answer a look turn to "the player" and speak: to the one who looked last, in all games. Whom the story tells to look at the player, to go
// to them or to fight them means the guest who is nearer than we are.
static int turns_to(const std::string& name, uint8_t* a) {  // host: to whose player, -1 to whom it means in each game
    if (!engine_hosting() || !starts_with(name, {"actions/npc[Q]/", "actions/entity/play[P]/sound ex"})) return -1;
    uint8_t* g = *(uint8_t**)(a + 0x10);
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        if (!(aims_at(a) & 1)) return -1;
        if (auto it = g_looked.find(g); it != g_looked.end()) return it->second;
    }
    if (!g_partner_here || !starts_with(name, {"actions/npc[Q]/set interest mode", "actions/npc[Q]/goto target", "actions/npc[Q]/set enemy"})) return -1;
    const int kind = script_kind(g), who = act_target_id(a, 0), to = (kind == SCRIPT_PLAIN || kind == SCRIPT_SCENE) && !either_player(g) && who >= 0 ? nearest(entity_by_id(who)) : 0;
    return to ? to : -1;
}
static void down_up(const char* why);
// A train of two wagons (l32 616, l33 521 and 4027) has a platform in each, and the script puts its one player on that of the zone they come into. With one of two players in each wagon
// both were on the platform that came last, and whoever stood in the other wagon fell through its floor. So each game goes by the zones that its own player is in.
static void wagons_note(uint8_t* a, uint8_t* me) {  // a: the block that puts us on a platform now
    uint8_t* g = *(uint8_t**)(a + 0x10);
    std::lock_guard<std::mutex> lk(g_act_mtx);
    g_wagons.clear();
    for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i) {
        uint8_t* zone = (*(uint8_t***)(g + 8))[i];
        if (class_of(zone) != 0xBBB090) continue;
        Wagon w = {zone, -1, -1, in_its_zone(zone, me)};
        for (int j = 0; j < *(uint16_t*)(g + 0x12); ++j)
            if (uint8_t* b = (*(uint8_t***)(g + 8))[j]; class_of(b) == kPlatformAttach) {
                if (opens_blow(zone, b)) w.in = act_target_id(b, 0);
                if (opens_blow(zone, b, 0x70)) w.out = act_target_id(b, 0);
            }
        if (w.in >= 0) g_wagons.push_back(w);
    }
}
static void own_wagon(uint8_t* me, bool now) {  // every frame, for whoever goes to the other wagon; now: a script has just put us on a platform
    uint8_t* on = me ? platform_of(me) : nullptr;
    int to = -1;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (Wagon& w : g_wagons) {
            const bool was = std::exchange(w.here, in_its_zone(w.zone, me));
            if (now && w.here && on && w.in == *(uint16_t*)(on + 0x108)) return;
            if (w.here && (now || !was)) to = w.in;
            else if (!w.here && was && w.out >= 0) to = w.out;
        }
    }
    uint8_t* p = on && to >= 0 ? entity_by_id((uint16_t)to) : nullptr;
    if (!p || p == on) return;
    platform_set(me, p);
    LOG_INFO(std::string("engine: in the wagon ") + entity_name(p + 0xA0));
}
// Host: the train or the lift leaves with all players. Whoever is not in it comes to one who is, to the very spot: a step behind them is outside the door.
// Where no zone waits for them (the wagons of l05 and l30) that is whoever is much farther from it than the nearest. In l18 the script puts both on the trolley itself, and the
// partner's copy is not there yet: brought along, they went back to where our copy still stood in their game, and fell.
static uint64_t g_both_moved = 0;  // when a script last put both players somewhere
static void ride_leaves(uint8_t* a) {
    const int id = act_target_id(a, 0);
    uint8_t *it = id >= 0 ? entity_by_id((uint16_t)id) : nullptr, *zone = nullptr, *of[kSlots];
    if (!controlled() || !partner_entity() || !it || GetTickCount64() - g_both_moved < 1000) return;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        if (g_rode.trigger && (*(uint8_t**)(g_rode.trigger + 0x10) == *(uint8_t**)(a + 0x10) || GetTickCount64() - g_rode.at < 1000)) zone = g_rode.trigger;
    }
    bool in[kSlots] = {};
    int to = -1;  // one who is in it
    for (int s = 0; s < kSlots; ++s) of[s] = body_of(s), in[s] = of[s] && zone && there(zone, of[s], nullptr);
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        if (zone) g_visits[zone].left = true, end_over(zone);  // from now on it waits for nobody: that of l33's 51C rides along and stays on when the lift has arrived
        for (int s = 0; s < kSlots; ++s) {
            for (Wagon& w : g_wagons) in[s] |= in_its_zone(w.zone, of[s]);  // the wagon of l05 is 22 m long
            if (in[s] && to < 0) to = s;
        }
    }
    if (to < 0) {
        const float* q = (float*)(it + 0xF0);
        for (int s = 0; s < kSlots; ++s) if (of[s] && (to < 0 || apart2(of[s], q) < apart2(of[to], q))) to = s;
        const float* u = (float*)(of[to] + 0xF0);
        for (int s = 0; s < kSlots; ++s) {
            const float* v = of[s] ? (float*)(of[s] + 0xF0) : u;
            in[s] = (hypotf(u[0] - v[0], u[2] - v[2]) <= 4 && fabsf(u[1] - v[1]) <= 1.5f) || apart2(of[to], q) * 4 >= apart2(of[s], q);
        }
    }
    for (int s = 0; s < kSlots; ++s) {
        if (!of[s] || in[s]) continue;
        LOG_INFO(std::string("engine: the ride begins without the ") + (s ? "partner" : "host") + ", bringing them");
        bring(s, true, to);
    }
}
// A scene shows its picture to both: whoever is much farther from it than the other one goes to them first, and whoever lies on the ground gets up.
static void go_along(const std::string& name, uint8_t* a) {
    const int id = name == "actions/player/attach camera" ? act_target_id(a, 0, 0xC0) : -1;  // +0xC0: what the camera hangs on
    if (id >= 0) down_up("a scene needs them");
    uint8_t *me = controlled(), *t = id >= 0 ? entity_by_id((uint16_t)id) : nullptr, *o = nullptr;
    int side = 0;
    for (int s = 0; me && t && s < kSlots; ++s)
        if (uint8_t* e = s == my_side() || g_steps[s].falls ? nullptr : body_of(s); e && (!o || apart2(e, (float*)(t + 0xF0)) < apart2(o, (float*)(t + 0xF0)))) o = e, side = s;
    if (!o || parent_of(me) || apart2(o, (float*)(t + 0xF0)) * 4 > apart2(me, (float*)(t + 0xF0))) return;
    const float *p = (float*)(me + 0xF0), *q = (float*)(o + 0xF0);
    if (hypotf(p[0] - q[0], p[2] - q[2]) > 10 || fabsf(p[1] - q[1]) > 10) go_to(side);
}
// Does "Enter" of this zone switch that block on, however late? Through logic, the ends of actions and signals.
static bool zone_leads(uint8_t* zone, uint8_t* to) {  // g_act_mtx held
    std::vector<uint8_t*> all = {zone};
    const auto add = [&](uint8_t* b) { if (std::find(all.begin(), all.end(), b) == all.end()) all.push_back(b); };
    for (size_t i = 0; i < all.size(); ++i) {
        if (block_name(all[i]) == kSignal)
            if (auto it = g_listen.find(block_text(all[i], 0x38)); it != g_listen.end()) for (auto& l : it->second) add(l.second);
        for (auto& [c, name] : block_outputs(all[i])) {
            if (!i && c != zone + 0x20) continue;
            int n;
            uint8_t*** pins = pins_of(c, &n);
            for (int j = 0; j < n; ++j) {
                uint8_t* next = pins[j] && !pin_is_ref(pins[j]) ? pins[j][0] : nullptr;
                if (next == to && pin_does(pins[j], 1)) return true;
                if (next && block_name(next).rfind("triggers/", 0) != 0) add(next);
            }
        }
    }
    return false;
}
// A wall that closes behind whoever set off a zone stays open in the others' games until they have come into that zone as well. It is a flag on each
// game's own copy of the wall (+0x200, bit 16) and stops the player of that game.
static int wall_waits(uint8_t* a, bool on, const ActKey& k) {  // host: in whose games, a bit for each player
    uint8_t* zone = nullptr;
    int came = 0;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        std::erase_if(g_walls, [&](Wall& w) { return w.block == a; });
        if (!on || !engine_hosting() || !g_partner_here || !partner_entity()) return 0;
        uint64_t at = 0;  // the last zone that leads there. It may have been a while: the hospital door of l01 also waits for its guard
        for (auto& [t, v] : g_visits) if (v.at > at && class_of(t) == 0xBBB090 && zone_leads(t, a)) zone = t, came = v.came, at = v.at;
        if (!zone && g_fired.trigger && GetTickCount64() - g_fired.at <= 300) zone = g_fired.trigger, came = 1 << g_fired.by;
    }
    if (!zone) return 0;
    int here = 0, all = 0;
    for (int s = 0; s < kSlots; ++s) if (uint8_t* e = body_of(s)) all |= 1 << s, here |= (there(zone, e, nullptr) ? 1 : 0) << s;
    const int open = all & ~(here ? here : came);
    std::lock_guard<std::mutex> lk(g_act_mtx);
    for (int s = 0; s < kSlots; ++s) if (open >> s & 1) g_walls.push_back({a, zone, s, k, came >> s & 1 ? 0 : GetTickCount64() + 5000});  // who was in there already is further on by now, or knows the way
    return open;
}
static void walls_in_save(bool open) {  // the save holds no word about the one who is not through yet, and both may begin in front of the wall: it keeps it open
    std::lock_guard<std::mutex> lk(g_act_mtx);
    for (Wall& w : g_walls) {
        const bool ours = std::any_of(g_walls.begin(), g_walls.end(), [&](Wall& o) { return o.block == w.block && !o.side; });  // open here anyway
        for (int i = 0, id; !ours && (id = act_target_id(w.block, i)) >= 0; ++i)
            if (uint8_t* e = entity_by_id((uint16_t)id)) *(uint32_t*)(e + 0x200) = open ? *(uint32_t*)(e + 0x200) & ~0x10000u : *(uint32_t*)(e + 0x200) | 0x10000;
    }
}
static void walls_update() {  // host, every frame
    std::vector<Wall> shut;
    int tell = 0;  // a door may have closed there too
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (Wall& w : g_walls) if (w.tell && GetTickCount64() > w.tell) tell |= 1 << w.side, w.tell = 0;
        shut = g_walls;
    }
    for (int s = 0; s < kSlots; ++s) if (tell >> s & 1) notice(s, NOTICE_CLOSED);
    std::erase_if(shut, [&](Wall& w) { uint8_t* e = body_of(w.side); return (e || !w.side) && !there(w.trigger, e, nullptr); });  // no partner any more: ours still waits for us
    for (Wall& w : shut) {
        act_slot_t orig = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_act_mtx);
            std::erase_if(g_walls, [&](Wall& o) { return o.block == w.block && o.side == w.side; });
            if (auto it = g_act_orig.find((uintptr_t)*(void**)w.block + kActSlots[1]); it != g_act_orig.end()) orig = it->second;
        }
        LOG_INFO("act on " + act_str(kWall, w.k) + (w.side ? " (the partner is through)" : " (we are through)"));
        uint8_t body[1 + sizeof(ActKey)] = {1};
        memcpy(body + 1, &w.k, sizeof(ActKey));
        if (w.side) engine_msg_send(MSG_ACT, body, sizeof(body), 1u << w.side);
        else if (orig) orig(w.block, 0, 0, 0);
    }
}
// Client at a mounted gun: what its own copy of the script does with the gun (shot sounds, barrel, hands) runs at once and not a
// round trip later. The host's word about each of them is dropped then.
struct Ahead { ActKey k; uint8_t code; uint64_t at; };
static std::vector<Ahead> g_ahead;  // game thread
static bool ran_ahead(const ActKey& k, unsigned code) {
    std::erase_if(g_ahead, [](Ahead& a) { return GetTickCount64() - a.at > 3000; });
    auto it = std::find_if(g_ahead.begin(), g_ahead.end(), [&](Ahead& a) {
        return a.code == code && a.k.owner == k.owner && a.k.count == k.count && a.k.index == k.index && a.k.cls == k.cls; });
    if (it == g_ahead.end()) return false;
    g_ahead.erase(it);
    return true;
}
static int g_key_of = -1;  // game thread, host: whose key press a plain script answers right now (lockers)
static uint64_t act_slot_call(uint8_t code, uint8_t* a, uint64_t x, uint64_t y, uint64_t z) {
    const int slot = code < 4 ? kActSlots[code] : -code;
    act_slot_t orig = code < 4 ? nullptr : g_act_fn_orig[code - 4];
    std::string name;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        auto it = g_act_orig.find((uintptr_t)*(void**)a + slot);
        if (code < 4 && it != g_act_orig.end()) orig = it->second;
        name = block_name(a);
    }
    const char* what = "";
    ActKey k = {};
    bool known = act_key(a, &k);
    uint8_t* me = controlled();
    int hit = -1;  // see struck
    bool mine = me && *(uint16_t*)(me + 0x108) == k.owner, personal = false;
    const bool own = known && script_kind(*(uint8_t**)(a + 0x10)) == SCRIPT_BODY;
    const int thing = known ? moves_thing(code, name, a) : -1;
    const bool round = goes_round(a, thing);
    int to = known && !own ? turns_to(name, a) : -1;
    const int wall = known && !own && code < 2 && name == kWall ? wall_waits(a, code == 1, k) : 0;
    int owner = known ? script_owner(*(uint8_t**)(a + 0x10), a, &personal) : -1;
    const bool platform = me && code == 1 && name == "actions/player/platform_attach" && other_body();  // the script is right about a player who is alone
    if (known && owner < 0 && code == 1 && script_holds(name) && engine_hosting() && script_kind(*(uint8_t**)(a + 0x10)) == SCRIPT_ATTACK) {
        script_start(*(uint8_t**)(a + 0x10), 0);  // nobody was seen starting it
        owner = script_owner(*(uint8_t**)(a + 0x10), a, &personal);
    }
    if (code < 2 && starts_with(name, kLasting)) {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        if (auto it = g_attacks.find(*(uint8_t**)(a + 0x10)); it != g_attacks.end()) {
            if (code) it->second.on.insert(a); else it->second.on.erase(a);
        }
    }
    if (owner > 0 && engine_hosting() && (code == 1 || code == 2) && name == "actions/engine/signal[S]") {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        if (starts_with(block_text(a, 0x38), kDeadly)) g_owned[*(uint8_t**)(a + 0x10)].lost = true;
    }
    if (personal && owner != my_side()) what = " (the other player's, not run)";
    else if (personal && my_side() && name == "actions/play color cube") what = " (would stay after the respawn, not run)";
    else if (personal) {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        if (code < 2) own_note(g_owned[*(uint8_t**)(a + 0x10)], a, code ? 0x20 : 0x30);
    }
    // The partner's body is a copy of ours, scripts included. The partner's game runs them, see act_tell.
    else if (own && me && !mine && engine_hosting()) {
        if (a != g_act_from_host) what = " (partner's script, not run)";
    } else if (known && local_slot() < 1) {
        if (own) act_tell(name, code, k, a);
        if (platform && !own && owner < 0) wagons_note(a, me), ride_leaves(a);  // before the partner hears of the platform: it takes them along from where they stand, and outside they fall
        if (!own && (code == 1 || code == 2) && (name == kBlow || starts_with(name, {kCamTrack, kMovement, "actions/engine/play hud particles", "actions/engine/discharge", "actions/physics/p-force", "actions/entity/move[M]"})))
            hit = struck(a);
        static struct { uint8_t* graph; int who; uint64_t at; } pushed = {};  // the second demon of l36 knocks a player back into the lift: view and legs are held for a moment
        if (name == kBlow) pushed = {*(uint8_t**)(a + 0x10), hit, GetTickCount64()};
        else if ((code == 1 || code == 2) && !own && starts_with(name, {"actions/player/attach camera", "actions/player/movement"}) && *(uint8_t**)(a + 0x10) == pushed.graph && GetTickCount64() - pushed.at < 5000) hit = pushed.who;
        if (name == "actions/engine/discharge") {  // everybody sees the bolt, and at whom it goes
            for (int s = 0; s < kSlots; ++s) if (hit == 1 << s) to = s;
            hit = -1;
        }
        const int prey = hit >= 0 ? -1 : only_felt(name, a) ? 0 : code != 1 && code != 2 ? -1 : name == "actions/entity/show hitmark" ? g_hit_by : g_key_of >= 0 && name == kCamTrack ? g_key_of : prey_only(name, a);
        if (prey > kFell) g_partner_died[prey - kFell] = 1, what = " (the partner dies)";
        const uint32_t whom = hit >= 0 ? name == kBlow ? 1 : hit : prey < 0 ? kAll : prey > kFell ? 1 : 1u << prey;  // in whose games it happens; blows are the host's word
        const uint32_t tell = whom & ~1u & ~wall;
        if (whom && !(whom & 1) && !leads_on(a)) what = " (the partner's, not run)";
        if (tell && !act_host_only(name) && !(mine && g_signal_owner == 0)) {  // not what our own door or wheel tells our player
            uint8_t body[1 + sizeof(k)] = {code};
            memcpy(body + 1, &k, sizeof(k));
            if (!own && !round) {
                int at = name.rfind("actions/entity/", 0) == 0 ? prey_who(*(uint8_t**)(a + 0x10)) : -1;
                if (at >= 0) { std::lock_guard<std::mutex> lk(g_act_mtx); if (!(aims_at(a) & 1)) at = -1; }
                if (to >= 0) at = to;
                if (hit > 0) at = -1;
                body[0] |= (1 + at) << kActAt;
                engine_msg_send(MSG_ACT, body, sizeof(body), tell);
                body[0] = code;
                if (code == 1 && (whom == kAll || (whom & 1 && whom & (whom - 1))) && name == "actions/entity/move[M]") {
                    std::lock_guard<std::mutex> lk(g_act_mtx);
                    if (aims_at(a, false) & 1) g_both_moved = GetTickCount64();
                }
            }
            const uint8_t* moved = moves_creature(name, a);
            const bool alone = moved && !(*(uint32_t*)(moved + 0x10C) & 8);  // bats, rats, bugs: not networked, and no save holds their motion
            if (uint32_t keep = own || act_lasts(name, a) || (moved && !alone) ? 0 : alone ? UINT32_MAX : act_replay_ms(name, mine)) {  // a joiner runs its own player's scripts itself
                const uint16_t who = alone ? *(uint16_t*)(moved + 0x108) : 0xFFFF;
                std::lock_guard<std::mutex> lk(g_msg_mtx);
                g_act_log.erase(std::remove_if(g_act_log.begin(), g_act_log.end(), [&](auto& l) {  // turning the head does not end a scene
                    return (!memcmp(l.body + 1, body + 1, 12) && (code < kActTurn || l.body[0] >= kActTurn)) || (alone && l.moved == who); }), g_act_log.end());
                g_act_log.push_back({game_clock(), keep, {}, who, tell});
                memcpy(g_act_log.back().body, body, sizeof(body));
            }
        }
        if (wall & 1) what = " (stays open here until we are through)";
    } else if (known && a != g_act_from_host && g_client_world && !g_host_gone) {
        // Out of air and other deaths by our own player's script leave the health alone. The host can't know: only we have
        // the mask. A dead body on both sides gets a new one like after a shot.
        if (mine && code == 1 && name == "actions/engine/show death menu" && *(float*)(me + 0x308) > 0) {
            *(float*)(me + 0x308) = -1;
            engine_msg_send(MSG_DIED, me + 0x108, 2);
        }
        if (!mine && (round || code >= kActNpc || (!act_host_only(name) && only_felt(name, a)))) ;  // here as well
        else if (owner == my_side() && class_of(entity_by_id(k.owner)) == kMountedGun) g_ahead.push_back({k, code, GetTickCount64()});
        else if (!mine && anim_tied(a, name, code)) anim_act(k, code, nullptr);
        else if (act_host_only(name) || !mine) {
            what = " (own script, not run)";
            if (!mine && code < 4 && name.rfind("actions/", 0) == 0 && asks_host(*(uint8_t**)(a + 0x10))) {
                uint8_t body[1 + sizeof(k)] = {code};
                k.pad = kAsks;
                memcpy(body + 1, &k, sizeof(k));
                engine_msg_send(MSG_ACT, body, sizeof(body));
                what = " (the host is asked)";
            }
        }
        else if (own) act_tell(name, code, k, a);
        else if (!act_first(a, slot)) what = " (repeated, not run)";
    }
    if (!round && g_act_logged++ < 20000) LOG_INFO(std::string("act ") + kActSlotName[code] + act_str(name, k) + (*what ? what : hit < 0 ? act_targets(a, orig) : hit == 0 ? " for nobody" : hit == 1 ? " for us" : !(hit & 1) ? " for the partner" : " for both"));
    if (!orig || *what) return 0;
    if (thing >= 0) g_moved_by[thing] = a;
    const int signal_owner = g_signal_owner;
    if (name == "actions/engine/signal[S]") g_signal_owner = own ? side_of(entity_by_id(k.owner)) : owner;
    if (platform) wagons_note(a, me);
    if (code == 1 && !own && owner < 0) go_along(name, a);
    if (platform && my_side() && host_body()) {
        const int id = act_target_id(a, 0);
        platform_note(id >= 0 ? entity_by_id((uint16_t)id) : nullptr);
    }
    const int guests = to > 0 ? 1 << to : hit > 0 && (name == kBlow || (name == "actions/entity/move[M]" && !(hit & 1))) ? hit & ~1 : 0;
    bool to_him = false;
    uint64_t r = 0;
    for (int s = 1; s < kSlots; ++s)
        if (uint8_t* p = guests >> s & 1 ? body_of(s) : nullptr) {
            g_player_is = p, player_changes(*(uint8_t**)(a + 0x10), false, false);
            r = orig(a, x, y, z);
            to_him = true;
        }
    if (to_him) g_player_is = nullptr, player_changes(*(uint8_t**)(a + 0x10), false, false);
    if (hit >= 0 ? hit & 1 || (name != kBlow && !to_him && leads_on(a)) : !to_him) r = orig(a, x, y, z);
    if (platform) own_wagon(me, true);
    g_signal_owner = signal_owner;
    const bool on = code == 1 || code == 2, lasts = code < 2 ? act_lasts(name, a) : false;
    if (own && mine && code == 1 && name == kMovement) station_moved(a, me);
    if ((lasts || (code < 4 && name == kCamTrack && (!on || cam_loop(a)))) && known && !own && !personal && (local_slot() < 1 || a == g_act_from_host) && !only_felt(name, a)) level_act_note(name, a, on);
    if (uint8_t* h = me && my_side() && name.rfind("actions/player/", 0) == 0 ? host_body() : nullptr) {
        if (name == "actions/player/map text" && !g_tasks_until) tasks_copy(me, h);
        else if (uint8_t* map = name == "actions/player/map text" && code < 2 ? map_of(h) : nullptr)  // tasks_wait takes it from there
            code ? task_add(map, a + 0x88, a[0x98], a[0x99]) : task_end(map, a + 0x88);
        if (name == "actions/player/way point") way_point_copy(me, h);
        if (name == "actions/player/friend mode") h[0x1351] = me[0x1351];
        if (name == "actions/player/platform_detach" && code == 1) {
            platform_note(nullptr);
            for (int s = 0; s < kSlots; ++s) if (uint8_t* o = s == my_side() ? nullptr : body_of(s)) platform_set(o, nullptr);
        }
    }
    // Client: what frees our player from a seat frees our copies of the others' bodies too. Their parent came with the save, and a
    // body with a parent does not follow its player's movement.
    if (code == 1 && name == "actions/entity/detach" && my_side())
        for (int i = 0, id; me && (id = act_target_id(a, i)) >= 0; ++i)
            for (int s = 0; id == *(uint16_t*)(me + 0x108) && s < kSlots; ++s) if (uint8_t* h = s == my_side() ? nullptr : body_of(s)) detach(h);
    return r;
}
template <uint8_t code>
static uint64_t __fastcall act_detour(uint8_t* a, uint64_t x, uint64_t y, uint64_t z) { return act_slot_call(code, a, x, y, z); }
template <size_t... i>
static bool act_fns_hook(std::index_sequence<i...>) {
    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    return ((memcmp(exe + kActFns[i].rva, kActFns[i].head, 4) == 0 &&
             MH_CreateHook(exe + kActFns[i].rva, (LPVOID)&act_detour<4 + i>, (LPVOID*)&g_act_fn_orig[i]) == MH_OK && MH_EnableHook(exe + kActFns[i].rva) == MH_OK) && ...);
}

static void block_run(const std::string& text) {  // "<owner's id> <index>/<blocks> on|off", as the log names it: that action or trigger, as if its script did it
    unsigned id = 0, i = 0, n = 0;
    char on[4] = {};
    uint8_t* b = nullptr;
    int slot = 0;
    if (sscanf_s(text.c_str(), "%x %u/%u %3s", &id, &i, &n, on, (unsigned)sizeof(on)) != 4 || i >= n) return;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (uint8_t* g : g_graphs)
            if (uint8_t* owner = *(uint8_t**)(g + 0x58); owner && *(uint16_t*)(owner + 0x108) == id && *(uint16_t*)(g + 0x12) == n) b = (*(uint8_t***)(g + 8))[i];
        const std::string& name = block_name(b);
        slot = name.rfind("actions/", 0) == 0 ? kActSlots[on[1] == 'n'] : name.rfind("triggers/", 0) == 0 ? (on[1] == 'n' ? 0x178 : 0x180) : 0;
    }
    if (slot) (*(act_slot_t*)(*(uint8_t**)b + slot))(b, 0, 0, 0);
    else LOG_WARN("engine: no action " + text);
}
// "@blocks <text>": the script blocks of the running level whose class name contains <text>, with their addresses. Block +8
// = its entity or graph owner; the ids are those of the "act" log lines. "@blocks #<id hex>": all blocks of this entity.
static void blocks_dump(const std::string& text) {
    std::lock_guard<std::mutex> lk(g_act_mtx);
    const int only = text[0] == '#' ? (int)strtoul(text.c_str() + 1, nullptr, 16) : -1;
    auto& names = g_block_name;
    int n = 0;
    for (uint8_t* g : g_graphs) {
        uint8_t* owner = *(uint8_t**)(g + 0x58);
        const int id = owner ? *(uint16_t*)(owner + 0x108) : 0xFFFF;
        for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i) {
            uint8_t* b = (*(uint8_t***)(g + 8))[i];
            auto it = b ? names.find(*(uint8_t**)b) : names.end();
            if (only >= 0 ? id != only || !b : it == names.end() || it->second.find(text) == std::string::npos) continue;
            if (++n > 200) continue;
            char l[256];
            snprintf(l, sizeof(l), "engine: block '%s' of %X '%s' %d/%d at %p", it == names.end() ? "?" : it->second.c_str(), id,
                     entity_name(owner + 0xA0), i, *(uint16_t*)(g + 0x12), b);
            LOG_INFO(l);
        }
    }
    LOG_INFO("engine: " + std::to_string(n) + " blocks '" + text + "' in " + std::to_string(g_graphs.size()) + " graphs");
}

// "@story": what story_rule says about every zone of the level.
static void story_dump() {
    std::vector<uint8_t*> zones;
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (uint8_t* g : g_graphs)
            for (int i = 0; i < *(uint16_t*)(g + 0x12); ++i) if (uint8_t* b = (*(uint8_t***)(g + 8))[i]; b && class_of(b) == 0xBBB090) zones.push_back(b);
    }
    static const char* const rule[] = {"the host's", "the story's", "the way out", "a ride", "death"};
    for (uint8_t* b : zones) {
        ActKey k = {};
        uint8_t* g = *(uint8_t**)(b + 0x10);
        bool own = own_place(b) || script_effect(g) == EFFECT_WALKER;
        { std::lock_guard<std::mutex> lk(g_act_mtx); own |= !zone_uses(b).empty(); }
        if (act_key(b, &k)) LOG_INFO(act_str(std::string("story rule '") + rule[story_rule(b)], k) + (hurts(b) ? ", a blow" : own ? ", each player's own" : script_kind(g) == SCRIPT_ATTACK ? ", a grab" :
                                     either_player(g) || shared_zone(b) ? ", either player's" : ""));
    }
    LOG_INFO("story rule: " + std::to_string(zones.size()) + " zones");
}

static void act_patch_slot(uint8_t* vt, int slot, void* detour) {  // caller holds g_act_mtx
    auto** p = (void**)(vt + slot);
    if (*p == detour || g_act_orig.count((uintptr_t)p)) return;
    DWORD old;
    if (!VirtualProtect(p, 8, PAGE_READWRITE, &old)) return;
    g_act_orig[(uintptr_t)p] = (act_slot_t)*p;
    *p = detour;
    VirtualProtect(p, 8, old, &old);
}

// A script of the world can take a key away from the player: "triggers/player/input" without links that swallows it (byte +0xD4 = 0).
// The client runs the triggers of such scripts and not their actions, so a zone took jump, crouch and sprint away there, and nothing
// gave them back (l19 E0A). There it goes on only when the host's does, and off when either one does.
static bool takes_key(uint8_t* b) {
    uint8_t *g = *(uint8_t**)(b + 0x10), *e = g ? *(uint8_t**)(g + 0x58) : nullptr;
    if (b[0xD4] || !e || carried_by_player(e)) return false;
    if (const int kind = script_kind(g); kind != SCRIPT_PLAIN && kind != SCRIPT_SCENE) return false;
    for (auto& [c, name] : block_outputs(b)) {
        int n;
        pins_of(c, &n);
        if (n) return false;
    }
    return true;
}
template <uint8_t off>
static uint64_t __fastcall keys_detour(uint8_t* b, uint64_t x, uint64_t y, uint64_t z) {
    act_slot_t orig;
    { std::lock_guard<std::mutex> lk(g_act_mtx); orig = g_act_orig[*(uintptr_t*)b + (off ? 0x180 : 0x178)]; }
    uint8_t body[1 + sizeof(ActKey)] = {kActKeys + off};
    auto* k = (ActKey*)(body + 1);
    if (b != g_act_from_host && takes_key(b) && act_key(b, k)) {
        const bool client = my_side() > 0;
        if (g_act_logged++ < 20000) LOG_INFO(std::string("act ") + kActSlotName[body[0]] + act_str("triggers/player/input", *k) + (client && !off ? " (the host decides)" : ""));
        if (client && !off) return 0;
        if (engine_hosting() && g_partner_here) engine_msg_send(MSG_ACT, body, sizeof(body));
    }
    return orig(b, x, y, z);
}

// Length of the vtable at vt. The code takes the address of every table with a "lea reg, [rip+x]", so it ends where the
// next such address begins. A slot behind the end belongs to another table: the "+0x178" of actions/logic/graph path (0x170
// bytes) is an interface function that the save code calls.
static size_t vtable_len(uint8_t* vt) {
    static const std::vector<uint8_t*> starts = [] {
        std::vector<uint8_t*> v;
        uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
        for (uint8_t* p = exe + 0x1000; p < exe + 0xA20800; ++p) {
            if ((p[0] & 0xFB) != 0x48 || p[1] != 0x8D || (p[2] & 0xC7) != 5) continue;
            uint8_t* t = p + 7 + *(int32_t*)(p + 3);
            if (t >= exe + 0xA21000 && t < exe + 0xF2D000) v.push_back(t);  // .rdata
        }
        std::sort(v.begin(), v.end());
        return v;
    }();
    auto it = std::upper_bound(starts.begin(), starts.end(), vt);
    return it == starts.end() ? 0 : *it - vt;
}
// Hooks every "actions/" and "station/" class once, before the first script runs: one throwaway block per class shows its vtable
// (about 530 small objects, never freed). Hooking classes as their blocks get created missed the ones whose templates the
// game loads before this DLL is in.
static void act_patch_all() {
    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    uint8_t* reg = ((uint8_t*(__fastcall*)())(exe + 0x6C8BF0))();
    int hooked = 0;
    std::string skipped;
    std::lock_guard<std::mutex> lk(g_act_mtx);
    for (int i = 0; i < *(uint16_t*)(reg + 10); ++i) {
        uint8_t* fac = *(uint8_t**)(*(uint8_t**)reg + i * 16 + 8);
        std::string name = fac ? interned_text(*(uint8_t**)(fac + 0x10)) : std::string();
        uint8_t* obj = fac ? (*(uint8_t*(__fastcall***)(void*))fac)[0](fac) : nullptr;
        if (!obj) continue;
        uint8_t* vt = *(uint8_t**)obj;
        g_block_name[vt] = name;
        if (starts_with(name, {"triggers/player/", "triggers/entity/look at"}) && name != "triggers/player/input" && name != "triggers/player/ladder") g_player_triggers.insert(vt);
        if (name == "triggers/player/input") {
            act_patch_slot(vt, 0x178, (void*)&keys_detour<0>);
            act_patch_slot(vt, 0x180, (void*)&keys_detour<1>);
        }
        // Vehicles and mounted guns too: the zones, hits and deaths that send them on are not the same ones in both games. But the
        // "... mode" blocks take whoever hangs on the thing, in each game its own player, and only once that player hangs there.
        if (!starts_with(name, {"actions/", "station/"}) || (name[0] == 's' && name.find(" mode") != std::string::npos)) continue;
        size_t len = vtable_len(vt);
        void* on = len >= 0x178 ? *(void**)(vt + 0x170) : nullptr;
        // Getters that write through rdx: engine/clone (does something on the server only) and net/respawn*.
        if (!on || on == exe + 0x6F56E0 || on == exe + 0x5D530) { skipped += name.substr(8) + ", "; continue; }
        act_patch_slot(vt, 0x170, (void*)&act_detour<1>);
        if (len >= 0x180) act_patch_slot(vt, 0x178, (void*)&act_detour<0>);
        if (len >= 0x198) {  // sounds, motions, camera tracks, ai/lead + follow, videos: started by the input itself
            for (int f : {0x708CD0, 0x405600, 0x7017F0, 0x6D040, 0x6FD060})
                if (*(uint8_t**)(vt + 0x188) == exe + f) act_patch_slot(vt, 0x188, (void*)&act_detour<2>);
            if (*(uint8_t**)(vt + 0x190) == exe + 0x7017A0) act_patch_slot(vt, 0x190, (void*)&act_detour<3>);
        }
        ++hooked;
    }
    LOG_INFO("engine: " + std::to_string(hooked) + " script action classes hooked, not: " + skipped);
}

// RVA 0x40A7F0 (block, action, 1 = pressed / 2 = released): a key that a world script waits for ("triggers/player/input" at
// cases, lockers, safes, ...). The press runs one game's script only, so for "use" the other game runs the same block.
using key_press_t = uint64_t(__fastcall*)(uint8_t*, uint64_t, uint32_t);
static key_press_t g_key_press_orig = nullptr;
static bool g_key_remote = false;  // game thread: the other player's press runs
static uint64_t __fastcall key_press_hook(uint8_t* b, uint64_t action, uint32_t flags) {
    uint8_t msg[14] = {};
    auto* k = (ActKey*)msg;
    uint8_t* graph = *(uint8_t**)(b + 0x10);
    if (const int owner = script_owner(graph); owner >= 0) return owner == my_side() ? g_key_press_orig(b, action, flags) : 0;
    if (!g_key_remote && (engine_hosting() ? g_partner_here.load() : engine_client_in_session()) &&
        act_key(b, k) && !carried_by_player(*(uint8_t**)(graph + 0x58))) {
        const int kind = script_kind(graph);
        if (kind == SCRIPT_ATTACK || own_place(b)) return g_key_press_orig(b, action, flags);
        if (engine_hosting() && kind == SCRIPT_OWNED) script_start(graph, 0);
        else if (kind != SCRIPT_PLAIN || (uint8_t)action == 0x23) {
            msg[12] = (uint8_t)action;
            msg[13] = (uint8_t)flags;
            engine_msg_send(MSG_KEY, msg, sizeof(msg));
            LOG_INFO("key " + std::to_string(flags) + act_str(" for ", *k));
            if (!engine_hosting() && kind != SCRIPT_PLAIN) return 0;  // the host answers: it is ours now, or the scene starts
        }
        if (kind == SCRIPT_PLAIN) used_by(graph, my_side());
        if (engine_hosting() && kind == SCRIPT_PLAIN) g_key_of = 0;
    }
    const uint64_t r = g_key_press_orig(b, action, flags);
    g_key_of = -1;
    return r;
}
static void key_run_remote(const std::string& args) {
    unsigned v[7] = {};  // the last: from which player
    if (sscanf_s(args.c_str(), "%x %u %u %x %x %u %u", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) != 7) return;
    const int from = (int)v[6];
    ActKey k = {(uint16_t)v[0], (uint16_t)v[1], (uint16_t)v[2], 0, v[3]};
    uint8_t* b = block_by_key(k);
    // Tapping goes on while the message that the story has switched this key off is under way: l00's door shut again after the last pull.
    const bool late = b && engine_hosting() && !trigger_on(b) && told_key(b);
    LOG_INFO("partner's key " + std::to_string(v[5]) + act_str(" for ", k) + (!b ? " (no such block here)" : late ? " (it is off)" : ""));
    if (!b || late) return;
    uint8_t* graph = *(uint8_t**)(b + 0x10);
    if (engine_hosting() && (too_late(graph, from) || !script_start(graph, from))) return;
    uint8_t msg[2 + 14] = {(uint8_t)from, MSG_KEY};
    memcpy(msg + 2, &k, sizeof(k));
    msg[14] = (uint8_t)v[4], msg[15] = (uint8_t)v[5];
    if (engine_hosting() && script_owner(graph) == from) {  // the partner's own from now on: the key works over there
        engine_msg_send(MSG_KEY, msg + 2, 14, 1u << from);
        return;
    }
    g_key_remote = true;
    if (script_kind(graph) == SCRIPT_PLAIN) {
        used_by(graph, from);
        if (engine_hosting()) g_key_of = from;
        if (engine_hosting() && g_guests_here > 1) engine_msg_send(MSG_FROM, msg, sizeof(msg), ~(1u << from));
    }
    g_key_press_orig(b, v[4], v[5]);
    g_key_remote = false;
    g_key_of = -1;
}

// Client: queue the host's forwarded script actions on the game thread (exec queue).
static void act_pending_run() {
    std::vector<std::string> acts;
    { std::lock_guard<std::mutex> lk(g_msg_mtx); acts.swap(g_act_pending); }
    for (auto& a : acts) engine_exec(a);
    std::lock_guard<std::mutex> lk(g_act_mtx);
    for (size_t i = 0; i < g_anim_acts.size(); ++i) {
        AnimAct& w = g_anim_acts[i];
        const uint32_t now = game_clock();
        if (w.host_args.empty()) continue;
        if (!w.done && now - w.at > kAnimWaitMs) {
            engine_exec("@act " + w.host_args + " 1");
            w.done = now;
        }
        for (; w.done && !w.then.empty() && now - w.done >= w.then[0].after; w.then.erase(w.then.begin())) engine_exec("@act " + w.then[0].args + " 1");
        if (w.done && w.then.empty()) g_anim_acts.erase(g_anim_acts.begin() + i--);
    }
}

// RVA 0x6D27E0 starts an animation on an entity and returns its state ("blend"): +8 time, +0xC length (both seconds), +0x1C
// speed, +0x67 flags (2 = loops). A replayed action must not start its animation from the beginning: act_run_local moves
// what it started forward to where the host's is.
using blend_t = uint8_t*(__fastcall*)(uint8_t*, uint16_t, uint16_t, float, uint16_t, uint8_t, void*, uint32_t);
static blend_t g_blend_orig = nullptr;
static std::vector<uint8_t*> g_act_blends;  // started by the action that act_run_local is running; game thread only
static uint8_t* __fastcall blend_hook(uint8_t* e, uint16_t motion, uint16_t part, float power, uint16_t from, uint8_t loop, void* par, uint32_t mix) {
    uint8_t* b = g_blend_orig(e, motion, part, power, from, loop, par, mix);
    if (b && g_act_age_ms && g_act_from_host) g_act_blends.push_back(b);
    return b;
}
// "@track <id hex>": log this entity's position 20 times a second with the game clock, to compare both games
static void track_entity() {  // every frame, game thread
    static uint64_t next = 0;
    if (g_track_id < 0 || GetTickCount64() < next) return;
    next = GetTickCount64() + 50;
    uint8_t* e = entity_by_id(g_track_id);
    if (!e) return;
    char b[128];
    snprintf(b, sizeof(b), "track %X (%.3f,%.3f,%.3f) clock %u", g_track_id, *(float*)(e + 0xF0), *(float*)(e + 0xF4), *(float*)(e + 0xF8), game_clock());
    LOG_INFO(b);
}
// The motion that a script gave a person or monster runs on by itself in each game, and only while that game draws the body: the two
// drift apart. The host tells once a second which one is at which second, the client moves its own there.
// The body's animator (skeleton+0xA0, vtable RVA 0xE4FF00): +0x28 clock of its last tick, +0x218 state memory, +0x220 size. In there the
// players of its motions, found by their contents: +8 that clock, +0x10 and +0x14 the second now and at the tick before, +0x18 length, +0x20 1/length, +0x35 flags:
// 1 = it runs, 2 = it goes round, its second then grows past the length, +0x96 number of the motion. While one motion blends into the next there are two. The motions' names:
// *(+0x9B8), +0x28 {data, name}[], +0x32 count.
static float* motion_time(uint8_t* e, uint32_t* name, bool* live) {
    __try {
        uint8_t *v = *(uint8_t**)(e + 0x100), *skel = v ? *(uint8_t**)(v + 0x100) : nullptr, *a = skel ? *(uint8_t**)(skel + 0xA0) : nullptr;
        uint8_t *given = *(uint8_t**)(e + 0x840), *mem = a ? *(uint8_t**)(a + 0x218) : nullptr;
        if (!mem || !given || *(uint8_t**)a != (uint8_t*)GetModuleHandleA(nullptr) + 0xE4FF00) return nullptr;
        const uint8_t* table = *(uint8_t**)(*(uint8_t**)(*(uint8_t**)(skel + 0x40) + 0x18) + 0x9B8);
        const uint32_t size = *(uint32_t*)(a + 0x220), clock = *(uint32_t*)(a + 0x28), count = table ? *(uint16_t*)(table + 0x32) : 0;
        for (uint8_t* p = mem; p + 0x98 <= mem + size; p += 4) {
            const uint16_t n = *(uint16_t*)(p + 0x96);
            const float len = *(float*)(p + 0x18);
            if (*(uint32_t*)(p + 8) != clock || n >= count || !(len > 0) || fabsf(len * *(float*)(p + 0x20) - 1) > 0.01f || !(p[0x35] & 1) ||
                *(uint8_t**)(*(uint8_t**)(table + 0x28) + n * 16 + 8) != given) continue;
            *name = *(uint32_t*)(given + 0x10);
            *live = game_clock() - clock < 200;
            return (float*)(p + 0x10);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return nullptr;
}
static bool second_of(uint8_t* man, float len, float* at) {  // now, of a script motion that is so long
    uint32_t name = 0;
    bool live = false;
    const float* t = man && is_creature(man) ? motion_time(man, &name, &live) : nullptr;
    if (!t || !live || fabsf(t[2] - len) > 0.01f) return false;
    *at = t[0] + (int)(game_clock() - ((const uint32_t*)t)[-2]) / 1000.f;
    return true;
}
static std::vector<uint16_t> g_acting;  // host: whom a script moves, looked up once a second (game thread)
static void motions_update() {  // every frame, game thread
    uint32_t name = 0;
    bool live = false;
    if (engine_client_in_session()) {
        struct Behind { uint32_t name; float left; };
        static std::unordered_map<uint16_t, Behind> behind;  // motions that run a sixth faster or slower until they are right: nobody sees that, but everybody sees a step
        static uint32_t last = 0;
        const uint32_t now = game_clock();
        const float most = (now - last < 100 ? now - last : 0) * 0.00016f;
        last = now;
        std::vector<Motion> in;
        { std::lock_guard<std::mutex> lk(g_msg_mtx); in.swap(g_motions_in); }
        for (auto& m : in) {
            uint8_t* e = entity_by_id(m.who);
            float* t = e && is_creature(e) ? motion_time(e, &name, &live) : nullptr;
            const bool was = behind.erase(m.who);
            if (!t || name != m.name) continue;
            const float len = t[2], d = t[0] > len || m.at > len ? remainderf(m.at - t[0], len) : m.at - t[0];  // past its length = it loops
            if (fabsf(d) < (was ? 0.03f : 0.05f)) continue;
            if (live && fabsf(d) < 1) {
                behind[m.who] = {name, d};
                continue;
            }
            t[0] = t[1] = t[0] + d < 0 ? t[0] + d + len : t[0] + d;
            static int logged = 0;
            if (fabsf(d) >= 1 && logged++ < 200) {
                char s[96];
                snprintf(s, sizeof(s), "engine: motion of %X moved by %.2f s to %.2f s", m.who, d, t[0]);
                LOG_INFO(s);
            }
        }
        std::erase_if(behind, [&](auto& b) {
            uint8_t* e = entity_by_id(b.first);
            float* t = e && is_creature(e) ? motion_time(e, &name, &live) : nullptr;
            if (!t || name != b.second.name) return true;
            const float step = std::clamp(b.second.left, -most, most);
            t[0] = (std::max)(0.f, t[0] + step);
            return !(b.second.left -= step);
        });
        return;
    }
    static uint64_t next = 0, held = 0;
    if (g_held) held = GetTickCount64();
    if (!engine_hosting() || !g_partner_here || GetTickCount64() < next) return;
    next = GetTickCount64() + (GetTickCount64() - held < 3000 ? 200 : 1000);  // a partner who has just come has every motion somewhere else
    uint8_t* server = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD850);  // shortcut: fixed RVA
    std::vector<Motion> out;
    for (int i = 0; server && i < *(uint16_t*)(server + 0x1A) && out.size() < 128; ++i) {
        uint8_t* e = *(uint8_t**)(*(uint8_t**)(server + 0x10) + i * 16 + 8);
        if (!e || (*(uint32_t*)(e + 0x10C) & 0x203) != 3 || !is_creature(e)) continue;
        if (const float* t = motion_time(e, &name, &live); t && live) out.push_back({*(uint16_t*)(e + 0x108), name, *t});
    }
    g_acting.clear();
    for (const Motion& m : out) g_acting.push_back(m.who);
    if (!out.empty()) engine_msg_send(MSG_MOTION, out.data(), out.size() * sizeof(Motion));
}
// Everything else that a script moves (trains, lifts, the jeep of l28) plays plain motions, which each game winds on by itself, and two clocks run apart.
// A railcar that `start drezina` has started has a speed of its own besides: an engine, a slope or the way to its target changes it a little every frame
// (RVA 0x3569B0, 0x357DA0), and the two cars came 1 to 2 m apart. So the host tells the second of each long motion, once a second, and of its railcars five
// times, and the client's follow. No event gets lost: a motion keeps the second of its next one (+0x60) and catches up on all until now (RVA 0x7E126F).
// The animator (skeleton+0xA0, vtable RVA 0xE4B420): +0xF8 its motions, count u16 +0x178, +0xE8 clock of its last tick: what nobody sees gets one every
// second or so. A motion: +8 the second at that tick, +0xC length, +0x10 number, +0x12 which bones, +0x1C speed, +0x67 flags: 1 runs, 2 goes round, 4 fades
// out. car+0x6A0 the motion that is its way, +0x6C0 the second again, +0x6C4 speed.
// Of the short loops only those matter that somebody works: the lever of l03's handcar and the man who pumps were up to half a stroke apart. The host says who
// is in step with such a loop, and the client gives it the second that this person is at over there.
static const uintptr_t kRailcar = 0xA73F58;
static int plain_motions(uint8_t* e, uint8_t*** first, float* late) {  // late = seconds since the last tick
    uint8_t *exe = (uint8_t*)GetModuleHandleA(nullptr), *v = *(uint8_t**)(e + 0x100);
    uint8_t* skel = v && *(uint8_t**)v == exe + 0xE59C90 ? *(uint8_t**)(v + 0x100) : nullptr;  // the visuals that have bones
    uint8_t* a = skel ? *(uint8_t**)(skel + 0xA0) : nullptr;
    if (!a || *(uint8_t**)a != exe + 0xE4B420) return 0;
    *first = (uint8_t**)(a + 0xF8), *late = (int)(game_clock() - *(uint32_t*)(a + 0xE8)) / 1000.f;
    return *(uint16_t*)(a + 0x178);
}
static uint8_t* railcar_way(uint8_t* e) { return class_of(e) == kRailcar ? *(uint8_t**)(e + 0x6A0) : nullptr; }
static int in_step(uint8_t* e, float at, float len) {  // who works this thing's loop: within 4 m, as long and at the same second; -1 = nobody
    for (uint16_t id : g_acting) {
        uint8_t* man = entity_by_id(id);
        const float *p = (float*)(e + 0xF0), *q = man ? (float*)(man + 0xF0) : nullptr;
        float second = 0;
        if (q && hypotf(hypotf(p[0] - q[0], p[1] - q[1]), p[2] - q[2]) < 4 && second_of(man, len, &second) && fabsf(remainderf(second - at, len)) < 0.05f) return id;
    }
    return -1;
}
static void rails_update() {  // every frame, game thread
    uint8_t** motions = nullptr;
    float late = 0;
    if (engine_client_in_session()) {
        static uint32_t last = 0;
        const uint32_t now = game_clock();
        const int dt = (int)(now - last);
        last = now;
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        if (dt < 0 || dt > 2000) g_rails.clear(), g_rail_lead = kNoLead;  // another level or checkpoint, with a clock of its own
        for (auto it = g_rails.begin(); it != g_rails.end();) {
            Lag& l = it->second;
            const Rail& r = l.told;
            const bool worked = r.part & 0x8000;
            const uint16_t part = r.part & 0x7FFF;
            uint8_t *e = entity_by_id(r.who), *way = e ? railcar_way(e) : nullptr;
            if (way && *(uint16_t*)(way + 0x12) != part) way = nullptr;
            uint8_t* m = way;
            for (int i = 0, n = e ? plain_motions(e, &motions, &late) : 0; i < n && !m; ++i)
                if (*(uint16_t*)(motions[i] + 0x12) == part && !(motions[i][0x67] & 4)) m = motions[i];
            float second = 0;
            if (!m || *(uint16_t*)(m + 0x10) != r.motion || !(m[0x67] & 1) || (!worked && !l.fresh && fabsf(l.left) < 0.001f) ||
                (worked && !second_of(entity_by_id((uint16_t)r.speed), *(float*)(m + 0xC), &second))) {
                it = g_rails.erase(it);
                continue;
            }
            float &at = *(float*)(m + 8), len = *(float*)(m + 0xC);
            if (worked) {
                l.left = remainderf(second - (at + *(float*)(m + 0x1C) * late), len);
            } else if (l.fresh) {
                l.left = r.at + r.speed * (int)(now + g_rail_lead - l.clock) / 1000 - (at + *(float*)(m + 0x1C) * late);
                if (m[0x67] & 2 && len > 0) l.left = remainderf(l.left, len);
                if (way) *(float*)(e + 0x6C4) = r.speed;
            }
            l.fresh = false;
            const bool jump = fabsf(l.left) > (way ? 3 * (std::max)(fabsf(r.speed), 0.02f) : 2);  // seconds behind: there at once, else not to be seen
            float step = jump ? l.left : l.left * (1 - expf(dt * (worked ? -0.005f : way ? -0.003f : -0.001f)));
            l.left -= step;
            if (!(m[0x67] & 2)) step = (std::min)(step, len - 0.01f - at);
            if (at + step > 0) {
                at += step;
                if (way) *(float*)(e + 0x6C0) += step;
            }
            ++it;
        }
        return;
    }
    static uint64_t next = 0;
    static int turn = 0;
    if (!engine_hosting() || !g_partner_here || GetTickCount64() < next) return;
    next = GetTickCount64() + 200;
    turn = (turn + 1) % 5;
    static std::unordered_map<uint16_t, float> told;  // a car that stands is not told again
    std::vector<uint8_t> out(4);
    *(uint32_t*)out.data() = game_clock();
    const auto tell = [&](uint8_t* e, uint8_t* m, float speed, int worked = 0) {
        const Rail r = {*(uint16_t*)(e + 0x108), *(uint16_t*)(m + 0x10), (uint16_t)(*(uint16_t*)(m + 0x12) | worked), *(float*)(m + 8) + *(float*)(m + 0x1C) * late, speed};
        out.insert(out.end(), (const uint8_t*)&r, (const uint8_t*)(&r + 1));
        if (out.size() < 1000) return;
        engine_msg_send(MSG_RAIL, out.data(), out.size());
        out.resize(4);
    };
    uint8_t* server = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD850);  // shortcut: fixed RVA
    for (int i = 0; server && i < *(uint16_t*)(server + 0x1A); ++i) {
        uint8_t* e = *(uint8_t**)(*(uint8_t**)(server + 0x10) + i * 16 + 8);
        if (!e) continue;
        uint8_t* way = railcar_way(e);
        if (way) {
            float& was = told[*(uint16_t*)(e + 0x108)];
            if (was != *(float*)(way + 8) && plain_motions(e, &motions, &late)) tell(e, way, *(float*)(e + 0x6C4));
            was = *(float*)(way + 8);
        }
        if ((!way && i % 5 != turn) || *(uint32_t*)(e + 0x10C) & 0x200) continue;
        for (int k = 0, n = plain_motions(e, &motions, &late); k < n; ++k) {
            uint8_t* m = motions[k];
            const float at = *(float*)(m + 8), len = *(float*)(m + 0xC), speed = *(float*)(m + 0x1C);
            if (m == way || (m[0x67] & 5) != 1 || speed == 0) continue;
            if (len > 3) {
                if (i % 5 == turn && (m[0x67] & 2 || at < len - 0.02f)) tell(e, m, speed);
            } else if (const int who = m[0x67] & 2 ? in_step(e, at + speed * late, len) : -1; who >= 0) tell(e, m, (float)who, 0x8000);
        }
    }
    if (out.size() > 4) engine_msg_send(MSG_RAIL, out.data(), out.size());
}
// The animation graph of a person or monster chooses by about 90 inputs ("inside_cover", "combat_pose", "step", ..). Most come from the
// creature's thinking, which only the host does, and the engine sends none of them: a soldier who sat behind his cover stood
// upright on the partner's screen. The host sends them, 3 to 10 times a second and what has changed first, and the client puts them
// into its copy before each tick of the animator (RVA 0x7C2590).
// Inputs: box = *(animator+0x30), data +0x100, count u16 +0x10A, 0x20 bytes each, type +0x18: 4 float, 6 shared string, 12 a motion
// {number, loop, 2 bytes, speed at +8}, 9 the handle of a cover, a record in the array *(RVA 0xF46B30) (count u16 0xF46B3A, 0x40 bytes
// each, the handle comes first), which is the same in both games: sent as its number. Names: motions+0x9A8, 24 bytes each.
// MSG_POSE: {u16 turn, then per creature {u16 id, u16 body state | command << 9, u8 inputs, u8 n, n * {u8 which, u8 type, value}}}.
struct Told { uint64_t next = 0; uint32_t was[256] = {}; int turn = 0; };             // host: what the client knows of a creature
struct Input { uint8_t type = 0, bits[3] = {}; uint16_t motion = 0; float want = 0, now = 0; uint8_t* text = nullptr; bool fresh = false; };
struct Pose { uint8_t* box = nullptr; uint64_t at = 0; std::vector<Input> in; uint16_t state = 0; uint8_t off = 0; };  // off: idle here and move there, or the other way round, so many times running
static std::unordered_map<uint8_t*, Pose> g_poses;  // client: by animator
static std::shared_mutex g_pose_mtx;                // the animators tick on worker threads
static uint8_t* pose_inputs(uint8_t* e, uint8_t** animator, uint8_t** names, int* count) {
    __try {
        uint8_t *v = *(uint8_t**)(e + 0x100), *skel = v ? *(uint8_t**)(v + 0x100) : nullptr, *a = skel ? *(uint8_t**)(skel + 0xA0) : nullptr;
        if (!a || *(uint8_t**)a != (uint8_t*)GetModuleHandleA(nullptr) + 0xE4FF00 || !*(uint8_t**)(a + 0x218)) return nullptr;
        uint8_t *box = *(uint8_t**)(a + 0x30), *motions = *(uint8_t**)(*(uint8_t**)(skel + 0x40) + 0x18);
        *animator = a, *names = *(uint8_t**)(motions + 0x9A8), *count = box ? *(uint16_t*)(box + 0x10A) : 0;
        return *count > 0 && *count < 256 && *count <= *(uint16_t*)(motions + 0x9B2) ? *(uint8_t**)(box + 0x100) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
// Left to each game: where it aims (the engine sends that every tick), hits (over within a frame), what a script plays (2.4).
static bool pose_is(uint8_t* names, int i, const char* what) {
    const uint8_t* s = *(uint8_t**)(names + 24 * i);
    return s && !strcmp((const char*)s + 0x14, what);
}
static bool pose_own(uint8_t* names, int i) {
    const uint8_t* s = *(uint8_t**)(names + 24 * i);
    if (!s) return true;
    for (const char* p : {"aim_", "hit_", "crit_", "default", "hour", "min", "sec"})
        if (!strncmp((const char*)s + 0x14, p, strlen(p))) return true;
    return false;
}
static uint8_t** cover_at(int i) {  // its handle, or null
    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    return i < *(uint16_t*)(exe + 0xF46B3A) ? *(uint8_t***)(*(uint8_t**)(exe + 0xF46B30) + 0x40 * i) : nullptr;
}
static uint16_t cover_number(const uint8_t* slot) {
    uint8_t **handle = slot[0x18] == 9 ? *(uint8_t***)slot : nullptr, *first = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xF46B30);
    const size_t i = handle && *handle ? (*handle - first) / 0x40 : 0xFFFF;
    return i < 0xFFFF && cover_at((int)i) == handle ? (uint16_t)i : 0xFFFF;
}
static const int kStates = 302;
static uint8_t** body_states() { return ((uint8_t**(__fastcall*)())((uint8_t*)GetModuleHandleA(nullptr) + 0x382700))() + 1; }  // names
static int body_state(uint8_t* unit) { uint8_t** n = body_states(); return (int)(std::find(n, n + kStates, *(uint8_t**)(unit + 0x858)) - n); }
static bool by_speed(int state) { return state == 1 || state == 57; }  // idle, move
static bool other_state(uint8_t* e) {  // is the host's copy in a state that its speed does not tell?
    uint8_t *a = nullptr, *names = nullptr;
    int count = 0;
    if (g_poses.empty() || !e || !pose_inputs(e, &a, &names, &count)) return false;
    std::shared_lock<std::shared_mutex> lk(g_pose_mtx);
    auto it = g_poses.find(a);
    return it != g_poses.end() && GetTickCount64() - it->second.at < 1500 && it->second.state < kStates && (!by_speed(it->second.state) || it->second.off > 2);
}
// What follows by itself under one command (attack, idle, reload) is in no message of the engine. The host's state counts unless it
// belongs to an older command than the client has (unit+0xA39, see unit_state_hook). The engine's own message can be a second later.
static void state_take(uint8_t* e, int state, int command) {
    uint8_t* unit = *(uint8_t**)(e + 0xA38);
    if (!unit || state >= kStates || (state >= 4 && state <= 6) || ((command - unit[0xA39]) & 0x1F) > 15 || before_own_order(unit, (uint8_t)command)) return;  // 6: a script's motion
    const int now = body_state(unit);
    if (now == state || ours_holds(e) || (by_speed(now) && by_speed(state) && !other_state(e))) return;  // the speed is quicker, but may be an old one
    (*(uint64_t(__fastcall***)(uint8_t*, uint8_t**, uint32_t, uint32_t, uint32_t))unit)[0x4A8 / 8](unit, body_states() + state, 0, 1, 1);
}
static uint8_t* pose_text(const std::string& s) {  // the engine's shared string, kept for ever
    static std::unordered_map<std::string, uint8_t*> known;
    if (s.empty()) return nullptr;
    uint8_t*& p = known[s];
    if (!p) ((void*(__fastcall*)(uint8_t**, const char*, uint16_t))((uint8_t*)GetModuleHandleA(nullptr) + 0x2D130))(&p, s.c_str(), 0);
    return p;
}
static void pose_read(const std::vector<uint8_t>& m) {
    using namespace DirectX::PackedVector;
    static uint16_t last = 0;
    size_t at = 2;
    auto u8 = [&]() -> uint8_t { return at < m.size() ? m[at++] : 0; };
    auto u16 = [&]() -> uint16_t { const uint8_t lo = u8(); return (uint16_t)(lo | u8() << 8); };
    if (m.size() < 2) return;
    const uint16_t turn = *(const uint16_t*)m.data();
    if ((uint16_t)(last - turn) < 100) return;  // overtaken by a later one
    last = turn;
    std::vector<std::pair<uint8_t*, uint16_t>> take;
    std::unique_lock<std::shared_mutex> lk(g_pose_mtx);
    while (at < m.size()) {
        uint8_t *e = entity_by_id(u16()), *a = nullptr, *names = nullptr;
        int count = 0;
        const uint16_t state = u16();
        const uint8_t inputs = u8(), n = u8();
        if (!e || !is_creature(e) || !pose_inputs(e, &a, &names, &count) || count != inputs) a = nullptr;
        Pose* p = a ? &g_poses[a] : nullptr;
        if (p && (p->box != *(uint8_t**)(a + 0x30) || p->in.size() != (size_t)count || GetTickCount64() - p->at > 3000)) *p = {*(uint8_t**)(a + 0x30), 0, std::vector<Input>(count)};
        if (p) {
            const int told = state & 511, here = *(uint8_t**)(e + 0xA38) ? body_state(*(uint8_t**)(e + 0xA38)) : told;
            if (p->state != told) p->off = 0;
            if (here != told && by_speed(here) && by_speed(told) && p->off < 3) ++p->off;
            p->at = GetTickCount64(), p->state = (uint16_t)told;
        }
        for (int i = 0; i < n; ++i) {
            const uint8_t which = u8();
            Input v;
            v.type = u8();
            if (v.type == 4) v.want = XMConvertHalfToFloat(u16());
            else if (v.type == 12) { v.motion = u16(); for (uint8_t& x : v.bits) x = u8(); v.want = XMConvertHalfToFloat(u16()); }
            else if (v.type == 9) v.text = (uint8_t*)cover_at(u16());
            else if (v.type == 6) { std::string s(u8(), 0); for (char& c : s) c = (char)u8(); if (p) v.text = pose_text(s); }
            else return;
            if (!p || which >= count) continue;
            Input& o = p->in[which];
            v.now = o.type == 4 ? o.now : v.want;
            // the graph plays a motion when its number changes, and the host's may be long over: not the first one we hear of
            v.fresh = v.type != 12 || (o.type == 12 && o.motion == v.motion ? o.fresh : o.type != 0);
            o = v;
        }
        if (p) take.push_back({e, state});
    }
    lk.unlock();
    for (auto& [e, state] : take) state_take(e, state & 511, state >> 9);
}
static uint64_t (__fastcall* g_anim_tick_orig)(uint8_t*) = nullptr;
static uint64_t __fastcall anim_tick_hook(uint8_t* a) {
    if (g_poses.empty()) return g_anim_tick_orig(a);
    std::shared_lock<std::shared_mutex> lk(g_pose_mtx);
    auto it = g_poses.find(a);
    if (it == g_poses.end() || GetTickCount64() - it->second.at > 3000 || it->second.box != *(uint8_t**)(a + 0x30) || *(uint16_t*)(it->second.box + 0x10A) != it->second.in.size()) {
        lk.unlock();
        return g_anim_tick_orig(a);
    }
    const float part = 1 - expf((int)(game_clock() - *(uint32_t*)(a + 0x28)) * -0.02f);  // follows within about 50 ms
    uint8_t* slot = *(uint8_t**)(it->second.box + 0x100);
    for (Input& v : it->second.in) {  // each animator ticks on one thread at a time
        uint8_t* s = slot;
        slot += 0x20;
        if (v.type == 4) {  // whole numbers are states or resets
            v.now = v.want == floorf(v.want) || fabsf(v.want - v.now) > 90 ? v.want : v.now + (v.want - v.now) * part;
            if (s[0x18] == 4) { *(float*)s = v.now; continue; }
        } else if (!v.type || !v.fresh || (v.type != 12 && s[0x18] == v.type && *(uint8_t**)s == v.text) || (v.type == 9 && !v.text && !s[0x18])) continue;
        ((void(__fastcall*)(uint8_t*))((uint8_t*)GetModuleHandleA(nullptr) + 0x5F300))(s);  // lets go of what was in it
        if (v.type == 4) *(float*)s = v.now;
        else if (v.type == 9 && !v.text) continue;
        else if (v.type != 12) {
            *(uint8_t**)s = v.text;
            if (v.text) InterlockedIncrement((LONG*)(v.text + 8));
        } else {
            *(uint16_t*)s = v.motion, *(uint16_t*)(s + 2) = v.bits[0], s[4] = v.bits[1], s[5] = v.bits[2], *(float*)(s + 8) = v.want;
            v.fresh = false;
        }
        s[0x18] = v.type;
    }
    lk.unlock();
    return g_anim_tick_orig(a);
}
static void poses_update() {  // every frame, game thread
    using namespace DirectX::PackedVector;
    if (engine_client_in_session()) {
        std::vector<std::vector<uint8_t>> in;
        { std::lock_guard<std::mutex> lk(g_msg_mtx); in.swap(g_poses_in); }
        for (auto& m : in) pose_read(m);
        return;
    }
    static std::unordered_map<uint16_t, Told> told;
    static uint64_t list_at = 0;
    static uint16_t turn = 0;
    if (!engine_hosting() || !g_partner_here || !partner_entity()) { told.clear(); list_at = 0; return; }
    const uint64_t now = GetTickCount64();
    if (now >= list_at) {
        list_at = now + 1000;
        std::unordered_map<uint16_t, Told> list;
        uint8_t* server = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD850);  // shortcut: fixed RVA
        for (int i = 0; server && i < *(uint16_t*)(server + 0x1A); ++i) {
            uint8_t* e = *(uint8_t**)(*(uint8_t**)(server + 0x10) + i * 16 + 8);
            if (e && (*(uint32_t*)(e + 0x10C) & 0x203) == 3 && is_creature(e) && !is_player(e)) list[*(uint16_t*)(e + 0x108)] = told[*(uint16_t*)(e + 0x108)];
        }
        told.swap(list);
    }
    std::vector<uint8_t> out;
    auto u8 = [&](int v) { out.push_back((uint8_t)v); };
    auto u16 = [&](int v) { u8(v); u8(v >> 8); };
    auto send = [&] {
        if (out.size() > 2) engine_msg_send(MSG_POSE, out.data(), out.size()), ++turn;
        out.clear();
        u16(turn);
    };
    send();
    for (auto& t : told) {
        uint8_t *e = now >= t.second.next ? entity_by_id(t.first) : nullptr, *a = nullptr, *names = nullptr;
        int count = 0;
        uint8_t* slot = e && *(float*)(e + 0x308) > 0 ? pose_inputs(e, &a, &names, &count) : nullptr;
        if (!slot) continue;
        float far2 = INFINITY;  // from the nearest guest
        for (int s = 1; s < kSlots; ++s)
            if (const uint8_t* p = body_of(s)) far2 = (std::min)(far2, powf(*(float*)(e + 0xF0) - *(float*)(p + 0xF0), 2) + powf(*(float*)(e + 0xF8) - *(float*)(p + 0xF8), 2));
        t.second.next = now + (far2 < 30 * 30 ? 100 : far2 < 70 * 70 ? 200 : 600);
        const size_t head = out.size();
        uint8_t* unit = *(uint8_t**)(e + 0xA38);
        u16(t.first), u16(unit ? body_state(unit) | (unit[0xA39] & 0x1F) << 9 : kStates), u8(count), u8(0);
        int n = 0;
        for (int i = 0; i < count; ++i) {
            const uint8_t *s = slot + 0x20 * i, type = s[0x18] || !pose_is(names, i, "cover") ? s[0x18] : 9;
            if ((type != 4 && type != 6 && type != 9 && type != 12) || pose_own(names, i)) continue;
            uint32_t& was = t.second.was[i];
            const uint32_t is = type == 6 ? (uint32_t)*(uint64_t*)s : type == 9 ? cover_number(s) : *(uint32_t*)s;
            const bool changed = type == 4 ? fabsf(*(float*)&is - *(float*)&was) > 0.02f * (std::max)(1.f, fabsf(*(float*)&was)) : is != was;
            if (!changed && (i + t.second.turn) % 11) continue;  // the rest in turns: a packet may be lost
            was = is;
            ++n;
            u8(i), u8(type);
            if (type == 4) u16(XMConvertFloatToHalf(*(float*)s));
            else if (type == 9) u16(is);
            else if (type == 12) u16(*(uint16_t*)s), u8(s[2]), u8(s[4]), u8(s[5]), u16(XMConvertFloatToHalf(*(float*)(s + 8)));
            else {
                const std::string text = *(uint8_t**)s ? (const char*)*(uint8_t**)s + 0x14 : "";
                u8((int)text.size());
                out.insert(out.end(), text.begin(), text.end());
            }
        }
        ++t.second.turn;
        out[head + 5] = (uint8_t)n;
        if (out.size() > 900) send();
    }
    send();
}
// What a player does with bare hands (a wheel, a switch, a door, a case) only its own game shows: the script draws a pair of first-person hands (link
// player+0x1740, drawn if (flags & 0x202) == 2) and hangs them on the thing. For the other player that body stood in front of it, arms down. So as long as
// they are drawn the game tells where they are, 30 times a second, and in the other game the arms of the body follow (limbs.h, FINDINGS 7.14).
// Bones: skeleton+0x50 = 0x90 bytes each, a 3 x 4 matrix first; +0x60 = definitions, 0xA0 each, parent u16 at +0x32; +0x80 = order. Names: motions+0x9D0.
struct Bones { uint8_t *skel = nullptr, *motions = nullptr, *animator = nullptr; int count = 0; };
static bool bones_in(uint8_t* skel, Bones* b) {
    __try {
        *b = {skel, *(uint8_t**)(*(uint8_t**)(skel + 0x40) + 0x18), *(uint8_t**)(skel + 0xA0), skel[0x89]};
        return b->motions && b->count;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool bones_of(uint8_t* e, Bones* b) {
    __try {
        uint8_t* v = *(uint8_t**)(e + 0x100);
        return v && *(uint8_t**)v == (uint8_t*)GetModuleHandleA(nullptr) + 0xE59C90 && *(uint8_t**)(v + 0x100) && bones_in(*(uint8_t**)(v + 0x100), b);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// Bodies that the story has switched off for now (entity+0x10C & 0x20) are drawn as they last stood, nothing works their pose out again. A save does not hold it:
// after loading one the plain game shows such people with their arms stretched out, the skeleton's default pose, until they are needed. The partner's world always
// comes out of a save. So the host tells how they stand, and keeps it in the .kit of its saves. MSG_STILL: for each {u16 id, u16 how many, Joint[]}.
struct Joint { int16_t turn[4], at[3]; };  // of a bone, in the body's axes; at: mm
static bool switched_off(uint8_t* e, Bones* b) { return (*(uint32_t*)(e + 0x10C) & 0x20) && bones_of(e, b) && b->animator; }
static bool default_pose(const Bones& b) {  // nearly all bones leave the skin (+0x30, a matrix too) where it was modeled; in any other pose none does
    int same = 0;
    for (int i = 0; i < b.count; ++i) {
        const float* skin = (const float*)(*(uint8_t**)(b.skel + 0x50) + 0x90 * i + 0x30);
        int k = 0;
        while (k < 12 && fabsf(skin[k] - (k % 5 ? 0.f : 1.f)) < 0.001f) ++k;
        same += k == 12;
    }
    return same * 2 > b.count;
}
static std::vector<uint8_t> stills() {
    using namespace DirectX;
    using namespace DirectX::PackedVector;
    std::vector<uint8_t> v;
    const auto put = [&](const auto& x) { v.insert(v.end(), (const uint8_t*)&x, (const uint8_t*)(&x + 1)); };
    uint8_t* server = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD850);  // shortcut: fixed RVA
    for (int i = 0; server && i < *(uint16_t*)(server + 0x1A); ++i) {
        uint8_t* e = *(uint8_t**)(*(uint8_t**)(server + 0x10) + i * 16 + 8);
        Bones b;
        if (!e || !switched_off(e, &b) || default_pose(b)) continue;
        put(*(uint16_t*)(e + 0x108)), put((uint16_t)b.count);
        for (int k = 0; k < b.count; ++k) {
            const XMMATRIX m = XMLoadFloat3x4((const XMFLOAT3X4*)(*(uint8_t**)(b.skel + 0x50) + 0x90 * k));
            Joint j;
            XMSHORTN4 turn;
            XMStoreShortN4(&turn, XMQuaternionRotationMatrix(m)), memcpy(j.turn, &turn, sizeof(j.turn));
            for (int a = 0; a < 3; ++a) j.at[a] = (int16_t)(std::clamp)(XMVectorGetByIndex(m.r[3], a) * 1000, -32767.f, 32767.f);
            put(j);
        }
    }
    return v;
}
static void stills_begin(std::vector<uint8_t> with) {
    std::lock_guard<std::mutex> lk(g_msg_mtx);
    g_stills_in = std::move(with), g_stills_anew = true;
}
static void stills_update() {  // every frame, game thread
    using namespace DirectX;
    using namespace DirectX::PackedVector;
    static std::vector<uint8_t> list;  // may be here before its world is
    static uint64_t next = 0;
    {
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        if (std::exchange(g_stills_anew, false)) list.swap(g_stills_in);
    }
    if (list.empty() || GetTickCount64() < next) return;
    next = GetTickCount64() + 200;
    for (size_t at = 0; at + 4 <= list.size();) {
        const auto* head = (const uint16_t*)&list[at];
        const auto* to = (const Joint*)(head + 2);
        at += 4 + head[1] * sizeof(Joint);
        uint8_t* e = at <= list.size() ? entity_by_id(head[0]) : nullptr;
        Bones b;
        if (!e || !switched_off(e, &b) || b.count != head[1] || !default_pose(b)) continue;
        for (int i = 0; i < b.count; ++i) {
            auto* m = (XMFLOAT3X4*)(*(uint8_t**)(b.skel + 0x50) + 0x90 * i);  // the bone, its skin, the skin one frame before
            const XMSHORTN4 turn(to[i].turn);
            XMMATRIX now = XMMatrixRotationQuaternion(XMQuaternionNormalize(XMLoadShortN4(&turn)));
            now.r[3] = XMVectorSet(to[i].at[0] / 1000.f, to[i].at[1] / 1000.f, to[i].at[2] / 1000.f, 1);
            const XMMATRIX skin = XMLoadFloat3x4(m + 1) * XMMatrixInverse(nullptr, XMLoadFloat3x4(m)) * now;
            XMStoreFloat3x4(m, now), XMStoreFloat3x4(m + 1, skin), XMStoreFloat3x4(m + 2, skin);
        }
        // RVA 0x7CC840 (skeleton, 1) moves what hangs on the bones; +0xC0: a bit for each place where something can hang
        memset(b.skel + 0xC0, 0xFF, 16);
        ((void(__fastcall*)(uint8_t*, uint32_t))((uint8_t*)GetModuleHandleA(nullptr) + 0x7CC840))(b.skel, 1);
    }
}
static int bone_by_name(const Bones& b, const char* name) {  // -1: it has none
    const uint8_t* t = *(uint8_t**)(b.motions + 0x9D0);
    for (int i = 0, n = *(uint16_t*)(b.motions + 0x9DA); i < n; ++i)
        if (const uint8_t* s = *(uint8_t* const*)(t + 16 * i); s && strcmp(name, (const char*)s + 0x14) == 0) return t[16 * i + 8];
    return -1;
}
static std::atomic<bool> g_guns_anew{false};  // a save was loaded
static void guns_free() {  // host, every frame: the hands of a partner who sat at a gun when the save was written still hang on it
    if (!g_level_running || !g_guns_anew.exchange(false)) return;
    uint8_t* server = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD850);  // shortcut: fixed RVA
    std::vector<uint8_t*> hands;
    for (int i = 0; server && i < *(uint16_t*)(server + 0x1A); ++i) {
        uint8_t* gun = *(uint8_t**)(*(uint8_t**)(server + 0x10) + i * 16 + 8);
        if (!gun || class_of(gun) != kMountedGun || gun[0x840]) continue;  // +0x840: the host sits there
        Bones b;
        for (int k = 0; k < *(uint16_t*)(gun + 0x15A); ++k)
            if (uint8_t* x = entity_child(gun, k); x && class_of(x) == 0xB14808 && bones_of(x, &b) && bone_by_name(b, "bip01_l_hand") >= 0) hands.push_back(x);  // not the figure on l16's tank
    }
    for (uint8_t* x : hands) {
        char b[96];
        snprintf(b, sizeof(b), "engine: hands %X off gun %X, nobody sits there", *(uint16_t*)(x + 0x108), *(uint16_t*)(parent_of(x) + 0x108));
        LOG_INFO(b);
        detach(x);
    }
}
static bool bone_numbers(const Bones& b, bool whole, limbs::Body* out) {  // false: another kind of body. Not whole: a pair of hands
    bool all = true;
    const auto find = [&](std::string name) -> uint8_t {
        const int i = bone_by_name(b, name.c_str());
        if (i < 0) all = false;
        return (uint8_t)(std::max)(i, 0);
    };
    *out = {};
    const int palm = find("bip01_l_finger13") != 0;  // these fingers have a joint more, inside the palm: 1, 11, 12, 13 against 1, 11, 12
    all = true;
    out->neck = find("bip01_neck");
    for (int i = 0; i < 2; ++i) {
        const std::string side = i ? "bip01_r_" : "bip01_l_";
        limbs::Arm& a = out->arm[i];
        a.upper = find(side + "upperarm"), a.fore = find(side + "forearm"), a.hand = find(side + "hand");
        for (int k = 0; k < 15; ++k) a.finger[k] = find(side + "finger" + std::to_string(k / 3) + (k % 3 + palm ? std::to_string(k % 3 + palm) : ""));
        if (whole) out->leg[i] = {find(side + "thigh"), find(side + "calf"), find(side + "foot")};
    }
    out->count = b.count;
    for (int i = 0; i < b.count; ++i) out->order[i] = (*(uint8_t**)(b.skel + 0x80))[i], out->parent[i] = *(uint16_t*)(*(uint8_t**)(b.skel + 0x60) + 0xA0 * i + 0x32);
    if (!whole) return all;
    out->root = find("bip01"), out->head = find("bip01_head");
    for (int i = 0; i < 4; ++i) {
        out->spine[i] = find("bip01_spine" + (i ? std::to_string(i) : ""));
        if (i && out->parent[out->spine[i]] != out->spine[i - 1]) all = false;
    }
    return all;
}
static DirectX::XMMATRIX place_of(const uint8_t* e) {  // of an entity, without its size
    using namespace DirectX;
    XMMATRIX m = XMLoadFloat4x4((const XMFLOAT4X4*)(e + 0xC0));
    for (int i = 0; i < 3; ++i) m.r[i] = XMVector3Normalize(XMVectorSetW(m.r[i], 0));
    m.r[3] = XMVectorSetW(m.r[3], 1);
    return m;
}
// The hands of the gun in hand are another model (56 bones, in the axes of the camera): *(player+0x12A8)+8 -> [0]+8 -> skeleton +0x10. Shooting, reloading
// and the knife the body plays by itself. Not so what these motions show: lighter, map, mask, charger, medkit, night vision, pumping a gun up, the clock.
static bool gun_hands(uint8_t* me, Bones* b) {
    __try {
        uint8_t *own = *(uint8_t**)(me + 0x12A8), *first = own && *(uint16_t*)(own + 0x12) ? **(uint8_t***)(own + 8) : nullptr, *view = first ? *(uint8_t**)(first + 8) : nullptr;
        return view && *(uint8_t**)(view + 0x10) && bones_in(*(uint8_t**)(view + 0x10), b);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
constexpr uint16_t kJustHands = 0xFFFF, kCharger = 0xFFFE, kNoGesture = 0;  // Hands.on, if the hands are not on a thing of the level
static uint16_t plays_gesture(const Bones& b) {
    if (!b.animator || *(uint8_t**)b.animator != (uint8_t*)GetModuleHandleA(nullptr) + 0xE4B420) return kNoGesture;
    const uint8_t *t = *(uint8_t**)(b.motions + 0x9B8), *list = t ? *(uint8_t* const*)(t + 0x28) : nullptr;  // it grows with every new gun
    for (int i = 0; list && i < *(uint16_t*)(b.animator + 0x178); ++i) {  // see plain_motions
        const uint8_t* m = ((uint8_t**)(b.animator + 0xF8))[i];
        const uint16_t number = *(const uint16_t*)(m + 0x10);
        const uint8_t* name = (m[0x67] & 5) == 1 && number < *(const uint16_t*)(t + 0x32) ? *(uint8_t* const*)(list + 16 * number + 8) : nullptr;
        if (!name) continue;
        for (const char* part : {"dynamo", "zazigalka", "lighter", "map_", "gasmask", "med_kit", "night", "_pamp", "_pump", "_time"})
            if (strstr((const char*)name + 0x14, part)) return *part == 'd' ? kCharger : kJustHands;
    }
    return kNoGesture;
}
static uint8_t* camera_on(uint8_t* me) {  // what a script has hung this player's camera on (attach camera), null: nothing
    uint8_t *cams = me ? *(uint8_t**)(me + 0x640) : nullptr, *cam = cams ? *(uint8_t**)(cams + 0x38 + 8 * *(int*)(cams + 0x68)) : nullptr;  // the active one of six
    uint8_t** link = cam ? *(uint8_t***)(cam + 0xF0) : nullptr;
    return link && *link ? *link - 0xA0 : nullptr;
}
static void hands_tell() {  // every frame, game thread
    using namespace DirectX;
    using namespace DirectX::PackedVector;
    static uint64_t next = 0, loose = 0;
    static int off = 0;  // so many times left to say that the hands are off
    static uint8_t* motions = nullptr;
    static int count = 0;
    static limbs::Body body;
    static bool known = false;
    uint8_t *me = *g_mp_flag && (g_client_world || g_partner_here) ? controlled() : nullptr, *e = me ? entity_by_id(*(uint16_t*)(me + 0x1748)) : nullptr, *on = nullptr;
    if (!me || GetTickCount64() < next) return;
    if (uint8_t** ladder = *(uint8_t***)(me + 0x1298); ladder && *ladder) {
        next = GetTickCount64() + 100;
        engine_msg_send(MSG_CLIMB, *ladder - 0xA0 + 0x108, 2);
        return;
    }
    Bones b;
    XMMATRIX world;
    const float* cam = (const float*)((uint8_t*)GetModuleHandleA(nullptr) + 0xFC1170);  // position, ahead, up: 4 floats each
    uint16_t what = kJustHands;
    if (uint8_t* gun = parent_of(me); gun && class_of(gun) == kMountedGun)  // its script hangs another pair on the part that turns
        for (int i = 0; i < *(uint16_t*)(gun + 0x15A); ++i)
            if (uint8_t* x = entity_child(gun, i); x && !is_player(x) && bones_of(x, &b) && bone_by_name(b, "bip01_l_hand") >= 0) e = x;
    const bool scene = e && (*(uint32_t*)(e + 0x10C) & 0x202) == 2 && bones_of(e, &b);
    if (!scene) loose = 0;
    if (scene) {
        world = place_of(e);
        if (on = parent_of(e); on && is_player(on)) on = nullptr;
        // When a scene begins and ends they hang on nothing for 0.1 s and are not where they belong: half of that way showed as a step of 15 cm
        if (on || !loose) loose = GetTickCount64();
        if (!on && GetTickCount64() - loose < 200) return;
        // One scene in ten leads only the camera (the bomb of l14). The player's own body does not turn along, its copy in the other game does: so its axes are not for telling where the hands are
        if (!on) on = camera_on(me);
    } else if (gun_hands(me, &b) && (what = plays_gesture(b)) != kNoGesture) {
        const XMVECTOR ahead = XMVectorSet(cam[4], cam[5], cam[6], 0), up = XMVectorSet(cam[8], cam[9], cam[10], 0);
        world.r[0] = XMVector3Cross(up, ahead), world.r[1] = up, world.r[2] = ahead, world.r[3] = XMVectorSet(cam[0], cam[1], cam[2], 1);
    } else {
        const uint32_t clock = game_clock();
        if (off) --off, next = GetTickCount64() + 30, engine_msg_send(MSG_HANDS, &clock, sizeof(clock));
        return;
    }
    off = 3;  // one can get lost
    next = GetTickCount64() + 30;
    if (b.motions != motions || b.count != count) motions = b.motions, count = b.count, known = bone_numbers(b, false, &body);
    if (!known) return;
    const auto joint = [&](int i) { const float* m = (const float*)(*(uint8_t**)(b.skel + 0x50) + 0x90 * i); return XMVector3Transform(XMVectorSet(m[3], m[7], m[11], 1), world); };
    // The other game puts the body where these hands are. That is right only at their player's eyes
    if (on && XMVectorGetX(XMVector3Length(XMVectorSubtract(joint(body.neck), XMVectorSet(cam[0], cam[1], cam[2], 1)))) > 1.5f) on = nullptr;
    const XMMATRIX to = XMMatrixInverse(nullptr, place_of(on ? on : me));
    const XMVECTOR turn = XMQuaternionMultiply(XMQuaternionRotationMatrix(world), XMQuaternionRotationMatrix(to));
    struct At { XMVECTOR at, turn; };
    const auto bone = [&](int i) -> At {
        const float* m = (const float*)(*(uint8_t**)(b.skel + 0x50) + 0x90 * i);
        XMMATRIX r = XMMatrixIdentity();
        for (int k = 0; k < 3; ++k) r.r[k] = XMVectorSet(m[k], m[4 + k], m[8 + k], 0);
        return {XMVector3Transform(joint(i), to), XMQuaternionMultiply(XMQuaternionRotationMatrix(r), turn)};
    };
    const auto pack = [](int16_t* out, FXMVECTOR q) { XMSHORTN4 v; XMStoreShortN4(&v, q); memcpy(out, &v, 8); };
    const auto mm = [](int16_t* out, FXMVECTOR v) { for (int i = 0; i < 3; ++i) out[i] = (int16_t)lrintf((std::clamp)(XMVectorGetByIndex(v, i), -32.f, 32.f) * 1000); };
    Hands h = {game_clock(), on ? *(uint16_t*)(on + 0x108) : what};
    XMVECTOR neck = bone(body.neck).at;
    if (on) {  // the first-person shoulders are 9 cm ahead of the neck, a body's are beside it: it stands so that the shoulders are where they should be
        const XMVECTOR up = XMVector3Normalize(XMVector3TransformNormal(g_XMIdentityR1, to));
        const XMVECTOR way = XMVectorSubtract(XMVectorScale(XMVectorAdd(bone(body.arm[0].upper).at, bone(body.arm[1].upper).at), 0.5f), neck);
        neck = XMVectorAdd(neck, XMVectorSubtract(way, XMVectorScale(up, XMVectorGetX(XMVector3Dot(way, up)))));
    }
    XMStoreFloat3((XMFLOAT3*)h.neck, neck);
    pack(h.view, turn);
    for (int i = 0; i < 2; ++i) {
        const limbs::Arm& a = body.arm[i];
        const At hand = bone(a.hand), fore = bone(a.fore);
        mm(h.arm[i].hand, XMVectorSubtract(hand.at, neck));
        // The side the elbow is on, from the axis it bends around. Its place does not tell it when the arm is nearly straight, and the other body's shoulders are not
        // quite where these are: the forearm rolled by up to 170 degrees against the hand. So the point is 2 m out
        const XMVECTOR side = XMVector3Normalize(XMVector3Cross(XMVectorSubtract(hand.at, bone(a.upper).at), XMVector3Rotate(g_XMIdentityR1, fore.turn)));
        mm(h.arm[i].elbow, XMVectorSubtract(XMVectorAdd(fore.at, XMVectorScale(side, 2)), neck));
        pack(h.arm[i].turn, hand.turn);
        XMVECTOR before = hand.turn;
        for (int k = 0; k < 15; ++k) {
            const XMVECTOR now = bone(a.finger[k]).turn;
            XMVECTOR q = XMQuaternionMultiply(now, XMQuaternionConjugate(k % 3 ? before : hand.turn));
            if (XMVectorGetW(q) < 0) q = XMVectorNegate(q);
            for (int c = 0; c < 3; ++c) h.arm[i].finger[k][c] = (int8_t)lrintf((std::clamp)(XMVectorGetByIndex(q, c), -1.f, 1.f) * 127);
            before = now;
        }
    }
    engine_msg_send(MSG_HANDS, &h, sizeof(h));
}
struct Held { uint32_t clock; uint16_t on; limbs::Pose pose; };  // a MSG_HANDS, places in the axes of the thing
static Held held_from(const Hands& h) {
    using namespace DirectX;
    using namespace DirectX::PackedVector;
    const auto turn = [](const int16_t* v) { XMFLOAT4 q; XMStoreFloat4(&q, XMQuaternionNormalize(XMLoadShortN4((const XMSHORTN4*)v))); return q; };
    Held r = {h.clock, h.on};
    const bool on = h.on < kCharger;
    const XMFLOAT3 neck = on ? XMFLOAT3{h.neck[0], h.neck[1], h.neck[2]} : XMFLOAT3{};
    const auto at = [&](const int16_t* v) { return XMFLOAT3{neck.x + v[0] / 1000.f, neck.y + v[1] / 1000.f, neck.z + v[2] / 1000.f}; };
    r.pose.place = on, r.pose.neck = neck, r.pose.view = turn(h.view);
    for (int i = 0; i < 2; ++i) {
        limbs::Hold& a = r.pose.arm[i];
        a.hand = at(h.arm[i].hand), a.elbow = at(h.arm[i].elbow), a.turn = turn(h.arm[i].turn), a.neck = !on;
        XMFLOAT3 seen;
        XMStoreFloat3(&seen, XMVector3InverseRotate(XMVectorSet(h.arm[i].hand[0] / 1000.f, h.arm[i].hand[1] / 1000.f, h.arm[i].hand[2] / 1000.f, 0), XMLoadFloat4(&r.pose.view)));
        a.seen = limbs::in_view(seen);
        for (int k = 0; k < 15; ++k) {
            const float x = h.arm[i].finger[k][0] / 127.f, y = h.arm[i].finger[k][1] / 127.f, z = h.arm[i].finger[k][2] / 127.f;
            XMStoreFloat4(&a.finger[k], XMQuaternionNormalize(XMVectorSet(x, y, z, sqrtf((std::max)(0.f, 1 - x * x - y * y - z * z)))));
        }
    }
    return r;
}
static std::mutex g_hands_mtx;  // the bones are worked out on worker threads
struct Shown {                  // the hands of another player's body
    uint8_t *bones = nullptr, *e = nullptr;  // g_hands_mtx, down to the glide
    bool hold = false, climb = false, rest = false, nod = false;
    float down = 0, is = 0;     // how far down its player looks, and how far down the motion has the head
    uint32_t clock = 0;
    limbs::Body body;
    DirectX::XMFLOAT4X4 thing, ladder, stood;  // the axes of what the hands are on, of the ladder, and the body's when it was posed last
    limbs::Pose told, pose;  // in the axes of the thing, and in the body's
    limbs::State state;
    limbs::Glide glide;
    std::atomic<uint8_t*> posed{nullptr};  // the bones once more: the threads that work out poses look here first
    uint8_t* pumps = nullptr;   // its inventory, while it has the charger out
    uint8_t in_hand = 22;       // the state it got meanwhile
    uint64_t hangs = 0, said = 0;  // since when its head hangs, and when the log heard of it
};
static Shown g_shown[kSlots];   // by slot
// RVA 0x25DB20 (inventory of the other player's body, state): the lowest 5 bits are the slot in hand, 22 = none. The other game tells the charger's slot only for
// half a second, then the gun's again, though its player has both hands at the charger: the gun stays on the back until that is away.
typedef uint64_t(__fastcall* in_hand_t)(uint8_t*, uint8_t*);
static in_hand_t g_in_hand_orig = nullptr;
static uint64_t __fastcall in_hand_hook(uint8_t* inv, uint8_t* state) {
    for (Shown& o : g_shown) {
        if (inv != o.pumps) continue;
        o.in_hand = *state;
        uint8_t none = (uint8_t)((*state & ~31) | 22);
        return g_in_hand_orig(inv, &none);
    }
    return g_in_hand_orig(inv, state);
}
// RVA 0x331730 (charger, use, factor, player) takes what the lamp or the goggles use from the battery, in each game for every player. But only a player's own game
// sees them pump: after a quarter of an hour the other one's lamp was dark here, and the sign that asks for pumping came up on our screen.
typedef void(__fastcall* battery_t)(uint8_t*, float, float, uint8_t*);
static battery_t g_battery_orig = nullptr;
static void __fastcall battery_hook(uint8_t* charger, float use, float factor, uint8_t* player) {
    if (!is_player(player) || player == controlled()) g_battery_orig(charger, use, factor, player);
}
// The charger hangs on the other player's body unseen, as all that is in its pockets. While its player pumps, it is in the hand. Not so the filter: the last one is
// gone in the middle of the change, and what hangs on a bone then never leaves the inventory (see mask_leaves). Map and lighter have no model but the first-person one.
static void charger_on(uint8_t* thing, uint16_t bone) {  // 0xFFFF: in the pocket
    // 3 x 4: where the first-person hands have bone_hand_right, seen from their hand
    static const float at[12] = {0.819f, -0.013f, 0.574f, 0.046f, 0.013f, 1, 0.005f, 0.044f, -0.574f, 0.004f, 0.819f, 0.048f};
    if (*(volatile uint16_t*)(thing + 0x120) == bone) return;
    memcpy(thing + 0x160, at, sizeof(at));
    *(volatile uint16_t*)(thing + 0x120) = bone;
    if (bone != 0xFFFF) _InterlockedOr((volatile long*)(thing + 0x10C), 2);
    else _InterlockedAnd((volatile long*)(thing + 0x10C), ~3L);
}
static void show_charger(Shown& o, uint8_t* body, bool on, const limbs::Body& bones) {
    uint8_t *inv = *(uint8_t**)(body + 0xB70), *was = std::exchange(o.pumps, on ? inv : nullptr);
    if (inv && was != o.pumps && (on || was == inv)) {
        uint8_t state = on ? inv[8] : o.in_hand;
        px<void>(inv, 0x2F8, &state);
    }
    for (int i = 0; i < *(uint16_t*)(body + 0x15A); ++i)
        if (uint8_t* thing = entity_child(body, i); thing && class_of(thing) == kChargerClass) charger_on(thing, on ? bones.arm[1].hand : 0xFFFF);
}
// shortcut: a friend saw a head hang on the chest though its player looked ahead, and the reason is not known. This line goes when a log has shown it
static void head_hangs(Shown& o, const Bones& b, const uint8_t* mind) {
    const float down = o.down, is = o.is;
    uint64_t &since = o.hangs, &said = o.said;
    const uint64_t now = GetTickCount64();
    if (is < 0.55f + 0.3f * down) { since = 0; return; }
    if (!since) since = now;
    if (now - since < 1000 || (said && now - said < 60000)) return;
    said = now;
    char t[160];
    snprintf(t, sizeof(t), "engine: partner's head hangs %.0f degrees, its player looks %.0f down: look %02X %02X %02X, inputs", is * 57.3f, down * 57.3f, mind[0x170A], mind[0x170B], mind[0x87A]);
    std::string s = t;
    const uint8_t* in = *(uint8_t**)(*(uint8_t**)(b.animator + 0x30) + 0x100);
    for (int i = 0; i < *(uint16_t*)(b.motions + 0x9B2); ++i, in += 0x20)
        if (in[0x18] == 4 && *(float*)in != 0) snprintf(t, sizeof(t), " %d=%.2f", i, *(float*)in), s += t;
    LOG_WARN(s);
}
static void hands_show(int side) {  // every frame, game thread
    using namespace DirectX;
    struct Told { std::vector<Held> got; uint64_t came = 0; int lead = kNoLead; uint8_t* motions = nullptr; int count = 0; limbs::Body body; bool known = false; };
    static Told all[kSlots];
    auto& [got, came, lead, motions, count, body, known] = all[side];
    Shown& shown = g_shown[side];
    Other& other = g_others[side];
    std::vector<Hands> in;
    { std::lock_guard<std::mutex> lk(g_msg_mtx); in.swap(other.hands); }
    const uint64_t now = GetTickCount64();
    for (const Hands& h : in) {
        const int l = (int)(h.clock - game_clock());
        if (now - came > 1000) got.clear(), lead = kNoLead;
        lead = l > lead || l < lead - 500 ? l : lead + (l - lead) / 8;  // as in rails_update
        came = now;
        if (got.empty() || (int)(h.clock - got.back().clock) > 0) got.push_back(held_from(h));
        if (got.size() > 12) got.erase(got.begin());
    }
    const int at = (int)(game_clock() + lead - 60);  // 60 ms behind, between two messages
    const uint32_t off = other.hands_off;
    const bool climb = now - other.climb_at < 400, hold = !climb && now - came < 300 && !got.empty() && !(off && (int)(off - got.back().clock) > 0 && at - (int)off >= 0);
    uint8_t* e = body_of(side);
    const bool stands = !climb && is_player(e) && *(float*)(e + 0x308) > 0 && !parent_of(e) && g_down.load().who != side;
    // Crouched with nothing in hand: the motions hold a gun that is not there
    const uint8_t *inv = stands && !hold && *(uint32_t*)(e + 0x1348) & 0x10 ? *(uint8_t**)(e + 0xB70) : nullptr, *mind = stands ? *(uint8_t**)(e + 0xA38) : nullptr;
    const bool rest = inv && (inv[8] & 31) == 22 && !shown.pumps, nod = mind && (!mind[0x170B] || rest);  // the motions at ease bend the head by a third of its player's look
    if (const bool pumps = known && hold && got.back().on == kCharger; is_player(e) && (pumps || shown.pumps)) show_charger(shown, e, pumps, body);
    Bones b;
    const bool has = e && bones_of(e, &b) && b.animator && *(uint8_t**)b.animator == (uint8_t*)GetModuleHandleA(nullptr) + 0xE4FF00;
    if (has && (b.motions != motions || b.count != count)) motions = b.motions, count = b.count, known = bone_numbers(b, true, &body);
    if (!has || !known) {
        shown.posed = nullptr;
        return;
    }
    const auto begin = [&](const uint8_t* on) {  // g_hands_mtx is held
        if (shown.bones != b.animator + 0x2880 || !shown.posed) shown.state = {}, shown.glide.count = 0, shown.clock = game_clock();
        shown.bones = b.animator + 0x2880, shown.e = e, shown.body = body;
        shown.hold = hold || rest, shown.climb = climb && on, shown.nod = nod;
        if (hold || rest) shown.rest = rest;  // else it goes on until the hands are off
        if (nod) shown.down = *(float*)(e + 0x650);
        if (on) XMStoreFloat4x4(climb ? &shown.ladder : &shown.thing, place_of(on));
        shown.posed = shown.bones;
    };
    if (uint8_t* ladder = climb ? entity_by_id(other.climb_on) : nullptr) {
        std::lock_guard<std::mutex> lk(g_hands_mtx);
        begin(ladder);
        return;
    }
    if (!hold) {
        std::lock_guard<std::mutex> lk(g_hands_mtx);
        begin(nullptr);
        if (nod && !rest && shown.state.nod >= 1) head_hangs(shown, b, mind);
        return;
    }
    size_t i = 0;
    while (i + 1 < got.size() && (int)(got[i + 1].clock - at) <= 0) ++i;
    limbs::Pose p = got[i].pose;
    if (i + 1 < got.size() && got[i + 1].on == got[i].on && (int)(at - got[i].clock) > 0)
        p = limbs::between(p, got[i + 1].pose, (float)(int)(at - got[i].clock) / (int)(got[i + 1].clock - got[i].clock));
    const uint8_t* on = p.place ? entity_by_id(got[i].on) : nullptr;
    if (p.place && !on) return;
    std::lock_guard<std::mutex> lk(g_hands_mtx);
    begin(on);
    shown.told = p;
}
// RVA 0x7F8EF0 (.., bones in their parents' axes, 0x30 bytes each, u32 how many, ..): the last step of a body's pose (feet on the ground) before the tree is worked out.
typedef uint64_t(__fastcall* pose_end_t)(void*, uint8_t*, uint32_t, uint32_t, void*, void*, void*);
static pose_end_t g_pose_end_orig = nullptr;
static bool stands_now(const uint8_t* e, DirectX::XMFLOAT4X4* at) {  // these bones may belong to a new body already, and the old one's memory be gone
    __try { DirectX::XMStoreFloat4x4(at, place_of(e)); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static uint64_t __fastcall pose_end_hook(void* a, uint8_t* bones, uint32_t each, uint32_t count, void* b, void* c, void* d) {
    using namespace DirectX;
    const uint64_t r = g_pose_end_orig(a, bones, each, count, b, c, d);
    Shown* const o = std::find_if(std::begin(g_shown), std::end(g_shown), [bones](Shown& s) { return s.posed.load(std::memory_order_relaxed) == bones; });
    if (o == std::end(g_shown)) return r;
    std::lock_guard<std::mutex> lk(g_hands_mtx);
    Shown& h = *o;
    XMFLOAT4X4 here;
    if (bones != h.bones || each != sizeof(limbs::Local) || (int)count != h.body.count || !stands_now(h.e, &here)) return r;
    const float dt = (std::clamp)((int)(game_clock() - h.clock), 0, 100) / 1000.f;
    h.clock = game_clock();
    const bool before = h.glide.count && dt < 0.1f;  // it was posed a moment ago, too
    limbs::glide((limbs::Local*)bones, h.body, h.glide, dt);
    // From the body's place of now: the engine has moved it since hands_show(). When a scene put its player behind the door the body was up to 70 cm off for some frames
    const XMMATRIX back = XMMatrixInverse(nullptr, XMLoadFloat4x4(&here));
    if (h.hold && !h.rest) {
        h.pose = limbs::taken(h.told, XMLoadFloat4x4(&h.thing) * back, h.pose);
        if (h.pose.place && before) XMStoreFloat4x4(&h.state.moved, XMLoadFloat4x4(&h.stood) * back);
    }
    h.stood = here;
    h.state.climb = (std::clamp)(h.state.climb + (h.climb ? dt : -dt) * 4, 0.f, 1.f);
    h.state.nod = (std::clamp)(h.state.nod + (h.nod ? dt : -dt) * 3, 0.f, 1.f);
    if (h.state.nod > 0) h.is = limbs::nod((limbs::Local*)bones, h.body, h.state, h.down, dt);
    if (h.rest) h.pose = limbs::rest((limbs::Local*)bones, h.body);
    if (limbs::tick(h.state, h.hold, h.pose, dt)) limbs::apply((limbs::Local*)bones, h.body, h.pose, h.state, dt);
    if (h.state.climb > 0) {  // the rungs are in the ladder's x-y plane; the body is on one side of it
        const XMMATRIX to = XMLoadFloat4x4(&h.ladder) * back;
        XMFLOAT3 at, out;
        XMStoreFloat3(&at, to.r[3]), XMStoreFloat3(&out, XMVectorScale(to.r[2], XMVectorGetX(XMVector3Dot(to.r[2], to.r[3])) < 0 ? -1.f : 1.f));
        limbs::climb((limbs::Local*)bones, h.body, {{at.x, 0, at.z}, atan2f(out.x, out.z), -at.y}, limbs::smooth(h.state.climb));
    }
    return r;
}
// RVA 0x245410 (gun+0x430, out: where the gun is) hangs what a body carries on its loc_wpn_* points. In the motions of a player who stands with a revolver
// in hand that point is 14 cm past the fingers, in those of one who crouches it is in them. The other player's revolver gets the second place in all of them. The threads that work out poses come here too:
// no entity_by_id, the game thread may be changing that table.
typedef void(__fastcall* gun_place_t)(uint8_t*, DirectX::XMFLOAT4X4*);
static gun_place_t g_gun_place_orig = nullptr;
static void __fastcall gun_place_hook(uint8_t* part, DirectX::XMFLOAT4X4* at) {
    using namespace DirectX;
    g_gun_place_orig(part, at);
    uint8_t* gun = part - 0x430;
    if (class_of(gun) != 0xAD2B98 || *(uint16_t*)(gun + 0x120) != 0xFFFF) return;  // a revolver, and not on a bone
    uint8_t* body = parent_of(gun);
    Bones b;
    if (!is_player(body) || body == controlled() || px<int>(body, 0xA70, gun) != 0 || !bones_of(body, &b)) return;  // 0 = in hand
    const int hand = bone_by_name(b, "bip01_r_hand");
    if (hand < 0) return;
    const XMMATRIX to = XMLoadFloat3x4((XMFLOAT3X4*)(*(uint8_t**)(b.skel + 0x50) + 0x90 * hand)) * place_of(body);
    XMStoreFloat3((XMFLOAT3*)at->m[3], XMVector3Transform(XMVectorSet(0.19f, 0.01f, 0.02f, 1), to));
}
// Corpses, dropped guns and other loose things fall by themselves, in each game its own way: they came to rest up to 3 m apart, and
// what the partner pushed stayed where it was for the host. The game in which a thing starts to move sends where its parts
// are, 10 times a second and a few times more when it lies still; the thing follows in the other game. If it moves in both,
// the host's counts. entity+0x318 = shell, parts +0x40 (count u16 +0x4A); part: flags +0x18 (0x40000 = free to move), pose
// +0x60 (12 floats), PhysX actor +0x40 (type u16 +8, 5 = rigid body) with its virtual functions; a pose is a Spot.
// MSG_FALL: {u16 turn, then per thing {u16 id, u8 parts, u8 lies still, parts * {position, 4 * i16 rotation}}}, the position of the
// first part as floats, of the others in mm from it. A gun that a player drops for another lies where that one was, without
// physics; its record has 0 parts and the 12 floats of its matrix (entity+0xC0, 4 rows of 4), and comes from that player's game.
struct Spot { float q[4], p[3]; };
struct Fall { int by = 0; uint16_t turn = 0; bool still = false; uint64_t at = 0; std::vector<Spot> from, to; float laid[4][3]; };  // follows that player's game
struct Seen { uint8_t rest = 0; bool up = false; uint64_t calm = 0; std::vector<float> was; int rounds = -1, carried = -1; bool theirs = false, ours = false; uint64_t left = 0; };  // rest: messages still to send
static uint8_t** fall_parts(uint8_t* e, int* n) {
    uint8_t *exe = (uint8_t*)GetModuleHandleA(nullptr), *shell = *(uint8_t**)(e + 0x318);
    if (!shell || (*(uint8_t**)shell != exe + 0xE4A1B8 && *(uint8_t**)shell != exe + 0xE48F50)) return nullptr;  // things, bodies
    if (*(uint8_t***)(e + 0x118) && **(uint8_t***)(e + 0x118)) return nullptr;  // somebody holds it
    *n = *(uint16_t*)(shell + 0x4A);
    uint8_t** parts = *(uint8_t***)(shell + 0x40);
    for (int i = 0; i < *n; ++i)  // shortcut: chains (another PhysX type) stay each game's own
        if (!*(uint8_t**)(parts[i] + 0x40) || *(uint16_t*)(*(uint8_t**)(parts[i] + 0x40) + 8) != 5) return nullptr;
    return *n > 0 && *n <= 32 ? parts : nullptr;
}
static Spot spot_of(uint8_t* part) {
    Spot s{};
    void* actor = *(void**)(part + 0x40);
    if (void* scene = px<void*>(actor, 0x30)) {
        px(scene, 0x308, (const char*)nullptr, 0u);  // lock for reading
        px<void*>(actor, 0xA0, &s);
        px(scene, 0x310);
    }
    return s;
}
static void put_part(uint8_t* part, const Spot& s) {
    static const float none[3] = {};
    void* actor = *(void**)(part + 0x40);
    void* scene = px<void*>(actor, 0x30);
    if (!scene) return;
    px(scene, 0x318, (const char*)nullptr, 0u);  // lock for writing
    px(actor, 0xA8, &s, true);
    px(actor, 0x130, &none[0], true), px(actor, 0x140, &none[0], true);  // no speed of its own
    px(scene, 0x320);
}
static bool can_fall(uint8_t* e) { return (*(uint8_t***)e)[0xDC0 / 8] == (uint8_t*)GetModuleHandleA(nullptr) + 0x21F140 || is_creature(e); }
static bool is_gun(uint8_t* e) { return (*(uint8_t***)e)[0x1358 / 8] == (uint8_t*)GetModuleHandleA(nullptr) + 0x2AAC80; }  // every kind of gun has it, and nothing else
// How many there are of a thing: rounds in a gun (with the one in the chamber) or a pack, money, medkits, grenades, throwing knives,
// arrows; the air in filters and in a gas mask in steps of 10 s. -1: nothing to count.
static int count_of(uint8_t* e) {
    if (is_gun(e)) return px<int>(e, 0x1358, 1u, 0u);
    switch (class_of(e)) {
        case 0xA66500: return *(uint16_t*)(e + 0x4F4);
        case 0xB09950: return __popcnt(*(uint32_t*)(e + 0x478) & 31);  // a bit for each, as they are drawn
        case 0xADD7C0: case 0xAE0558: case 0xAED058: return *(int*)(e + 0xB2C);
        case 0xA67B78: return *(int*)(e + 0x5BC);
        case 0xAE66E0: return *(int*)(e + 0x74C);
        case 0xB0BFA0: return (int)(*(float*)(e + 0x680) / 10);
        case 0xAFAA90: return (int)(*(float*)(e + 0x44C) / 10);
    }
    return -1;
}
static void count_set(uint8_t* e, int n) {
    switch (class_of(e)) {
        case 0xA66500: *(uint16_t*)(e + 0x4F4) = (uint16_t)n; return;
        case 0xB09950: *(uint32_t*)(e + 0x478) = (1u << (std::min)(n, 5)) - 1; return;
        case 0xADD7C0: case 0xAE0558: case 0xAED058: *(int*)(e + 0xB2C) = n; return;
        case 0xA67B78: *(int*)(e + 0x5BC) = n; return;
        case 0xAE66E0: *(int*)(e + 0x74C) = n; return;
        case 0xB0BFA0: *(float*)(e + 0x680) = n * 10.f; return;
        case 0xAFAA90: *(float*)(e + 0x44C) = n * 10.f; return;
    }
    px(e, 0x1350, n, 1u);
    const int shown = px<int>(e, 0x1358, 0u, 0u);
    px(e, 0x10E0, shown), px(e, 0x10D8, shown);
}
// For a gun of the partner's new body also the slot the old one had it in: bits 10 to 14, +8 = in hand. Only for guns: sticky bombs have slot 9
// and timed grenades 10, and became a second gun 1 and 2 on the host's copy. That found them instead of the gun in hand: the partner's body
// held the revolver like a rifle.
static int count_slot(uint8_t* e) {
    uint8_t* item = item_of(e);
    const int n = count_of(e);
    if (n < 0 || !item || !is_gun(e) || !gun_slot(item[0xAA] & ~8)) return n;
    uint8_t* inv = *(uint8_t**)(item + 0x88);  // none: it waits for the new body, with the 8 in the slot itself
    return (std::min)(n, 0x3FF) | (item[0xAA] | (inv && px<uint8_t*>(inv, 0x68, 0ull, 0ull, 0ull) == item ? 8 : 0)) << 10;
}
static int slot_split(uint8_t* e, int& n) {
    uint8_t* item = item_of(e);
    if (!item || !gun_slot(item[0xAA] & ~8)) return 0;
    const int slot = n >> 10 & 31;
    n &= 0x3FF;
    return is_gun(e) ? slot : 0;  // version 0.5.0 and its saves have a slot in the number of sticky bombs, too
}
// Each game counts for itself. What a player carries is counted by that player's game, a loose thing by the host's: taking the
// rounds out of a gun that lies around (tap of the use key) emptied it for that player only, both could take them. What is left in
// something that a player drops is known to the game of that player. MSG_ROUNDS tells the other game: {u16 id, u16 count}[]. With
// 0x8000 the host tells the partner how much its new body has.
static void count_update(uint16_t id, uint8_t* e, Seen& s, std::unordered_map<uint16_t, uint16_t>& told, bool host, bool carried, std::vector<uint16_t>& out) {
    int n = count_of(e);
    if (n < 0) return;
    auto t = told.find(id);
    uint8_t* by = parent_of(e);
    // A thrown knife is the thing from the pocket itself, with the number that is left there. The host makes the next one for the pocket from it, and then only
    // the thrower's game sets it to 1: whoever took the partner's knife got nothing. Now both set it, and leave it alone until the next one is there.
    if (is_player(by)) s.left = 0;
    else if (class_of(e) == 0xAED058) {
        if (s.ours || (host && s.theirs)) s.left = GetTickCount64(), s.ours = s.theirs = false;
        if (s.left && GetTickCount64() - s.left < 500) return;
        if (s.left) count_set(e, n = 1), told.erase(id), t = told.end(), s.left = 0;
    }
    if (by && is_creature(by)) {
        s.rounds = -1, s.rest = 0, s.up = true, s.ours = by == controlled(), s.theirs = !s.ours && (!host || is_player(by));
        if (t != told.end()) {
            int m = t->second & 0x7FFF;
            const int whose = side_of(by);
            if (t->second & 0x8000) if (const int slot = slot_split(e, m); slot && (!whose || whose == my_side())) g_slots_told[id] = (uint8_t)slot;
            if (m != n && (s.theirs || t->second & 0x8000)) count_set(e, n = m);
            if (!s.theirs || is_player(by)) told.erase(t);  // a dead man's gun that has already fallen over there: needed again when it falls here
        }
        if (s.ours && carried && n != s.carried) out.push_back(id), out.push_back((uint16_t)(s.carried = n));
        return;
    }
    s.carried = -1;
    if (t != told.end()) {
        s.rounds = t->second;
        if (s.theirs || s.rounds < n) count_set(e, n = s.rounds);
        s.theirs = false;
        told.erase(t);
    }
    if (n == s.rounds || s.theirs) return;
    if (host || s.up || s.rounds >= 0) out.push_back(id), out.push_back((uint16_t)n);
    s.rounds = n;
}
static bool dying(uint8_t* e) { return *(float*)(e + 0x308) <= 0 && *(uint32_t*)(e + 0x314) & 2 && !*(void**)(e + 0x318); }
// RVA 0x242860 (creature, hit) picks the death motion from the bone that was hit and the creature's speed. The speed is not the same in both games: a
// soldier fell backwards in one and forwards in the other. So the host names its choice, "" = none, goes limp at once.
static uint64_t(__fastcall* g_die_way_orig)(uint8_t*, uint8_t*) = nullptr;
static uint64_t __fastcall die_way_hook(uint8_t* e, uint8_t* hit) {
    const uint64_t r = g_die_way_orig(e, hit);
    if (!engine_hosting() || !g_partner_here || is_player(e) || *(uint16_t*)(e + 0x70A)) return r;  // or a script holds it, see hold_hook
    const std::string m = std::string((char*)e + 0x108, 2) + (dying(e) ? interned_text(*(uint8_t**)(e + 0x468)) : "");
    engine_msg_send(MSG_DIE, m.data(), m.size());
    return r;
}
static void dies_update() {  // client, every frame, game thread
    struct Die { std::string how; uint64_t until; };
    static std::unordered_map<uint16_t, Die> dies;  // the message can come before the death
    {
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        for (auto& [id, how] : g_dies_in) dies[id] = {how, GetTickCount64() + 1000};
        g_dies_in.clear();
    }
    for (auto it = dies.begin(); it != dies.end();) {
        uint8_t* e = entity_by_id(it->first);
        if (e && is_creature(e) && *(float*)(e + 0x308) > 0 && GetTickCount64() < it->second.until) { ++it; continue; }
        const std::string how = it->second.how;
        it = dies.erase(it);
        if (!e || !is_creature(e) || *(float*)(e + 0x308) > 0 || *(void**)(e + 0x318)) continue;
        const std::string own = dying(e) ? interned_text(*(uint8_t**)(e + 0x468)) : "";
        if (own == how) continue;
        char b[200];
        snprintf(b, sizeof(b), "engine: %X dies like the host's: '%.60s' -> '%.60s'", *(uint16_t*)(e + 0x108), own.c_str(), how.c_str());
        LOG_INFO(b);
        uint8_t* name = pose_text(how);
        auto* hands = (volatile long*)(e + 0x314);
        _InterlockedOr(hands, 2);
        if (!name || !((uint64_t(__fastcall*)(uint8_t*, uint8_t**, uint8_t))((uint8_t*)GetModuleHandleA(nullptr) + 0x2250A0))(e + 0x438, &name, 0))
            _InterlockedAnd(hands, ~2L);
    }
}
// A gun or mask that makes room for another goes where that one was: on the ground, or on the bone of a corpse or locker. A player's own inventory (RVA
// 0x4E9EA0, 0x4F78E0) queues that in its own game only, with 0x6D3F30 (&thing, matrix) and 0x6DDA60 (&thing, &holder, &bone, offset 3 x 4). For the
// other game the partner kept the old mask, on the face. The addresses are those of handles (entity+0xA0).
static uint64_t(__fastcall* g_put_at_orig)(uint8_t***, const float*) = nullptr;
static uint64_t(__fastcall* g_put_on_orig)(uint8_t***, uint8_t***, uint8_t**, const float*) = nullptr;
static void put_tell(uint8_t*** thing, uint8_t*** on, uint8_t* bone, const float* at) {
    uint8_t *e = *thing && **thing ? **thing - 0xA0 : nullptr, *to = on && *on && **on ? **on - 0xA0 : nullptr;
    if (!e || !at || parent_of(e) != controlled() || (on && !to)) return;
    Put p{*(uint16_t*)(e + 0x108), to ? *(uint16_t*)(to + 0x108) : (uint16_t)0xFFFF};
    memcpy(p.at, at, on ? 48 : 64);
    const std::string m = std::string((char*)&p, sizeof(p)) + interned_text(bone);
    engine_msg_send(MSG_PUT, m.data(), m.size());
}
static uint64_t __fastcall put_at_hook(uint8_t*** thing, const float* at) {
    put_tell(thing, nullptr, nullptr, at);
    return g_put_at_orig(thing, at);
}
static uint64_t __fastcall put_on_hook(uint8_t*** thing, uint8_t*** on, uint8_t** bone, const float* at) {
    const uintptr_t from = (uintptr_t)_ReturnAddress() - (uintptr_t)GetModuleHandleA(nullptr);
    if (from > 0x4E9EA0 && from < 0x4F8000) put_tell(thing, on, *bone, at);  // the inventory's; guns, scripts and others use it too
    return g_put_on_orig(thing, on, bone, at);
}
static void puts_update(const std::vector<std::pair<Put, std::string>>& in) {
    for (auto& [p, name] : in) {
        uint8_t *e = entity_by_id(p.what), *to = p.on == 0xFFFF ? nullptr : entity_by_id(p.on), *by = e ? parent_of(e) : nullptr;
        if (!e || !g_put_on_orig || (by && (!is_player(by) || by == controlled())) || (p.on != 0xFFFF && !to) || !*(void**)(e + 0xA0) || (to && !*(void**)(to + 0xA0))) continue;
        char b[160];
        snprintf(b, sizeof(b), "engine: the partner puts %X '%.60s' %s %X '%.40s'", p.what, entity_name(e + 0xA0), to ? "on" : "down", p.on, name.c_str());
        LOG_INFO(b);
        uint8_t* bone = pose_text(name);
        if (to) g_put_on_orig((uint8_t***)(e + 0xA0), (uint8_t***)(to + 0xA0), &bone, p.at);
        else g_put_at_orig((uint8_t***)(e + 0xA0), p.at);
    }
}
static void falls_update() {  // every frame, game thread
    static std::unordered_map<uint16_t, Fall> falls;
    static std::unordered_map<uint16_t, Seen> seen;
    static std::unordered_map<uint16_t, uint16_t> told;  // rounds
    static uint64_t list_at = 0, next = 0, carried_at = 0;
    static uint16_t turn = 0;
    const uint64_t now = GetTickCount64();
    const bool host = engine_hosting();
    const bool both = host ? g_partner_here && partner_entity() : engine_client_in_session();
    std::vector<std::pair<int, std::vector<uint8_t>>> in;
    std::vector<std::pair<Put, std::string>> puts;
    {
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        in.swap(g_falls_in);
        puts.swap(g_puts_in);
        if (both) for (auto& g : g_rounds_in) told[g.first] = g.second;
        if (both || host) g_rounds_in.clear();  // the counts of our new body come with the body, or before it
    }
    if (!both) { seen.clear(), falls.clear(), told.clear(); list_at = 0; return; }
    puts_update(puts);
    std::vector<uint8_t> out;
    auto put = [&](auto v) { out.insert(out.end(), (uint8_t*)&v, (uint8_t*)&v + sizeof(v)); };
    auto send = [&](uint32_t to = kAll) { if (out.size() > 2) engine_msg_send(MSG_FALL, out.data(), out.size(), to), ++turn; out.clear(); put(turn); };
    send();
    for (auto& [by, m] : in) {
        size_t at = 2;
        auto get = [&](auto v) { if (at + sizeof(v) <= m.size()) memcpy(&v, m.data() + at, sizeof(v)); else memset(&v, 0, sizeof(v)); at += sizeof(v); return v; };
        while (at + 4 < m.size()) {
            const size_t begins = at;
            const uint16_t id = get(uint16_t());
            Fall g;
            g.by = by, g.turn = *(uint16_t*)m.data(), g.at = now;
            g.to.resize(get(uint8_t()));
            g.still = get(uint8_t()) != 0;
            if (g.to.empty()) for (auto& row : g.laid) for (float& v : row) v = get(float());
            for (Spot& s : g.to) {
                for (float& v : s.p) v = &s == g.to.data() ? get(float()) : g.to[0].p[&v - s.p] + get(int16_t()) / 1000.f;
                for (float& v : s.q) v = get(int16_t()) / 32767.f;
            }
            auto own = seen.find(id);
            if (host && own != seen.end() && own->second.rest) continue;  // it moves here as well
            auto f = falls.find(id);
            if (f != falls.end() && (f->second.by != g.by || (int16_t)(g.turn - f->second.turn) <= 0)) continue;  // whoever was first counts until it lies still
            falls[id] = std::move(g);
            if (host && g_guests_here > 1 && at <= m.size()) out.insert(out.end(), m.begin() + begins, m.begin() + at);
        }
        send(~(1u << (std::max)(by, 0)));
    }
    for (auto it = falls.begin(); it != falls.end();) {
        Fall& f = it->second;
        uint8_t* e = entity_by_id(it->first);
        int n = 0;
        uint8_t** parts = e && can_fall(e) ? fall_parts(e, &n) : nullptr;
        bool done = now - f.at > 500;  // lost: it falls by itself again
        if (e && is_creature(e) && dying(e))
            _InterlockedAnd((volatile long*)(e + 0x314), ~2L);  // the host's has gone limp: so does ours, with its next step
        if (f.to.empty() && e && can_fall(e) && !*(void**)(e + 0x318) && !parent_of(e)) {
            float m[16];
            memcpy(m, e + 0xC0, sizeof(m));
            for (int i = 0; i < 4; ++i) memcpy(m + i * 4, f.laid[i], 12);
            px(e, 0x190, &m[0], 0);
            done = true;
        }
        if (parts && n == (int)f.to.size()) {
            const bool fresh = f.from.empty();
            bool same = f.still && fresh;  // then don't wake it: many things sleep a little above the ground
            if (fresh) for (int i = 0; i < n; ++i) {
                const Spot x = spot_of(parts[i]), &y = f.to[i];
                same &= fabsf(x.p[0] - y.p[0]) + fabsf(x.p[1] - y.p[1]) + fabsf(x.p[2] - y.p[2]) < 0.01f &&
                        fabsf(x.q[0] * y.q[0] + x.q[1] * y.q[1] + x.q[2] * y.q[2] + x.q[3] * y.q[3]) > 0.9999f;
                f.from.push_back(x);
            }
            if (fresh) f.at = now;
            const float a = (std::min)(1.f, (now - f.at) / 110.f);
            if (!same && !(*(uint32_t*)(parts[0] + 0x18) & 0x40000)) px(*(void**)(e + 0x318), 0x68, false), px(*(void**)(e + 0x318), 0x70);  // still fixed here
            for (int i = 0; i < n && !same; ++i) {
                const Spot &x = f.from[i], &y = f.to[i];
                const float side = x.q[0] * y.q[0] + x.q[1] * y.q[1] + x.q[2] * y.q[2] + x.q[3] * y.q[3] < 0 ? -a : a;
                Spot s;
                float len = 0;
                for (int k = 0; k < 4; ++k) s.q[k] = x.q[k] * (1 - a) + y.q[k] * side, len += s.q[k] * s.q[k];
                for (float& v : s.q) v /= sqrtf(len);
                for (int k = 0; k < 3; ++k) s.p[k] = x.p[k] + (y.p[k] - x.p[k]) * a;
                if (len > 0.01f) put_part(parts[i], s);
            }
            done |= same || (f.still && a == 1);
            Seen& s = seen[it->first];
            s.rest = 0, s.calm = now + 3000, s.was.resize(n * 12);
            for (int i = 0; i < n; ++i) memcpy(&s.was[i * 12], parts[i] + 0x60, 48);
        }
        if (done) it = falls.erase(it); else ++it;
    }
    if (now < next) return;
    next = now + 100;
    if (now >= list_at) {
        const bool all = host && seen.empty();  // a partner who has just come needs what fell before
        list_at = now + 1000;
        std::unordered_map<uint16_t, Seen> list;
        uint8_t* server = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD850);  // shortcut: fixed RVA
        for (int i = 0; server && i < *(uint16_t*)(server + 0x1A); ++i) {
            uint8_t* e = *(uint8_t**)(*(uint8_t**)(server + 0x10) + i * 16 + 8);
            if (!e || !can_fall(e) || is_player(e)) continue;
            Seen& s = list[*(uint16_t*)(e + 0x108)] = std::move(seen[*(uint16_t*)(e + 0x108)]);
            if (all) s.rest = 1;
        }
        seen.swap(list);
    }
    const bool carried = now >= carried_at;  // a machine gun counts fast, and every reliable message costs a world update
    if (carried) carried_at = now + 500;
    std::vector<uint16_t> counts;
    for (size_t i = 0; i < g_kit_counts.size();) {
        const auto [id, told, whose] = g_kit_counts[i];
        uint8_t* e = entity_by_id(id);
        if (!e || !parent_of(e)) { ++i; continue; }  // not there yet
        int n = told;
        if (const int slot = slot_split(e, n)) item_of(e)[0xAA] = slot & ~8;
        if (count_of(e) != n) count_set(e, n);
        counts.push_back(id), counts.push_back(told | 0x8000);
        g_kit_counts.erase(g_kit_counts.begin() + i);
    }
    for (auto& t : seen) {
        uint8_t* e = entity_by_id(t.first);
        int n = 0;
        if (e && !is_creature(e)) count_update(t.first, e, t.second, told, host, carried, counts);
        if (falls.count(t.first)) e = nullptr;
        uint8_t** parts = e ? fall_parts(e, &n) : nullptr;
        Seen& s = t.second;
        if (s.ours && e && !parent_of(e)) {
            s.ours = false;
            if (!parts) s.rest = 5;
        }
        if (s.rest && e && !parts && !parent_of(e) && !*(void**)(e + 0x318) && !is_creature(e)) {
            --s.rest;
            put(t.first), put((uint8_t)0), put((uint8_t)1);
            for (int i = 0; i < 4; ++i) for (int k = 0; k < 3; ++k) put(((float*)(e + 0xC0))[i * 4 + k]);
        }
        if (e && !parts) s.up = true;  // alive, or in somebody's hand
        if (!parts || !(*(uint32_t*)(parts[0] + 0x18) & 0x40000)) continue;
        const bool first = s.was.size() != (size_t)n * 12;
        bool moved = first && s.up;
        s.was.resize(n * 12);
        const float much = now < s.calm ? 0.03f : 0.004f;  // it has just followed: where it settles by itself is no news
        for (int i = 0; i < n && !moved && !first; ++i)
            for (int k = 0; k < 12; ++k) moved |= fabsf(((float*)(parts[i] + 0x60))[k] - s.was[i * 12 + k]) > much;
        if (moved) s.rest = 5;
        if (moved || first) for (int i = 0; i < n; ++i) memcpy(&s.was[i * 12], parts[i] + 0x60, 48);
        if (!s.rest) continue;
        --s.rest;
        put(t.first), put((uint8_t)n), put((uint8_t)!moved);
        const Spot root = spot_of(parts[0]);
        for (int i = 0; i < n; ++i) {
            const Spot at = i ? spot_of(parts[i]) : root;
            for (int k = 0; k < 3; ++k) if (i) put((int16_t)((at.p[k] - root.p[k]) * 1000)); else put(at.p[k]);
            for (float v : at.q) put((int16_t)(v * 32767));
        }
        if (out.size() > 750) send();
    }
    send();
    for (size_t i = 0; i < counts.size(); i += 400) engine_msg_send(MSG_ROUNDS, &counts[i], (std::min)(counts.size() - i, (size_t)400) * 2);
}
static void blends_forward(float s) {
    for (uint8_t* b : g_act_blends) {
        float len = *(float*)(b + 0xC), t = *(float*)(b + 8) + s * *(float*)(b + 0x1C);
        if (len > 0) *(float*)(b + 8) = b[0x67] & 2 ? fmodf(t, len) : (std::min)(t, len);
    }
    g_act_blends.clear();
}

// The host's action meets our copy of the world, which can lack something it takes for granted. Better without the action
// than without the game.
static bool act_call(act_slot_t f, uint8_t* block) {
    __try { f(block, 0, 0, 0); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Game thread: another player's own script does this to entity "on", see act_tell. from: whose game says so.
static void act_told(unsigned code, const ActKey& k, unsigned on, int from) {
    if (code >= kActSeen) { look_told(code, k, on, from); return; }
    if (on == kAsks) {  // the partner burns a web, see asks_host
        uint8_t *b = my_side() || code > 3 ? nullptr : block_by_key(k), *g = b ? *(uint8_t**)(b + 0x10) : nullptr;
        bool ok = asks_host(g);
        std::string what;
        { std::lock_guard<std::mutex> lk(g_act_mtx); what = block_name(b); }
        ok &= what.rfind("actions/", 0) == 0;
        if (ok) {  // what follows from what we have begun already, we did first
            std::lock_guard<std::mutex> lk(g_msg_mtx);
            for (auto& l : g_act_log) ok &= l.body[0] != code || memcmp(l.body + 1, &k, sizeof(k)) != 0 || game_clock() - l.at > 5000;
        }
        LOG_INFO(std::string("act the partner asks for: ") + kActSlotName[code] + act_str(what, k) + (ok ? "" : " (no)"));
        if (!ok) return;
        prey_update(g, from);
        act_call((act_slot_t)(*(void***)b)[kActSlots[code] / 8], b);  // through our hook, so it goes back to the partner as well
        return;
    }
    uint8_t *of = from >= 0 && from != my_side() ? body_of(from) : nullptr, *e = entity_by_id(on), *b = nullptr;
    if (uint8_t* w = my_side() && code >= kActHold ? entity_by_id(k.owner) : nullptr; w && !is_player(w)) of = w;
    std::string name;
    if (of && e && *(uint16_t*)(of + 0x108) == k.owner && is_creature(e)) {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        for (uint8_t* g : g_graphs) if (*(uint8_t**)(g + 0x58) == of && (b = act_find_in(g, k))) break;
        name = block_name(b);
    }
    act_slot_t f = code < 4 || code >= kActHold ? nullptr : (act_slot_t)((uint8_t*)GetModuleHandleA(nullptr) + kActFns[code - 4].rva);
    if (b && code >= kActHold && name.rfind("triggers/npc", 0) == 0) {
        f = (act_slot_t)(*(void***)b)[(code == kActHold ? 0x178 : 0x180) / 8];
        b[0x63] |= 3;  // on and off at once, not with the next frame: the deadly hit may come right behind
    }
    if (b && code < 4) { std::lock_guard<std::mutex> lk(g_act_mtx); if (g_act_orig.count(*(uintptr_t*)b + kActSlots[code])) f = (act_slot_t)(*(void***)b)[kActSlots[code] / 8]; }
    // The host lets a script of the partner's game touch the partner and whom it can reach, nobody else.
    bool ok = b && f && (is_player(e) ? e == of && act_on_life(name) : code >= kActHold || name.rfind("actions/", 0) == 0);
    if (ok && !my_side() && e != of) {
        float d2 = 0;
        for (int i = 0; i < 3; ++i) { float d = *(float*)(e + 0xF0 + 4 * i) - *(float*)(of + 0xF0 + 4 * i); d2 += d * d; }
        ok = d2 < 100;
    }
    if (g_act_logged++ < 20000) LOG_INFO(std::string("act of the other player's own script: ") + kActSlotName[code] + act_str(name, k) + " on " + std::to_string(on) + (ok ? "" : " (not possible)"));
    if (!ok) return;
    if (e != of) g_told_target = (uint16_t)on;
    g_act_from_host = b;
    if (!act_call(f, b)) LOG_ERROR(std::string("act of the other player's own script ") + act_str(name, k) + " failed");
    if (!my_side() && e != of && name == "actions/entity/death protection") {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        std::erase_if(g_guarded, [&](auto& p) { return p.second == on; });
        if (code == 1 || code == 2) g_guarded.push_back({b, (uint16_t)on});
    }
    g_act_from_host = nullptr;
}

// What an action sets off has to wait with it. The animation takes the mask out of Bourbon's hand, and that puts it on his head:
// the other way round it lay on the ground in the partner's game for the rest of the level. What comes later for the same block
// waits too, or it would be switched off before it is on.
static bool anim_follows(uint8_t* a, const ActKey& k, unsigned code, const std::string& args) {
    std::lock_guard<std::mutex> lk(g_act_mtx);
    auto before = [&](const ActKey& from) {
        if (!memcmp(&from, &k, sizeof(k))) return true;
        uint8_t* b = act_find_in(*(uint8_t**)(a + 0x10), from);
        if (!b) return false;
        for (auto& [c, name] : block_outputs(b)) {
            int n;
            uint8_t*** pins = pins_of(c, &n);
            for (int i = 0; i < n; ++i) if (pins[i] && pins[i][0] == a && pin_does(pins[i], code)) return true;
        }
        return false;
    };
    for (AnimAct& w : g_anim_acts) {
        if (w.host_args.empty() || w.k.owner != k.owner) continue;
        if (!before(w.k) && std::none_of(w.then.begin(), w.then.end(), [&](auto& t) { return before(t.k); })) continue;
        w.then.push_back({k, game_clock() - w.at, args});
        return true;
    }
    return false;
}

// The engine keeps a frame's attach and detach requests in two queues, net core +0xE0 and +0x108, and works off the detaches first
// (RVA 0x6A3D90, then 0x6A4920). A joiner gets an attach and the detach that came seconds after it in one frame and was left with a thing
// that hung on (l36: Miller and the car's gun). So a detach drops what waits to attach the same thing.
static void drop_attach(uint8_t* e) {
    uint8_t* net = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD850);
    while (_InterlockedCompareExchange((long*)(net + 0xD8), -1, 0)) YieldProcessor();  // the queue's lock
    for (int i = 0; i < *(uint16_t*)(net + 0xEA); ++i) {  // 0x60 bytes each, +0x38 the thing's handle, the engine skips an entry without one
        uint8_t*& h = *(uint8_t**)(*(uint8_t**)(net + 0xE0) + i * 0x60 + 0x38);
        if (h && *(uint8_t**)h == e + 0xA0) _InterlockedDecrement((long*)(h + 8)), h = nullptr;
    }
    _InterlockedExchange((long*)(net + 0xD8), 0);
}

// Client, game thread: run the host's action on our copy of the block. What the host's own player script does, we do to
// our player, plus to our copy of the host's player if it shows (actions/player/ always means the local player).
static void act_run_local(const std::string& args) {
    unsigned code = 0, v[4] = {}, age = 0, waited = 0, on = 0;
    int from = 0;
    if (sscanf_s(args.c_str(), "%u %x %u %u %x %u %u %x %d", &code, &v[0], &v[1], &v[2], &v[3], &age, &waited, &on, &from) < 5) return;
    const int at = (int)(code >> kActAt) - 1;
    uint8_t* const at_whom = at >= 0 && at < kSlots && at != my_side() ? body_of(at) : nullptr;  // null: our own player
    if ((code &= (1 << kActAt) - 1) >= std::size(kActSlotName)) return;
    ActKey k = {(uint16_t)v[0], (uint16_t)v[1], (uint16_t)v[2], 0, v[3]};
    if (on || code >= kActSeen) { act_told(code, k, on, from); return; }
    if (code >= kActKeys) {
        uint8_t* b = block_by_key(k);
        std::string name;
        { std::lock_guard<std::mutex> lk(g_act_mtx); name = block_name(b); }
        if (b && b[0x60] == (code == kActKeys)) return;  // it is
        LOG_INFO(std::string("act host ") + kActSlotName[code] + act_str(name, k) + (b ? "" : " (no such block here)"));
        g_act_from_host = b;
        if (b) act_call((act_slot_t)(*(void***)b)[(code == kActKeys ? 0x178 : 0x180) / 8], b);
        g_act_from_host = nullptr;
        return;
    }
    if (code >= kActHold || ran_ahead(k, code)) return;
    uint8_t* me = controlled();
    std::string name;
    uint8_t* obj[2] = {};
    bool host_player = me && g_players && g_players->size > 0 && k.owner == *(uint16_t*)((uint8_t*)g_players->array + 0x64);
    ActKey mine = k;
    if (host_player) mine.owner = *(uint16_t*)(me + 0x108);
    {
        std::lock_guard<std::mutex> lk(g_act_mtx);
        auto n = g_block_name.find((uint8_t*)GetModuleHandleA(nullptr) + k.cls);
        if (n != g_block_name.end()) name = n->second;
        bool both = host_player && name.rfind("actions/player/", 0) != 0;
        // breath and mask sounds of the host's player are its own business
        if (host_player && (name.rfind("actions/entity/play[P]/", 0) == 0 || name.rfind("actions/player/gasmask", 0) == 0)) mine.owner = k.owner;
        for (uint8_t* g : g_graphs) {
            if (!obj[0]) obj[0] = act_find_in(g, mine);
            if (!obj[1] && both) obj[1] = act_find_in(g, k);
        }
    }
    if (obj[1] == obj[0]) obj[1] = nullptr;
    if (obj[0] && !host_player && !age && !waited && anim_tied(obj[0], name, code)) {
        bool first = anim_act(k, code, &args);
        LOG_INFO(std::string("act host ") + kActSlotName[code] + act_str(name, k) + (first ? " (waits for the animation)" : " (done by the animation)"));
        return;
    }
    if (obj[0] && !host_player && !age && !waited && anim_follows(obj[0], k, code, args)) {
        LOG_INFO(std::string("act host ") + kActSlotName[code] + act_str(name, k) + " (after one that waits for the animation)");
        return;
    }
    const int slot = code < 4 ? kActSlots[code] : -(int)code;
    bool first = !obj[0] || !(host_player || mine.owner == (me ? *(uint16_t*)(me + 0x108) : 0xFFFF)) || act_first(obj[0], slot);
    static int logged = 0;
    if (logged++ < 20000) LOG_INFO(std::string("act host ") + kActSlotName[code] + act_str(name, mine) + (!obj[0] ? " (no such block here)" : first ? "" : " (repeated, not run)"));
    if (!first) obj[0] = nullptr;
    for (uint8_t* o : obj) {
        if (!o) continue;
        act_slot_t f = code < 4 ? nullptr : (act_slot_t)((uint8_t*)GetModuleHandleA(nullptr) + kActFns[code - 4].rva);  // through our hook
        if (code < 4) { std::lock_guard<std::mutex> lk(g_act_mtx); if (g_act_orig.count(*(uintptr_t*)o + slot) || name == "trade/purge slot") f = (act_slot_t)(*(void***)o)[slot / 8]; }
        if (!f) continue;  // the host has only patched slots to send (and see gift_needs_room), so this is another build
        if (age && (code == 1 || code == 2) && name == kCamTrack && cam_loop(o)) continue;  // told twice, see level_acts
        g_act_from_host = o;
        g_act_age_ms = age;
        if (age && name == "actions/engine/signal[S]") g_signal_only = me;  // the level has heard it before the save
        // An effect that the level hangs on "the player" goes to each game's own, a prop (l19: the child on the back) to the host.
        if (const int id = name == "actions/entity/attach" ? act_target_id(o, 0) : -1; id >= 0)
            if (uint8_t* e = entity_by_id(id); e && class_of(e) == 0xA69168) g_player_is = host_body();
        for (int i = 0, id; name == "actions/entity/detach" && (id = act_target_id(o, i)) >= 0; ++i)
            if (uint8_t* e = entity_by_id(id)) drop_attach(e);
        if (at_whom) g_player_is = at_whom, player_changes(*(uint8_t**)(o + 0x10), false, false);
        if (!act_call(f, o)) LOG_ERROR(std::string("act host ") + kActSlotName[code] + act_str(name, mine) + " failed");
        blends_forward(age / 1000.0f);
        g_act_from_host = nullptr;
        g_act_age_ms = 0;
        g_signal_only = g_player_is = nullptr;
        if (at_whom) player_changes(*(uint8_t**)(o + 0x10), false, false);
    }
}

using cam_update_t = uint64_t(__fastcall*)(uint8_t*);
static cam_update_t g_cam_update_orig = nullptr;  // RVA 0x6C3930(camera manager): every frame, after the player's camera is set
// The player's camera set: *(player+0x640) { +0x38 cameras[6]; +0x68 active index; +0x95 exclusive }. Index 5 = attached to
// an entity's bone by a script (RVA 0x140392FD0).
static int player_cam(bool* exclusive) {
    __try {
        uint8_t* e = controlled();
        uint8_t* c = e ? *(uint8_t**)(e + 0x640) : nullptr;
        if (!c) return -1;
        *exclusive = c[0x95] != 0;
        return *(int*)(c + 0x68);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
// The other player's body stands in the picture while a scene runs, because the scene knows only one Artyom. A scene =
// our camera is not at our own body, or a script has attached it (camera 5). It is hidden too when it stands where our
// camera or our own body is: both players sit on Artyom's chair in l04, and the camera leans half a metre forward.
// Hidden = the engine's question "may this entity be drawn" (RVA 0x6D7F10, asked when an entity's entry in the spatial
// index is refreshed) is answered with no for the body and all it carries. The update list (0x66FC50 on 0xFBDFD0) makes
// the engine ask again.
static std::mutex g_hide_mtx;                               // the refresh may run on worker threads
static std::unordered_map<uint16_t, uint8_t*> g_hidden;     // entity id -> entity
static bool hidden(uint8_t* e) {
    std::lock_guard<std::mutex> lk(g_hide_mtx);
    for (auto& h : g_hidden) if (h.second == e) return true;
    return false;
}
typedef int(__fastcall* drawable_t)(uint8_t*);
static drawable_t g_drawable_orig = nullptr;
static int __fastcall drawable_hook(uint8_t* e) { return hidden(e) ? 0 : g_drawable_orig(e); }
// RVA 0x6D73B0: an entity that is drawn draws what hangs on it with it, without that question (l04: the body on the scene's bench).
typedef uint64_t(__fastcall* draw_child_t)(uint8_t*, void*, void*, void*, void*, uint32_t, uint32_t);
static draw_child_t g_draw_child_orig = nullptr;
static uint64_t __fastcall draw_child_hook(uint8_t* e, void* a, void* b, void* c, void* d, uint32_t x, uint32_t y) {
    return hidden(e) ? 0 : g_draw_child_orig(e, a, b, c, d, x, y);
}
static uint8_t* entity_child(uint8_t* e, int i) {  // handles at +0x150, count u16 +0x15A
    __try {
        uint8_t** h = i < *(uint16_t*)(e + 0x15A) ? (*(uint8_t****)(e + 0x150))[i] : nullptr;
        return h && *h ? *h - 0xA0 : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
static void with_children(uint8_t* e, std::unordered_map<uint16_t, uint8_t*>& out, int depth = 0) {
    out[*(uint16_t*)(e + 0x108)] = e;
    uint8_t* c;
    for (int i = 0; depth < 4 && (c = entity_child(e, i)); ++i) with_children(c, out, depth + 1);
}
static bool head_at(uint8_t* e, float* out) {  // where a person's head is drawn: a scene can have it metres away from the place of the body
    Bones b;
    const int head = bones_of(e, &b) ? bone_by_name(b, "bip01_head") : -1;
    if (head < 0) return false;
    const float *bone = (const float*)(*(uint8_t**)(b.skel + 0x50) + 0x90 * head), in[3] = {bone[3], bone[7], bone[11]};
    from_axes(e, in, out);
    return true;
}
static void partner_hide_update() {
    static uint64_t next = 0;
    if (GetTickCount64() < next) return;
    next = GetTickCount64() + 50;
    const float* cam = (float*)((uint8_t*)GetModuleHandleA(nullptr) + 0xFC1170);
    auto off2 = [&](uint8_t* e, const float* from) { float x = *(float*)(e + 0xF0) - from[0], z = *(float*)(e + 0xF8) - from[2]; return x * x + z * z; };
    uint8_t* me = controlled();
    bool excl;
    bool scene = me && (off2(me, cam) > 0.9f * 0.9f || player_cam(&excl) == 5);
    std::unordered_map<uint16_t, uint8_t*> want;
    for (int i = 0; me && g_players && i < (int)g_players->size; ++i) {
        uint8_t* pl = (uint8_t*)g_players->array + i * 0x70;
        if (i == local_slot() || slot_state(i) != 5) continue;
        uint8_t* e = entity_by_id(*(uint16_t*)(pl + 0x64));
        float head[3];
        if (e && e != me && (scene || off2(e, cam) < 0.4f * 0.4f || off2(e, (float*)(me + 0xF0)) < 0.3f * 0.3f ||
                             (head_at(e, head) && hypotf(hypotf(head[0] - cam[0], head[1] - cam[1]), head[2] - cam[2]) < 0.35f))) with_children(e, want);
    }
    static uint64_t until = 0;  // it stays hidden a moment longer: between two scenes, or while both squeeze past each other, it blinked
    if (!want.empty()) until = GetTickCount64() + 400;
    if (want == g_hidden || (want.empty() && GetTickCount64() < until)) return;
    if (want.empty() != g_hidden.empty()) LOG_INFO(want.empty() ? "other player's body: shown" : scene ? "other player's body: hidden (scene)" : "other player's body: hidden (in our camera)");
    {
        std::lock_guard<std::mutex> lk(g_hide_mtx);
        g_hidden.swap(want);
    }
    auto ask_again = [exe = (uint8_t*)GetModuleHandleA(nullptr)](uint8_t* handle) { ((void(__fastcall*)(void*, void*))(exe + 0x66FC50))(exe + 0xFBDFD0, handle); };
    for (auto* m : { &want, &g_hidden })
        for (auto& h : *m) {
            if (entity_by_id(h.first) != h.second || !*(void**)(h.second + 0xA0)) continue;
            ask_again(h.second + 0xA0);
            if (uint8_t** on = *(uint8_t***)(h.second + 0x118); on && *on && is_player(h.second)) ask_again(*on);
        }
}
// The other players' names above their heads: where that is in our picture. Right after the camera, whose view and projection in one matrix are at RVA 0xFC1230.
static std::atomic<uint64_t> g_name_at[kSlots] = {};  // two floats, see CoopStatus; 0 = nowhere
static void name_update(int side) {
    uint8_t* him = body_of(side);
    float to[2] = {}, p[3];
    if (him && controlled() && !hidden(him) && head_at(him, p)) {
        const float* m = (const float*)((uint8_t*)GetModuleHandleA(nullptr) + 0xFC1230);
        p[1] += 0.3f;
        const auto on = [&](int i) { return p[0] * m[i] + p[1] * m[4 + i] + p[2] * m[8 + i] + m[12 + i]; };
        if (const float w = on(3); w > 0.1f && fabsf(on(0)) < w && fabsf(on(1)) < w) to[0] = 0.5f + on(0) / w / 2, to[1] = 0.5f - on(1) / w / 2;
    }
    uint64_t both;
    memcpy(&both, to, 8);
    g_name_at[side] = both;
}
// The gas mask that the other player wears is an item without a place on the body: nobody saw it. Now it sits on the head (bone 1), with the
// offset that the story gives the masks of its dead. Its cracks the engine shows already (RVA 0x32C520).
static void mask_on_head(uint8_t* mask, bool on) {
    static const float at[12] = {0, 1, 0, 0.09f, 1, 0, 0, 0.001f, 0, 0, -1, 0.122f};  // 3 x 4
    auto* bone = (volatile uint16_t*)(mask + 0x120);
    auto* flags = (volatile long*)(mask + 0x10C);  // 1, 2 = visible
    if ((*bone == 1) == on) return;
    if (on) memcpy(mask + 0x160, at, sizeof(at));
    *bone = on ? 1 : 0xFFFF;
    if (on) _InterlockedOr(flags, 2);
    else _InterlockedAnd(flags, ~3L);
}
// A player's night vision goggles take their key (N) only once they were put on, and the game puts on what is picked up. Those that came with the
// partner's kit (respawn, next level, rejoin) never were, so the key was dead. State byte +0x19: 0xFF not put on, 4 off, 1 on; +0x6C9 = asked for.
static void goggles_ready(uint8_t* me) {
    uint8_t* inv = *(uint8_t**)(me + 0xB70);
    static uint64_t next = 0;
    if (!*g_mp_flag || !*(uint16_t*)(inv + 0x6A0) || GetTickCount64() < next) return;
    const uint8_t* state = inv + 0x100 + (*(uint16_t*)(inv + 0x6A0) - 1) * 0x1E0;
    if (state[0x19] != 0xFF || inv[0x6C9] != 0xFF) return;
    next = GetTickCount64() + 1000;  // refused while the hands are busy
    px(inv, 0x2E0);
}
static void masks_update() {  // every frame, game thread
    uint8_t* me = controlled();
    for (int s = 0; s < kSlots; ++s) {
        uint8_t* body = body_of(s);
        for (int i = 0; body && i < *(uint16_t*)(body + 0x15A); ++i)
            if (uint8_t* m = entity_child(body, i); m && body == me && class_of(m) == 0xB11410) goggles_ready(me);
            else if (m && class_of(m) == 0xAFAA90) {
                mask_on_head(m, body != me && ((uint32_t(__fastcall*)(uint8_t*))(*(void***)(m + 0x430))[0x50 / 8])(m + 0x430));  // is it worn
                // A broken one is thrown away by the hands of its owner, in the owner's game only, and only the host can delete a thing for both.
                static std::pair<uint8_t*, uint64_t> all[kSlots];
                auto& broken = all[s];
                if (body == me || !engine_hosting() || *(float*)(m + 0x308) > 0) continue;
                if (broken.first != m) broken = {m, GetTickCount64() + 3000};
                else if (GetTickCount64() > broken.second) broken.second += 3000, ((void(__fastcall*)(void*))((uint8_t*)GetModuleHandleA(nullptr) + 0x6D3720))(m + 0xA0);
            }
    }
}
// What hangs on a bone leaves a body by another way (vtbl+0xA50 before, +0xA58 after, else +0xA28, +0xA38), and that one does not take it out of the
// inventory. So a player's mask comes off the bone first. The same for a hit: RVA 0x32AFC0 spares it like its player only if it sits on no bone.
typedef uint64_t(__fastcall* mask_leaves_t)(uint8_t*, void***, void*);
template <int Slot, int Orig> static uint64_t __fastcall mask_leaves(uint8_t* m, void*** from, void* flags) {
    if (!*from || !**from || !is_player((uint8_t*)**from - 0xA0)) return ((mask_leaves_t)((uint8_t*)GetModuleHandleA(nullptr) + Orig))(m, from, flags);
    mask_on_head(m, false);
    return ((mask_leaves_t)(*(void***)m)[Slot / 8])(m, from, flags);
}
static uint64_t __fastcall mask_hit(uint8_t* m, void* hit) {
    if (is_player(parent_of(m))) mask_on_head(m, false);
    return ((uint64_t(__fastcall*)(uint8_t*, void*))((uint8_t*)GetModuleHandleA(nullptr) + 0x1C890C))(m, hit);
}
// RVA 0x32B570 (mask, hit on the player who wears it). Chance decides whether a hit cracks the mask too, and each game threw its own dice: a mask had
// other cracks in the other game and broke at another time. Now only the host's count, and the crack goes to both games as every damage does.
static uint64_t(__fastcall* g_mask_struck_orig)(uint8_t*, uint8_t*) = nullptr;
static uint64_t __fastcall mask_struck_hook(uint8_t* m, uint8_t* hit) {
    if (!*((uint8_t*)GetModuleHandleA(nullptr) + 0xFBDF2A)) return g_mask_struck_orig(m, hit);
    if (!engine_hosting()) return 0;
    auto* flags = (uint16_t*)(hit + 0x36);
    const uint16_t was = *flags;
    *flags = (uint16_t)((was | 4) & ~(8 | kHandedOn));  // 8: came as a message, counts here only. 4: goes out whoever did it
    const uint64_t r = g_mask_struck_orig(m, hit);
    *flags = was;
    return r;
}
static bool install_masks(uint8_t* exe) {
    auto slot = [exe](int at, int was, auto fn) { void *a = exe + was, *b = (void*)fn; return code_patch(exe + 0xAFAA90 + at, &a, &b, sizeof(a)); };
    return MH_CreateHook(exe + 0x32B570, (LPVOID)&mask_struck_hook, (LPVOID*)&g_mask_struck_orig) == MH_OK && MH_EnableHook(exe + 0x32B570) == MH_OK &&
           slot(0xA50, 0x748F30, &mask_leaves<0xA28, 0x748F30>) && slot(0xA58, 0x21E900, &mask_leaves<0xA38, 0x21E900>) && slot(0x1B0, 0x1C890C, &mask_hit);
}
// ---- Down instead of dead -------------------------------------------------------------------------------------------------------------------
// The host can choose this in the menu ("revive" in the ini). Whom a hit would kill lies on the ground instead, and another player has half a minute
// to get them up: hold "use" beside them. Nobody there in time, a second one down, or a death that is no hit (gas, water, a scene): back to the checkpoint, as in
// the story. The host decides, as only the server may send a death (RVA 0x6D4F10), and tells the other games (MSG_DOWN). A player's health is their own
// game's business, the copies follow.
// shortcut: one at a time, also with three players; more than one needs a list in MSG_DOWN and on the display.
constexpr int kDownMs = kDownSeconds * 1000, kHelpMs = 4000, kUnhurtMs = 3000;
constexpr float kReach = 2, kReachSeated = 5;  // who sits in a vehicle can't come nearer
static std::atomic<bool> g_revive{false};      // host: chosen in the menu
static std::atomic<bool> g_near_down{false};   // the other player lies within our reach
static std::atomic<bool> g_use_held{false};
static std::atomic<uint64_t> g_up_at{0};       // when somebody got up last
static std::atomic<float> g_down_off{0}, g_down_turn{0};  // the way to them: metres, and how far to the right of where we look (radians)
void engine_set_revive(bool on) { g_revive = on; }
bool engine_revive() { return engine_client_in_session() ? g_down.load().rule != 0 : g_revive.load(); }

static bool we_lie() { return g_down.load().who == my_side(); }
static bool unhurt(uint8_t* e) {  // who is down, or was a moment ago
    const int who = is_player(e) ? side_of(e) : -2;
    static std::atomic<int> last{-1};
    const int down = g_down.load().who;
    if (down >= 0) last = down;
    return who == down || (who == last && GetTickCount64() - g_up_at < kUnhurtMs);
}
static uint8_t camera_held() {  // our player's: 1 = a script has locked it on something (number 5), 2 = it hangs on something
    uint8_t *me = controlled(), *cams = me ? *(uint8_t**)(me + 0x640) : nullptr;
    return cams ? (*(int*)(cams + 0x68) == 5) | (camera_on(me) != nullptr) << 1 : 0;
}
static bool scene_has(int player) {  // host: a script holds that player's camera
    uint8_t cam = player ? 0 : camera_held();
    if (player) { std::lock_guard<std::mutex> lk(g_msg_mtx); cam = g_guests[player].camera; }
    if (cam & 1) return true;
    // A script's "on" counts while the camera really hangs there: the last door of l19 never switches it off, the scene behind the door takes it back. The partner's game needs a moment to say it.
    std::lock_guard<std::mutex> lk(g_act_mtx);
    return std::any_of(g_owned.begin(), g_owned.end(), [&](auto& o) { return o.second.owner == player && (o.second.held & 2) && (cam & 2 || GetTickCount64() - o.second.busy < 1000); });
}
static bool goes_down(uint8_t* e, const uint8_t* hit) {  // host: a hit is about to kill this one. True = it does not
    if (!engine_hosting() || !g_partner_here || !partner_entity() || !is_player(e)) return false;
    const int who = side_of(e);
    Down d = g_down;
    if (body_of(who) != e) return false;
    if (d.who == who) return true;
    if (!g_revive || g_partner_dead) return false;
    // A scene or a creature has hold of them, so they can't lie down. The game leaves a last bit of health (0.01), and that is all a blow takes that a
    // healthy player would live through: a demon lets go for 0.2. A blow of 1 or more is meant to kill.
    if (scene_has(who)) return hit && *(float*)(hit + 0x14) < 1;
    if (d.who >= 0) return false;
    d.who = (int8_t)who, d.left = kDownMs, d.help = 0;
    g_down = d;
    LOG_INFO(std::string("engine: down instead of dead: ") + (who ? "the partner" : "the host"));
    return true;
}
static void down_up(const char* why) {  // host: on their feet again
    Down d = g_down;
    if (!engine_hosting() || d.who < 0) return;
    LOG_INFO(std::string("engine: up again: ") + why);
    if (uint8_t* e = body_of(d.who)) *(float*)(e + 0x308) = (std::max)(*(float*)(e + 0x308), 0.35f), e[0x321] = 2;  // nobody else: with three, one of them can be dead by now
    d.who = -1;
    g_down = d;
    g_up_at = GetTickCount64();
}
// The animation graph (FINDINGS 7.3) puts a player's body into the state "player", and no way leads out of that one: it refuses all others. Stopped (animator
// vtbl+0x90) and started anew it takes any. A script's motion is the state "do_not_disturb", with the motion's number in the input "default". From then on the
// body also takes the "move" and "crouch_move" that RVA 0x27D380 asks for every frame, so nobody else may ask while it lies.
static std::atomic<uint8_t*> g_lies{nullptr};
using graph_ask_t = uint64_t(__fastcall*)(uint8_t*, uint8_t**, uint8_t);  // RVA 0x2250A0 (entity+0x438, state, _): 0 = no way there
static graph_ask_t g_graph_ask_orig = nullptr;
static uint64_t __fastcall graph_ask_hook(uint8_t* graph, uint8_t** state, uint8_t x) {
    return g_lies && graph == g_lies + 0x438 ? 1 : g_graph_ask_orig(graph, state, x);
}
static bool body_plays(uint8_t* e, const char* motion, bool loop, bool anew) {  // null: a player's body as usual
    uint8_t *exe = (uint8_t*)GetModuleHandleA(nullptr), *a = nullptr, *names = nullptr;
    int count = 0, number = -1;
    uint8_t* slot = pose_inputs(e, &a, &names, &count);
    if (!slot) return false;
    if (motion) {
        const uint8_t *motions = *(uint8_t**)(*(uint8_t**)(*(uint8_t**)(*(uint8_t**)(e + 0x100) + 0x100) + 0x40) + 0x18), *t = *(uint8_t**)(motions + 0x9B8);
        for (int i = 0; t && number < 0 && i < *(uint16_t*)(t + 0x32); ++i)
            if (interned_text(*(uint8_t**)(*(uint8_t**)(t + 0x28) + 16 * i + 8)) == motion) number = i;
        if (number < 0) return false;
    }
    if (anew) (*(void(__fastcall***)(uint8_t*))a)[0x90 / 8](a);
    for (int i = 0; motion && i < count; ++i) {
        if (!pose_is(names, i, "default")) continue;
        uint8_t* s = slot + 0x20 * i;
        ((void(__fastcall*)(uint8_t*))(exe + 0x5F300))(s);  // lets go of what was in it
        memset(s, 0, 0x18), *(uint16_t*)s = (uint16_t)number, *(uint16_t*)(s + 2) = loop ? 1 : 2, *(float*)(s + 8) = 1, s[0x18] = 12;
    }
    if (!anew) return true;  // the graph sees the new number by itself
    uint8_t* state = pose_text(motion ? "do_not_disturb" : "player");
    return g_graph_ask_orig(e + 0x438, &state, 1) != 0;
}
static void down_shows(int side) {  // another player's body, every frame: falls, lies and aims, gets up. -1: none is down
    static uint16_t who = 0xFFFF;
    static uint64_t lies_at = 0;
    uint8_t* e = side >= 0 ? body_of(side) : nullptr;
    if (e) {  // not in a seat
        std::lock_guard<std::mutex> lk(g_msg_mtx);
        if (const Other& o = g_others[side]; parent_of(e) || (o.ride.sits && GetTickCount64() - o.ride_ms < 500)) e = nullptr;
    }
    const uint16_t id = e ? *(uint16_t*)(e + 0x108) : 0xFFFF;
    if (who != 0xFFFF && who != id) {
        uint8_t* up = entity_by_id(std::exchange(who, (uint16_t)0xFFFF));
        g_lies = nullptr;
        if (is_player(up)) body_plays(up, nullptr, false, true);
    }
    g_lies = e;
    if (e && who != id) {
        who = id, lies_at = GetTickCount64() + 900;
        if (!body_plays(e, "m_crt_to_wnd_lie_01", false, true)) LOG_INFO("engine: no motion for a downed body");
    } else if (e && lies_at && GetTickCount64() > lies_at) {
        lies_at = 0;
        body_plays(e, "m_wnd_lie_idle_0", true, false);
    }
}
// The play style: "Survival" or "Spartan". The game's own "g_survival_mode" refuses once a level is loaded.
static void play_style(bool survival) {  // game thread
    auto* exe = (uint8_t*)GetModuleHandleA(nullptr);
    exe[0xFD51EC] = survival;
    if (uint8_t* me = controlled()) ((void(__fastcall*)(void*, uint8_t))(exe + 0x1E1480))(me, survival);
}
// The host's difficulty and play style hold for both. The engine tells them to a joiner and later only a changed difficulty, and the partner could
// set another one in their own options.
static void same_rules(const Down& d, bool new_level) {  // client, game thread
    auto* exe = (uint8_t*)GetModuleHandleA(nullptr);
    uint8_t &difficulty = exe[0xFD51EB], survival = exe[0xFD51EC], *level = *(uint8_t**)(exe + 0xFBD820);
    static uint8_t shown = 0;
    if (new_level) shown = difficulty;
    if (!level || !controlled() || !g_rules_told.exchange(false)) return;
    if (difficulty != d.difficulty || survival != d.survival)
        LOG_INFO("engine: the host's difficulty " + std::to_string(d.difficulty) + ", survival " + std::to_string(d.survival) + "; ours was " + std::to_string(difficulty) + ", " +
                 std::to_string(survival));
    g_own_difficulty = difficulty = d.difficulty;
    if (survival != d.survival) play_style(d.survival);
    if (std::exchange(shown, difficulty) == difficulty) return;
    // as the engine does it in the host's game (end of RVA 0x6B7590): who cares about the difficulty hears of it, and the display is made anew
    for (int i = 0; i < *(uint16_t*)(level + 0x1FA); ++i)
        if (void* e = (*(void***)(level + 0x1F0))[i]) (*(void(__fastcall***)(void*))e)[0x170 / 8](e);
    ((void(__fastcall*)(void*))(exe + 0x68C080))(*(void**)(exe + 0xFBD818));
}
static void down_update() {  // every frame, game thread
    static uint32_t clock = 0;
    static uint64_t tell = 0;
    static int8_t was = -1;
    static int level = 0, difficulty = -1;  // of the last frame; -1: not hosting
    const uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    const uint32_t then = std::exchange(clock, game_clock());
    const int dt = (int)(std::min)(clock - then, 100u);  // stands still in a pause; the next level begins anew
    const uint64_t now = GetTickCount64();
    const bool host = engine_hosting();
    uint8_t* me = controlled();
    Down d = g_down;
    const bool new_level = std::exchange(level, g_level_starts.load()) != level, partner = !host && engine_client_in_session();
    if (new_level || (!host && !partner)) d.who = was = -1, g_down = d;
    if (partner) same_rules(d, new_level);
    g_chokes = partner && me && g_no_save_orig && g_no_save_orig(me);
    g_camera = partner ? camera_held() : 0;
    const int before = std::exchange(difficulty, host && !new_level ? exe[0xFD51EB] : -1);
    if (before >= 0 && difficulty >= 0 && before != difficulty) ui_rules_of_save(ui_newest_save().c_str());  // changed in the options: the checkpoint goes on with it
    const bool ours = d.who == my_side();
    float to[3] = {}, off = INFINITY;  // the way to whoever is down, or to the nearest other player
    for (int s = 0; me && s < kSlots; ++s) {
        const uint8_t* e = s == my_side() || (d.who >= 0 && !ours && s != d.who) ? nullptr : body_of(s);
        if (!e || sqrtf(apart2(e, (float*)(me + 0xF0))) >= off) continue;
        for (int i = 0; i < 3; ++i) to[i] = ((float*)(e + 0xF0))[i] - ((float*)(me + 0xF0))[i];
        off = sqrtf(to[0] * to[0] + to[1] * to[1] + to[2] * to[2]);
    }
    const float* look = (float*)((uint8_t*)GetModuleHandleA(nullptr) + 0xFC1180);
    g_down_off = off, g_down_turn = atan2f(look[2] * to[0] - look[0] * to[2], look[0] * to[0] + look[2] * to[2]);
    const bool beside = d.who >= 0 && !ours && off < (parent_of(me) ? kReachSeated : kReach) && *(float*)(me + 0x308) > 0, helps = beside && g_use_held;
    g_near_down = beside;
    if (host) {
        if (d.who >= 0 && d.left) {
            bool others = false, free = false;  // who could help, and is in no scene
            for (int s = 0; s < kSlots; ++s) if (s != d.who && body_of(s)) others = true, free |= !scene_has(s);
            if (helps || now - g_helped_at < 300) d.help = (uint16_t)(d.help + dt);
            else if (!d.help || now - g_helped_at > 1000)  // else a guest's line has a gap: go on where they were
                d.help = 0, d.left = (uint16_t)(std::max)(0, d.left - (others && !free ? 0 : dt));
            g_down = d;
            if (!d.left) LOG_INFO("engine: nobody helped in time");
            if (d.help >= kHelpMs) down_up("helped");
            else if (scene_has(d.who)) down_up("a scene needs them");
            else if (!body_of(d.who)) down_up("gone");
            else if (!others) d.left = 0, g_down = d;  // nobody left to help
            d = g_down;
        }
        d.rule = g_revive, d.difficulty = exe[0xFD51EB], d.survival = exe[0xFD51EC];
        if (now >= tell) tell = now + (d.who >= 0 || now - g_up_at < 1000 ? 100 : 1000), engine_msg_send(MSG_DOWN, &d, sizeof(d));
    } else if (helps && now >= tell) tell = now + 100, engine_msg_send(MSG_DOWN, "", 0);
    if (d.who >= 0) {
        if (ours && me) {
            *(float*)(me + 0x308) = 0.01f;
            if (uint8_t** ladder = *(uint8_t***)(me + 0x1298); ladder && *ladder) (*ladder - 0xA0)[0x25E] = 5;  // lets go of us, as when it is switched off (RVA 0x3638A0)
            if (uint8_t* seat = parent_of(me); was != d.who && seat && class_of(seat) == kMountedGun) use_thing(seat, 2);  // off the gun, as with the use key
        }
        if (uint8_t* e = host ? body_of(d.who) : nullptr) e[0x321] = 0;  // a team that is nobody's enemy
    } else if (was >= 0) {
        g_up_at = now;
        if (was == my_side() && me) *(float*)(me + 0x308) = (std::max)(*(float*)(me + 0x308), 0.35f);
    }
    down_shows(d.who >= 0 && !ours ? d.who : -1);
    was = d.who;
}
// RVA 0x273CA0 and 0x274780 (receiver at player+0xE20, action, key, modifiers, _): a key goes down, and up. Whoever is down can look around and handle the
// gun in their hands, and the menus still open.
using key_t = uint64_t(__fastcall*)(uint8_t*, uint32_t, uint32_t, uint32_t, uint32_t);
static key_t g_key_down_orig = nullptr, g_key_up_orig = nullptr;
static uint64_t __fastcall key_down_hook(uint8_t* r, uint32_t action, uint32_t key, uint32_t mods, uint32_t x) {
    // not: jump, crouch, sprint, lean, use, knife, medkit, map, throw
    const auto may = [&] {
        for (uint32_t a : {0x22, 0x24, 0x26, 0x27, 0x2A, 0x2B, 0x2F, 0x30, 0x35}) if (action == a) return true;  // light, pause, quit, console, mask, goggles, weapons, filter
        return action <= 8 || (action >= 0x18 && action <= 0x1F) || action >= 0x4E;                             // look, weapons with fire, aim and reload, menus
    };
    if (action == 0x23) g_use_held = true;
    if ((we_lie() && !may()) || (action == 0x23 && g_near_down)) return 1;
    return g_key_down_orig(r, action, key, mods, x);
}
static uint64_t __fastcall key_up_hook(uint8_t* r, uint32_t action, uint32_t key, uint32_t mods, uint32_t x) {
    if (action == 0x23) g_use_held = false;
    return g_key_up_orig(r, action, key, mods, x);
}
// RVA 0x276C10 (player, wanted: 1 forward, 2 back, 4 and 8 to the sides, 0x10 crouch ..., what of it goes, _, _)
using walk_t = uint64_t(__fastcall*)(uint8_t*, uint32_t, uint32_t*, float, uint32_t*);
static walk_t g_walk_orig = nullptr;
static uint64_t __fastcall walk_hook(uint8_t* e, uint32_t wanted, uint32_t* goes, float x, uint32_t* y) {
    if (e == controlled() && (we_lie() || (g_near_down && g_use_held))) wanted = 0x10;
    return g_walk_orig(e, wanted, goes, x, y);
}
// RVA 0x6C3200 (camera manager, place, direction, up, _, _): the view of our player, every frame before the camera tracks. Whoever is down sees the world
// from near the ground, the head to one side.
using view_t = uint64_t(__fastcall*)(uint8_t*, float*, float*, float*, void*, void*);
static view_t g_view_orig = nullptr;
static uint64_t __fastcall view_hook(uint8_t* mgr, float* at, float* ahead, float* up, void* x, void* y) {
    static float low = 0;  // 0 to 1
    static uint32_t then = 0;
    const uint32_t clock = game_clock();
    const float dt = (std::min)(clock - then, 100u) / 1000.f;
    then = clock;
    uint8_t* me = controlled();
    low = std::clamp(low + (we_lie() && me && !parent_of(me) ? dt : -dt) * 2, 0.f, 1.f);  // who sits somewhere stays there
    if (low > 0) {
        const float s = low * low * (3 - 2 * low), roll = 0.2f * s;
        at[1] -= 0.75f * s;
        const float right[3] = {up[1] * ahead[2] - up[2] * ahead[1], up[2] * ahead[0] - up[0] * ahead[2], up[0] * ahead[1] - up[1] * ahead[0]};
        for (int i = 0; i < 3; ++i) up[i] = up[i] * cosf(roll) + right[i] * sinf(roll);
    }
    return g_view_orig(mgr, at, ahead, up, x, y);
}
static bool install_down(uint8_t* exe) {
    struct { uintptr_t at; const char* code; size_t n; void* hook; void** orig; } hooks[] = {
        {0x273CA0, "\x48\x89\x5C\x24\x08\x44\x89\x4C\x24\x20\x44\x89\x44\x24\x18", 15, (void*)&key_down_hook, (void**)&g_key_down_orig},
        {0x274780, "\x44\x89\x4C\x24\x20\x44\x89\x44\x24\x18\x89\x54\x24\x10", 14, (void*)&key_up_hook, (void**)&g_key_up_orig},
        {0x276C10, "\x48\x89\x5C\x24\x18\x48\x89\x74\x24\x20\x57\x48\x83\xEC\x30", 15, (void*)&walk_hook, (void**)&g_walk_orig},
        {0x2250A0, "\x48\x89\x5C\x24\x08\x48\x89\x6C\x24\x10\x48\x89\x74\x24\x18\x48\x89\x7C\x24\x20", 20, (void*)&graph_ask_hook, (void**)&g_graph_ask_orig},
        {0x6C3200, "\x48\x89\x5C\x24\x10\x48\x89\x74\x24\x18\x48\x89\x7C\x24\x20\x41\x56", 17, (void*)&view_hook, (void**)&g_view_orig},
    };
    for (auto& h : hooks)
        if (memcmp(exe + h.at, h.code, h.n) != 0 || MH_CreateHook(exe + h.at, h.hook, h.orig) != MH_OK || MH_EnableHook(exe + h.at) != MH_OK) return false;
    return true;
}
static bool g_masks = false;
static uint64_t __fastcall cam_update_hook(uint8_t* mgr) {
    uint64_t r = g_cam_update_orig(mgr);
    partner_hide_update();
    for (int s = 0; s < kSlots; ++s) if (s != my_side()) name_update(s);
    if (g_masks) masks_update();
    down_update();
    for (int s = 1; s < kSlots; ++s) guest_handle_follow(s);
    track_entity();
    motions_update();
    rails_update();
    poses_update();
    hands_tell();
    for (int s = 0; s < kSlots; ++s) if (s != my_side()) hands_show(s);
    dies_update();
    falls_update();
    loot_update();
    stills_update();
    guns_free();
    ghost_update();
    attack_update();
    use_sides_back(false);
    if (engine_hosting()) uses_tell(), trails_update(), end_update(), walls_update(), torches_update();
    if (engine_hosting() && !g_partner_here) g_lead = 0;
    own_wait_run();
    player_triggers_follow();
    tasks_wait();
    station_wait();
    bool excl = false;
    int cam = player_cam(&excl);
    static int last = -2, logged = 0;
    if (cam != last && logged++ < 300) LOG_INFO("camera " + std::to_string(last) + " -> " + std::to_string(cam) + (excl ? " exclusive" : ""));
    last = cam;
    return r;
}

// Camera tracks (FINDINGS 7.4). Manager = *(0xFBD7A8 + 0x10): +0x18 track*[], +0x22 count (u16). Track: +8 definition
// (flags u16 at +8: 0x40 = HUD off, 0x10 = hands off: a scene, not a small effect such as a step), +0x10 name (chars at
// +0x14).
using track_create_t = uint8_t*(__fastcall*)(uint8_t*, void*, uint8_t, float, void*, uint32_t, float);
static track_create_t g_track_create_orig = nullptr;
static const char* track_name(uint8_t* t) {
    __try { uint8_t* n = *(uint8_t**)(t + 0x10); return n ? (const char*)n + 0x14 : "?"; } __except (EXCEPTION_EXECUTE_HANDLER) { return "?"; }
}
static bool track_scene(uint8_t* t) { return *(uint16_t*)(*(uint8_t**)(t + 8) + 8) & 0x50; }
static uint8_t* __fastcall track_create_hook(uint8_t* mgr, void* name, uint8_t single, float x, void* cb, uint32_t flags, float w) {
    void* ret = _ReturnAddress();
    uint8_t* t = g_track_create_orig(mgr, name, single, x, cb, flags, w);
    if (t && g_act_age_ms) {  // we joined in the middle of this scene: go to where the host's track is
        uint8_t* def = *(uint8_t**)(t + 8);
        float from = *(float*)(def + 0x10), len = *(float*)(def + 0x14) - from, age = g_act_age_ms / 1000.0f;
        if (len > 0) from += *(uint16_t*)(def + 8) & 4 ? fmodf(age, len) : (std::min)(age, len);
        // RVA 0x755F20: set time (track, time, time, even if unchanged)
        ((void(__fastcall*)(uint8_t*, float, float, uint8_t))((uint8_t*)GetModuleHandleA(nullptr) + 0x755F20))(t, from, from, 1);
    }
    if (t && track_scene(t)) {
        char b[256];
        snprintf(b, sizeof(b), "track create '%s' t=%p def flags=%X single=%u at %.2f of %.2f s flags=%X w=%.2f from %llX", track_name(t), t,
                 *(uint16_t*)(*(uint8_t**)(t + 8) + 8), single, *(float*)(t + 0xC0), *(float*)(*(uint8_t**)(t + 8) + 0x14), flags, w,
                 (uint8_t*)ret - (uint8_t*)GetModuleHandleA(nullptr));
        LOG_INFO(b);
    }
    return t;
}
static void tracks_dump(bool raw) {
    uint8_t* pm = *(uint8_t**)((uint8_t*)GetModuleHandleA(nullptr) + 0xFBD7A8);
    uint8_t* mgr = pm ? *(uint8_t**)(pm + 0x10) : nullptr;
    for (int i = 0; mgr && i < *(uint16_t*)(mgr + 0x22); ++i) {
        uint8_t* t = (*(uint8_t***)(mgr + 0x18))[i];
        char b[200];
        snprintf(b, sizeof(b), "track %d '%s' at %.2f def flags=%X bits=%X", i, track_name(t), *(float*)(t + 0xC0), *(uint16_t*)(*(uint8_t**)(t + 8) + 8), *(uint32_t*)(t + 0x18));
        LOG_INFO(b);
        if (!raw || !track_scene(t)) continue;
        std::string l;
        for (int o = 0; o < 0x158; o += 4) {
            snprintf(b, sizeof(b), "%s+%03X %08X %.4g", o % 32 ? " | " : "\n    ", o, *(uint32_t*)(t + o), *(float*)(t + o));
            l += b;
        }
        LOG_INFO("track raw" + l);
    }
}

// RVA 0x79C810 (move*, collision flags*, capsule): only with the MP flag on, the engine sweeps our own capsule against every
// other body and shortens the move, to nothing once we stand inside one. Both players leave a shared seat (the bar in
// l04_riga) on the same spot, and the client could not take a step. Single player never runs it: the filter of the
// capsules decides there (player vtbl+0x600), and that one lets players of one team pass through each other.
static void __fastcall mp_block_hook(void*, void*, void*) {}

// RVA 0x2496A0 (view, int) creates a weapon's HUD view if it has none. The create call (vtbl+0xA0) can fail while the view
// of the old body still exists, and the next call uses the result unchecked (client crash at RVA 0x249390 right after
// a respawn). Without a view the engine tries again at the next use (RVA 0x24BD50).
using make_view_t = void(__fastcall*)(void**, uint32_t);
static make_view_t g_make_view_orig = nullptr;
static void __fastcall make_view_hook(void** view, uint32_t a) {
    __try { g_make_view_orig(view, a); }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION && !view[1] ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {}
}

// RVA 0x6748E0 loads a save into the level that is there. For a joining client that is the host's world, on the loader thread
// right after its map. A "disconnect" that was queued while the map loaded runs in between and takes the level (RVA 0xFBD820)
// away: crash at RVA 0x674ECA. Without a level say "failed" (RVA 0xFE4960 = 0) and the engine ends the load by itself.
using load_save_t = uint64_t(__fastcall*)(void*, void*, void*, uint32_t);
static load_save_t g_load_save_orig = nullptr;
static uint64_t __fastcall load_save_hook(void* engine, void* name, void* stream, uint32_t flags) {
    auto* exe = (uint8_t*)GetModuleHandleA(nullptr);
    if (*(void**)(exe + 0xFBD820)) {
        const uint64_t r = g_load_save_orig(engine, name, stream, flags);
        kit_arrives();  // after the load: it starts the world anew ("creating main scene")
        loot_begin(std::move(g_loot_next)), g_loot_next.clear();
        g_guns_anew = !g_client_world;
        return r;
    }
    LOG_INFO("engine: save not loaded, its level is gone");
    *(uint32_t*)(exe + 0xFE4960) = 0;
    return 0;
}

// On a train, a lift or a vehicle each game tells its own player's place in that thing's axes. The engine shows the other player
// 50 ms late, lets the copy catch up at 10 per second (RVA 0x1F61F0) and moves its legs by its way through the world (RVA
// 0x2406A0): on a trolley at 5 m/s the copy ran on the spot, a metre behind.
static void ride_tell() {
    static uint64_t next = 0;
    static Ride last = {0xFFFF};
    uint8_t *me = controlled(), *on = me ? platform_of(me) : nullptr;
    if (me && !on) on = parent_of(me);
    Ride r = {on ? *(uint16_t*)(on + 0x108) : (uint16_t)0xFFFF, me && parent_of(me)};
    if (on) to_axes(on, (float*)(me + 0xF0), r.at);
    if (on && class_of(on) == kMountedGun) memcpy(r.at + 3, on + 0x6C8, 8);
    bool same = r.on == last.on && r.sits == last.sits;
    for (int i = 0; i < 5; ++i) same = same && fabsf(r.at[i] - last.at[i]) < (i < 3 ? 0.002f : 0.05f);
    const uint64_t now = GetTickCount64();
    if (now < next || (same && (!on || now < next + 170))) return;
    last = r, next = now + 33;
    engine_msg_send(MSG_RIDE, &r, sizeof(r));
}
struct Rider {
    uint8_t *e = nullptr, *on = nullptr;  // another player's copy and what it rides without hanging on it
    float at[5] = {};                     // its place there: follows the messages within about 50 ms
    uint64_t jumped = 0;                  // when a scene put its player elsewhere
    uint8_t* before = nullptr;
    float first[12] = {};                 // the vehicle's axes when the ride began: measured in them, nobody walks on a lift because it turns
};
static Rider g_riders[kSlots];            // by slot
static void forget_steps(uint8_t* e) {                  // its last 8 places, which its legs go by
    if (uint8_t* last = *(uint8_t**)(e + 0x4F0)) *(uint16_t*)(last + 0x40) = *(uint16_t*)(last + 0x64) = *(uint16_t*)(last + 0x88) = 0;
}
using place_t = uint64_t(__fastcall*)(uint8_t*, float, float*, float*, float*, uint32_t*);
static place_t g_place_orig = nullptr;
static uint64_t __fastcall place_hook(uint8_t* e, float dt, float* matrix, float* ahead, float* at, uint32_t* flag) {
    uint8_t* states = *(uint8_t**)(e + 0x1C0);  // what came from the network; slot 0 answers for a time and keeps the answer
    int side = 0;
    while (side < kSlots && (side == my_side() || body_of(side) != e)) ++side;
    if (side == kSlots) return g_place_orig(e, dt, matrix, ahead, at, flag);
    Rider& rider = g_riders[side];
    const bool again = e == rider.e;
    rider.e = nullptr;  // until asked anew: what it rode can be gone
    if (states) {
        Ride r;
        uint64_t came;
        { std::lock_guard<std::mutex> lk(g_msg_mtx); r = g_others[side].ride, came = g_others[side].ride_ms; }
        uint8_t* on = GetTickCount64() - came < 500 && !parent_of(e) ? entity_by_id(r.on) : nullptr;
        using state_at_t = uint32_t(__fastcall*)(uint8_t*, float*, float*, uint32_t, uint32_t*, uint32_t);
        const bool known = (**(state_at_t**)states)(states, ahead, at, 0x30, flag, 0) != 0;
        const auto put = [&](const float* to) { for (float* place : {matrix + 12, (float*)(states + 0x2A0), (float*)(states + 0x2E0)}) memcpy(place, to, 12); };
        if (on && known) {
            float to[3], d2 = 0;
            for (int i = 0; i < 5; ++i) rider.at[i] = on == rider.on && again ? rider.at[i] + (r.at[i] - rider.at[i]) * (1 - expf(dt * -20)) : r.at[i];
            from_axes(on, rider.at, to);
            if (class_of(on) == kMountedGun && !on[0x840]) memcpy(on + 0x6C8, rider.at + 3, 8);  // only its gunner's game turns it (RVA 0x35EF10); +0x840: we sit there too
            for (int i = 0; i < 3; ++i) d2 += (to[i] - at[i]) * (to[i] - at[i]);
            if (!(d2 <= 36)) on = nullptr;  // that thing is elsewhere in our game, or the message holds no numbers
            else put(to);
        } else on = nullptr;
        // Brought to the other one, or moved by the story: that is no walk. The copy slid there, 10 m a picture, and set off every zone on the way, deadly ones too.
        const float* newest = *(uint16_t*)(states + 0x29A) ? *(float**)(states + 0x290) : nullptr;
        const auto far_from = [newest](const float* p) { float d2 = 0; for (int i = 0; i < 3; ++i) d2 += (newest[i] - p[i]) * (newest[i] - p[i]); return d2 > 25; };
        if (known && !on && newest && (far_from(at) || far_from(matrix + 12))) put(newest), forget_steps(e);
        // A scene puts its player at the door at once, and the hands that hold its body where the eyes are (hands_show) are told up to 50 ms later: the body slid there and came back. So it waits for them
        const uint64_t now = GetTickCount64();
        if (!on && newest && *(uint16_t*)(states + 0x29A) > 1 && now - rider.jumped > 500 && is_put(newest[0] - newest[16], newest[2] - newest[18], *(uint32_t*)(newest + 12) - *(uint32_t*)(newest + 28))) rider.jumped = now;
        if (now - rider.jumped < 100) dt = 0;  // it eases by dt
        rider.on = on, rider.e = e;
    }
    return g_place_orig(e, dt, matrix, ahead, at, flag);
}
using speed_t = uint64_t(__fastcall*)(uint8_t*, float*, float*, float*, float*);
static speed_t g_speed_orig = nullptr;
static uint64_t __fastcall speed_hook(uint8_t* e, float* matrix, float* speed, float* way, float* turn) {  // right after place_hook
    const auto rider = std::find_if(std::begin(g_riders), std::end(g_riders), [e](Rider& r) { return r.e == e; });
    if (rider == std::end(g_riders)) return g_speed_orig(e, matrix, speed, way, turn);
    const auto pace = [&](float* m) {
        const uint64_t known = g_speed_orig(e, m, speed, way, turn);
        g_copy_speed[rider - g_riders] = known ? *speed : 0;
        return known;
    };
    uint8_t *hangs = parent_of(e), *on = hangs ? hangs : rider->on;
    if (on != rider->before) {
        forget_steps(e);
        if (on) memcpy(rider->first, on + 0xC0, sizeof(rider->first));
    }
    rider->before = on;
    const float* first = rider->first;
    if (!on) return pace(matrix);
    alignas(16) float m[16];
    memcpy(m, matrix, sizeof(m));
    const float* now = (float*)(on + 0xC0);
    for (int r = 0; r < 4; ++r) {  // right, up, forward, place
        float own[3];
        for (int i = 0; i < 3; ++i)
            own[i] = r == 3 ? hangs ? 0 : rider->at[i]  // who hangs on something does not walk
                            : matrix[4 * r] * now[4 * i] + matrix[4 * r + 1] * now[4 * i + 1] + matrix[4 * r + 2] * now[4 * i + 2];
        for (int i = 0; i < 3; ++i) m[4 * r + i] = own[0] * first[i] + own[1] * first[4 + i] + own[2] * first[8 + i];
    }
    return pace(m);
}

static place_t g_place_creature_orig = nullptr;
struct Placed { uint32_t at, jumped; };  // when a copy last went by the network, and when it last jumped (game clock)
// A person whom a script puts elsewhere, or who comes out of hiding there, has not walked: the copy slid there within 0.2 s, up to 13 m and in plain view.
// from: where it was. True: this is such a jump, and what it was told before is forgotten.
static bool is_jump(uint8_t* e, const float* from, const Placed* was) {
    uint8_t* states = *(uint8_t**)(e + 0x1C0);
    const int n = states ? *(uint16_t*)(states + 0x29A) : 0;
    uint8_t* s = n ? *(uint8_t**)(states + 0x290) : nullptr;  // newest first, 0x40 bytes each: 0x30 of state (place, angle at +0x10), then its time
    const uint32_t now = game_clock();
    if (!s || (int)(now - *(uint32_t*)(s + 0x30)) > 500) return false;
    const auto way = [s](const void* p) {
        const float *a = (float*)s, *b = (const float*)p;
        return sqrtf((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
    };
    bool jump = (!was || now - was->at > 500) && way(from) > 1;
    jump |= n > 1 && is_cut(way(s + 0x40), *(float*)(s + 0x10) - *(float*)(s + 0x50), *(uint32_t*)(s + 0x30) - *(uint32_t*)(s + 0x70), was && now - was->jumped < 200);
    if (jump) for (uint8_t* old : {states + 0x2A0, states + 0x2E0}) memcpy(old, s, 0x30);
    for (int i = 1; jump && i < n; ++i) memcpy(s + 0x40 * i, s, 0x30);
    return jump;
}
// A creature that dies on its feet plays a death motion (bit 2 of entity+0x314) and goes limp 0.5 to 2 s later. The motion carries it along, up to
// 3 m, but only in the host's game: on a client nothing moves a body that is in the hands of its own motion (RVA 0x19DEDC). It died on the spot
// and jumped when it went limp. With another bit there (8 is free) the engine sees a dying body that the network moves. See also falls_update.
static uint64_t __fastcall place_creature_hook(uint8_t* e, float dt, float* matrix, float* ahead, float* at, uint32_t* flag) {
    if (local_slot() <= 0) return g_place_creature_orig(e, dt, matrix, ahead, at, flag);
    const bool dies = dying(e);
    auto* hands = (volatile long*)(e + 0x314);
    if (dies) _InterlockedOr(hands, 8), _InterlockedAnd(hands, ~2L);
    const float from[3] = {matrix[12], matrix[13], matrix[14]};
    const uint64_t r = g_place_creature_orig(e, dt, matrix, ahead, at, flag);
    if (r) {
        static std::unordered_map<uint8_t*, Placed> placed;
        static std::mutex mtx;
        const uint32_t now = game_clock();
        Placed p{now, now - 1000};
        bool known;
        { std::lock_guard<std::mutex> lk(mtx); const auto was = placed.find(e); if ((known = was != placed.end())) p = was->second; }
        if (!(*hands & 2) && is_jump(e, from, known ? &p : nullptr)) {
            if (now - p.jumped >= 200) p.jumped = now;  // counted from the first one, or somebody who runs on would jump again and again
            g_place_creature_orig(e, 0.1f, matrix, ahead, at, flag);  // 0.1 s: it eases no more
        }
        p.at = now;
        std::lock_guard<std::mutex> lk(mtx);
        if (placed.size() > 4000) placed.clear();
        placed[e] = p;
    }
    if (dies) _InterlockedOr(hands, 2), _InterlockedAnd(hands, ~8L);
    return r;
}

static void install_netframe_counter() {
    auto* exe = (uint8_t*)GetModuleHandleA(nullptr);
    if (!install_slot_choice(exe)) LOG_ERROR("engine: slot choice: bytes differ, who comes back can get another player's things");
    if (memcmp(exe + 0x1F61F0, "\x48\x89\x5C\x24\x18\x55\x56\x41\x54\x41\x56\x41\x57\x48\x81\xEC\xA0", 17) != 0 ||
        memcmp(exe + 0x2406A0, "\x48\x8B\xC4\x48\x89\x58\x18\x55\x56\x41\x56\x48\x83\xEC\x70", 15) != 0 ||
        MH_CreateHook(exe + 0x1F61F0, (LPVOID)&place_hook, (LPVOID*)&g_place_orig) != MH_OK || MH_EnableHook(exe + 0x1F61F0) != MH_OK ||
        MH_CreateHook(exe + 0x2406A0, (LPVOID)&speed_hook, (LPVOID*)&g_speed_orig) != MH_OK || MH_EnableHook(exe + 0x2406A0) != MH_OK)
        LOG_ERROR("engine: rider hook failed: the other player hangs behind on trains");
    if (memcmp(exe + 0x7F8EF0, "\x48\x8B\xC4\x44\x89\x48\x20\x44\x89\x40\x18\x48\x89\x50\x10\x48\x89\x48\x08\x55\x53\x57", 22) != 0 ||
        MH_CreateHook(exe + 0x7F8EF0, (LPVOID)&pose_end_hook, (LPVOID*)&g_pose_end_orig) != MH_OK || MH_EnableHook(exe + 0x7F8EF0) != MH_OK)
        LOG_ERROR("engine: pose hook failed: the other player's hands stay down at wheels and switches");
    if (memcmp(exe + 0x245410, "\x48\x89\x5C\x24\x10\x48\x89\x74\x24\x18\x57\x48\x83\xEC\x40", 15) != 0 ||
        MH_CreateHook(exe + 0x245410, (LPVOID)&gun_place_hook, (LPVOID*)&g_gun_place_orig) != MH_OK || MH_EnableHook(exe + 0x245410) != MH_OK)
        LOG_ERROR("engine: gun place hook failed: the other player's revolver floats beside the hand");
    if (memcmp(exe + 0x25DB20, "\x48\x89\x5C\x24\x10\x48\x89\x6C\x24\x18\x48\x89\x7C\x24\x20\x41\x56\x48\x83\xEC\x30", 21) != 0 ||
        MH_CreateHook(exe + 0x25DB20, (LPVOID)&in_hand_hook, (LPVOID*)&g_in_hand_orig) != MH_OK || MH_EnableHook(exe + 0x25DB20) != MH_OK)
        LOG_ERROR("engine: slot hook failed: the other player keeps the gun in hand at the charger");
    if (memcmp(exe + 0x331730, "\x4D\x85\xC9\x0F\x84\xD9\x00\x00\x00\x48\x8B\xC4\x48\x89\x58\x08\x57", 17) != 0 ||
        MH_CreateHook(exe + 0x331730, (LPVOID)&battery_hook, (LPVOID*)&g_battery_orig) != MH_OK || MH_EnableHook(exe + 0x331730) != MH_OK)
        LOG_ERROR("engine: battery hook failed: the other player's lamp gets dark");
    if (memcmp(exe + 0x19DEDC, "\x48\x8B\xC4\x48\x89\x58\x10\x48\x89\x70\x18\x48\x89\x78\x20\x55", 16) != 0 ||
        MH_CreateHook(exe + 0x19DEDC, (LPVOID)&place_creature_hook, (LPVOID*)&g_place_creature_orig) != MH_OK || MH_EnableHook(exe + 0x19DEDC) != MH_OK)
        LOG_ERROR("engine: dying hook failed: creatures die on the spot on the client and jump when they fall");
    if (memcmp(exe + 0x242860, "\x4C\x8B\xDC\x57\x41\x56\x48\x81\xEC\x98\x00\x00\x00\x48\x8B", 15) != 0 ||
        MH_CreateHook(exe + 0x242860, (LPVOID)&die_way_hook, (LPVOID*)&g_die_way_orig) != MH_OK || MH_EnableHook(exe + 0x242860) != MH_OK)
        LOG_ERROR("engine: death hook failed: creatures can fall another way on the client");
    if (memcmp(exe + 0x6A7D70, "\x48\x8B\xC4\x4C\x89\x48\x20\x4C\x89\x40\x18\x48\x89\x50\x10", 15) != 0 ||
        MH_CreateHook(exe + 0x6A7D70, (LPVOID)&spawn_copies_hook, (LPVOID*)&g_spawn_copies_orig) != MH_OK || MH_EnableHook(exe + 0x6A7D70) != MH_OK)
        LOG_ERROR("engine: spawn copy hook failed: a new body can lack parts");
    if (memcmp(exe + 0x6748E0, "\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x48\x89\x7C\x24\x20\x55", 16) != 0 ||
        MH_CreateHook(exe + 0x6748E0, (LPVOID)&load_save_hook, (LPVOID*)&g_load_save_orig) != MH_OK || MH_EnableHook(exe + 0x6748E0) != MH_OK)
        LOG_ERROR("engine: save load hook failed: leaving while a level loads can crash");
    if (memcmp(exe + 0x5EAD0, "\x48\x89\x5C\x24\x10\x48\x89\x6C\x24\x18\x56\x57\x41\x56\x48\x83\xEC\x20", 18) != 0 ||
        MH_CreateHook(exe + 0x5EAD0, (LPVOID)&variant_hook, (LPVOID*)&g_variant_orig) != MH_OK || MH_EnableHook(exe + 0x5EAD0) != MH_OK ||
        memcmp(exe + 0x7D9BA0, "\x48\x8B\xC4\x4C\x89\x48\x20\x4C\x89\x40\x18\x48\x89\x50\x10\x55\x53\x57", 18) != 0 ||
        MH_CreateHook(exe + 0x7D9BA0, (LPVOID)&dice_hook, (LPVOID*)&g_dice_orig) != MH_OK || MH_EnableHook(exe + 0x7D9BA0) != MH_OK)
        LOG_ERROR("engine: motion variant hook failed: each game picks its own");
    static const char kPick[] = "\x48\x89\x5C\x24\x10\x48\x89\x6C\x24\x18\x48\x89\x74\x24\x20\x57\x41\x56";
    if (memcmp(exe + 0x74A990, "\x48\x8B\xC4\x4C\x89\x48\x20\x4C\x89\x40\x18\x55\x48\x8D\x68\xB8", 16) != 0 || memcmp(exe + 0x8BABF0, kPick, 18) != 0 ||
        memcmp(exe + 0x8BAA00, kPick, 18) != 0 || MH_CreateHook(exe + 0x74A990, (LPVOID)&plays_hook, (LPVOID*)&g_plays_orig) != MH_OK || MH_EnableHook(exe + 0x74A990) != MH_OK ||
        memcmp(exe + 0x75F610, "\x48\x8B\xC4\x48\x89\x58\x08\x4C\x89\x48\x20\x4C\x89\x40\x18\x55\x56\x57", 18) != 0 || MH_CreateHook(exe + 0x75F610, (LPVOID)&says_hook, (LPVOID*)&g_says_orig) != MH_OK || MH_EnableHook(exe + 0x75F610) != MH_OK ||
        MH_CreateHook(exe + 0x8BABF0, (LPVOID)&recording_hook<0>, (LPVOID*)&g_recording_orig[0]) != MH_OK || MH_EnableHook(exe + 0x8BABF0) != MH_OK ||
        MH_CreateHook(exe + 0x8BAA00, (LPVOID)&recording_hook<1>, (LPVOID*)&g_recording_orig[1]) != MH_OK || MH_EnableHook(exe + 0x8BAA00) != MH_OK)
        LOG_ERROR("engine: sound variant hook failed: each game picks its own");
    if (memcmp(exe + 0x7C2590, "\x48\x89\x5C\x24\x10\x48\x89\x74\x24\x18\x57\x48\x83\xEC\x20\x80\x3D", 17) != 0 ||
        MH_CreateHook(exe + 0x7C2590, (LPVOID)&anim_tick_hook, (LPVOID*)&g_anim_tick_orig) != MH_OK || MH_EnableHook(exe + 0x7C2590) != MH_OK)
        LOG_ERROR("engine: animator hook failed: enemies stand upright behind their cover on the client");
    if (memcmp(exe + 0x79C810, "\x48\x8B\xC4\x55\x53\x41\x56\x41\x57", 9) != 0 ||
        MH_CreateHook(exe + 0x79C810, (LPVOID)&mp_block_hook, nullptr) != MH_OK || MH_EnableHook(exe + 0x79C810) != MH_OK)
        LOG_ERROR("engine: player collision hook failed: players can block each other");
    if (memcmp(exe + 0x2496A0, "\x40\x55\x56\x57\x48\x83\xEC\x40\x48\x83\x79\x08\x00", 13) != 0 ||
        MH_CreateHook(exe + 0x2496A0, (LPVOID)&make_view_hook, (LPVOID*)&g_make_view_orig) != MH_OK || MH_EnableHook(exe + 0x2496A0) != MH_OK)
        LOG_ERROR("engine: weapon view hook failed");
    if (memcmp(exe + 0x6C3930, "\x48\x8B\xC4\x48\x89\x48\x08", 7) != 0 ||
        MH_CreateHook(exe + 0x6C3930, (LPVOID)&cam_update_hook, (LPVOID*)&g_cam_update_orig) != MH_OK || MH_EnableHook(exe + 0x6C3930) != MH_OK)
        LOG_ERROR("engine: camera hook failed");
    if (memcmp(exe + 0x732BC0, "\x40\x56\x48\x83\xEC\x40\x80\x79\x60\x01", 10) != 0 ||
        MH_CreateHook(exe + 0x40EDF0, (LPVOID)&use_who_hook, (LPVOID*)&g_use_who_orig) != MH_OK || MH_EnableHook(exe + 0x40EDF0) != MH_OK ||
        MH_CreateHook(exe + 0x732BC0, (LPVOID)&who_hook, (LPVOID*)&g_who_orig) != MH_OK || MH_EnableHook(exe + 0x732BC0) != MH_OK)
        LOG_ERROR("engine: trigger user hooks failed");
    if (memcmp(exe + 0x407874, "\x48\x89\x5C\x24\x18\x57\x48\x83\xEC\x20\x48\x8B\xFA", 13) != 0 || MH_CreateHook(exe + 0x407874, (LPVOID)&zone_who_hook, (LPVOID*)&g_zone_who_orig) != MH_OK ||
        MH_EnableHook(exe + 0x407874) != MH_OK)
        LOG_ERROR("engine: zone hook failed: traps close for the host only");
    if (memcmp(exe + 0x732310, "\x41\x56\x48\x83\xEC\x50\x48\x83\x3D", 9) != 0 || memcmp(exe + 0x732600, "\x40\x57\x48\x83\xEC\x30\x80\x79\x60\x01", 10) != 0 ||
        MH_CreateHook(exe + 0x732310, (LPVOID)&zone_check_hook, (LPVOID*)&g_zone_check_orig) != MH_OK || MH_EnableHook(exe + 0x732310) != MH_OK ||
        MH_CreateHook(exe + 0x732600, (LPVOID)&zone_wait_hook, (LPVOID*)&g_zone_wait_orig) != MH_OK || MH_EnableHook(exe + 0x732600) != MH_OK)
        LOG_ERROR("engine: story zone hooks failed: some zones hear the partner's visit twice or not at all");
    if (memcmp(exe + 0x4D3120, "\x40\x57\x41\x54\x48\x83\xEC\x78\x48\x8B\xF9\x48\x83\xC1\x68", 15) != 0 || memcmp(exe + 0x34A50, "\x48\x89\x5C\x24\x10\x57\x48\x83\xEC\x20\x48\x8B\x02", 13) != 0 ||
        MH_CreateHook(exe + 0x4D3120, (LPVOID)&guide_hook, (LPVOID*)&g_guide_orig) != MH_OK || MH_EnableHook(exe + 0x4D3120) != MH_OK)
        LOG_ERROR("engine: guide hook failed: people who lead the way wait for the host only");
    if (!install_liana(exe)) LOG_ERROR("engine: liana patch failed: they strike at the host only");
    if (memcmp(exe + 0x2FF500, "\x48\x89\x5C\x24\x08\x48\x89\x6C\x24\x10\x48\x89\x74\x24\x18\x57\x48\x83\xEC\x30", 20) != 0 || memcmp(exe + 0x3B2730, "\x40\x53\x48\x83\xEC\x40\x48\x8B\x41\x08\x48\x8B\xDA", 13) != 0 ||
        MH_CreateHook(exe + 0x2FF500, (LPVOID)&hit_scale_hook, (LPVOID*)&g_hit_scale_orig) != MH_OK || MH_EnableHook(exe + 0x2FF500) != MH_OK ||
        MH_CreateHook(exe + 0x3B2730, (LPVOID)&foe_weight_hook, (LPVOID*)&g_foe_weight_orig) != MH_OK || MH_EnableHook(exe + 0x3B2730) != MH_OK || !install_any_player(exe))
        LOG_ERROR("engine: enemy hooks failed: they treat the partner differently from the host");
    if (!(g_masks = install_masks(exe))) LOG_ERROR("engine: mask patch failed: nobody sees the other's gas mask");
    if (!install_down(exe)) LOG_ERROR("engine: down hooks failed: whoever is down walks about");
    if (!install_throws(exe)) LOG_ERROR("engine: throw patch failed: a throwing knife crashes the other player's game");
    if (memcmp(exe + 0x24E3D0, "\x48\x8B\xC4\x48\x89\x58\x10\x4C\x89\x40\x18\x55\x56\x57\x41\x54", 16) != 0 || MH_CreateHook(exe + 0x24E3D0, (LPVOID)&flight_hit_hook, (LPVOID*)&g_flight_hit_orig) != MH_OK ||
        MH_EnableHook(exe + 0x24E3D0) != MH_OK)
        LOG_ERROR("engine: flight hook failed: thrown knives stay in a player in one game only");
    if (memcmp(exe + 0x25CAB0, "\x48\x89\x5C\x24\x18\x44\x89\x4C\x24\x20\x55\x56\x57\x41\x54", 15) != 0 ||
        MH_CreateHook(exe + 0x25CAB0, (LPVOID)&room_hook, (LPVOID*)&g_room_orig) != MH_OK || MH_EnableHook(exe + 0x25CAB0) != MH_OK)
        LOG_ERROR("engine: room hook failed: what a full player leaves behind is gone in the other game");
    if (memcmp(exe + 0x6D3F30, "\x40\x53\x48\x81\xEC\x90\x00\x00\x00\x0F\x10\x02", 12) != 0 || memcmp(exe + 0x6DDA60, "\x48\x8B\xC4\x48\x89\x58\x20\x55\x56\x57\x41\x54", 12) != 0 ||
        MH_CreateHook(exe + 0x6D3F30, (LPVOID)&put_at_hook, (LPVOID*)&g_put_at_orig) != MH_OK || MH_EnableHook(exe + 0x6D3F30) != MH_OK ||
        MH_CreateHook(exe + 0x6DDA60, (LPVOID)&put_on_hook, (LPVOID*)&g_put_on_orig) != MH_OK || MH_EnableHook(exe + 0x6DDA60) != MH_OK)
        LOG_ERROR("engine: put hooks failed: a mask left for another stays with its player in the other game");
    if (memcmp(exe + 0x488054, "\xB0\x01\x48\x8B\xD1\x38\x41\x60", 8) != 0 || MH_CreateHook(exe + 0x488054, (LPVOID)&zone_any_hook, (LPVOID*)&g_zone_any_orig) != MH_OK ||
        MH_EnableHook(exe + 0x488054) != MH_OK)
        LOG_ERROR("engine: trap hook failed: a rope trap the partner walks into shakes the host");
    if (MH_CreateHook(exe + 0x6ACB70, (LPVOID)&use_event_hook, (LPVOID*)&g_use_event_orig) != MH_OK || MH_EnableHook(exe + 0x6ACB70) != MH_OK ||
        memcmp(exe + 0x6A85C0, "\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x48\x89\x7C\x24\x20\x4C\x89\x44\x24\x18", 20) != 0 ||
        MH_CreateHook(exe + 0x6A85C0, (LPVOID)&copy_one_hook, (LPVOID*)&g_copy_one_orig) != MH_OK || MH_EnableHook(exe + 0x6A85C0) != MH_OK ||
        memcmp(exe + 0x246FF0, "\x48\x89\x5C\x24\x10\x48\x89\x6C\x24\x18\x48\x89\x74\x24\x20\x57\x41\x56\x41\x57", 20) != 0 ||
        MH_CreateHook(exe + 0x246FF0, (LPVOID)&may_take_hook<0>, (LPVOID*)&g_may_take_orig[0]) != MH_OK || MH_EnableHook(exe + 0x246FF0) != MH_OK ||
        memcmp(exe + 0x3505E0, "\x41\xC7\x01\x00\x00\x00\x00\x48\x85\xD2\x74\x19\x80\xB9\x58\x06\x00\x00\x08\x74", 20) != 0 ||
        MH_CreateHook(exe + 0x3505E0, (LPVOID)&may_take_hook<1>, (LPVOID*)&g_may_take_orig[1]) != MH_OK || MH_EnableHook(exe + 0x3505E0) != MH_OK)
        LOG_ERROR("engine: use hooks failed: what one player takes the other does not get");
    if (memcmp(exe + 0x37B6A0, "\x40\x57\x41\x56\x48\x83\xEC\x58\x80\xB9\x76\x07\x00\x00\x00", 15) != 0 ||
        MH_CreateHook(exe + 0x37B6A0, (LPVOID)&web_burns_hook, (LPVOID*)&g_web_burns_orig) != MH_OK || MH_EnableHook(exe + 0x37B6A0) != MH_OK)
        LOG_ERROR("engine: web hook failed: webs burn in one game only");
    if (memcmp(exe + 0x3B7060, "\x48\x89\x5C\x24\x18\x55\x56\x57\x41\x54\x41\x55\x41\x56\x41\x57\x48\x83\xEC\x50\x48\x8B\xF9", 23) != 0 ||
        memcmp(exe + 0x2F1060, "\x0F\xB6\x81\x39\x0A\x00\x00\xFE\xC0", 9) != 0 || MH_CreateHook(exe + 0x2F1060, (LPVOID)&unit_count_hook, (LPVOID*)&g_unit_count_orig) != MH_OK ||
        MH_EnableHook(exe + 0x2F1060) != MH_OK ||
        MH_CreateHook(exe + 0x3B7060, (LPVOID)&unit_state_hook, (LPVOID*)&g_unit_state_orig) != MH_OK || MH_EnableHook(exe + 0x3B7060) != MH_OK)
        LOG_ERROR("engine: unit state hook failed: the client can crash in a fight");
    if (memcmp(exe + 0x3B6C20, "\x48\x89\x5C\x24\x18\x48\x89\x6C\x24\x20\x56\x57\x41\x56\x48\x83\xEC\x20", 18) != 0 ||
        MH_CreateHook(exe + 0x3B6C20, (LPVOID)&unit_tell_hook, (LPVOID*)&g_unit_tell_orig) != MH_OK || MH_EnableHook(exe + 0x3B6C20) != MH_OK)
        LOG_ERROR("engine: unit message hook failed: people stand still after a looping motion on the client");
    if (memcmp(exe + 0x730530, "\x48\x89\x5C\x24\x18\x55\x56\x57", 8) != 0 ||
        MH_CreateHook(exe + 0x730530, (LPVOID)&attack_start_hook, (LPVOID*)&g_attack_start_orig) != MH_OK || MH_EnableHook(exe + 0x730530) != MH_OK ||
        memcmp(exe + 0x27D230, "\x40\x53\x48\x83\xEC\x40\x48\x8B\xD9", 9) != 0 ||
        MH_CreateHook(exe + 0x27D230, (LPVOID)&die_hook, (LPVOID*)&g_die_orig) != MH_OK || MH_EnableHook(exe + 0x27D230) != MH_OK)
        LOG_ERROR("engine: attack hooks failed: a monster that killed the partner can hold him for good");
    if (memcmp(exe + 0x1E3110, "\x48\x89\x5C\x24\x08\x57\x48\x83\xEC\x40\xF6\x42\x36\x08", 14) != 0 ||
        MH_CreateHook(exe + 0x1E3110, (LPVOID)&player_hit_hook, (LPVOID*)&g_player_hit_orig) != MH_OK || MH_EnableHook(exe + 0x1E3110) != MH_OK)
        LOG_ERROR("engine: hit hook failed: players can hurt each other");
    if (memcmp(exe + 0x3C7C90, "\x48\x89\x5C\x24\x08\x57\x48\x83\xEC\x20\x49\x8B\xD8\x4D\x85\xC0", 16) != 0 || memcmp(exe + 0x3C7BF0, "\x48\x89\x5C\x24\x08\x48\x89\x6C\x24\x10\x56", 11) != 0 ||
        MH_CreateHook(exe + 0x3C7C90, (LPVOID)&may_hit_hook<0>, (LPVOID*)&g_may_hit_orig[0]) != MH_OK || MH_EnableHook(exe + 0x3C7C90) != MH_OK ||
        MH_CreateHook(exe + 0x3C7BF0, (LPVOID)&may_hit_hook<1>, (LPVOID*)&g_may_hit_orig[1]) != MH_OK || MH_EnableHook(exe + 0x3C7BF0) != MH_OK)
        LOG_ERROR("engine: bullet filter hooks failed: the players' bodies stop each other's bullets");
    if (memcmp(exe + 0x25E5F0, "\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x57\x48\x83\xEC\x30\x48\x8B\xF9\xE8", 19) != 0 ||
        MH_CreateHook(exe + 0x25E5F0, (LPVOID)&inventory_new_hook, (LPVOID*)&g_inventory_new_orig) != MH_OK || MH_EnableHook(exe + 0x25E5F0) != MH_OK)
        LOG_ERROR("engine: inventory hook failed: a player's hands can count as taken after a respawn");
    if (memcmp(exe + 0x25C410, "\x44\x88\x4C\x24\x20\x44\x88\x44\x24\x18\x53\x55\x56\x41\x54", 15) != 0 ||
        MH_CreateHook(exe + 0x25C410, (LPVOID)&take_in_hook, (LPVOID*)&g_take_in_orig) != MH_OK || MH_EnableHook(exe + 0x25C410) != MH_OK)
        LOG_ERROR("engine: take-in hook failed: the partner's new body starts with two guns drawn");
    if (memcmp(exe + 0x6D4F10, "\x48\x89\x5C\x24\x08\x48\x89\x6C\x24\x10\x48\x89\x74\x24\x18\x57\x48\x83\xEC\x20", 20) != 0 ||
        MH_CreateHook(exe + 0x6D4F10, (LPVOID)&hit_send_hook, (LPVOID*)&g_hit_send_orig) != MH_OK || MH_EnableHook(exe + 0x6D4F10) != MH_OK ||
        memcmp(exe + 0x220DB0, "\x4C\x8B\xDC\x55\x56\x41\x54\x41\x57\x49\x8D\x6B\xA1", 13) != 0 ||
        MH_CreateHook(exe + 0x220DB0, (LPVOID)&hand_on_hook, (LPVOID*)&g_hand_on_orig) != MH_OK || MH_EnableHook(exe + 0x220DB0) != MH_OK ||
        memcmp(exe + 0x2966B0, "\x48\x83\xEC\x28\x48\x81\xC1\x10\x07", 9) != 0 ||
        MH_CreateHook(exe + 0x2966B0, (LPVOID)&trigger_hook, (LPVOID*)&g_trigger_orig) != MH_OK || MH_EnableHook(exe + 0x2966B0) != MH_OK ||
        memcmp(exe + 0x513930, "\x48\x89\x5C\x24\x10\x48\x89\x6C\x24\x18\x56\x48\x83\xEC\x40", 15) != 0 ||
        MH_CreateHook(exe + 0x513930, (LPVOID)&arms_hook, (LPVOID*)&g_arms_orig) != MH_OK || MH_EnableHook(exe + 0x513930) != MH_OK ||
        memcmp(exe + 0x22A0D0, "\x40\x55\x56\x41\x56\x48\x83\xEC\x40\x4D\x8B\xF0\x48\x8B\xF2", 15) != 0 ||
        MH_CreateHook(exe + 0x22A0D0, (LPVOID)&fired_hook, (LPVOID*)&g_fired_orig) != MH_OK || MH_EnableHook(exe + 0x22A0D0) != MH_OK ||
        memcmp(exe + 0x2F14E0, "\x4C\x89\x4C\x24\x20\x53\x55\x41\x54\x41\x56\x48\x83\xEC\x68", 15) != 0 ||
        MH_CreateHook(exe + 0x2F14E0, (LPVOID)&think_hook, (LPVOID*)&g_think_orig) != MH_OK || MH_EnableHook(exe + 0x2F14E0) != MH_OK ||
        memcmp(exe + 0x261700, "\x48\x89\x6C\x24\x20\x57\x41\x56\x41\x57\x48\x83\xEC\x40", 14) != 0 ||
        MH_CreateHook(exe + 0x261700, (LPVOID)&shot_from_hook, (LPVOID*)&g_shot_from_orig) != MH_OK || MH_EnableHook(exe + 0x261700) != MH_OK)
        LOG_ERROR("engine: hit and shot hooks failed: nobody can be knocked out from behind, and soldiers shoot differently in the two games");
    if (memcmp(exe + 0x6D7F10, "\x40\x53\x48\x83\xEC\x20\xB8\xFF\xFF\x00\x00", 11) != 0 ||
        MH_CreateHook(exe + 0x6D7F10, (LPVOID)&drawable_hook, (LPVOID*)&g_drawable_orig) != MH_OK || MH_EnableHook(exe + 0x6D7F10) != MH_OK ||
        memcmp(exe + 0x6D73B0, "\x48\x89\x5C\x24\x08\x48\x89\x6C\x24\x10", 10) != 0 ||
        MH_CreateHook(exe + 0x6D73B0, (LPVOID)&draw_child_hook, (LPVOID*)&g_draw_child_orig) != MH_OK || MH_EnableHook(exe + 0x6D73B0) != MH_OK)
        LOG_WARN("drawable test not hooked: the other player's body stays visible in scenes");
    if (memcmp(exe + 0x6D27E0, "\x40\x53\x56\x57\x41\x54\x41\x57", 8) != 0 ||
        MH_CreateHook(exe + 0x6D27E0, (LPVOID)&blend_hook, (LPVOID*)&g_blend_orig) != MH_OK || MH_EnableHook(exe + 0x6D27E0) != MH_OK)
        LOG_ERROR("engine: animation hook failed");
    if (memcmp(exe + 0x6C5060, "\x48\x89\x5C\x24\x08\x48\x89\x6C\x24\x18", 10) != 0 ||
        MH_CreateHook(exe + 0x6C5060, (LPVOID)&track_create_hook, (LPVOID*)&g_track_create_orig) != MH_OK || MH_EnableHook(exe + 0x6C5060) != MH_OK)
        LOG_ERROR("engine: camera track hook failed");
    if (memcmp(exe + 0x752C20, "\x40\x53\x48\x83\xEC\x20\x80\x79\x30\x00", 10) != 0 ||
        MH_CreateHook(exe + 0x752C20, (LPVOID)&graph_start_hook, (LPVOID*)&g_graph_start_orig) != MH_OK || MH_EnableHook(exe + 0x752C20) != MH_OK ||
        MH_CreateHook(exe + 0x752AD0, (LPVOID)&graph_clear_hook, (LPVOID*)&g_graph_clear_orig) != MH_OK || MH_EnableHook(exe + 0x752AD0) != MH_OK ||
        MH_CreateHook(exe + 0x5A8A0, (LPVOID)&graph_free_hook, (LPVOID*)&g_graph_free_orig) != MH_OK || MH_EnableHook(exe + 0x5A8A0) != MH_OK)
        LOG_ERROR("engine: script graph hooks failed");
    if (memcmp(exe + 0x40A7F0, "\x48\x83\xEC\x38\x80\xB9\xD6\x00\x00\x00", 10) != 0 ||
        MH_CreateHook(exe + 0x40A7F0, (LPVOID)&key_press_hook, (LPVOID*)&g_key_press_orig) != MH_OK || MH_EnableHook(exe + 0x40A7F0) != MH_OK)
        LOG_ERROR("engine: key trigger hook failed: a case opens in one game only");
    if (memcmp(exe + 0x41F0CC, "\x48\x89\x5C\x24\x10\x57\x48\x83\xEC\x20\x48\x8B\x01", 13) != 0 || memcmp(exe + 0x41F13C, "\x40\x53\x48\x83\xEC\x20\x48\x8B\xD9\x48\x81\xC1\xB0", 13) != 0 ||
        memcmp(exe + 0x411F84, "\x40\x53\x48\x83\xEC\x20\x80\x79\x60\x01", 10) != 0 ||
        MH_CreateHook(exe + 0x41F0CC, (LPVOID)&seen_hook, (LPVOID*)&g_seen_orig) != MH_OK || MH_EnableHook(exe + 0x41F0CC) != MH_OK ||
        MH_CreateHook(exe + 0x41F13C, (LPVOID)&lost_hook, (LPVOID*)&g_lost_orig) != MH_OK || MH_EnableHook(exe + 0x41F13C) != MH_OK ||
        MH_CreateHook(exe + 0x411F84, (LPVOID)&look_hook, (LPVOID*)&g_look_orig) != MH_OK || MH_EnableHook(exe + 0x411F84) != MH_OK)
        LOG_ERROR("engine: look hooks failed: beggars and others wait for the host's look");
    if (memcmp(exe + 0x3E90C0, "\x48\x83\xEC\x28\x4C\x8D\x8A\x00\x07\x00\x00", 11) != 0 ||
        MH_CreateHook(exe + 0x3E90C0, (LPVOID)&hold_hook<0>, (LPVOID*)&g_hold_orig[0]) != MH_OK || MH_EnableHook(exe + 0x3E90C0) != MH_OK ||
        memcmp(exe + 0x3E9120, "\x48\x8B\xC1\x48\x8D\x8A\x00\x07\x00\x00", 10) != 0 ||
        MH_CreateHook(exe + 0x3E9120, (LPVOID)&hold_hook<1>, (LPVOID*)&g_hold_orig[1]) != MH_OK || MH_EnableHook(exe + 0x3E9120) != MH_OK ||
        memcmp(exe + 0x4737CC, "\x40\x53\x48\x83\xEC\x20\x48\x8B\x01\x48\x8B\xD9\xFF\x90\x98\x01\x00\x00", 18) != 0 ||
        MH_CreateHook(exe + 0x4737CC, (LPVOID)&trigger_fired_hook, (LPVOID*)&g_trigger_fired_orig) != MH_OK || MH_EnableHook(exe + 0x4737CC) != MH_OK)
        LOG_ERROR("engine: zombie trigger hooks failed: enemies drop at once when the other player knocks them out");
    if (memcmp(exe + 0x4006F0, "\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x55\x57\x41\x56\x48\x8D", 16) != 0 ||
        MH_CreateHook(exe + 0x4006F0, (LPVOID)&landing_hook, (LPVOID*)&g_landing_orig) != MH_OK || MH_EnableHook(exe + 0x4006F0) != MH_OK)
        LOG_ERROR("engine: landing hook failed: a demon may drop its prey where there is no floor");
    if (memcmp(exe + 0x411D68, "\x48\x83\xEC\x28\x80\x79\xF8\x01", 8) != 0 || MH_CreateHook(exe + 0x411D68, (LPVOID)&torch_told_hook, (LPVOID*)&g_torch_told_orig) != MH_OK ||
        MH_EnableHook(exe + 0x411D68) != MH_OK)
        LOG_ERROR("engine: torch hook failed: scripts that wait for a torch know the host's only");
    if (memcmp(exe + 0x421CA8, "\x48\x89\x5C\x24\x10\x48\x89\x7C\x24\x18\x55\x41\x56", 13) != 0 ||
        MH_CreateHook(exe + 0x421CA8, (LPVOID)&target_list_hook, (LPVOID*)&g_target_list_orig) != MH_OK || MH_EnableHook(exe + 0x421CA8) != MH_OK)
        LOG_ERROR("engine: target list hook failed: the partner can't knock anybody out from behind");
    if (memcmp(exe + 0x4A3BEC, "\x48\x89\x5C\x24\x08\x57\x48\x83\xEC\x30\x48\x8B\xFA", 13) != 0 || memcmp(exe + 0x222380, "\x40\x53\x55\x57", 4) != 0 ||
        MH_CreateHook(exe + 0x4A3BEC, (LPVOID)&default_player_hook, (LPVOID*)&g_default_player_orig) != MH_OK || MH_EnableHook(exe + 0x4A3BEC) != MH_OK ||
        MH_CreateHook(exe + 0x40DD6C, (LPVOID)&close_stop_hook, (LPVOID*)&g_close_stop_orig) != MH_OK || MH_EnableHook(exe + 0x40DD6C) != MH_OK ||
        memcmp(exe + 0x40DCC4, "\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x20\x57", 11) != 0 || memcmp(exe + 0x222290, "\x48\x89\x5C\x24\x10\x48\x89\x74\x24\x18", 10) != 0 ||
        MH_CreateHook(exe + 0x40DCC4, (LPVOID)&close_start_hook, (LPVOID*)&g_close_start_orig) != MH_OK || MH_EnableHook(exe + 0x40DCC4) != MH_OK ||
        memcmp(exe + 0x473E4C, "\x48\x83\xEC\x28\x0F\x57\xDB\x0F\x2F\xCB", 10) != 0 ||
        MH_CreateHook(exe + 0x473E4C, (LPVOID)&close_fires_hook, (LPVOID*)&g_close_fires_orig) != MH_OK || MH_EnableHook(exe + 0x473E4C) != MH_OK ||
        memcmp(exe + 0x40A298, "\x40\x53\x48\x83\xEC\x20\x48\x8B\xD9\x48\x8B\xCA", 12) != 0 || memcmp(exe + 0x40A324, "\x40\x53\x48\x83\xEC\x20\x48\x8B\xD9\x48\x8B\xCA", 12) != 0 ||
        MH_CreateHook(exe + 0x40A298, (LPVOID)&health_start_hook, (LPVOID*)&g_health_start_orig) != MH_OK || MH_EnableHook(exe + 0x40A298) != MH_OK ||
        MH_CreateHook(exe + 0x40A324, (LPVOID)&health_stop_hook, (LPVOID*)&g_health_stop_orig) != MH_OK || MH_EnableHook(exe + 0x40A324) != MH_OK)
        LOG_ERROR("engine: player trigger hooks failed: demons don't grab the partner");
    if (memcmp(exe + 0x4A3C6C, "\x48\x83\xEC\x28\x0F\x2F\x49\x58\x8A\x41\x5C", 11) != 0 ||
        MH_CreateHook(exe + 0x4A3C6C, (LPVOID)&stir_hook, (LPVOID*)&g_stir_orig) != MH_OK || MH_EnableHook(exe + 0x4A3C6C) != MH_OK)
        LOG_ERROR("engine: speed hook failed: lightning strikes the partner when the host moves");
    if (memcmp(exe + 0x1E63C0, "\x48\x8B\xC4\x48\x89\x58\x10\x48\x89\x68\x18", 11) != 0 || memcmp(exe + 0x39DB80, "\x4C\x8B\xDC\x49\x89\x4B\x08\x55\x57", 9) != 0 ||
        MH_CreateHook(exe + 0x1E63C0, (LPVOID)&torch_lights_hook, (LPVOID*)&g_torch_lights_orig) != MH_OK || MH_EnableHook(exe + 0x1E63C0) != MH_OK ||
        MH_CreateHook(exe + 0x39DB80, (LPVOID)&foe_told_hook, (LPVOID*)&g_foe_told_orig) != MH_OK || MH_EnableHook(exe + 0x39DB80) != MH_OK ||
        memcmp(exe + 0x56CAA0, "\x48\x89\x5C\x24\x10\x55\x56\x57", 8) != 0 || memcmp(exe + 0x95BF20, "\x4C\x8B\x0A\x4C\x8B\xD9", 6) != 0 ||
        MH_CreateHook(exe + 0x56CAA0, (LPVOID)&foe_choice_hook, (LPVOID*)&g_foe_choice_orig) != MH_OK || MH_EnableHook(exe + 0x56CAA0) != MH_OK)
        LOG_ERROR("engine: enemy hooks failed: monsters hunt only the host, arachnids don't mind the partner's torch");
    if (memcmp(exe + 0x733AB0, "\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x57", 11) != 0 ||
        MH_CreateHook(exe + 0x733AB0, (LPVOID)&player_list_hook, (LPVOID*)&g_player_list_orig) != MH_OK || MH_EnableHook(exe + 0x733AB0) != MH_OK ||
        memcmp(exe + 0x72F6C0, "\x80\x79\x60\x01\x75\x09", 6) != 0 ||
        MH_CreateHook(exe + 0x72F6C0, (LPVOID)&signal_hook, (LPVOID*)&g_signal_orig) != MH_OK || MH_EnableHook(exe + 0x72F6C0) != MH_OK ||
        MH_CreateHook(exe + 0x3D3320, (LPVOID)&menu_event_hook, (LPVOID*)&g_menu_event_orig) != MH_OK || MH_EnableHook(exe + 0x3D3320) != MH_OK ||
        !act_fns_hook(std::make_index_sequence<std::size(kActFns)>()))
        LOG_ERROR("engine: script owner hooks failed");
    if (memcmp(exe + 0x6951C0, "\x48\x8B\xC4\x4C\x89\x40\x18\x55\x57", 9) != 0 ||
        MH_CreateHook(exe + 0x6951C0, (LPVOID)&give_hook, (LPVOID*)&g_give_orig) != MH_OK || MH_EnableHook(exe + 0x6951C0) != MH_OK ||
        memcmp(exe + 0x6A9710, "\x48\x89\x5C\x24\x08\x57\x48\x83\xEC\x20\x48\x8B", 12) != 0 ||
        MH_CreateHook(exe + 0x6A9710, (LPVOID)&remove_hook, (LPVOID*)&g_remove_orig) != MH_OK || MH_EnableHook(exe + 0x6A9710) != MH_OK)
        LOG_ERROR("engine: shop hook failed: the partner pays for nothing");
    if (memcmp(exe + 0x5A86F0, "\x48\x89\x6C\x24\x10\x56\x57\x41\x54\x41\x56\x41\x57", 13) != 0 || memcmp(exe + 0x5A8C70, "\x48\x89\x5C\x24\x08\x57\x48\x83\xEC\x20", 10) != 0 ||
        memcmp(exe + 0x5A8450, "\x40\x56\x57\x48\x83\xEC\x38", 7) != 0 || memcmp(exe + 0x5A7DA0, "\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x57", 11) != 0 ||
        MH_CreateHook(exe + 0x5A7DA0, (LPVOID)&test_hook, (LPVOID*)&g_test_orig) != MH_OK || MH_EnableHook(exe + 0x5A7DA0) != MH_OK ||
        MH_CreateHook(exe + 0x5A86F0, (LPVOID)&take_hook, (LPVOID*)&g_take_orig) != MH_OK || MH_EnableHook(exe + 0x5A86F0) != MH_OK ||
        MH_CreateHook(exe + 0x5A8C70, (LPVOID)&gold_hook, (LPVOID*)&g_gold_orig) != MH_OK || MH_EnableHook(exe + 0x5A8C70) != MH_OK ||
        MH_CreateHook(exe + 0x5A8450, (LPVOID)&purge_hook, (LPVOID*)&g_purge_orig) != MH_OK || MH_EnableHook(exe + 0x5A8450) != MH_OK)
        LOG_ERROR("engine: gift hooks failed: what the story gives hangs on one player here and on the other there");
    if (memcmp(exe + 0x278F40, "\x48\x8B\xC4", 3) != 0 || MH_CreateHook(exe + 0x278F40, (LPVOID)&bullet_hook, (LPVOID*)&g_bullet_orig) != MH_OK ||
        MH_EnableHook(exe + 0x278F40) != MH_OK ||
        memcmp(exe + 0x3605E0, "\x48\x89\x5C\x24\x08\x57\x48\x83\xEC\x20\x48\x8B\x81\xD0\xFE\xFF\xFF", 17) != 0 ||
        MH_CreateHook(exe + 0x3605E0, (LPVOID)&gun_starts_hook, (LPVOID*)&g_gun_starts_orig) != MH_OK || MH_EnableHook(exe + 0x3605E0) != MH_OK ||
        memcmp(exe + 0x35F430, "\x48\x89\x5C\x24\x10\x48\x89\x6C\x24\x18\x56\x57\x41\x56\x48\x83", 16) != 0 ||
        MH_CreateHook(exe + 0x35F430, (LPVOID)&gun_order_hook, (LPVOID*)&g_gun_order_orig) != MH_OK || MH_EnableHook(exe + 0x35F430) != MH_OK)
        LOG_ERROR("engine: bullet hooks failed: the partner's mounted gun hits nobody, and those of soldiers fire differently in the two games");
    if (auto sj = find("40 55 56 41 54 41 55 41 56 48 8D 6C 24 C9 48 81 EC D0 00 00 00 4C 8D B1 88 01 00 00 4C"))
        if (MH_CreateHook((LPVOID)*sj, (LPVOID)&send_job_hook, (LPVOID*)&g_send_job_orig) == MH_OK) {
            MH_EnableHook((LPVOID)*sj);
            g_net_time = (uint32_t*)(*sj + 0x55 + *(int32_t*)(*sj + 0x51));  // mov rax,[rip+disp] at +0x4E
        }
    if (memcmp(exe + 0x6B1990, "\x48\x89\x5C\x24\x10\x48\x89\x6C\x24\x18\x48\x89\x4C\x24\x08\x56", 16) != 0 ||
        MH_CreateHook(exe + 0x6B1990, (LPVOID)&read_state_hook, (LPVOID*)&g_read_state_orig) != MH_OK || MH_EnableHook(exe + 0x6B1990) != MH_OK)
        LOG_ERROR("engine: state hook failed: the other game's bodies move unevenly over an uneven line");
    if (auto cs = find("0F B6 54 24 78 4C 8B C7 49 8B CE E8")) {
        LPVOID ps = (LPVOID)(*cs + 16 + *(int32_t*)(*cs + 12));
        if (MH_CreateHook(ps, (LPVOID)&peer_send_hook, (LPVOID*)&g_peer_send_orig) == MH_OK) MH_EnableHook(ps);
    }
    auto at = find("40 53 48 83 EC 30 80 3D ? ? ? ? 00 48 8B D9 75");
    if (at && MH_CreateHook((LPVOID)*at, (LPVOID)&netframe_hook, (LPVOID*)&g_netframe_orig) == MH_OK)
        MH_EnableHook((LPVOID)*at);
    auto sv = find("48 89 5C 24 08 44 89 44 24 18 55 56 57 41 54 41 55 41 56 41 57 48 81 EC A0 04 00 00 45 33 ED");
    if (sv && MH_CreateHook((LPVOID)*sv, (LPVOID)&service_hook, (LPVOID*)&g_service_orig) == MH_OK)
        MH_EnableHook((LPVOID)*sv);
    LOG_INFO(std::string("engine: enet event log ") + (sv ? "on" : "NOT FOUND"));
}

// *(g_level+0x38) = the entity this instance controls (a client's send job only sends while it is set, RVA
// 0x6B4D00). Id at +0x108 (+0xA0+0x68); position guessed as the transform translation at +0xA0+0x50.
static void ctl_str(char* b, size_t n) {
    uint8_t* level = g_level_signal ? *(uint8_t**)((uint8_t*)g_level_signal + 0x21 + *(int32_t*)((uint8_t*)g_level_signal + 0x1D)) : nullptr;
    __try {
        uint8_t* e = level ? *(uint8_t**)(level + 0x38) : nullptr;
        if (e) snprintf(b, n, " ctl=%X@(%.1f,%.1f,%.1f) p=%X h=%.2f", *(uint16_t*)(e + 0x108), *(float*)(e + 0xF0),
                        *(float*)(e + 0xF4), *(float*)(e + 0xF8),
                        parent_of(e) ? *(uint16_t*)(parent_of(e) + 0x108) : 0xFFFF, *(float*)(e + 0x308));  // p = parent id
        else snprintf(b, n, " ctl=none");
        // host's networked entities (send candidates, FUN_140747630): net_core+0x168 {u16 id; pad; handle} x count(+0x172)
        if (g_players) {
            uint8_t* nc = (uint8_t*)g_players - 0x18;
            int cnt = *(uint16_t*)(nc + 0x172);
            size_t used = strlen(b);
            used += snprintf(b + used, n - used, " net=%d", cnt);
            for (int i = 0; i < cnt && i < 6 && used < n; ++i)
                used += snprintf(b + used, n - used, "%c%X", i ? ',' : ':', *(uint16_t*)(*(uint8_t**)(nc + 0x168) + i * 16));
        }
        for (uint8_t* a : g_seen_actors) {  // actors the aim hook saw, same layout
            size_t used = strlen(b);
            if (a && used < n) snprintf(b + used, n - used, " a%X@(%.1f,%.1f)", *(uint16_t*)(a + 0x108),
                                        *(float*)(a + 0xF0), *(float*)(a + 0xF8));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { snprintf(b, n, " ctl=?"); }
}

// per net player: actor id (+0x64), state bits (+0x68 >> 16 & 7; 4 = waiting for actor, 5 = linked), net pos (+0x48)
static std::string slots_str() {
    std::string s;
    for (int i = 0; g_players && i < g_players->size && i < 4; ++i) {
        uint8_t* p = (uint8_t*)g_players->array + i * 0x70;
        char b[96];
        snprintf(b, sizeof(b), " s%d=%X/%u/(%.1f,%.1f,%.1f)", i, *(uint16_t*)(p + 0x64), (*(uint32_t*)(p + 0x68) >> 16) & 7,
                 *(float*)(p + 0x48), *(float*)(p + 0x4C), *(float*)(p + 0x50));
        s += b;
    }
    char b[256];
    const float* cam = (const float*)((uint8_t*)GetModuleHandleA(nullptr) + 0xFC1170);  // device camera: position, direction
    snprintf(b, sizeof(b), " cam=(%.2f,%.2f,%.2f)>(%.2f,%.2f,%.2f)", cam[0], cam[1], cam[2], cam[4], cam[5], cam[6]);
    s += b;
    ctl_str(b, sizeof(b));
    return s + b;
}

std::string engine_stats() {
    return "engine_mp=" + std::to_string(g_mp_flag ? *g_mp_flag : -1) +
           " netframes=" + std::to_string(g_netframes.load()) +
           " players=" + std::to_string(g_players ? g_players->size : -1) +
           " service_calls=" + std::to_string(g_service_calls.load()) + " sends=" + std::to_string(g_sends.load()) +
           " msg_tx=" + std::to_string(g_msg_tx.load()) + " msg_rx=" + std::to_string(g_msg_rx.load()) +
           " send_jobs=" + std::to_string(g_send_jobs.load()) + " next_send=" + std::to_string(g_last_next_send.load()) +
           " net_time=" + std::to_string(g_net_time ? *g_net_time : 0) +
           (g_loader ? " paused=" + std::to_string(((uint8_t*)g_loader)[0x3244]) + "/" + std::to_string(((uint8_t*)g_loader)[0x3245]) +
                       " pstack=" + std::to_string(*(uint16_t*)((uint8_t*)g_loader + 0x16fe0 + 8)) + "/" + std::to_string(*(uint16_t*)((uint8_t*)g_loader + 0x16fe0 + 10)) : std::string()) +
           " local_idx=" + std::to_string(g_players ? *(int32_t*)((uint8_t*)g_players - 0x18 + 8) : -2) + slots_str();
}

int engine_who_died() {
    uint8_t* e = controlled();
    if (!g_mp_flag || !*g_mp_flag || local_slot() != 0 || !e) return 0;
    if (*(float*)(e + 0x308) <= 0 || death_menu()) return 1;
    const Down d = g_down;
    return g_partner_dead ? 1 + g_partner_dead : d.who >= 0 && !d.left ? d.who + 1 : 0;  // nobody came in time
}
void engine_tell_death(int who) {
    const uint8_t body = (uint8_t)who;
    if (who) coop_notice(died_text(who == 1));
    engine_msg_send(MSG_DIED, &body, 1);
}
bool engine_host_reloads() { return g_host_reloads && GetTickCount64() - g_host_reloads < 30000; }
bool engine_hosts_here() { return engine_hosting() && g_hosted_start == g_level_starts; }
bool engine_client_in_session() {
    return !g_host_gone && g_mp_flag && *g_mp_flag && local_slot() >= 1 && g_players->size >= 2 && controlled();
}
bool engine_level_following() { return g_level_follow && !g_host_gone; }  // when its game dies while it loads, nobody has to wait for the level
bool engine_level_ready() { return (g_preload != 1 || loader_state() == 2) && g_level_ready.exchange(false); }  // our own copy first
bool engine_loaded_ahead() { return g_preload == 1 && loader_state() == 2; }
// net_core.host is a real ENet host (1 = local-only marker) and we are slot 0. A joining game has slot 0 too until the host
// answers: seen as "new level while hosting", and the client became a host.
bool engine_hosting() { return g_players && *(uintptr_t*)((uint8_t*)g_players - 0x18) > 1 && local_slot() == 0 && !g_connected; }

CoopStatus coop_status() {
    CoopStatus st;
    {
        std::lock_guard<std::mutex> lk(g_status_mtx);
        st.level = g_level_name;
    }
    st.host = engine_hosting();
    // Not the engine's player list: it keeps the slots of players who left. A client has the host as long as it has a slot.
    const bool guest = !st.host && (g_partner_here || (local_slot() >= 1 && !g_host_gone));
    st.players = guest ? (std::max)(g_players_told.load(), 2) : 1 + g_guests_here;
    st.places = guest ? g_places_told : g_max_players;
    st.ping_ms = (std::max)(steam_ping(), lan_ping());  // the highest: of a guest to the host, of the host to its guests
    if (std::lock_guard<std::mutex> lk(g_msg_mtx); st.host) for (const Guest& g : g_guests) if (g.peer) st.ping_ms = (std::max)(st.ping_ms, g.ping);
    if (st.ping_ms < 0) st.ping_ms = g_ping_ms;
    if (g_level_follow || (!g_level_running && !st.level.empty())) st.phase = CoopPhase::Loading;
    else if (g_held && !g_host_gone) st.phase = CoopPhase::Waiting, st.partner_paused = g_partner == PAUSED;
    else if (st.host) st.phase = st.players > 1 ? CoopPhase::Playing : CoopPhase::Hosting;
    else if (engine_client_in_session()) st.phase = CoopPhase::Playing;
    else if (g_mp_flag && *g_mp_flag) st.phase = CoopPhase::Connecting;
    else st.phase = st.level.empty() ? CoopPhase::Menu : CoopPhase::Level;
    st.for_partner = in_lobby();
    st.revive = engine_revive();
    if (const uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr); !st.level.empty() && st.phase != CoopPhase::Loading) st.difficulty = exe[0xFD51EB], st.survival = exe[0xFD51EC];
    const Down d = g_down;
    if (st.phase == CoopPhase::Playing && d.who >= 0 && d.left) {
        st.down = d.who == my_side() ? 0 : 1;
        st.down_left = d.left / 1000.f, st.helped = (float)d.help / kHelpMs;
        st.down_off = g_down_off, st.down_turn = g_down_turn, st.down_near = g_near_down;
    }
    std::lock_guard<std::mutex> lk(g_msg_mtx);
    if (st.players > 1) {
        int who = 0;
        for (int s = 1; st.host && !who && s < kSlots; ++s) if (g_guests[s].peer) who = s;
        st.partner = g_others[st.down == 1 ? d.who : who].name;
    }
    for (int s = 0; st.phase == CoopPhase::Playing && !paused_by_player() && s < kSlots; ++s) {
        const uint64_t to = s == my_side() ? 0 : g_name_at[s].load();
        if (!to) continue;
        CoopMate m{1 + s, g_others[s].name};
        memcpy(&m.x, &to, 4), memcpy(&m.y, (const char*)&to + 4, 4);
        st.mates.push_back(m);
    }
    return st;
}
void coop_notice(const std::string& text) {
    std::lock_guard<std::mutex> lk(g_status_mtx);
    static std::string last;
    static uint64_t at = 0;
    if (text == last && GetTickCount64() - at < 3000) return;  // both games may have found the same reason
    last = text, at = GetTickCount64();
    LOG_INFO("notice: " + text);
    if (g_notices.size() < 16) g_notices.push_back(text);
}
void coop_say(const std::string& text) {
    engine_msg_send(MSG_CHAT, text.data(), text.size());
    std::lock_guard<std::mutex> lk(g_msg_mtx);
    g_chat.push_back({true, text});
}
std::vector<ChatLine> coop_take_chat() {
    std::lock_guard<std::mutex> lk(g_msg_mtx);
    return std::exchange(g_chat, {});
}

std::vector<std::string> coop_take_notices() {
    std::lock_guard<std::mutex> lk(g_status_mtx);
    return std::exchange(g_notices, {});
}

bool engine_exec(const std::string& cmd) {
    if (!g_get_console || !g_peek_orig) return false;
    std::lock_guard<std::mutex> lock(g_cmd_mutex);
    g_cmd_queue.push_back(cmd);
    g_cmd_pending = true;
    return true;
}

} // namespace metro_coop
