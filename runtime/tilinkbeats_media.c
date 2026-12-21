// Tilink Beats' YouTube Music stations (tilinkbeats.h): the player's own YouTube Music, in a window of their own
// browser, started and controlled from the game. Savage Wind plays, decodes and downloads none of that music: the
// browser does, signed in as the player, exactly as when they open it themselves.
//
// Windows only for now:
//   - the window: Chrome's (or Edge's) "app" window of music.youtube.com (--app=<url>: no tabs, no address bar), with
//     the profile the browser last used (else a browser with several profiles asks which one, and nothing plays),
//     started minimized; the game window gets the foreground back if the browser took it;
//   - the control: the system's media sessions (Windows.Media.Control, what the volume flyout's media buttons use).
//     Such a window's session is named after the site ("Chrome.music.youtube.com_/watch"), so it is told from the
//     browser's other tabs. It gives the track's title, artist and picture, and takes play, pause and next;
//   - a playlist's picture: its service's public oEmbed answer (title and thumbnail of a public playlist), over WinHTTP.
// The WinRT interfaces are called through their vtables (slot numbers from the SDK's windows.media.control.idl): the
// MinGW headers the build uses have no Windows.Media.Control.
#include "tilinkbeats.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "imageload.h"
#include "rt.h"

#ifndef _WIN32

bool st_media_supported(void) { return false; }
void st_media_want(const char *url, bool playing) { (void)url, (void)playing; }
void st_media_next(void) {}
void st_media_prev(void) {}
void st_media_volume(float level) { (void)level; }
int st_media_now(char *title, size_t tcap, char *artist, size_t acap, unsigned *cover_gen) {
    (void)title, (void)tcap, (void)artist, (void)acap, (void)cover_gen;
    return 0;
}
uint8_t *st_media_cover(int *w, int *h) { (void)w, (void)h; return NULL; }
uint8_t *st_media_playlist_cover(const char *url, int *w, int *h, unsigned *gen) {
    (void)url, (void)w, (void)h, (void)gen;
    return NULL;
}
void st_media_shutdown(void) {}

#else

#define COBJMACROS
#include <windows.h>
#include <objidl.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <winhttp.h>
#include <pthread.h>
#include <stdatomic.h>

#define SITE "music.youtube.com"
#define LIKED "LM"   // the signed-in player's liked music: what the plain YouTube Music station opens

// ------------------------------------------------------------------ WinRT through vtables
typedef void *WSTR;
#define SLOT(o, i, T) ((T)(*(void ***)(o))[i])
static void rel(void *o) {
    if (o) SLOT(o, 2, ULONG(WINAPI *)(void *))(o);
}
static HRESULT(WINAPI *pRoInitialize)(int);
static HRESULT(WINAPI *pRoGetActivationFactory)(WSTR, const GUID *, void **);
static HRESULT(WINAPI *pWindowsCreateString)(const wchar_t *, UINT32, WSTR *);
static HRESULT(WINAPI *pWindowsDeleteString)(WSTR);
static const wchar_t *(WINAPI *pWindowsGetStringRawBuffer)(WSTR, UINT32 *);
static HRESULT(WINAPI *pCreateStreamOverRandomAccessStream)(void *, const GUID *, void **);

