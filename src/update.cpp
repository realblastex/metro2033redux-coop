// Checks GitHub Releases once in the background using WinHTTP (no external dependencies).
// If a newer tag is found, shows a single notice and exposes the version to the UI.
#include "update.h"

#include <windows.h>
#include <winhttp.h>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

#include "logger.h"
#include "status.h"

namespace metro_coop {

static std::mutex g_update_mtx;
static std::string g_latest_tag;

struct SemVer {
    int major = 0, minor = 0, patch = 0;
};

static bool parse_version(const std::string& tag, SemVer& out) {
    const char* s = tag.c_str();
    if (*s == 'v' || *s == 'V') ++s;
    out = {};
    const int n = sscanf_s(s, "%d.%d.%d", &out.major, &out.minor, &out.patch);
    return n >= 2 && out.major >= 0 && out.minor >= 0 && out.patch >= 0;
}

static bool is_newer_version(const std::string& candidate, const std::string& current) {
    SemVer a, b;
    if (!parse_version(candidate, a) || !parse_version(current, b)) return false;
    if (a.major != b.major) return a.major > b.major;
    if (a.minor != b.minor) return a.minor > b.minor;
    return a.patch > b.patch;
}

// Extracts the value of "tag_name":"..." from a GitHub Releases JSON response without a JSON library.
static std::string parse_release_tag(const std::string& json) {
    const size_t key = json.find("\"tag_name\"");
    if (key == std::string::npos) return "";
    const size_t colon = json.find(':', key + 10);
    if (colon == std::string::npos) return "";
    const size_t q1 = json.find('"', colon + 1);
    if (q1 == std::string::npos) return "";
    const size_t q2 = json.find('"', q1 + 1);
    if (q2 == std::string::npos || q2 - q1 > 32) return "";
    return json.substr(q1 + 1, q2 - q1 - 1);
}

#define COOP_WIDEN2(x) L##x
#define COOP_WIDEN(x) COOP_WIDEN2(x)

static std::string fetch_latest_json() {
    std::string body;
    HINTERNET session = WinHttpOpen(L"metro2033redux-coop/" COOP_WIDEN(COOP_VERSION), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return body;
    WinHttpSetTimeouts(session, 5000, 5000, 5000, 5000);

    HINTERNET connect = WinHttpConnect(session, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", L"/repos/realblastex/metro2033redux-coop/releases/latest",
                                                     nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                                : nullptr;
    if (request) {
        const wchar_t* headers = L"Accept: application/vnd.github+json\r\n";
        if (WinHttpSendRequest(request, headers, (DWORD)-1, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(request, nullptr)) {
            DWORD status = 0, status_size = sizeof(status);
            if (WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size, WINHTTP_NO_HEADER_INDEX) && status == 200) {
                char buf[4096];
                DWORD got = 0;
                while (WinHttpReadData(request, buf, sizeof(buf), &got) && got > 0 && body.size() < 65536)
                    body.append(buf, got);
            } else {
                LOG_WARN("update: GitHub returned HTTP " + std::to_string(status));
            }
        }
        WinHttpCloseHandle(request);
    }
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return body;
}

static void check_once() {
    const std::string json = fetch_latest_json();
    if (json.empty()) return;
    const std::string tag = parse_release_tag(json);
    if (tag.empty()) return;
    if (is_newer_version(tag, COOP_VERSION)) {
        {
            std::lock_guard<std::mutex> lk(g_update_mtx);
            g_latest_tag = tag;
        }
        LOG_INFO("update: newer version available: " + tag + " (current " COOP_VERSION ")");
        coop_notice("COOP: New update " + tag + " available.");
    } else {
        LOG_INFO("update: up to date (" COOP_VERSION ", latest " + tag + ")");
    }
}

void update_init() {
    if (!g_check_updates) return;
    std::thread([] {
        Sleep(3000);  // wait briefly so the game's UI is ready to show notices
        check_once();
    }).detach();
}

std::string update_available() {
    std::lock_guard<std::mutex> lk(g_update_mtx);
    return g_latest_tag;
}

}  // namespace metro_coop
