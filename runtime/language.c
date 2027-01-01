// Game languages: which text language the game is told is the system's (am GetDesiredLanguage, set GetLanguageCode)
// and which voices it plays. BOTW picks its region language (USen, EUes, JPja, ...) from that code and loads
// Pack/Bootup_<it>.pack (the texts) and Voice/<it or a fallback>/ (the voices: JPja for Korean and Chinese, USen for
// British English). On the console the voices always follow; here Voice/ can be redirected to another language's
// folder (runtime/services/fs.c, voice_redirect).
#include "language.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "gamefs.h"
#include "game_sites.h"
#include "mods.h"
#include "paths.h"
#include "platform.h"
#include "settings.h"
#ifdef _WIN32
#include <windows.h>
#endif

const TextLanguage g_text_languages[] = {
    {"Auto (system)", NULL, NULL},
    {"English (US)", "en-US", "USen"},
    {"English (UK)", "en-GB", "EUen"},
    {"Spanish (Latin America)", "es-419", "USes"},
    {"Spanish (Spain)", "es", "EUes"},
    {"French (Canada)", "fr-CA", "USfr"},
    {"French (France)", "fr", "EUfr"},
    {"German", "de", "EUde"},
    {"Italian", "it", "EUit"},
    {"Dutch", "nl", "EUnl"},
    {"Russian", "ru", "EUru"},
    {"Portuguese (Brazil)", "pt-BR", "USpt"},
    {"Japanese", "ja", "JPja"},
    {"Korean", "ko", "KRko"},
    // (the switch's own codes, as the game compares them: it has zh-Hans / zh-Hant in its table, not zh-CN / zh-TW)
    {"Chinese (Simplified)", "zh-Hans", "CNzh"},
    {"Chinese (Traditional)", "zh-Hant", "TWzh"},
    {"Thai", "th", "THth"},
    [TEXT_ARABIC] = {"Arabic", "en-US", "USen"},  // Arabic RomFS translation, same game locale as US English
};
const int g_ntext_languages = sizeof g_text_languages / sizeof g_text_languages[0];

// Only offer the translation on 1.9.0 with the matching pack, bitmap fonts and size table.
// The menus query this every frame. Recheck once a second while files are being installed.
static bool pack_file(const char *path) {
    struct stat st;
    return !stat(path, &st) && S_ISREG(st.st_mode) && st.st_size > 0;
}

static int text_count(bool refresh) {
    static int count;
    static uint64_t checked_ns;
    uint64_t now = plat_now_ns();
    if (!refresh && checked_ns && now - checked_ns < 1000000000ull) return count;
    checked_ns = now;
    char p[1200];
    int available = TEXT_ARABIC - 1;
    if (rt_game_path("romfs/Pack/Bootup_THth.pack", p, sizeof p) && gf_is_file(p, NULL)) {
        available++;  // Thai
        if (pack_file(ARABIC_ROMFS "/Pack/Bootup_USen.pack") &&
            pack_file(ARABIC_ROMFS "/Font/Font_US.sbfarc") &&
            pack_file(ARABIC_ROMFS "/System/Resource/ResourceSizeTable.product.srsizetable"))
            available++;
    }
    count = available;
    return count;
}

int language_text_count(void) { return text_count(false); }

int language_text_index(void) {
    int i = g_settings.text_language;
    return i > 0 && i < language_text_count() ? i : 0;
}

const VoiceLanguage g_voice_languages[] = {
    {"Same as text", NULL},
    {"English", "USen"},
    {"Spanish (Latin America)", "USes"},
    {"Spanish (Spain)", "EUes"},
    {"French", "EUfr"},
    {"German", "EUde"},
    {"Italian", "EUit"},
    {"Russian", "EUru"},
    {"Japanese", "JPja"},
};
const int g_nvoice_languages = sizeof g_voice_languages / sizeof g_voice_languages[0];

// A host locale name ("es-MX", "pt_BR.UTF-8", "zh-Hant-TW") -> one of the game's codes
static const char *code_for_locale(const char *loc) {
    char l[16] = {0};
    for (int i = 0; i < 15 && loc[i] && loc[i] != '.' && loc[i] != '@'; i++) l[i] = loc[i] == '_' ? '-' : loc[i];
    if (!strncmp(l, "en-GB", 5) || !strncmp(l, "en-IE", 5) || !strncmp(l, "en-AU", 5) || !strncmp(l, "en-NZ", 5))
        return "en-GB";
    if (!strncmp(l, "es-ES", 5) || !strcmp(l, "es")) return "es";
    if (!strncmp(l, "es", 2)) return "es-419";  // (es-MX, es-AR, es-419, ...)
    if (!strncmp(l, "fr-CA", 5)) return "fr-CA";
    if (!strncmp(l, "fr", 2)) return "fr";
    if (!strncmp(l, "pt", 2)) return "pt-BR";  // (the only Portuguese the game has)
    if (!strncmp(l, "zh", 2))
        return strstr(l, "Hant") || strstr(l, "TW") || strstr(l, "HK") || strstr(l, "MO") ? "zh-Hant" : "zh-Hans";
    static const char *const two[] = {"de", "it", "nl", "ru", "ja", "ko"};
    for (int i = 0; i < 6; i++) if (!strncmp(l, two[i], 2)) return two[i];
    return "en-US";
}