static const GUID k_iid_async_info = {0x00000036, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID k_iid_manager_statics = {0x2050C4EE, 0x11A0, 0x57DE, {0xAE, 0xD7, 0xC9, 0x7C, 0x70, 0x33, 0x82, 0x45}};
static const GUID k_iid_istream = {0x0000000C, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};

static bool winrt_load(void) {
    HMODULE c = LoadLibraryW(L"combase.dll"), s = LoadLibraryW(L"shcore.dll");
    if (!c || !s) return false;
    pRoInitialize = (void *)GetProcAddress(c, "RoInitialize");
    pRoGetActivationFactory = (void *)GetProcAddress(c, "RoGetActivationFactory");
    pWindowsCreateString = (void *)GetProcAddress(c, "WindowsCreateString");
    pWindowsDeleteString = (void *)GetProcAddress(c, "WindowsDeleteString");
    pWindowsGetStringRawBuffer = (void *)GetProcAddress(c, "WindowsGetStringRawBuffer");
    pCreateStreamOverRandomAccessStream = (void *)GetProcAddress(s, "CreateStreamOverRandomAccessStream");
    return pRoInitialize && pRoGetActivationFactory && pWindowsCreateString && pWindowsDeleteString &&
           pWindowsGetStringRawBuffer && pCreateStreamOverRandomAccessStream;
}

// Waits for an IAsyncOperation (up to 3 s); true when it completed
static bool await(void *op) {
    void *info = NULL;
    if (!op || FAILED(SLOT(op, 0, HRESULT(WINAPI *)(void *, const GUID *, void **))(op, &k_iid_async_info, &info))) return false;
    int status = 0;
    for (int i = 0; i < 300; i++) {
        if (FAILED(SLOT(info, 7, HRESULT(WINAPI *)(void *, int *))(info, &status)) || status) break;
        Sleep(10);
    }
    rel(info);
    return status == 1;
}
// An operation's object result (released by the caller); the operation is released here
static void *await_object(void *op) {
    void *out = NULL;
    if (await(op)) SLOT(op, 8, HRESULT(WINAPI *)(void *, void **))(op, &out);
    rel(op);
    return out;
}
static void fire(void *session, int slot) {   // a Try...Async without arguments: sent, its answer not waited for long
    void *op = NULL;
    if (SUCCEEDED(SLOT(session, slot, HRESULT(WINAPI *)(void *, void **))(session, &op))) await(op), rel(op);
}
static void hstr_utf8(WSTR h, char *out, size_t cap) {
    UINT32 n = 0;
    const wchar_t *w = h ? pWindowsGetStringRawBuffer(h, &n) : NULL;
    int len = w && n ? WideCharToMultiByte(CP_UTF8, 0, w, (int)n, out, (int)cap - 1, NULL, NULL) : 0;
    out[len > 0 ? len : 0] = 0;
    if (h) pWindowsDeleteString(h);
}

static void *g_manager;
static bool manager_get(void) {
    if (g_manager) return true;
    static const wchar_t cls[] = L"Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager";
    WSTR name = NULL;
    void *statics = NULL, *op = NULL;
    if (FAILED(pWindowsCreateString(cls, (UINT32)(sizeof cls / sizeof *cls - 1), &name))) return false;
    HRESULT hr = pRoGetActivationFactory(name, &k_iid_manager_statics, &statics);
    pWindowsDeleteString(name);
    if (FAILED(hr)) return false;
    if (SUCCEEDED(SLOT(statics, 6, HRESULT(WINAPI *)(void *, void **))(statics, &op))) g_manager = await_object(op);
    rel(statics);
    return g_manager != NULL;
}

// The site's session (the last one of several), or NULL
static void *session_find(void) {
    void *view = NULL, *found = NULL;
    if (!manager_get() || FAILED(SLOT(g_manager, 7, HRESULT(WINAPI *)(void *, void **))(g_manager, &view)) || !view) return NULL;
    UINT32 n = 0;
    SLOT(view, 7, HRESULT(WINAPI *)(void *, UINT32 *))(view, &n);
    for (UINT32 i = 0; i < n && i < 64; i++) {
        void *s = NULL;
        WSTR id = NULL;
        char app[256];
        if (FAILED(SLOT(view, 6, HRESULT(WINAPI *)(void *, UINT32, void **))(view, i, &s)) || !s) continue;
        SLOT(s, 6, HRESULT(WINAPI *)(void *, WSTR *))(s, &id);
        hstr_utf8(id, app, sizeof app);
        if (strstr(app, SITE)) rel(found), found = s;
        else rel(s);
    }
    rel(view);
    return found;
}

// ------------------------------------------------------------------ shared state
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_started;
static char g_want_list[64];        // the playlist id wanted ("": whatever the app has, LIKED when we must open it)
static bool g_want_on, g_want_playing;
static _Atomic bool g_next, g_prev, g_quit;
static _Atomic float g_volume = 1.0f;   // the level wanted of the browser's sound
static int g_state;
static char g_title[160], g_artist[160];
static unsigned g_cover_gen;
static uint8_t *g_cover;            // the track's picture, RGBA
static int g_cover_w, g_cover_h;
// the playlist's picture
static char g_pl_id[64];
static uint8_t *g_pl_cover;
static int g_pl_w, g_pl_h;
static unsigned g_pl_gen;
static _Atomic bool g_pl_fetch;

// A playlist link's id (list=<id>), only its safe characters: nothing else of the player's text reaches a command line
static bool list_id(const char *url, char *out, size_t cap) {
    out[0] = 0;
    if (!url || strncmp(url, "https://" SITE "/", sizeof "https://" SITE "/" - 1)) return false;
    const char *p = strstr(url, "list=");
    if (!p) return false;
    size_t n = 0;
    for (p += 5; *p && *p != '&' && *p != '#'; p++) {
        bool ok = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-';
        if (!ok || n + 1 >= cap) return out[0] = 0, false;
        out[n++] = *p;
    }
    out[n] = 0;
    return n > 0;
}

// ------------------------------------------------------------------ the browser window
static bool app_path(const wchar_t *exe, wchar_t *out, DWORD cap) {
    wchar_t key[160];
    _snwprintf(key, 160, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\%ls", exe);
    for (int i = 0; i < 2; i++) {
        DWORD size = cap * sizeof(wchar_t);
        if (RegGetValueW(i ? HKEY_CURRENT_USER : HKEY_LOCAL_MACHINE, key, NULL, RRF_RT_REG_SZ, NULL, out, &size) == ERROR_SUCCESS &&
            GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES)
            return true;
    }
    return false;
}

// The profile the browser last used (its "Local State" file's profile.last_used), "Default" when it can't be read
static void last_profile(const wchar_t *user_data, wchar_t *out, size_t cap) {
    wchar_t path[MAX_PATH];
    char *buf = NULL;
    _snwprintf(out, cap, L"Default");
    if (!ExpandEnvironmentStringsW(user_data, path, MAX_PATH)) return;
    FILE *f = _wfopen(path, L"rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n > 0 && n < (32l << 20) && (buf = malloc((size_t)n + 1)) && fread(buf, 1, (size_t)n, f) == (size_t)n) {
        buf[n] = 0;
        const char *p = strstr(buf, "\"last_used\":\"");
        char name[64];
        size_t k = 0;
        for (p = p ? p + 13 : NULL; p && *p && *p != '"' && k + 1 < sizeof name; p++) {
            bool ok = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == ' ' || *p == '_';
            if (!ok) { k = 0; break; }
            name[k++] = *p;
        }
        name[k] = 0;
        if (k) MultiByteToWideChar(CP_UTF8, 0, name, -1, out, (int)cap);
    }
    free(buf);
    fclose(f);
}

static bool site_window(HWND h) {   // an app window of the site (a browser tab's title ends with the browser's name)
    wchar_t cls[64], title[256];
    if (!IsWindowVisible(h) || !GetClassNameW(h, cls, 64) || wcscmp(cls, L"Chrome_WidgetWin_1")) return false;
    if (!GetWindowTextW(h, title, 256) || !wcsstr(title, L"YouTube Music")) return false;
    return !wcsstr(title, L"Google Chrome") && !wcsstr(title, L"Microsoft") && !wcsstr(title, L"Edge");
}
static BOOL CALLBACK close_site_window(HWND h, LPARAM l) {
    if (site_window(h)) PostMessageW(h, WM_CLOSE, 0, 0), (*(int *)l)++;
    return TRUE;
}
static BOOL CALLBACK count_site_window(HWND h, LPARAM l) {
    if (site_window(h)) (*(int *)l)++;
    return TRUE;
}
// A browser window that is not the game's: the app window while it loads has the address as its title, so the class
// is what tells it (the front window the game lost its place to right after we started the browser)
static bool browser_window(HWND h) {
    wchar_t cls[64];
    return GetClassNameW(h, cls, 64) && !wcscmp(cls, L"Chrome_WidgetWin_1");
}
// The site's windows closed, and gone: a page that plays asks "Leave site?" when its window is closed, a question
// nobody would answer, so the caller pauses it first. True when none is left.
static bool windows_close(void) {
    int n = 0;
    EnumWindows(close_site_window, (LPARAM)&n);
    for (int i = 0; i < 40 && n; i++) {
        Sleep(50);
        n = 0;
        EnumWindows(count_site_window, (LPARAM)&n);
    }
    return n == 0;
}

// The browser's windows that were there before we opened ours: any other one of its windows afterwards is ours
static HWND g_known[128];
static int g_nknown;
static BOOL CALLBACK note_browser_window(HWND h, LPARAM l) {
    (void)l;
    if (browser_window(h) && g_nknown < 128) g_known[g_nknown++] = h;
    return TRUE;
}
static bool known_window(HWND h) {
    for (int i = 0; i < g_nknown; i++)
        if (g_known[i] == h) return true;
    return false;
}
static BOOL CALLBACK find_new_window(HWND h, LPARAM l) {
    if (IsWindowVisible(h) && browser_window(h) && !known_window(h)) *(HWND *)l = h;
    return TRUE;
}

static bool g_opened;               // a window of ours may be up
static HWND g_ours;                 // it, while it is parked in a corner waiting for its player (NULL: minimized since)
static void ours_minimize(void) {
    if (g_ours && IsWindow(g_ours)) SetWindowPos(g_ours, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE), ShowWindow(g_ours, SW_SHOWMINNOACTIVE);
    g_ours = NULL;
}
static char g_opened_list[64];

static bool window_open(const char *list) {
    wchar_t exe[MAX_PATH], profile[64], cmd[1024];
    const wchar_t *data = L"%LOCALAPPDATA%\\Google\\Chrome\\User Data\\Local State";
    if (!app_path(L"chrome.exe", exe, MAX_PATH)) {
        if (!app_path(L"msedge.exe", exe, MAX_PATH)) return LOG("[tilinkbeats] no Chrome or Edge to open YouTube Music in\n"), false;
        data = L"%LOCALAPPDATA%\\Microsoft\\Edge\\User Data\\Local State";
    }
    last_profile(data, profile, 64);
    if (!windows_close()) LOG("[tilinkbeats] a YouTube Music window stayed open\n");   // (one window: its session is ours)
    _snwprintf(cmd, 1024, L"\"%ls\" --profile-directory=\"%ls\" --app=https://" L"" SITE L"/watch?list=%hs", exe, profile, list);
    STARTUPINFOW si = {.cb = sizeof si, .dwFlags = STARTF_USESHOWWINDOW, .wShowWindow = SW_SHOWMINNOACTIVE};
    PROCESS_INFORMATION pi;
    HWND before = GetForegroundWindow();
    g_nknown = 0;
    EnumWindows(note_browser_window, 0);
    // The game has the front: while this lock holds, no other program can take it (the browser's new window would).
    // Windows lifts it by itself when the player switches windows; we lift it once the window has settled.
    DWORD front_pid = 0;
    GetWindowThreadProcessId(before, &front_pid);
    bool locked = front_pid == GetCurrentProcessId() && LockSetForegroundWindow(LSFW_LOCK);
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return (void)(locked && LockSetForegroundWindow(LSFW_UNLOCK)), LOG("[tilinkbeats] the browser didn't start (%lu)\n", GetLastError()), false;
    CloseHandle(pi.hThread), CloseHandle(pi.hProcess);
    // The page only starts its player in a window that has been on screen: one minimized at once, sent behind the
    // others or moved off screen never gets a media session (tried). So the new window is parked with three pixels
    // of it in a screen corner, over the others and never activated, and the worker minimizes it once it plays.
    // Up to 15 s for it to appear (a browser that was not running takes its time), then 2 s of watching the front.
    int quiet = 0;
    g_ours = NULL;
    for (int i = 0; i < 750 && before && quiet < 100; i++) {
        HWND now = GetForegroundWindow(), ours = NULL;
        EnumWindows(find_new_window, (LPARAM)&ours);
        if (ours && !g_ours) {
            POINT at = {GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) - 3,
                        GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN) - 3};
            MONITORINFO mi = {.cbSize = sizeof mi};
            if (!MonitorFromPoint(at, MONITOR_DEFAULTTONULL) && GetMonitorInfoW(MonitorFromWindow(before, MONITOR_DEFAULTTOPRIMARY), &mi))
                at.x = mi.rcMonitor.right - 3, at.y = mi.rcMonitor.bottom - 3;   // (that corner is on no monitor)
            g_ours = ours;
            SetWindowPos(ours, HWND_TOPMOST, at.x, at.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
        }
        if (now && now != before && browser_window(now) && !known_window(now)) SetForegroundWindow(before), quiet = 0;
        else if (g_ours) quiet++;
        Sleep(20);
    }
    if (locked) LockSetForegroundWindow(LSFW_UNLOCK);
    g_opened = true;
    snprintf(g_opened_list, sizeof g_opened_list, "%s", list);
    LOG("[tilinkbeats] YouTube Music window opened (list %s)\n", list);
    return true;
}

// ------------------------------------------------------------------ pictures
static uint8_t *stream_rgba(void *ras, int *w, int *h) {   // a WinRT random access stream's image
    IStream *st = NULL;
    uint8_t *data = NULL, *px = NULL;
    size_t n = 0, cap = 0;
    if (FAILED(pCreateStreamOverRandomAccessStream(ras, &k_iid_istream, (void **)&st)) || !st) return NULL;
    for (;;) {
        if (n + 65536 > cap) {
            uint8_t *more = cap < (16u << 20) ? realloc(data, cap += 262144) : NULL;
            if (!more) break;
            data = more;
        }
        ULONG got = 0;
        if (FAILED(IStream_Read(st, data + n, 65536, &got)) || !got) break;
        n += got;
    }
    IStream_Release(st);
    if (n) px = rt_image_rgba_mem(data, (int)n, w, h);
    free(data);
    return px;
}

static uint8_t *http_get(const wchar_t *host, const wchar_t *path, size_t *size) {
    uint8_t *data = NULL;
    size_t n = 0, cap = 0;
    HINTERNET ses = WinHttpOpen(L"SavageWind", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, NULL, NULL, 0);
    HINTERNET con = ses ? WinHttpConnect(ses, host, INTERNET_DEFAULT_HTTPS_PORT, 0) : NULL;
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", path, NULL, NULL, NULL, WINHTTP_FLAG_SECURE) : NULL;
    DWORD status = 0, len = sizeof status;
    if (req && WinHttpSendRequest(req, NULL, 0, NULL, 0, 0, 0) && WinHttpReceiveResponse(req, NULL) &&
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &status, &len, NULL) && status == 200) {
        for (;;) {
            if (n + 65536 > cap) {
                uint8_t *more = cap < (8u << 20) ? realloc(data, cap += 262144) : NULL;
                if (!more) break;
                data = more;
            }
            DWORD got = 0;
            if (!WinHttpReadData(req, data + n, 65536, &got) || !got) break;
            n += got;
        }
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    if (ses) WinHttpCloseHandle(ses);
    if (!n) free(data), data = NULL;
    *size = n;
    return data;
}

// The picture the playlist's public page names (og:image, on YouTube's image host): the playlist's own square one
static uint8_t *playlist_page_picture(const char *id, int *w, int *h) {
    wchar_t path[128], img[1024];
    size_t n = 0, k = 0;
    _snwprintf(path, 128, L"/playlist?list=%hs", id);
    char *html = (char *)http_get(L"www.youtube.com", path, &n);
    if (!html) return NULL;
    html = realloc(html, n + 1), html[n] = 0;
    static const char key[] = "<meta property=\"og:image\" content=\"https://i.ytimg.com/";
    const char *p = strstr(html, key);
    for (p = p ? p + sizeof key - 2 : NULL; p && *p && *p != '"' && k + 1 < 1024; p++) {
        if (!strncmp(p, "&amp;", 5)) { img[k++] = L'&', p += 4; continue; }
        bool ok = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || strchr("/_-.?=", *p);
        if (!ok) { k = 0; break; }
        img[k++] = (wchar_t)*p;
    }
    img[k] = 0;
    free(html);
    size_t in = 0;
    uint8_t *jpg = k ? http_get(L"i.ytimg.com", img, &in) : NULL;
    uint8_t *px = jpg ? rt_image_rgba_mem(jpg, (int)in, w, h) : NULL;
    free(jpg);
    return px;
}

// The playlist's picture: its page's, else oEmbed's thumbnail_url (its first video's), which must be on the same host
static void playlist_fetch(const char *id) {
    wchar_t path[256];
    size_t n = 0;
    int pw = 0, ph = 0;
    uint8_t *page = playlist_page_picture(id, &pw, &ph);
    if (page) {
        pthread_mutex_lock(&g_lock);
        free(g_pl_cover);
        g_pl_cover = page, g_pl_w = pw, g_pl_h = ph, g_pl_gen++;
        pthread_mutex_unlock(&g_lock);
        LOG("[tilinkbeats] playlist %s: its picture fetched\n", id);
        return;
    }
    _snwprintf(path, 256, L"/oembed?format=json&url=https%%3A%%2F%%2Fwww.youtube.com%%2Fplaylist%%3Flist%%3D%hs", id);
    char *json = (char *)http_get(L"www.youtube.com", path, &n);
    uint8_t *px = NULL;
    int w = 0, h = 0;
    if (json) {
        json = realloc(json, n + 1), json[n] = 0;
        static const char key[] = "\"thumbnail_url\":\"https://i.ytimg.com/";
        const char *p = strstr(json, key);
        wchar_t img[256];
        size_t k = 0;
        for (p = p ? p + sizeof key - 2 : NULL; p && *p && *p != '"' && k + 1 < 256; p++) {
            if (*p == '\\') continue;
            bool ok = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || strchr("/_-.", *p);
            if (!ok) { k = 0; break; }
            img[k++] = (wchar_t)*p;
        }
        img[k] = 0;
        size_t in = 0;
        uint8_t *jpg = k ? http_get(L"i.ytimg.com", img, &in) : NULL;
        if (jpg) px = rt_image_rgba_mem(jpg, (int)in, &w, &h);
        free(jpg), free(json);
    }
    pthread_mutex_lock(&g_lock);
    free(g_pl_cover);
    g_pl_cover = px, g_pl_w = w, g_pl_h = h, g_pl_gen++;
    pthread_mutex_unlock(&g_lock);
    LOG("[tilinkbeats] playlist %s: picture %s\n", id, px ? "fetched" : "not available");
}

// A session paused, and waited for (2 s at most): a page that plays asks "Leave site?" when its window is closed
static void session_pause_wait(void *session) {
    if (!session) return;
    fire(session, 11);
    for (int i = 0; i < 20; i++) {
        void *info = NULL;
        int status = 0;
        Sleep(100);
        if (SUCCEEDED(SLOT(session, 9, HRESULT(WINAPI *)(void *, void **))(session, &info)) && info)
            SLOT(info, 7, HRESULT(WINAPI *)(void *, int *))(info, &status), rel(info);
        if (status != 4) break;
    }
}

// ------------------------------------------------------------------ the browser's volume
// The browser's sound in the Windows mixer (its audio sessions on the default output): the radio's volume, since the
// media session has none. It is every sound of that browser, so the level it had comes back when the station stops.
static const GUID k_clsid_mmenum = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const GUID k_iid_mmenum = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const GUID k_iid_session_manager2 = {0x77AA99A0, 0x1BD6, 0x484F, {0x8B, 0xC7, 0x2C, 0x65, 0x4C, 0x9A, 0x9B, 0x6F}};
static const GUID k_iid_session_control2 = {0xBFB7FF88, 0x7239, 0x4FC9, {0x8F, 0xA2, 0x07, 0xC9, 0x50, 0xBE, 0x9C, 0x6D}};
static const GUID k_iid_simple_volume = {0x87CE5498, 0x68D6, 0x44E5, {0x92, 0x15, 0x6D, 0xA4, 0x7E, 0xF8, 0x83, 0xD8}};
static float g_browser_was = -1;   // the browser's level before we touched it (-1: untouched)

static bool browser_process(DWORD pid) {
    wchar_t path[MAX_PATH];
    DWORD n = MAX_PATH;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    bool ok = h && QueryFullProcessImageNameW(h, 0, path, &n);
    if (h) CloseHandle(h);
    if (!ok) return false;
    const wchar_t *name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    return !_wcsicmp(name, L"chrome.exe") || !_wcsicmp(name, L"msedge.exe");
}

// level 0..1, or below 0: back to what it was
static void browser_volume(float level) {
    if (level < 0 && g_browser_was < 0) return;
    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IAudioSessionManager2 *mgr = NULL;
    IAudioSessionEnumerator *list = NULL;
    int n = 0, set = 0;
    if (SUCCEEDED(CoCreateInstance(&k_clsid_mmenum, NULL, CLSCTX_ALL, &k_iid_mmenum, (void **)&en)) && en &&
        SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eMultimedia, &dev)) && dev &&
        SUCCEEDED(IMMDevice_Activate(dev, &k_iid_session_manager2, CLSCTX_ALL, NULL, (void **)&mgr)) && mgr &&
        SUCCEEDED(IAudioSessionManager2_GetSessionEnumerator(mgr, &list)) && list)
        IAudioSessionEnumerator_GetCount(list, &n);
    for (int i = 0; i < n; i++) {
        IAudioSessionControl *c = NULL;
        IAudioSessionControl2 *c2 = NULL;
        ISimpleAudioVolume *vol = NULL;
        DWORD pid = 0;
        if (FAILED(IAudioSessionEnumerator_GetSession(list, i, &c)) || !c) continue;
        if (SUCCEEDED(IAudioSessionControl_QueryInterface(c, &k_iid_session_control2, (void **)&c2)) && c2 &&
            SUCCEEDED(IAudioSessionControl2_GetProcessId(c2, &pid)) && pid && browser_process(pid) &&
            SUCCEEDED(IAudioSessionControl_QueryInterface(c, &k_iid_simple_volume, (void **)&vol)) && vol) {
            float was = 1;
            if (g_browser_was < 0 && SUCCEEDED(ISimpleAudioVolume_GetMasterVolume(vol, &was))) g_browser_was = was;
            float to = level < 0 ? g_browser_was : level * (g_browser_was < 0 ? 1 : g_browser_was);
            if (SUCCEEDED(ISimpleAudioVolume_SetMasterVolume(vol, to < 0 ? 0 : to > 1 ? 1 : to, NULL))) set++;
        }
        if (vol) ISimpleAudioVolume_Release(vol);
        if (c2) IAudioSessionControl2_Release(c2);
        IAudioSessionControl_Release(c);
    }
    if (list) IAudioSessionEnumerator_Release(list);
    if (mgr) IAudioSessionManager2_Release(mgr);
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    if (level < 0 && set) LOG("[tilinkbeats] the browser's volume is back at %d%%\n", (int)(g_browser_was * 100 + 0.5f)), g_browser_was = -1;
}

