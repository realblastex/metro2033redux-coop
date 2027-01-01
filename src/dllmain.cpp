// metro_coop.dll entry point. Loads the per-install config, starts our log + the engine log capture, installs the
// engine hooks (engine.cpp), then runs a 16 ms loop that executes `exec_on_start` and logs a heartbeat every ~10 s.
//
// Players have this DLL as <game dir>\dinput8.dll. The game imports one function from the DirectInput DLL of that name, so
// Windows loads ours with it, and the game starts from Steam as always (its DRM is left alone, see wait_for_code()). Two
// copies on one PC need the launcher, which injects metro_coop.dll.
//
// Mod folder = <game dir>\metro_coop\ (with the launcher: the folder that holds metro_coop.dll):
//   metro_coop.ini  config (created with defaults on first run; the launcher writes mode/join_address/engine_bind_port)
//   metro_coop.log  our log (heartbeat, @-command results)
//   engine.log      every line the engine logs, timestamped
#include <windows.h>
#include <unknwn.h>
#include <atomic>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "display.h"
#include "engine.h"
#include "lan.h"
#include "lang.h"
#include "logger.h"
#include "presence.h"
#include "status.h"
#include "steam.h"
#include "ui.h"

namespace metro_coop {

struct Config {
    std::string exec_on_start;      // ';'-separated engine console commands and @-commands (see docs/DEVELOPING.md)
    uint32_t exec_delay_s = 5;      // delay after injection before exec_on_start starts
    bool keep_active = true;        // keep a session running while the window is unfocused (network play needs this)
    uint32_t fps_limit = 0;         // frames per second at most, 0 = no limit
    uint16_t engine_bind_port = 0;  // 0 = engine default 1000; e.g. 1001 for a second instance on the same PC
    std::string join_address;       // the host joined last
    std::string player_name;        // shown in the game list of other players; empty = the name in the store
    int max_players = 3;            // for so many is a game that this one hosts, the host included
    std::string mode;               // set by the launcher: "host" = host once a level is loaded, "join" = join join_address
                                    // once the main menu is up; empty = the player uses the co-op menu
};

static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

// "key = value" lines; lines starting with ';' or '#' are comments (values may contain ';').
static Config load_config(const std::string& path) {
    Config c;
    std::ifstream in(path);
    if (!in) {
        std::ofstream out(path);
        // [coop] lets the launcher use Get/WritePrivateProfileString; load_config skips the section line (no '=')
        out << "[coop]\n; Metro 2033 Redux co-op - docs/DEVELOPING.md in the repository explains the settings\n"
               "exec_on_start = \nexec_delay_s = 5\nkeep_active = true\nengine_bind_port = 0\n"
               "join_address = \nmode = \nmenu_key = F7\nplayer_name = \nlanguage = auto\ndiscord_status = true\nsteam_status = true\nepic_status = true\nrevive = false\nraw_mouse = true\n";
        return c;
    }
    for (std::string line; std::getline(in, line);) {
        line = trim(line);
        size_t eq = line.find('=');
        if (line.empty() || line[0] == ';' || line[0] == '#' || eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        if (k == "exec_on_start") c.exec_on_start = v;
        else if (k == "exec_delay_s") c.exec_delay_s = (uint32_t)strtoul(v.c_str(), nullptr, 0);
        else if (k == "keep_active") c.keep_active = v == "true" || v == "1";
        else if (k == "fps_limit") c.fps_limit = (uint32_t)strtoul(v.c_str(), nullptr, 0);
        else if (k == "engine_bind_port") c.engine_bind_port = (uint16_t)strtoul(v.c_str(), nullptr, 0);
        else if (k == "join_address") c.join_address = v;
        else if (k == "player_name") c.player_name = v;
        else if (k == "max_players") c.max_players = atoi(v.c_str());
        else if (k == "mode") c.mode = v;
    }
    return c;
}

static std::atomic<bool> g_running{false};
static std::string instance_dir();

// Runs exec_on_start one command at a time. Handled here: "@wait <s>", "@wait_log <text> [timeout_s]" (until an
// engine log line contains <text>, default 120 s) and "@skip_video [timeout_s]" (pad A every second until the engine
// logs "^skip_video") and "@pass_title" (past the intro video and the title screen, if we are not already). Everything
// else goes to engine_exec (console commands and the other @-commands).
static std::atomic<bool> g_passing_title{false};  // "@pass_title" is at work
bool coop_passing_title() { return g_passing_title; }

class ExecRunner {
public:
    bool host_next = false;  // "@host_next": run "@host" as soon as a story level runs (main loop)

    explicit ExecRunner(Config& c) : cfg_(c), cmds_(c.exec_on_start), next_ms_(GetTickCount64() + c.exec_delay_s * 1000ull) {}

    void tick() {
        uint64_t now = GetTickCount64();
        if (wait_deadline_) {
            if (engine_wait_log_hit() || (now >= wait_deadline_ && !engine_loads())) {  // a slow PC may need longer for a level
                LOG_INFO(std::string("exec: log wait ") + (engine_wait_log_hit() ? "done" : "TIMED OUT"));
                wait_deadline_ = next_press_ = 0;
                engine_wait_log("");
            } else if (next_press_ && now >= next_press_) {
                engine_exec("@pad 1000 0 0 200");
                next_press_ = now + 1000;
            }
            return;
        }
        if (g_passing_title) {
            // The first key at the title screen loads the player's profile (settings, key bindings, saves) and counts as the
            // first level start. "Use" (E) also skips the intro video before it.
            if (engine_level_starts()) { g_passing_title = false; next_ms_ = now + 1000; }
            else if (now >= next_ms_) { engine_exec("@awake"); ui_press_key(0x12, 100); next_ms_ = now + 1500; }
            return;
        }
        while (now >= next_ms_ && pos_ < cmds_.size()) {
            size_t q = cmds_.find(';', pos_);
            if (q == std::string::npos) q = cmds_.size();
            std::string c = trim(cmds_.substr(pos_, q - pos_));
            pos_ = q + 1;
            // macros: "@host" (on a loaded single-player level), "@join <ip>", "@leave" and "@reload" expand in place
            std::string macro;
            // "gamesave coop_session" first: what "@reload" loads until the first checkpoint while hosting. "@host_again" comes right
            // from a save: writing it anew let a script of l36 that starts a loop with every load run once more after each death.
            // a second time would throw out a partner who has just come in
            if (c == "@host" && engine_hosts_here()) { LOG_INFO("this level is hosted already"); continue; }
            if (c == "@host" || c == "@host_again")
                macro = std::string("@title Metro Redux [host];@place left;") + (c == "@host" ? "gamesave coop_session;@wait_log total : gamesave 5;" : "") + "@net_host;@link_actor";
            else if (c.rfind("@join ", 0) == 0 && engine_client_in_session())
                macro = "disconnect;@follow_done;@wait 0.5;" + c;  // a second "connect" from inside a session crashes (RVA 0x2721EC)
            else if (c.rfind("@join ", 0) == 0) {
                cfg_.join_address = trim(c.substr(6));  // for joining again later
                if (cfg_.join_address != kSteamHost)
                    WritePrivateProfileStringA("coop", "join_address", cfg_.join_address.c_str(), (instance_dir() + "metro_coop.ini").c_str());
                macro = "@title Metro Redux [client];@connect " + cfg_.join_address +
                        ";@wait_log mapstate_loaded_and_waiting 60;@mp 1;@wait 0.2;@finish_load;@unpause_all;@place right";
            } else if (c == "@leave" || c == "@reload") {
                // To the main menu. A bare "disconnect" leaves the player in the console, and "change_map" (the game's own
                // "quit to main menu") crashes after a failed join (RVA 0x6B8032). The rest passes "press start", which the
                // engine skips ("mapstate_running" at once) when the player came from that menu entry.
                if (!engine_level_starts()) continue;  // still at the title screen: nothing has started yet
                // While a level loads all this waits for its end, so wait for the menu's own load and not for just any.
                macro = "@nowait;disconnect;@follow_done;server;map 2033\\000;@wait_log maps\\2033\\000 120;@wait_log : mapstate_ 30;@finish_load;@unpause_all";
                if (const std::string video = c == "@leave" ? std::exchange(ui_end_video(), "") : ""; !video.empty()) macro += ";r_video " + video;  // needs a level to show in
                macro = (c == "@leave" ? "@bye;@wait 0.3;" : "@wait 0.1;") + macro;  // "disconnect" drops what is not sent yet
                // The host's last checkpoint, and host again. Loading it right in the session crashes (RVA 0x3175A, FINDINGS 6).
                // With others in the session it stands still until they are back.
                if (c == "@reload") {
                    const CoopStatus st = coop_status();
                    const std::string rules = st.difficulty < 0 ? "" : "g_game_difficulty " + std::to_string(st.difficulty) + ";";  // the menu in between has the player's own
                    macro += (st.players > 1 ? ";@lobby 120 " + std::to_string(st.players - 1) : "") + ";@own_saves;" + rules + "gameload " + ui_newest_save() + ";@wait_log mapstate_loaded_and_waiting 60;@wait 1;@finish_load;@wait 1;@unpause_all;@host_again";
                }
            } else if (c == "@finish_load" && engine_reads_save()) macro = "@wait 0.1;" + c;  // a save follows right after its level
            if (!macro.empty()) {
                if (pos_ > cmds_.size()) pos_ = cmds_.size();  // macro was the last command
                cmds_.insert(pos_, macro + ";");
                continue;
            }
            if (c.rfind("@wait ", 0) == 0) { next_ms_ = now + (uint64_t)(atof(c.c_str() + 6) * 1000); return; }
            bool skip = c.rfind("@skip_video", 0) == 0;
            if (skip || c.rfind("@wait_log ", 0) == 0) {
                std::string text = skip ? "^skip_video" : c.substr(10);
                unsigned timeout = 120;
                if (skip) {
                    if (c.size() > 12) timeout = atoi(c.c_str() + 12);
                } else if (size_t sp = text.find_last_of(' ');
                           sp != std::string::npos && sp + 1 < text.size() &&
                           text.find_first_not_of("0123456789", sp + 1) == std::string::npos) {
                    timeout = atoi(text.c_str() + sp + 1);  // trailing number = timeout
                    text.resize(sp);
                }
                LOG_INFO("exec: waiting for log '" + text + "' (" + std::to_string(timeout) + " s)");
                engine_wait_log(text);
                wait_deadline_ = now + timeout * 1000ull;
                next_press_ = skip ? now : 0;
                return;
            }
            char* end = nullptr;
            if (c == "@host_next") host_next = true;
            else if (c == "@pass_title") {
                g_passing_title = !engine_level_starts(); next_ms_ = now + 500; if (g_passing_title) return;
                engine_exec("skip_video");  // the main menu's idle video would cover the loading screen
            }
            else if (c == "@hb") { LOG_INFO("heartbeat: " + engine_stats()); engine_log_acts_again(); }  // tests: state now, not at the next 10 s beat
            else if (c == "@steam create") steam_create_lobby();  // tests: the lobby without the menu
            else if (c == "@steam join") { for (auto& f : steam_friends()) if (f.lobby) { steam_join_lobby(f.lobby); break; } }
            else if (c == "@steam ready") steam_set_ready(true);
            else if (c == "@steam invite") { for (auto& f : steam_friends()) if (f.in_game) steam_invite(f.id); }
            else if (c.rfind("@key ", 0) == 0) {  // "@key <code hex> <ms> [delay ms]"
                const uint32_t key = strtoul(c.c_str() + 5, &end, 16), ms = strtoul(end, &end, 10);
                ui_press_key(key, ms, strtoul(end, nullptr, 10));
            } else if (c.rfind("@mouse ", 0) == 0) {  // tests: "@mouse <x> <y>" in the co-op menu
                const float x = strtof(c.c_str() + 7, &end);
                ui_move_mouse(x, strtof(end, nullptr));
            }
            else if (!c.empty()) engine_exec(c);
        }
    }

    bool idle() const { return pos_ >= cmds_.size() && !wait_deadline_ && !g_passing_title; }

    // runs right after the command in progress (a running @wait / @wait_log finishes first)
    void insert_next(const std::string& c) {
        if (pos_ > cmds_.size()) pos_ = cmds_.size();
        cmds_.insert(pos_, c + ";");
    }

    // runs after whatever is still queued (hotkeys)
    void push(const std::string& c) {
        if (pos_ > cmds_.size()) pos_ = cmds_.size();
        if (!cmds_.empty() && cmds_.back() != ';') cmds_ += ';';
        cmds_ += c;
    }

    // forgets everything queued, a running "@wait_log" included
    void clear() {
        cmds_.clear();
        pos_ = 0;
        next_ms_ = wait_deadline_ = next_press_ = 0;
        engine_wait_log("");
        host_next = g_passing_title = false;
    }

private:
    Config& cfg_;
    std::string cmds_;
    size_t pos_ = 0;
    uint64_t next_ms_, wait_deadline_ = 0, next_press_ = 0;
};

static std::mutex g_run_mtx;
static std::string g_run_queue;  // coop_run() -> main loop
void coop_run(const std::string& commands) {
    std::lock_guard<std::mutex> lk(g_run_mtx);
    g_run_queue += commands + ";";
}

static HMODULE g_module = nullptr;

static std::string module_path(HMODULE m) {
    char path[MAX_PATH] = {};
    GetModuleFileNameA(m, path, MAX_PATH);
    return path;
}

static bool g_installed = false;  // we are <game dir>\dinput8.dll, here from the start; else the launcher injected us

// The mod folder with a trailing backslash: config and logs.
static std::string instance_dir() {
    const std::string dll = module_path(g_module), dir = dll.substr(0, dll.find_last_of("\\/") + 1);
    g_installed = !_stricmp(dll.c_str() + dir.size(), "dinput8.dll");
    return g_installed ? dir + "metro_coop\\" : dir;
}

// The exe of the Next-Gen update, by its PE header: every address in this mod is for that one. Steam's copy is encrypted on
// disk but the same in memory once its DRM has let the player in. Epic Games and GOG have the same one without the DRM's section.
static bool supported_exe() {
    const uint8_t* exe = (uint8_t*)GetModuleHandleA(nullptr);
    auto* nt = (IMAGE_NT_HEADERS*)(exe + ((IMAGE_DOS_HEADER*)exe)->e_lfanew);
    const DWORD size = nt->OptionalHeader.SizeOfImage;
    return nt->FileHeader.TimeDateStamp == 0x6ADB4A67 && (size == 0x15A9000 || size == 0x156F000);
}

// Until the game's code is readable (the first bytes of its real entry point, RVA 0x615F28), which Steam's DRM can delay by
// starting Steam first; then as long as in the tested builds, so that the game has finished starting before we hook it.
static void wait_for_code() {
    static const uint8_t entry[] = {0x48, 0x83, 0xEC, 0x28, 0xE8, 0x4F, 0x04, 0x00, 0x00};
    while (memcmp((uint8_t*)GetModuleHandleA(nullptr) + 0x615F28, entry, sizeof(entry))) Sleep(50);
    Sleep(g_installed ? 5000 : 2000);
}

static DWORD WINAPI main_thread(LPVOID) {
    const std::string dir = instance_dir(), exe = module_path(nullptr);
    if (_stricmp(exe.c_str() + exe.find_last_of("\\/") + 1, "metro.exe")) return 0;  // some other program of that folder
    CreateDirectoryA(dir.c_str(), nullptr);
    Logger::instance().init(dir + "metro_coop.log");
    LOG_INFO("metro_coop starting in " + exe + ", version " COOP_VERSION);
    if (!supported_exe()) {
        LOG_ERROR("this metro.exe is not the supported build");
        const wchar_t* msg = system_lang() == Lang::Ru
            ? L"Кооп-мод не знает эту версию игры и останется выключен. Требуется обновление Next-Gen для Metro 2033 Redux.\n\nЧтобы играть без мода, удалите dinput8.dll из папки с игрой."
            : L"The co-op mod does not know this version of the game, so it stays off. It needs the Next-Gen update of Metro 2033 Redux.\n\nTo play without the mod, delete dinput8.dll from the game folder.";
        MessageBoxW(nullptr, msg, L"Metro 2033 Redux co-op", MB_ICONWARNING | MB_SETFOREGROUND);
        return 0;
    }
    Config cfg = load_config(dir + "metro_coop.ini");
    lang_init(dir + "metro_coop.ini");
    LOG_INFO("exec_on_start: '" + cfg.exec_on_start + "' after " + std::to_string(cfg.exec_delay_s) + " s");

    wait_for_code();
    if (!engine_init(dir + "engine.log")) {
        LOG_ERROR("engine_init failed");
        return 0;
    }
    engine_set_bind_port(cfg.engine_bind_port);
    if (cfg.keep_active) engine_keep_active(!g_installed);
    display_init(dir + "metro_coop.ini");  // the launcher's test copies: the game had started before us
    engine_set_fps_limit(cfg.fps_limit);
    engine_set_max_players(cfg.max_players);
    lan_init(cfg.player_name, cfg.engine_bind_port ? cfg.engine_bind_port : 1000);
    ui_init(dir + "metro_coop.ini");
    if (g_installed) presence_init();  // not from the launcher's test copies: they would show on the tester's profile

    ExecRunner exec(cfg);
    // shortcut: "host at the first level start after the menu" assumes injection before the menu loads (the launcher
    // injects ~3 s after launch, the menu comes ~14 s later); if injection is late, host from the co-op menu
    bool auto_done = cfg.mode != "host" && cfg.mode != "join";
    // tests: host from this save. Past the title screen, then gameload; the auto host below fires once the level runs.
    char load[64] = {};
    if (cfg.mode == "host" && GetEnvironmentVariableA("METRO_COOP_LOAD", load, sizeof(load)))
        exec.push("@pass_title;gameload " + std::string(load) + ";@wait_log mapstate_loaded_and_waiting 30;@wait 1;@finish_load");
    if (!auto_done) LOG_INFO("mode: " + cfg.mode);
    uint64_t dead_since = 0;    // host: its player or the partner's is dead
    int hosted_level = 0;       // host: level starts counted when this game last hosted
    bool in_session = false;    // client: in a session that nobody ended, so join again when the host is gone
    uint64_t join_until = 0;    // client: keep asking the host until then
    uint64_t asked = 0;         // client: when it asked last
    bool answered = false;      // client: the host answered that and its level loads
    uint64_t follow_since = 0;  // client: waits for the host's next level
    uint64_t ahead = 0;         // partner in a Steam lobby: when the host was last seen loading its level
    bool leaving = false;       // "@leave" or "@reload" runs, the session it ends is still there
    // What the player, the menu or a test asks for. What ends the session also drops all that is queued or would bring it back.
    auto run = [&](std::string c) {
        if (size_t at = (std::max)({c.rfind("@leave") + 1, c.rfind("@reload") + 1, c.rfind("@bye") + 1})) {  // npos + 1 = 0
            c.erase(0, at - 1);
            LOG_INFO("ending the session: " + c);
            if (c.rfind("@leave", 0) == 0) steam_leave_lobby();
            else if (c.rfind("@reload", 0) == 0 && !dead_since) engine_tell_death(0);  // LAST CHECKPOINT: the partner then asks for the new game 5 s sooner
            exec.clear();
            in_session = false;
            auto_done = leaving = true;
            hosted_level = 0;
            join_until = dead_since = follow_since = 0;
        }
        exec.push(c);
    };
    g_running = true;
    for (uint64_t tick = 1; g_running; ++tick) {
        uint64_t now = GetTickCount64();
        // the menu is the 1st level start, but only once someone presses a key at the title screen ("@pass_title")
        if (!auto_done && (cfg.mode == "join" || engine_level_starts() >= 2)) {
            auto_done = true;
            LOG_INFO("auto " + cfg.mode);
            if (cfg.mode == "host") exec.insert_next("@wait 2;@unpause_all;@host");
            else join_until = now + 180000;
        }
        if (exec.host_next) {
            static bool loading = false;
            const CoopPhase phase = coop_status().phase;
            // a level the player picked in the game's own menu: it waits for the partner like the ones from ours
            if (phase == CoopPhase::Loading && !loading) engine_exec("@lobby -1 " + std::to_string((std::max)((int)steam_lobby().players.size() - 1, 1)));
            loading = phase == CoopPhase::Loading;
            if (phase == CoopPhase::Level || phase == CoopPhase::Waiting) {
                exec.host_next = false;
                exec.push("@wait 1;@host");
            }
        }
        // Host: a player died, whoever it is. All go back: load the newest save, a checkpoint this game wrote while hosting
        // ("coop_auto_save", written loadable since FINDINGS 6) or "coop_session" (written by @host). The clients lose the host and
        // join again (below).
        if (const int who = leaving ? 0 : engine_who_died()) {
            if (!dead_since) dead_since = now, engine_tell_death(who);
            if (now - dead_since > 4000) run("@reload");
        } else dead_since = 0;
        // Host: a story level change ("change_map") keeps the network session but loads a new level, so host again
        // there (new "coop_session" save, slot 0 linked to the new level's player). The client follows, see below.
        if (exec.idle()) leaving = false;  // not before: a join that was already under way can still get in while we leave
        if (engine_hosting() && !leaving) {
            int ls = engine_level_starts();
            if (!hosted_level) hosted_level = ls;
            else if (ls > hosted_level) {
                hosted_level = ls;
                LOG_INFO("new level while hosting: hosting again");
                exec.push("@unpause_all;@host;@wait 0.2;@level_ready");  // clients follow on @level_ready
            }
        }
        // Client: the host changed the level. Once it says the new level is hosted, join again (that loads the host's world).
        if (!engine_level_following()) follow_since = 0;
        if (!leaving && engine_level_ready()) {
            LOG_INFO("host's new level is ready: rejoining");
            in_session = false;
            join_until = now + 180000;
            asked = 0;
        } else if (engine_level_following()) {
            if (!follow_since) follow_since = now;
            if (now - follow_since > 240000 && !ahead) in_session = false, join_until = now + 180000;  // in a lobby we know what the host does, see below
        } else if (engine_client_in_session()) in_session = !leaving, join_until = 0;
        else if (in_session) {  // the host is gone without a goodbye: it loads its last checkpoint, or it crashed
            const bool died = engine_host_reloads();
            if (!died) coop_notice(tr("The host's game is gone. You join again as soon as it is back.", "Игра хоста пропала. Вы подключитесь снова, как только она вернётся."));
            in_session = answered = false;
            join_until = now + 180000;
            // it is back within seconds, and one "connect" keeps knocking for 6.4 s. Our copy of its next level has to go first
            asked = coop_status().phase == CoopPhase::Loading ? 0 : died ? now - 5000 : now;
        }
        // partner in a Steam lobby: while the host's level loads, load it here as well. Once it runs, join it. Both only when nothing else is going on here
        if (steam_in_lobby() && !join_until && !in_session && !engine_client_in_session() && exec.idle()) {
            const SteamLobby lobby = steam_lobby();
            const bool busy = engine_level_following() || coop_status().phase == CoopPhase::Loading;
            if (!lobby.host && ui_level_known(lobby.level)) {
                if (!ahead && !busy) exec.push("@pass_title;@own_saves;@ahead 2033\\" + lobby.level), cfg.join_address = kSteamHost;
                ahead = now;
            } else if (steam_host_runs() && (!busy || engine_loaded_ahead())) {
                LOG_INFO("the lobby's host plays: joining");
                cfg.join_address = kSteamHost;
                join_until = now + 180000;
                asked = ahead = 0;
            } else if (ahead && !steam_host_runs() && now - ahead > 15000) {
                if (engine_level_following()) coop_notice(tr("The host did not start the game.", "Хост не запустил игру.")), run("@leave");
                ahead = 0;
            }
        }
        if (ahead && !steam_in_lobby() && exec.idle()) {  // the lobby closed meanwhile
            if (engine_level_following()) run("@leave");
            ahead = 0;
        }
        if (const int why = engine_refused(); why == 1 || (why && !join_until)) {  // else we ask again anyway
            coop_notice(why == 1 ? tr("That game has no free place.", "В этой игре нет свободных мест.") : tr("The host's next level still loads. Try again in a moment.", "Следующий уровень хоста ещё загружается. Попробуйте через минуту."));
            run("@leave");
        }
        if (join_until && cfg.join_address == kSteamHost && !steam_in_lobby()) run("@leave");  // the lobby is closed: nobody to wait for
        else if (join_until && now > join_until) {
            coop_notice(tr("The host does not answer any more.", "Хост больше не отвечает."));
            run("@leave");
        } else if (join_until) {
            // an unanswered "connect" gives up after 6.4 s; after an answer the level loads and then our body has to arrive
            const CoopPhase phase = coop_status().phase;
            if ((phase == CoopPhase::Loading || phase == CoopPhase::Waiting) && asked && exec.idle()) answered = true;  // else our own copy of the level still loads, and "connect" waits for that
            if (phase == CoopPhase::Loading && asked) asked = now, join_until = (std::max)(join_until, now + 60000);
            if (!engine_level_starts() && asked) asked = now;  // "@pass_title" still runs
            // in a lobby we know when the host is back; connects sent before would wait in Steam's queue and disturb the next one
            if (now - asked > (answered ? 30000 : 8000) && (cfg.join_address != kSteamHost || steam_host_runs())) {
                LOG_INFO("asking the host: " + cfg.join_address);
                asked = now;
                answered = false;
                exec.clear();
                exec.push("@pass_title;disconnect;@follow_done;@wait 0.5;@join " + cfg.join_address);
            }
        }
        // tests: a cmd.txt written next to the DLL runs like exec_on_start, then it is deleted (write it elsewhere and
        // rename it into place, so it is never read half-written)
        if (tick % 15 == 0) {
            std::string file = dir + "cmd.txt", all;
            if (std::ifstream in(file); in)
                for (std::string line; std::getline(in, line);) if (!trim(line).empty()) all += trim(line) + ";";
            if (!all.empty()) {
                DeleteFileA(file.c_str());
                LOG_INFO("cmd.txt: " + all);
                run(all);
            }
        }
        {
            std::lock_guard<std::mutex> lk(g_run_mtx);
            if (!g_run_queue.empty()) {
                auto_done = true;  // the player decides now, no automatic host or join any more
                join_until = 0;
                run(std::exchange(g_run_queue, {}));
            }
        }
        exec.tick();
        engine_tick();
        steam_tick();
        if (tick % 625 == 0) LOG_INFO("heartbeat: " + engine_stats());  // ~10 s; tests read state from here
        Sleep(16);
    }
    return 0;
}

}  // namespace metro_coop

// GetProcAddress without GetProcAddress: Epic's overlay replaces that one and gives out a DirectInput8Create of its own, which calls the
// "dinput8.dll" that the game has loaded. That is ours, so the two called each other until the stack was full.
static void* export_of(HMODULE dll, const char* name) {
    const auto* base = (const uint8_t*)dll;
    if (!base) return nullptr;
    const auto* nt = (const IMAGE_NT_HEADERS*)(base + ((const IMAGE_DOS_HEADER*)base)->e_lfanew);
    const auto* table = (const IMAGE_EXPORT_DIRECTORY*)(base + nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress);
    const auto *names = (const DWORD*)(base + table->AddressOfNames), *functions = (const DWORD*)(base + table->AddressOfFunctions);
    for (DWORD i = 0; i < table->NumberOfNames; ++i)
        if (!strcmp((const char*)base + names[i], name)) return (void*)(base + functions[((const WORD*)(base + table->AddressOfNameOrdinals))[i]]);
    return nullptr;
}

// What the game wants from dinput8.dll: passed on to the one from Windows.
extern "C" __declspec(dllexport) HRESULT WINAPI DirectInput8Create(HINSTANCE inst, DWORD version, REFIID iid, void** out, IUnknown* outer) {
    static const auto real = [] {
        char path[MAX_PATH] = {};
        GetSystemDirectoryA(path, MAX_PATH);
        // Main thread, between the game's window and its first picture: just the time for the hooks around them
        if (metro_coop::supported_exe()) metro_coop::display_init(metro_coop::instance_dir() + "metro_coop.ini");
        return (decltype(&DirectInput8Create))export_of(LoadLibraryA((std::string(path) + "\\dinput8.dll").c_str()), "DirectInput8Create");
    }();
    return real ? real(inst, version, iid, out, outer) : E_FAIL;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        metro_coop::g_module = module;
        // never do real work under the loader lock: start a thread instead
        if (HANDLE t = CreateThread(nullptr, 0, metro_coop::main_thread, nullptr, 0, nullptr)) CloseHandle(t);
    } else if (reason == DLL_PROCESS_DETACH) {
        metro_coop::g_running = false;
    }
    return TRUE;
}
