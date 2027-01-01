#pragma once
// Optional background check against GitHub Releases for a newer version of the mod.
// Notification only: never downloads or replaces any files.
#include <atomic>
#include <string>

namespace metro_coop {

inline std::atomic<bool> g_check_updates{true};

// Starts a single background HTTPS GET to GitHub Releases if [coop] check_updates is enabled.
void update_init();

// Returns the newer release tag (e.g. "v0.7.0") if one was found, or empty string otherwise.
std::string update_available();

// Returns the release URL for the latest version.
constexpr const char* kReleasesUrl = "https://github.com/realblastex/metro2033redux-coop/releases/latest";

}  // namespace metro_coop