// ------------------------------------------------------------------ the worker
static void track_read(void *session) {   // title, artist and picture, when the title changed
    void *op = NULL, *props = NULL;
    if (FAILED(SLOT(session, 7, HRESULT(WINAPI *)(void *, void **))(session, &op)) || !(props = await_object(op))) return;
    WSTR t = NULL, a = NULL;
    char title[160], artist[160];
    SLOT(props, 6, HRESULT(WINAPI *)(void *, WSTR *))(props, &t);
    SLOT(props, 9, HRESULT(WINAPI *)(void *, WSTR *))(props, &a);
    hstr_utf8(t, title, sizeof title), hstr_utf8(a, artist, sizeof artist);
    pthread_mutex_lock(&g_lock);
    bool changed = strcmp(title, g_title) || strcmp(artist, g_artist) || (!g_cover && title[0]);
    pthread_mutex_unlock(&g_lock);
    if (changed) {
        void *thumb = NULL, *ras = NULL;
        uint8_t *px = NULL;
        int w = 0, h = 0;
        SLOT(props, 15, HRESULT(WINAPI *)(void *, void **))(props, &thumb);
        if (thumb && SUCCEEDED(SLOT(thumb, 6, HRESULT(WINAPI *)(void *, void **))(thumb, &op)) && (ras = await_object(op)))
            px = stream_rgba(ras, &w, &h);
        rel(ras), rel(thumb);
        pthread_mutex_lock(&g_lock);
        bool new_track = strcmp(title, g_title) || strcmp(artist, g_artist);
        snprintf(g_title, sizeof g_title, "%s", title), snprintf(g_artist, sizeof g_artist, "%s", artist);
        if (px || new_track) free(g_cover), g_cover = px, g_cover_w = w, g_cover_h = h, g_cover_gen++;
        pthread_mutex_unlock(&g_lock);
    }
    rel(props);
}

