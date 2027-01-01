// Lobbies and the session's packets over Steam.
//
// The engine's network code is ENet on one UDP socket. Packets for 240.0.0.<n>, an address range that exists nowhere, go
// to player n of the lobby as Steam messages instead, and messages from that player come in as packets from there. ENet
// goes on doing what it does on UDP: connecting, order, repeats and timeouts. Steam finds the way (its relays, or a
// direct connection when both players' Steam settings allow it) and encrypts.
//
// All calls into Steam happen inside the game's own SteamAPI_RunCallbacks, one after the other; only sending and receiving
// messages happens on the network thread, which Steam allows.
#include "steam.h"

#include <winsock2.h>
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <utility>

#include "MinHook.h"
#include "lang.h"
#include "logger.h"
#include "presence.h"
#include "status.h"

namespace metro_coop {

// The C functions of the steam_api64.dll that comes with the game.
#define STEAM_API(X) \
    X(void, SteamAPI_RunCallbacks, ()) \
    X(void, SteamAPI_RegisterCallback, (void*, int)) \
    X(void, SteamAPI_RegisterCallResult, (void*, uint64_t)) \
    X(void*, SteamAPI_SteamUser_v023, ()) \
    X(void*, SteamAPI_SteamUtils_v010, ()) \
    X(void*, SteamAPI_SteamFriends_v018, ()) \
    X(void*, SteamAPI_SteamMatchmaking_v009, ()) \
    X(void*, SteamAPI_SteamNetworkingUtils_SteamAPI_v004, ()) \
    X(void*, SteamAPI_SteamNetworkingMessages_SteamAPI_v002, ()) \
    X(uint32_t, SteamAPI_ISteamUtils_GetAppID, (void*)) \
    X(bool, SteamAPI_ISteamUser_BLoggedOn, (void*)) \
    X(uint64_t, SteamAPI_ISteamUser_GetSteamID, (void*)) \
    X(int, SteamAPI_ISteamFriends_GetFriendCount, (void*, int)) \
    X(uint64_t, SteamAPI_ISteamFriends_GetFriendByIndex, (void*, int, int)) \
    X(int, SteamAPI_ISteamFriends_GetFriendPersonaState, (void*, uint64_t)) \
    X(const char*, SteamAPI_ISteamFriends_GetFriendPersonaName, (void*, uint64_t)) \
    X(bool, SteamAPI_ISteamFriends_GetFriendGamePlayed, (void*, uint64_t, void*)) \
    X(void, SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialog, (void*, uint64_t)) \
    X(bool, SteamAPI_ISteamFriends_SetRichPresence, (void*, const char*, const char*)) \
    X(uint64_t, SteamAPI_ISteamMatchmaking_CreateLobby, (void*, int, int)) \
    X(uint64_t, SteamAPI_ISteamMatchmaking_JoinLobby, (void*, uint64_t)) \
    X(void, SteamAPI_ISteamMatchmaking_LeaveLobby, (void*, uint64_t)) \
    X(bool, SteamAPI_ISteamMatchmaking_InviteUserToLobby, (void*, uint64_t, uint64_t)) \
    X(bool, SteamAPI_ISteamMatchmaking_RequestLobbyData, (void*, uint64_t)) \
    X(uint64_t, SteamAPI_ISteamMatchmaking_GetLobbyOwner, (void*, uint64_t)) \
    X(int, SteamAPI_ISteamMatchmaking_GetNumLobbyMembers, (void*, uint64_t)) \
    X(uint64_t, SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex, (void*, uint64_t, int)) \
    X(const char*, SteamAPI_ISteamMatchmaking_GetLobbyData, (void*, uint64_t, const char*)) \
    X(bool, SteamAPI_ISteamMatchmaking_SetLobbyData, (void*, uint64_t, const char*, const char*)) \
    X(const char*, SteamAPI_ISteamMatchmaking_GetLobbyMemberData, (void*, uint64_t, uint64_t, const char*)) \
    X(void, SteamAPI_ISteamMatchmaking_SetLobbyMemberData, (void*, uint64_t, const char*, const char*)) \
    X(void, SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess, (void*)) \
    X(bool, SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValueInt32, (void*, int, int32_t)) \
    X(int, SteamAPI_ISteamNetworkingMessages_SendMessageToUser, (void*, const void*, const void*, uint32_t, int, int)) \
    X(int, SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel, (void*, int, uint8_t**, int)) \
    X(bool, SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser, (void*, const void*)) \
    X(int, SteamAPI_ISteamNetworkingMessages_GetSessionConnectionInfo, (void*, const void*, void*, void*)) \
    X(void, SteamAPI_SteamNetworkingIdentity_SetSteamID64, (void*, uint64_t)) \
    X(uint64_t, SteamAPI_SteamNetworkingIdentity_GetSteamID64, (const void*)) \
    X(void, SteamAPI_SteamNetworkingMessage_t_Release, (void*))
#define X(ret, name, args) static ret(*name) args;
STEAM_API(X)
#undef X

constexpr char kKey[] = "metro_coop";  // lobby data: marks our lobbies, the value is kCoopProtocol
constexpr int kChannel = 33;           // of Steam's messages; the game itself sends none

static void *g_user, *g_friends, *g_match, *g_net;
static uint32_t g_app = 0;

static std::mutex g_mtx;  // for the four below, which any thread may use
static std::vector<std::function<void()>> g_todo;
static SteamLobby g_shown;
static std::vector<SteamFriend> g_friend_list;
static std::string g_problem = "Steam is not running.";
static std::atomic<uint64_t> g_friends_until{0};
static std::atomic<int> g_state{0};     // SteamLobby::State, for the session code
static std::atomic<bool> g_host{false};
static std::atomic<bool> g_started{false};
static std::atomic<int> g_leaves{0};    // asked to leave, not done yet
static std::atomic<int> g_ping{-1};

// Steam thread only
static SteamLobby g_lobby;
static uint64_t g_me = 0, g_id = 0, g_host_id = 0, g_entering = 0, g_invite = 0;
static std::set<uint64_t> g_invited;

// 240.0.0.<n> is player n: 1 = the lobby's host, then everybody else in the order they came. Kept when the lobby ends, so
// a running session survives a short loss of Steam's servers; a new lobby starts over.
static std::atomic<uint64_t> g_players[255];

static int player_number(uint64_t id) {
    for (int i = 1; i < 255 && g_players[i]; ++i) if (g_players[i] == id) return i;
    return 0;
}

struct Identity {  // SteamNetworkingIdentity
    uint8_t raw[136] = {};
    explicit Identity(uint64_t id) { SteamAPI_SteamNetworkingIdentity_SetSteamID64(raw, id); }
};

// --- the game's packets ---------------------------------------------------------------------------------------------

static decltype(&WSASendTo) g_send_orig = nullptr;
static decltype(&WSARecvFrom) g_recv_orig = nullptr;

static int WSAAPI send_hook(SOCKET s, LPWSABUF buf, DWORD count, LPDWORD sent, DWORD flags, const sockaddr* to, int to_len,
                            LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE done) {
    const uint8_t* ip = to ? (const uint8_t*)&((const sockaddr_in*)to)->sin_addr : nullptr;
    if (!ip || ip[0] != 240) return g_send_orig(s, buf, count, sent, flags, to, to_len, ov, done);
    uint8_t packet[4096];  // ENet's largest packet
    DWORD n = 0;
    for (DWORD i = 0; i < count && n + buf[i].len <= sizeof(packet); n += buf[i++].len) memcpy(packet + n, buf[i].buf, buf[i].len);
    // unreliable, at once, and a broken connection is set up again; what gets lost ENet sends again
    if (const uint64_t id = ip[3] < 255 ? g_players[ip[3]].load() : 0)
        SteamAPI_ISteamNetworkingMessages_SendMessageToUser(g_net, Identity(id).raw, packet, n, 0 | 1 | 32, kChannel);
    *sent = n;
    return 0;
}

static int WSAAPI recv_hook(SOCKET s, LPWSABUF buf, DWORD count, LPDWORD got, LPDWORD flags, sockaddr* from, LPINT from_len,
                            LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE done) {
    // SteamNetworkingMessage_t (64 bit): +0 data, +8 size, +0x10 the sender's identity
    for (uint8_t* m; from && g_players[1] && SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel(g_net, kChannel, &m, 1) == 1;) {
        const int size = *(int*)(m + 8), number = player_number(SteamAPI_SteamNetworkingIdentity_GetSteamID64(m + 0x10));
        const bool ok = number && size > 0 && (ULONG)size <= buf[0].len;
        if (ok) {
            memcpy(buf[0].buf, *(void**)m, size);
            *got = size;
            *flags = 0;
            auto* a = (sockaddr_in*)from;
            *a = {};
            a->sin_family = AF_INET;
            a->sin_port = htons(1000);  // the port the engine connects to
            a->sin_addr.s_addr = htonl(240u << 24 | number);
        }
        SteamAPI_SteamNetworkingMessage_t_Release(m);
        if (ok) return 0;
    }
    return g_recv_orig(s, buf, count, got, flags, from, from_len, ov, done);
}

// Changes one entry in the exe's import table, so only the game's own calls are redirected and not Steam's or ours.
template <class F> static bool patch_import(const char* dll, const char* name, F* to, F** orig) {
    uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    auto* nt = (IMAGE_NT_HEADERS*)(exe + ((IMAGE_DOS_HEADER*)exe)->e_lfanew);
    *orig = (F*)GetProcAddress(GetModuleHandleA(dll), name);
    for (auto* d = (IMAGE_IMPORT_DESCRIPTOR*)(exe + nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress); d->Name; ++d) {
        if (_stricmp((char*)exe + d->Name, dll)) continue;
        for (void** at = (void**)(exe + d->FirstThunk); *at; ++at) {
            DWORD old;
            if (*at != (void*)*orig || !VirtualProtect(at, sizeof(*at), PAGE_READWRITE, &old)) continue;
            *at = (void*)to;
            VirtualProtect(at, sizeof(*at), old, &old);
            return true;
        }
    }
    LOG_ERROR(std::string("steam: import not found: ") + name);
    return false;
}

// --- lobbies --------------------------------------------------------------------------------------------------------

static void fail(const std::string& why) {
    LOG_INFO("steam: " + why);
    coop_notice(why);
    g_lobby = {};
}

static void leave() {
    if (g_id) SteamAPI_ISteamMatchmaking_LeaveLobby(g_match, g_id);
    if (g_lobby.state) LOG_INFO("steam: left the lobby");
    g_id = 0;
    g_lobby = {};
    g_state = SteamLobby::None;
}

static void enter(bool host) {
    leave();
    void* utils = SteamAPI_SteamNetworkingUtils_SteamAPI_v004();
    SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess(utils);
    // Steam sends one player no more than 256 KB per second unless the game sets SendRateMin (10) and SendRateMax (11), both alike. A world has up to 710 KB, and the partner waits for it
    for (int rate : {10, 11})
        if (!SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValueInt32(utils, rate, 1 << 20)) LOG_WARN("steam: the send rate stays as it was");
    g_lobby.state = SteamLobby::Entering;
    g_lobby.host = host;
    g_entering = GetTickCount64();
    g_invited.clear();
}

static void await(int event, uint64_t call);  // on_event(event, ...) gets the answer to that call

static void join(uint64_t lobby) {
    LOG_INFO("steam: joining a lobby");
    enter(false);
    await(504, SteamAPI_ISteamMatchmaking_JoinLobby(g_match, lobby));
}

// Steam reports one lobby up to four times: "created" and "entered", each as the answer to our call and to everybody
static void entered(uint64_t lobby) {
    if (g_lobby.state != SteamLobby::Entering) {
        if (lobby != g_id) SteamAPI_ISteamMatchmaking_LeaveLobby(g_match, lobby);  // the player changed their mind meanwhile
        return;
    }
    g_id = lobby;
    const std::string mine = std::to_string(kCoopProtocol);
    if (g_lobby.host) {
        g_host_id = g_me;
        SteamAPI_ISteamMatchmaking_SetLobbyData(g_match, g_id, kKey, mine.c_str());
    } else {
        g_host_id = SteamAPI_ISteamMatchmaking_GetLobbyOwner(g_match, g_id);
        const std::string theirs = SteamAPI_ISteamMatchmaking_GetLobbyData(g_match, g_id, kKey);
        if (theirs != mine) {
            leave();
            return fail(theirs.empty() ? tr("That is not a lobby of the co-op mod.", "Это лобби не от кооп-мода.")
                                       : tr("The host has another version of the co-op mod.", "У хоста другая версия кооп-мода."));
        }
    }
    for (auto& p : g_players) p = 0;
    g_players[1] = g_host_id;
    g_lobby.state = SteamLobby::Open;
    LOG_INFO(std::string("steam: in a lobby as ") + (g_lobby.host ? "host" : "partner"));
}

static int places_of(uint64_t lobby) { return std::clamp(atoi(SteamAPI_ISteamMatchmaking_GetLobbyData(g_match, lobby, "places")), 2, 8); }
static void publish(const char* key, const std::string& value) {
    if (value != SteamAPI_ISteamMatchmaking_GetLobbyData(g_match, g_id, key))
        SteamAPI_ISteamMatchmaking_SetLobbyData(g_match, g_id, key, value.c_str());
}

static void refresh_lobby() {
    if (g_lobby.state == SteamLobby::Entering && GetTickCount64() - g_entering > 20000) fail(tr("Steam does not answer.", "Steam не отвечает."));
    if (!g_id) return;
    std::vector<SteamPlayer> players;
    for (int i = 0, n = SteamAPI_ISteamMatchmaking_GetNumLobbyMembers(g_match, g_id); i < n; ++i) {
        SteamPlayer p;
        p.id = SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex(g_match, g_id, i);
        p.name = SteamAPI_ISteamFriends_GetFriendPersonaName(g_friends, p.id);
        p.me = p.id == g_me;
        p.host = p.id == g_host_id;
        const char* ready = SteamAPI_ISteamMatchmaking_GetLobbyMemberData(g_match, g_id, p.id, "ready");  // null: just left
        p.ready = p.host || (ready && *ready == '1');
        for (int k = 1; !p.me && k < 255; ++k) {
            if (g_players[k] == p.id) break;
            if (!g_players[k]) { g_players[k] = p.id; break; }
        }
        players.insert(p.host ? players.begin() : players.end(), p);
    }
    if (players.empty() || !players[0].host) {
        leave();
        return fail(players.empty() ? tr("The connection to Steam is lost, and the lobby with it.", "Связь со Steam потеряна, лобби закрыто.")
                                    : tr("The host closed the lobby.", "Хост закрыл лобби."));
    }
    auto in = [](const std::vector<SteamPlayer>& list, uint64_t id) {
        return std::any_of(list.begin(), list.end(), [&](const SteamPlayer& p) { return p.id == id; });
    };
    for (auto& p : players) if (!p.me && !g_lobby.players.empty() && !in(g_lobby.players, p.id)) coop_notice(p.name + tr(" is in the lobby.", " вошёл в лобби."));
    for (auto& p : g_lobby.players) if (!in(players, p.id)) coop_notice(p.name + tr(" left the lobby.", " вышел из лобби."));
    g_lobby.players = std::move(players);

    if (!g_lobby.host) {
        const int state = atoi(SteamAPI_ISteamMatchmaking_GetLobbyData(g_match, g_id, "state"));
        g_lobby.state = state >= SteamLobby::Open && state <= SteamLobby::Running ? (SteamLobby::State)state : SteamLobby::Open;
        g_lobby.pick = SteamAPI_ISteamMatchmaking_GetLobbyData(g_match, g_id, "pick");
        g_lobby.rules = SteamAPI_ISteamMatchmaking_GetLobbyData(g_match, g_id, "rules");
        g_lobby.revive = *SteamAPI_ISteamMatchmaking_GetLobbyData(g_match, g_id, "revive") == '1';
        g_lobby.places = places_of(g_id);
        g_lobby.level = g_lobby.state == SteamLobby::Starting ? SteamAPI_ISteamMatchmaking_GetLobbyData(g_match, g_id, "level") : "";
        return;
    }
    static uint64_t loading = 0;
    const CoopStatus s = coop_status();
    const uint64_t now = GetTickCount64();
    if (s.phase == CoopPhase::Loading) loading = now;
    // Hosting begins a few seconds after the load. A level that runs longer without it is one the host plays alone.
    const bool starting = s.phase == CoopPhase::Loading || (s.phase == CoopPhase::Level && now - loading < 10000);
    g_lobby.state = s.host ? SteamLobby::Running : starting ? SteamLobby::Starting : SteamLobby::Open;
    publish("level", g_lobby.level = g_lobby.state == SteamLobby::Starting && s.for_partner ? s.level : "");  // not one that the host plays alone
    publish("state", std::to_string(g_lobby.state));
    publish("pick", g_lobby.pick);
    publish("rules", g_lobby.rules);
    publish("places", std::to_string(g_lobby.places));
    publish("revive", (g_lobby.revive = s.revive) ? "1" : "0");
}

// What friends see: "status" in Steam's "view game info", and all players as one group in the friends list. A line of text in
// that list needs one that the game's publisher has uploaded for it ("steam_display").
static void show(const char* key, const std::string& value) {
    static std::map<std::string, std::string> shown;
    if (std::string& was = shown[key]; was != value) SteamAPI_ISteamFriends_SetRichPresence(g_friends, key, (was = value).c_str());
}
static void show_all() {
    const bool on = g_show_steam, group = on && g_id;
    if (const std::string text = on ? presence_text() : ""; !on || !text.empty()) show("status", text);
    show("steam_player_group", group ? std::to_string(g_id) : "");
    show("steam_player_group_size", group ? std::to_string(g_lobby.players.size()) : "");
}

// An accepted invite waits until a level has finished loading, and a session of ours ends first.
static void follow_invite() {
    static uint64_t left_for = 0;
    if (!g_invite) return;
    const CoopPhase phase = coop_status().phase;
    if (phase == CoopPhase::Menu || phase == CoopPhase::Level) {
        left_for = 0;
        join(std::exchange(g_invite, 0));
    } else if (phase != CoopPhase::Loading && left_for != g_invite) {
        left_for = g_invite;
        coop_run("@leave");
    }
}

static int ping() {  // the highest: of the host to its guests, of a guest to the host
    int most = -1;
    for (int i = 1; i < 255 && g_players[i]; ++i) {
        const uint64_t id = g_players[i];
        int status[64] = {};  // SteamNetConnectionRealTimeStatus_t: state (3 = connected), ping in ms
        if (id != g_me && SteamAPI_ISteamNetworkingMessages_GetSessionConnectionInfo(g_net, Identity(id).raw, nullptr, status) == 3) most = (std::max)(most, status[1]);
    }
    return most;
}

static std::vector<SteamFriend> find_friends() {
    std::vector<SteamFriend> out;
    constexpr int kFriends = 4;  // k_EFriendFlagImmediate
    for (int i = 0, n = SteamAPI_ISteamFriends_GetFriendCount(g_friends, kFriends); i < n; ++i) {
        SteamFriend f;
        f.id = SteamAPI_ISteamFriends_GetFriendByIndex(g_friends, i, kFriends);
        if (!SteamAPI_ISteamFriends_GetFriendPersonaState(g_friends, f.id)) continue;  // offline
        f.name = SteamAPI_ISteamFriends_GetFriendPersonaName(g_friends, f.id);
        f.invited = g_invited.count(f.id) != 0;
        struct { uint64_t game; uint32_t ip; uint16_t port, query; uint64_t lobby; } info = {};  // FriendGameInfo_t
        f.in_game = SteamAPI_ISteamFriends_GetFriendGamePlayed(g_friends, f.id, &info) && (info.game & 0xFFFFFF) == g_app;
        if (f.in_game && info.lobby && info.lobby != g_id) {
            // the answer to this question is there at one of the next refreshes
            SteamAPI_ISteamMatchmaking_RequestLobbyData(g_match, info.lobby);
            if (std::to_string(kCoopProtocol) == SteamAPI_ISteamMatchmaking_GetLobbyData(g_match, info.lobby, kKey) &&
                SteamAPI_ISteamMatchmaking_GetNumLobbyMembers(g_match, info.lobby) < places_of(info.lobby))
                f.lobby = info.lobby;
        }
        out.push_back(f);
    }
    auto rank = [](const SteamFriend& f) { return f.lobby ? 0 : f.in_game ? 1 : 2; };
    std::stable_sort(out.begin(), out.end(), [&](auto& a, auto& b) {
        return rank(a) != rank(b) ? rank(a) < rank(b) : _stricmp(a.name.c_str(), b.name.c_str()) < 0;
    });
    return out;
}

// --- Steam's thread -------------------------------------------------------------------------------------------------

static void on_event(int id, const uint8_t* p) {
    const uint64_t first = *(const uint64_t*)p;
    if (id == 333) {  // GameLobbyJoinRequested_t { lobby, friend }: an invite accepted, or "Join Game" in the friends list
        if (first != g_id) g_invite = first;
    } else if (id == 513) {  // LobbyCreated_t { int result; uint64 lobby }
        if (*(const int*)p == 1) entered(*(const uint64_t*)(p + 8));
        else if (g_lobby.state == SteamLobby::Entering) fail("Steam could not create a lobby (code " + std::to_string(*(const int*)p) + ").");
    } else if (id == 504) {  // LobbyEnter_t { uint64 lobby; uint32 permissions; bool locked; uint32 response }
        const uint32_t answer = *(const uint32_t*)(p + 16);
        if (answer == 1) entered(first);
        else if (g_lobby.state == SteamLobby::Entering)
            fail(answer == 2 ? "That lobby does not exist any more." : answer == 4 ? "That lobby is full."
                             : "Steam did not let you into the lobby (code " + std::to_string(answer) + ").");
    } else if (id == 1251) {  // SteamNetworkingMessagesSessionRequest_t { identity }: only from players of our lobby
        refresh_lobby();
        if (player_number(SteamAPI_SteamNetworkingIdentity_GetSteamID64(p)))
            SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser(g_net, p);
    } else if (id == 1252) {  // SteamNetworkingMessagesSessionFailed_t { SteamNetConnectionInfo_t }
        LOG_WARN("steam: connection lost, reason " + std::to_string(*(const int*)(p + 180)) + " " + std::string((const char*)p + 184, strnlen((const char*)p + 184, 128)));
    }
}

struct Callback {  // CCallbackBase as steam_api64.dll expects it; the game's own have the same layout (vtable RVA 0xE24BD0)
    Callback(int id, int bytes) : id(id), bytes(bytes) {}
    virtual void result(void* data, bool failed, uint64_t) { if (!failed) event(data); }
    virtual void event(void* data) { on_event(id, (const uint8_t*)data); }
    virtual int size() { return bytes; }
    uint8_t flags = 0;
    int id, bytes;
};
static Callback g_callbacks[] = {{333, 16}, {504, 24}, {513, 16}, {1251, 136}, {1252, 696}};
static Callback g_answers[] = {{504, 24}, {513, 16}};
static void await(int event, uint64_t call) {
    for (Callback& c : g_answers) if (c.id == event && call) SteamAPI_RegisterCallResult(&c, call);
}

static void (*g_run_orig)() = nullptr;
static bool g_mock = false;

// False when it cannot work in this game.
static bool frame() {
    static uint64_t next = 0, next_friends = 0;
    if (g_mock) SteamAPI_RunCallbacks();
    if (!g_started) {  // the game has called SteamAPI_Init before it runs callbacks
        g_user = SteamAPI_SteamUser_v023();
        g_friends = SteamAPI_SteamFriends_v018();
        g_match = SteamAPI_SteamMatchmaking_v009();
        g_net = SteamAPI_SteamNetworkingMessages_SteamAPI_v002();
        void* utils = SteamAPI_SteamUtils_v010();
        if (!g_user || !g_friends || !g_match || !g_net || !utils) return true;
        g_app = SteamAPI_ISteamUtils_GetAppID(utils);
        g_me = SteamAPI_ISteamUser_GetSteamID(g_user);
        if (!patch_import("WS2_32.dll", "WSASendTo", &send_hook, &g_send_orig) || !patch_import("WS2_32.dll", "WSARecvFrom", &recv_hook, &g_recv_orig))
            return false;
        for (Callback& c : g_callbacks) SteamAPI_RegisterCallback(&c, c.id);
        g_started = true;
        LOG_INFO("steam: ready");
        // Steam starts the game like this when the player accepts an invite or clicks "Join Game" while it is not running
        if (const char* at = strstr(GetCommandLineA(), "+connect_lobby ")) g_invite = strtoull(at + 15, nullptr, 10);
    }
    std::vector<std::function<void()>> todo;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        todo.swap(g_todo);
    }
    for (auto& f : todo) f();
    const uint64_t now = GetTickCount64();
    if (now >= next || !todo.empty()) {
        next = now + 250;
        follow_invite();
        refresh_lobby();
        show_all();
        g_ping = ping();
        std::lock_guard<std::mutex> lk(g_mtx);
        g_problem = SteamAPI_ISteamUser_BLoggedOn(g_user) ? "" : "offline";
        g_shown = g_lobby;
        g_state = g_lobby.state;
        g_host = g_lobby.host;
    }
    if (now < g_friends_until && now >= next_friends) {
        next_friends = now + 2000;
        std::vector<SteamFriend> list = find_friends();
        std::lock_guard<std::mutex> lk(g_mtx);
        g_friend_list = std::move(list);
    }
    return true;
}