static const char *host_locale(void) {
    static char loc[64];
    static bool ready;
    if (ready) return loc;
    ready = true;
#ifdef _WIN32
    wchar_t w[LOCALE_NAME_MAX_LENGTH];  // (the display language, not the formats' locale)
    if (LCIDToLocaleName(MAKELCID(GetUserDefaultUILanguage(), SORT_DEFAULT), w, LOCALE_NAME_MAX_LENGTH, 0))
        WideCharToMultiByte(CP_UTF8, 0, w, -1, loc, sizeof loc, NULL, NULL);
#else
    const char *e = getenv("LC_ALL");
    if (!e || !*e) e = getenv("LC_MESSAGES");
    if (!e || !*e) e = getenv("LANG");
    if (e && *e && strcmp(e, "C") && strcmp(e, "POSIX")) snprintf(loc, sizeof loc, "%s", e);
#endif
    if (!loc[0]) snprintf(loc, sizeof loc, "en-US");
    return loc;
}

static const char *host_code(void) {
    static const char *code;
    if (!code) code = code_for_locale(host_locale());
    return code;
}

// Menu-only languages the game itself doesn't have (Turkish, Hebrew) and Thai (whose pack only exists from 1.9.0 on):
// when Text is Auto, Savage Wind's own menus still follow the host's display language while the game gets en-US.
static const char *menu_code_for_locale(const char *loc) {
    char l[4] = {0};
    for (int i = 0; i < 3 && loc[i] && loc[i] != '.' && loc[i] != '@'; i++)
        l[i] = loc[i] == '_' ? '-' : (char)tolower((unsigned char)loc[i]);
    if (!l[2] || l[2] == '-') {
        if (!strncmp(l, "tr", 2)) return "tr";
        if (!strncmp(l, "he", 2) || !strncmp(l, "iw", 2)) return "he";
        if (!strncmp(l, "th", 2)) return "th";
    }
    return code_for_locale(loc);
}

static const char *host_menu_code(void) {
    static const char *code;
    if (!code) code = menu_code_for_locale(host_locale());
    return code;
}

const char *language_text_code(void) {
    int i = language_text_index();
    return i > 0 ? g_text_languages[i].code : host_code();
}

const char *language_menu_code(void) {
    int i = language_text_index();
    return i > 0 ? g_text_languages[i].code : host_menu_code();
}

static int booted_text = -1, booted_voice = -1;
static const char *booted_folder;
static int arabic;
void language_booted(void) {
    booted_text = g_settings.text_language;
    booted_voice = g_settings.voice_language;
    booted_folder = language_text_folder();
    // The generator emits the seven sites together. A library without them must keep stock USen.
    arabic = booted_text == TEXT_ARABIC && g_site.arabic_reader && text_count(true) > TEXT_ARABIC &&
             mods_session_language(ARABIC_ROMFS, "Arabic");
}

// Keep the writer consistent with the loaded resources until the next boot.
int language_arabic(void) { return arabic; }
const char *language_booted_folder(void) { return booted_folder; }
int language_pending(void) {
    return booted_text >= 0 && (booted_text != g_settings.text_language || booted_voice != g_settings.voice_language);
}

const char *language_text_folder(void) {
    int li = language_text_index();
    if (li > 0) return g_text_languages[li].folder;
    const char *code = language_text_code();  // (Automatic: the language the game is given, by its code)
    for (int pass = 0; code && pass < 2; pass++)
        for (int k = 1; k < g_ntext_languages; k++) {
            const char *kc = g_text_languages[k].code;
            if (kc && (pass ? !strncmp(kc, code, 2) : !strcmp(kc, code))) return g_text_languages[k].folder;
        }
    return "USen";
}

const char *language_voice_folder(void) {
    int i = g_settings.voice_language;
    return i > 0 && i < g_nvoice_languages ? g_voice_languages[i].folder : NULL;
}