static void *media_thread(void *arg) {
    (void)arg;
    if (!winrt_load() || FAILED(pRoInitialize(1))) return LOG("[tilinkbeats] no Windows media sessions\n"), NULL;
    bool engaged = false;        // a station of ours used the session since it was last let go
    float vol_set = -1;          // the level the browser's sound carries (-1: its own)
    DWORD opened_at = 0, cmd_at = 0;
    while (!g_quit) {
        char list[64];
        pthread_mutex_lock(&g_lock);
        bool on = g_want_on, playing = g_want_playing;
        snprintf(list, sizeof list, "%s", g_want_list);
        pthread_mutex_unlock(&g_lock);
        if (atomic_exchange(&g_pl_fetch, false)) {
            char id[64];
            pthread_mutex_lock(&g_lock);
            snprintf(id, sizeof id, "%s", g_pl_id);
            pthread_mutex_unlock(&g_lock);
            if (id[0]) playlist_fetch(id);
        }
        if (!on && !engaged) { Sleep(250); continue; }
        void *session = session_find();
        DWORD now = GetTickCount();
        int state = 0;
        // (a plain station takes the app as it is, unless we opened it on a playlist: then it goes to the liked music)
        if (on && !list[0] && (!session || (g_opened && strcmp(g_opened_list, LIKED)))) snprintf(list, sizeof list, "%s", LIKED);
        // (between two tracks the session can be gone for a moment: while our window is still up on this list, it is
        // waited for, since opening the list again would start it from its first track)
        int windows = 0;
        if (!session && g_opened && !strcmp(g_opened_list, list)) EnumWindows(count_site_window, (LPARAM)&windows);
        bool reopen = on && list[0] && !windows && (!session || !g_opened || strcmp(g_opened_list, list));
        if (reopen && playing && (!opened_at || now - opened_at > 20000 || (g_opened && strcmp(g_opened_list, list)))) {
            session_pause_wait(session);   // (another list plays there: closing its window then asks nothing)
            rel(session), session = NULL;
            window_open(list);
            opened_at = GetTickCount(), now = opened_at;
        }
        if (!session && !on) {   // (let go with no session left: its window, if we opened one, closes all the same)
            engaged = false;
            if (g_opened) windows_close(), g_opened = false, opened_at = 0;
            if (vol_set >= 0) browser_volume(-1), vol_set = -1;
        }
        if (g_ours && now - opened_at > 40000) ours_minimize();   // (it never played: not left in the corner)
        if (!session) state = on && opened_at && now - opened_at < 30000 ? 1 : 0;
        else {
            void *info = NULL;
            int status = 0;
            if (SUCCEEDED(SLOT(session, 9, HRESULT(WINAPI *)(void *, void **))(session, &info)) && info)
                SLOT(info, 7, HRESULT(WINAPI *)(void *, int *))(info, &status), rel(info);
            bool is_playing = status == 4;
            if (is_playing && g_ours) ours_minimize();   // (its player runs: the window can go)
            state = is_playing ? 3 : 2;
            bool want = on && playing;
            if (on) engaged = true;
            if (want != is_playing && now - cmd_at > 1500) fire(session, want ? 10 : 11), cmd_at = now;
            if (!on && (!is_playing || want == is_playing)) engaged = false;   // paused: the app is the player's again
            if (on && atomic_exchange(&g_next, false)) fire(session, 16);
            if (on && atomic_exchange(&g_prev, false)) fire(session, 17);
            // the radio's volume on the browser's sound while the station plays; its own again once it has stopped
            float level = atomic_load(&g_volume);
            if (on && is_playing && (vol_set < 0 || level > vol_set + 0.01f || level < vol_set - 0.01f)) browser_volume(level), vol_set = level;
            if (!engaged && vol_set >= 0) browser_volume(-1), vol_set = -1;
            // the radio is off, or its cycle is gone: the window we opened closes (a player's own one stays, paused)
            if (!on && !engaged && g_opened) {
                if (!windows_close()) LOG("[tilinkbeats] a YouTube Music window stayed open\n");
                g_opened = false, opened_at = 0;
                LOG("[tilinkbeats] YouTube Music window closed\n");
            }
            if (on) track_read(session);
            rel(session);
        }
        pthread_mutex_lock(&g_lock);
        g_state = state;
        pthread_mutex_unlock(&g_lock);
        Sleep(on ? 300 : 150);
    }
    return NULL;
}