static void run_hook() {
    static std::atomic_flag busy = ATOMIC_FLAG_INIT;  // the game calls this from its main loop and from its loader
    static bool works = true;
    if (busy.test_and_set()) return;
    g_run_orig();
    if (works) works = frame();
    busy.clear();
}

void steam_tick() {
    static bool done = false;
    HMODULE game = done ? nullptr : GetModuleHandleA("steam_api64.dll"), dll = game;
    if (!game && !done) {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_problem = "no_steam";
    }
    if (!game) return;
    done = true;
    char mock[MAX_PATH] = {};  // tests: a stand-in for Steam, two copies on one PC are two players then (tests/steam_mock.cpp)
    if (GetEnvironmentVariableA("METRO_COOP_STEAM_MOCK", mock, sizeof(mock))) g_mock = true, dll = LoadLibraryA(mock);
    std::string missing = dll ? "" : "the mock";
#define X(ret, name, args) if (dll && !(name = (ret(*) args)GetProcAddress(dll, #name))) missing = #name;
    STEAM_API(X)
#undef X
    void* run = (void*)GetProcAddress(game, "SteamAPI_RunCallbacks");
    if (missing.empty() && run && MH_CreateHook(run, (LPVOID)&run_hook, (LPVOID*)&g_run_orig) == MH_OK && MH_EnableHook(run) == MH_OK) return;
    LOG_ERROR("steam: can't use steam_api64.dll, missing: " + missing);
    std::lock_guard<std::mutex> lk(g_mtx);
    g_problem = "old_api";
}

