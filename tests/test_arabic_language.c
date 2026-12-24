// Keep the menu clock fixed so boot must recheck even a recently cached pack.
#include <assert.h>
#include <string.h>
#include <sys/stat.h>

static const char *missing;
static int mount_ok, attempts;
static int fake_stat(const char *path, struct stat *st) {
    st->st_mode = S_IFREG;
    st->st_size = 1;
    return missing && strstr(path, missing) ? -1 : 0;
}

#define stat(path, st) fake_stat(path, st)
#include "../runtime/language.c"
#undef stat

Settings g_settings;
GameSites g_site;

uint64_t plat_now_ns(void) { return 1; }
bool gf_is_file(const char *path, uint64_t *size) {
    (void)size;
    return !missing || !strstr(path, missing);
}
bool rt_game_path(const char *rel, char *out, size_t n) {
    return snprintf(out, n, "%s", rel) < (int)n;
}
bool mods_session_language(const char *dir, const char *name) {
    assert(!strcmp(dir, ARABIC_ROMFS) && !strcmp(name, "Arabic"));
    attempts++;
    return mount_ok;
}

int main(void) {
    assert(language_text_count() == TEXT_ARABIC + 1);
    assert(!strcmp(language_text_key(1), "USen") && !strcmp(language_text_key(TEXT_ARABIC), "ar"));
    g_settings.text_language = TEXT_ARABIC;
    language_booted();
    assert(!language_arabic() && !attempts);
    g_site.arabic_reader = 1;
    const char *files[] = {"Bootup_THth", "Font_US", "Bootup_USen", "ResourceSizeTable"};
    for (int i = 0; i < 4; ++i) {
        missing = files[i];
        language_booted();
        assert(!language_arabic() && !attempts);
    }
    missing = NULL;
    language_booted();
    assert(!language_arabic() && attempts == 1);
    mount_ok = 1;
    language_booted();
    assert(language_arabic() && attempts == 2);
    g_settings.text_language = 1;
    assert(language_pending() && language_arabic());
    for (int i = 0; i < TEXT_ARABIC; ++i) {
        g_settings.text_language = i;
        language_booted();
        assert(!language_arabic() && attempts == 2);
    }
    return 0;
}