static void start(void) {
    if (g_started) return;
    pthread_t t;
    g_started = !pthread_create(&t, NULL, media_thread, NULL);
    if (g_started) pthread_detach(t);
}

bool st_media_supported(void) { return true; }

void st_media_want(const char *url, bool playing) {
    char id[64] = "";
    if (url && url[0]) list_id(url, id, sizeof id);
    pthread_mutex_lock(&g_lock);
    g_want_on = url != NULL, g_want_playing = playing;
    snprintf(g_want_list, sizeof g_want_list, "%s", id);
    if (url) start();
    pthread_mutex_unlock(&g_lock);
}

void st_media_next(void) { g_next = true; }
void st_media_prev(void) { g_prev = true; }
void st_media_volume(float level) { atomic_store(&g_volume, level < 0 ? 0 : level > 1 ? 1 : level); }

int st_media_now(char *title, size_t tcap, char *artist, size_t acap, unsigned *cover_gen) {
    pthread_mutex_lock(&g_lock);
    int state = g_state;
    snprintf(title, tcap, "%s", g_title), snprintf(artist, acap, "%s", g_artist);
    if (cover_gen) *cover_gen = g_cover ? g_cover_gen : 0;
    pthread_mutex_unlock(&g_lock);
    return state;
}

static uint8_t *copy_px(const uint8_t *px, int w, int h, int *ow, int *oh) {
    uint8_t *out = px && w > 0 && h > 0 ? malloc((size_t)w * h * 4) : NULL;
    if (out) memcpy(out, px, (size_t)w * h * 4), *ow = w, *oh = h;
    return out;
}