// --- for the menu and the session code ------------------------------------------------------------------------------

static void later(std::function<void()> f) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_started) g_todo.push_back(std::move(f));
}

std::string steam_problem() {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_problem == "offline") return tr("Steam is offline.", "Steam не в сети.");
    if (g_problem == "no_steam") return tr("Lobbies need the game from Steam.", "Для лобби нужна версия игры из Steam.");
    if (g_problem == "old_api") return tr("The game's steam_api64.dll is too old for lobbies.", "Файл steam_api64.dll игры слишком старый для лобби.");
    if (g_problem == "Steam is not running.") return tr("Steam is not running.", "Steam не запущен.");
    return g_problem;
}

SteamLobby steam_lobby() {
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_shown;
}

std::vector<SteamFriend> steam_friends() {
    g_friends_until = GetTickCount64() + 3000;
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_friend_list;
}

void steam_create_lobby() {
    later([] {
        if (g_lobby.state) return;
        LOG_INFO("steam: creating a lobby");
        enter(true);
        await(513, SteamAPI_ISteamMatchmaking_CreateLobby(g_match, 1, g_lobby.places = coop_status().places));  // k_ELobbyTypeFriendsOnly
    });
}
void steam_join_lobby(uint64_t lobby) {
    later([=] { join(lobby); });
}
void steam_leave_lobby() {
    if (!g_started) return;
    ++g_leaves;
    later([] {
        leave();
        --g_leaves;
    });
}
void steam_set_ready(bool ready) {
    later([=] { if (g_id) SteamAPI_ISteamMatchmaking_SetLobbyMemberData(g_match, g_id, "ready", ready ? "1" : "0"); });
}
void steam_set_pick(const std::string& text, const std::string& rules) {
    later([=] {
        if (g_lobby.host) g_lobby.pick = text, g_lobby.rules = rules;
    });
}
void steam_invite(uint64_t friend_id) {
    later([=] { if (g_id && SteamAPI_ISteamMatchmaking_InviteUserToLobby(g_match, g_id, friend_id)) g_invited.insert(friend_id); });
}
void steam_invite_overlay() {
    later([] { if (g_id) SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialog(g_friends, g_id); });
}

void steam_drop_packets() {
    for (uint8_t* m; g_started && SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel(g_net, kChannel, &m, 1) == 1;)
        SteamAPI_SteamNetworkingMessage_t_Release(m);
}
bool steam_in_lobby() { return g_state >= SteamLobby::Open; }
int steam_ping() { return g_ping; }
bool steam_host_runs() { return g_state == SteamLobby::Running && !g_host && !g_leaves; }

}  // namespace metro_coop
