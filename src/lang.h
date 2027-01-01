#pragma once
// Language selection for the in-game UI, notices and presence: English (default) or Russian.
// Reads [coop] language = auto|en|ru from metro_coop.ini; "auto" follows Windows' UI language.
#include <windows.h>
#include <string>

namespace metro_coop {

enum class Lang { En, Ru };

inline Lang& current_lang() {
    static Lang lang = Lang::En;
    return lang;
}

inline bool is_ru() { return current_lang() == Lang::Ru; }
inline const char* tr(const char* en, const char* ru) { return is_ru() ? ru : en; }
inline const char* lang_code(Lang lang) { return lang == Lang::Ru ? "ru" : "en"; }
inline const char* lang_name(Lang lang) { return lang == Lang::Ru ? "РУССКИЙ" : "ENGLISH"; }

inline Lang system_lang() { return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_RUSSIAN ? Lang::Ru : Lang::En; }

inline void lang_init(const std::string& ini) {
    char v[16] = {};
    GetPrivateProfileStringA("coop", "language", "auto", v, sizeof(v), ini.c_str());
    if (!_stricmp(v, "ru")) current_lang() = Lang::Ru;
    else if (!_stricmp(v, "en")) current_lang() = Lang::En;
    else current_lang() = system_lang();
}

inline void lang_set(Lang lang, const std::string& ini) {
    current_lang() = lang;
    WritePrivateProfileStringA("coop", "language", lang_code(lang), ini.c_str());
}

}  // namespace metro_coop