uint8_t *st_media_cover(int *w, int *h) {
    pthread_mutex_lock(&g_lock);
    uint8_t *out = copy_px(g_cover, g_cover_w, g_cover_h, w, h);
    pthread_mutex_unlock(&g_lock);
    return out;
}

uint8_t *st_media_playlist_cover(const char *url, int *w, int *h, unsigned *gen) {
    char id[64];
    if (!list_id(url, id, sizeof id)) return *gen = 0, NULL;
    pthread_mutex_lock(&g_lock);
    if (strcmp(id, g_pl_id)) {   // another link: its picture is fetched by the worker
        snprintf(g_pl_id, sizeof g_pl_id, "%s", id);
        free(g_pl_cover), g_pl_cover = NULL, g_pl_gen++;
        g_pl_fetch = true;
        start();
    }
    *gen = g_pl_cover ? g_pl_gen : 0;
    uint8_t *out = w ? copy_px(g_pl_cover, g_pl_w, g_pl_h, w, h) : NULL;
    pthread_mutex_unlock(&g_lock);
    return out;
}

void st_media_shutdown(void) {
    static atomic_bool done;
    if (atomic_exchange(&done, true)) return;
    g_quit = true;
    // (from here: the worker may be gone before it sees the station stop. Paused first, so the window closes unasked;
    // should it stay open all the same, the music is at least paused)
    if (winrt_load()) pRoInitialize(1);
    void *session = session_find();
    bool opened = g_opened;
    if (session) session_pause_wait(session);
    rel(session);
    bool closed = opened && windows_close();
    g_opened = false;
    browser_volume(-1);
    LOG("[tilinkbeats] the game ends: YouTube Music %s%s\n", session ? "paused" : "had no session",
        !opened ? "" : closed ? ", its window closed" : ", its window stayed open");
}

#endif
