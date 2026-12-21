// The start screen's Saves tab (Settings, menu.mm tab 3; never in the in-game menu: the game must not be running while
// its saves change). It lists the slots of the save folder with their pictures, imports a Wii U / Cemu save
// (runtime/services/save_convert.c), backs the saves up and opens their folder.
//
// An import runs on a worker thread, in two steps with the player's yes between them: the save is converted into a new
// staging folder next to the save folder (the saves are not touched), then, once confirmed, the save folder is moved
// whole to a dated backup folder and the staged one takes its place. Nothing is deleted at any point. Close to 200
// small files and the game's flag tables: well under a second on an SSD, but reading Bootup.pack can take a few on a
// slow disk, so it is not done on the UI thread.
//
// Save profiles (runtime/services/save_profiles.h) are the first section: the profile in use is the save folder everything
// below works on. Their operations (switch, create, copy, rename, delete) run on the same worker, one at a time.
//
// Dates come from the file times of caption.sav (when the game wrote the slot): the save has no date of its own that
// is known without the game's data. The play time is caption.sav's PlayTime flag when it has one, else not shown.
#ifdef SW_METAL
#import <Metal/Metal.h>
#endif
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <atomic>
#include <string>
#include <unordered_map>
#include <vector>

#include "i18n.h"
#include "imgui.h"
#include "ui_theme.h"
#include "option_rows.h"
#include "saves_tab.h"

#include "imageload.h"  // (stb_image: the pictures are JPEG)

extern "C" {
#include "../language.h"
#include "../paths.h"
#include "../services/save_convert.h"
#include "../services/save_history_play.h"
extern const char *g_romfs_dir;
#include "../services/save_profiles.h"
#include "../settings.h"
SDL_Window *ui_window(void);
#ifdef SW_METAL
void *ui_metal_device(void);
#else
uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);  // runtime/nvn/vulkan/imgui_glue.cpp
void vk_imgui_texture_free(uint64_t tex);
#endif
}
void reveal_folder(const std::string &dir);  // launcher.mm: Explorer / Finder / the file manager

namespace {

enum Phase { IDLE, WORKING, CONFIRM, DONE, LOADING };  // of the worker; DONE: the result stays shown until the next job
enum Kind { NONE, IMPORTED, IMPORT_FAILED, BACKED_UP, BACKUP_FAILED, CANCELLED, EXPORTED, EXPORT_FAILED, PROFILE_DONE, PROFILE_FAILED, HISTORY_RESTORED, HISTORY_FAILED };  // (new kinds at the end: tools/test_saves_tab.cpp prints the numbers)
enum Job { JOB_CONVERT, JOB_INSTALL, JOB_BACKUP, JOB_LIST, JOB_EXPORT_STAGE, JOB_EXPORT_INSTALL, JOB_PROFILE, JOB_HISTORY_RESTORE, JOB_HISTORY_LIST };
enum ProfileOp { PO_SWITCH, PO_CREATE, PO_COPY, PO_RENAME, PO_DELETE };

std::string g_game_root;                // <root>/romfs/Pack/Bootup.pack has the flag tables
std::atomic<int> g_phase{IDLE};         // written by the worker, read here (release / acquire: the fields below follow it)
pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
std::string g_picked_import, g_picked_export, g_picked_save_dir;  // the folders the dialogs gave (SDL calls back on any thread)
pthread_t g_worker;
bool g_joinable;                       // only the UI / exit thread starts and joins workers
std::atomic<bool> g_cancel{false};
std::atomic<bool> g_dialog{false};      // the folder dialog is open

// the last job's outcome
Kind g_kind = NONE;
int g_code;                             // ScCode of a failure
std::string g_detail;                   // its variable part (a path or a reason)
std::string g_backup;                   // the backup folder made (or to be made)
std::string g_export_dst;               // the destination folder for export
ScReport g_rep;                         // an import/export: the slots and the flag counts
ScStage *g_stage;                       // converted, waiting for the player's yes
std::string g_stage_dir;
bool g_had_saves;                       // the save folder is there: the import backs it up
int g_warnings, g_files;
bool g_seen_done = true, g_popup_shown;

// the slots in the save folder
struct Thumb { uint64_t tex = 0; int w = 0, h = 0; bool tried = false; };
std::vector<ScSlot> g_slots;
std::vector<ScSlot> g_loaded_slots;      // worker writes; the UI takes it after the phase is published
bool g_slots_ready;
int g_list_return_phase;
ScRecovery g_recovery;                  // worker writes it with the slot list
ScCode g_cleanup_code = SC_OK;
std::string g_cleanup_detail;
std::vector<Thumb> g_thumbs;
struct HistoryRow { ScHistoryEntry save; std::string location, region; };
std::vector<HistoryRow> g_history, g_loaded_history;
bool g_history_ready;
int g_history_last_frame = -100;
std::string g_history_selected;
// the profiles
std::vector<SpProfile> g_profiles;
std::vector<SpProfile> g_loaded_profiles;  // worker writes; the UI takes them with the slots
std::string g_sel;                       // the profile the actions below the list work on (empty: the one in use)
std::string g_loaded_sel;                // worker: the profile to select after its job
bool g_loaded_sel_set;
char g_pname[SP_NAME_MAX + 1];           // the name field
ProfileOp g_pop;                         // the last profile job
SpCode g_pcode;
std::string g_pname_done, g_pdetail;     // its names (what it was done to) and the system's reason
uint64_t g_pbytes;
bool g_delete_open, g_delete_popup_shown;  // the delete confirmation
std::string g_delete_name;
int g_delete_slots;
int g_last_frame = -100;                // the frame the tab was last drawn in: a gap means it was left and is back

std::string save_dir() {
    char buf[1100];
    sp_active_save_dir(NULL, buf, sizeof buf);  // (the same folder the game would use: SAVAGEWIND_SAVE_DIR, else the profile in use)
    std::string d = buf;
    while (d.size() > 1 && (d.back() == '/' || d.back() == '\\')) d.pop_back();
    return d;
}

// ------------------------------------------------------------------ pictures
#ifdef SW_METAL
std::vector<id<MTLTexture>> g_mtl;  // (ImGui only holds the pointer)
#endif

uint64_t texture_rgba(const unsigned char *px, int w, int h) {
#ifdef SW_METAL
    id<MTLDevice> dev = (__bridge id<MTLDevice>)ui_metal_device();
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                   width:w height:h mipmapped:NO];
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    if (!t) return 0;
    [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:px bytesPerRow:(NSUInteger)w * 4];
    g_mtl.push_back(t);
    return (uint64_t)(intptr_t)(__bridge void *)t;
#else
    return vk_imgui_texture_rgba(px, w, h);
#endif
}

void texture_free(uint64_t tex) {
#ifdef SW_METAL
    for (size_t i = 0; i < g_mtl.size(); i++)
        if ((uint64_t)(intptr_t)(__bridge void *)g_mtl[i] == tex) { g_mtl.erase(g_mtl.begin() + i); break; }
#else
    vk_imgui_texture_free(tex);
#endif
}

void free_thumbs() {
    for (Thumb &t : g_thumbs)
        if (t.tex) texture_free(t.tex);
    g_thumbs.clear();
}

std::string slot_picture(const ScSlot &s) { return save_dir() + "/save_0/" + s.name + "/caption.jpg"; }

// One picture per frame, so a long list doesn't hold the frame up
void load_one_thumb() {
    for (size_t i = 0; i < g_slots.size(); i++) {
        Thumb &t = g_thumbs[i];
        if (t.tried || !g_slots[i].has_picture) continue;
        t.tried = true;
        std::string path = slot_picture(g_slots[i]);
        int w, h;
        if (!rt_image_info(path.c_str(), &w, &h) || w <= 0 || h <= 0 || w > 4096 || h > 4096) return;
        unsigned char *px = rt_image_rgba(path.c_str(), &w, &h);
        if (!px) return;
        t.tex = texture_rgba(px, w, h);
        t.w = w, t.h = h;
        rt_image_free(px);
        return;
    }
}

void read_history(const char *dir, const std::string &root) {
    ScHistoryEntry *history = NULL;
    int hn = sc_history_list(dir, &history);
    g_loaded_history.clear();
    if (hn) {
        using PlaceNames = std::unordered_map<std::string, std::string>;
        PlaceNames names;
        const char *lang = language_text_folder();
        auto store_name = [](void *ctx, const char *label, size_t len, const char *name) {
            static_cast<PlaceNames *>(ctx)->emplace(std::string(label, len), name);
        };
        sc_history_place_names(root.c_str(), lang, store_name, &names);
        if (names.empty() && strcmp(lang, "USen"))
            sc_history_place_names(root.c_str(), "USen", store_name, &names);  // i18n-skip: game language folder
        g_loaded_history.reserve(hn);
        for (int i = 0; i < hn; i++) {
            const ScHistoryEntry &entry = history[i];
            g_loaded_history.push_back({entry, names[entry.location_key], names[entry.region_key]});
        }
    }
    free(history);
    g_history_ready = true;
}

void take_history() {
    g_history.swap(g_loaded_history);
    g_loaded_history.clear();
    g_history_ready = false;
}

void read_slots() {  // (worker only: no UI or texture calls)
    ScReport r = {};
    g_cleanup_code = sc_cleanup_stages(save_dir().c_str(), g_stage ? g_stage_dir.c_str() : NULL, &g_recovery, &r);
    g_cleanup_detail = r.detail;
    ScSlot *v = NULL;
    int n = sc_list_slots((save_dir() + "/save_0").c_str(), &v);
    g_loaded_slots.clear();
    if (n) g_loaded_slots.assign(v, v + n);
    free(v);
    SpProfile *pv = NULL;
    int pn = sp_list(NULL, &pv);
    g_loaded_profiles.assign(pv, pv + pn);
    free(pv);
    read_history(save_dir().c_str(), g_game_root);
    g_slots_ready = true;
}

void take_slots() {
    free_thumbs();
    g_slots.swap(g_loaded_slots);
    g_loaded_slots.clear();
    g_thumbs.assign(g_slots.size(), Thumb());
    take_history();
    g_profiles.swap(g_loaded_profiles);
    g_loaded_profiles.clear();
    if (g_loaded_sel_set) g_sel = g_loaded_sel, g_loaded_sel_set = false;
    bool sel_ok = false;
    for (const SpProfile &p : g_profiles) sel_ok |= g_sel == p.name;
    if (!sel_ok) g_sel.clear();
    g_slots_ready = false;
}

// ------------------------------------------------------------------ the worker
struct Work { int what; std::string src, dst; ProfileOp op; };

bool cancel_work(void *) { return g_cancel.load(std::memory_order_relaxed); }

void *worker(void *p) {
    Work *w = (Work *)p;
    std::string save = save_dir();
    ScReport r = {};
    if (w->what == JOB_HISTORY_LIST) {
        read_history(w->src.c_str(), w->dst);
        g_phase.store(IDLE, std::memory_order_release);
    } else if (w->what == JOB_LIST) {
        read_slots();
        g_phase.store(g_list_return_phase, std::memory_order_release);
    } else if (w->what == JOB_HISTORY_RESTORE) {
        ScCode c = sc_history_restore(save.c_str(), w->src.c_str(), &r);
        g_code = c;
        g_detail = r.detail;
        g_kind = c == SC_OK ? HISTORY_RESTORED : HISTORY_FAILED;
        sc_report_free(&r);
        read_slots();
        g_phase.store(g_kind == NONE ? IDLE : DONE, std::memory_order_release);
    } else if (w->what == JOB_PROFILE) {
        const char *a = w->src.c_str(), *b = w->dst.c_str();
        sp_cleanup(NULL);  // (what an interrupted copy or delete left)
        SpCode c = SP_OK;
        uint64_t bytes = 0;
        std::string select;  // what is selected afterwards
        switch (w->op) {
        case PO_SWITCH: c = sp_set_active(NULL, a), select = a; break;
        case PO_CREATE: c = sp_create(NULL, b), select = b; break;
        case PO_COPY: c = sp_copy(NULL, a, b, &bytes), select = c == SP_OK ? b : a; break;
        case PO_RENAME: c = sp_rename(NULL, a, b), select = c == SP_OK ? b : a; break;
        case PO_DELETE: c = sp_delete(NULL, a); break;
        }
        g_pop = w->op, g_pcode = c, g_pdetail = c == SP_OK ? "" : sp_detail(), g_pbytes = bytes;
        g_pname_done = w->op == PO_CREATE || w->op == PO_COPY || w->op == PO_RENAME ? w->dst : w->src;
        g_kind = c == SP_OK ? PROFILE_DONE : PROFILE_FAILED;
        g_loaded_sel = select, g_loaded_sel_set = true;
        read_slots();
        g_phase.store(DONE, std::memory_order_release);
    } else if (w->what == JOB_CONVERT) {
        ScFormat *fmt = NULL;
        ScStage *st = NULL;
        char stage[1100], backup[1100];
        sc_stage_path(save.c_str(), stage, sizeof stage);
        sc_backup_path(save.c_str(), backup, sizeof backup);
        ScLock *probe = NULL;  // (only a look: the install takes the lock again for the swap itself)
        bool in_use = sc_lock_take(save.c_str(), &probe) == SC_LOCK_BUSY;
        sc_lock_drop(probe);
        if (in_use) {  // (a game is running: not worth converting for)
            r.code = SC_IN_USE;
        } else if (cancel_work(NULL)) {
            r.code = SC_CANCELLED;
        } else if (rt_is_link(save.c_str()) || rt_is_link((save + "/save_0").c_str())) {
            r.code = SC_LINKED;
        } else if (sc_format_load((g_game_root + "/romfs/Pack/Bootup.pack").c_str(), &fmt, &r) == SC_OK) {
            ScCancel cancel = {cancel_work, NULL};
            sc_convert_cancel(w->src.c_str(), stage, fmt, 0, &cancel, &st, &r);
            sc_format_free(fmt);
        }
        g_code = r.code, g_detail = r.detail;
        g_rep = r;
        if (r.code == SC_OK) {
            g_stage = st, g_stage_dir = stage, g_backup = backup;
            struct stat sb;
            g_had_saves = stat(save.c_str(), &sb) == 0;
            g_phase.store(CONFIRM, std::memory_order_release);
        } else {
            g_kind = r.code == SC_CANCELLED ? CANCELLED : IMPORT_FAILED;
            g_phase.store(DONE, std::memory_order_release);
        }
    } else if (w->what == JOB_INSTALL) {
        ScCode c = sc_stage_install(g_stage, save.c_str(), g_backup.c_str(), &r);
        g_code = c, g_detail = r.detail, g_warnings = r.warnings;
        if (c == SC_OK) {
            g_stage = NULL;
            g_kind = IMPORTED;
            if (!g_had_saves) g_backup.clear();
        } else {
            if (c == SC_MOVED) sc_stage_keep(g_stage);  // (both copies must stay available for recovery)
            else sc_stage_discard(g_stage);
            g_stage = NULL;
            g_kind = IMPORT_FAILED;
        }
        sc_report_free(&r);
        if (c == SC_OK || c == SC_MOVED) read_slots();
        g_phase.store(DONE, std::memory_order_release);
    } else if (w->what == JOB_EXPORT_STAGE) {
        ScFormat *fmt = NULL;
        ScStage *st = NULL;
        char stage[1100];
        sc_stage_export_path(save.c_str(), stage, sizeof stage);
        ScLock *probe = NULL;
        bool in_use = sc_lock_take(save.c_str(), &probe) == SC_LOCK_BUSY;
        sc_lock_drop(probe);
        if (in_use) {
            r.code = SC_IN_USE;
        } else if (cancel_work(NULL)) {
            r.code = SC_CANCELLED;
        } else if (sc_format_load((g_game_root + "/romfs/Pack/Bootup.pack").c_str(), &fmt, &r) == SC_OK) {
            ScCancel cancel = {cancel_work, NULL};
            sc_convert_cancel(w->src.c_str(), stage, fmt, SC_TO_WIIU, &cancel, &st, &r);
            sc_format_free(fmt);
        }
        g_code = r.code, g_detail = r.detail;
        g_rep = r;
        if (r.code == SC_OK) {
            g_stage = st, g_stage_dir = stage, g_export_dst = w->dst;
            g_phase.store(CONFIRM, std::memory_order_release);
        } else {
            g_kind = r.code == SC_CANCELLED ? CANCELLED : EXPORT_FAILED;
            g_phase.store(DONE, std::memory_order_release);
        }
    } else if (w->what == JOB_EXPORT_INSTALL) {
        ScCode c = sc_stage_export(g_stage, w->dst.c_str(), &r);
        g_code = c, g_detail = r.detail, g_warnings = r.warnings;
        if (c == SC_OK) {
            g_stage = NULL;
            g_kind = EXPORTED;
        } else {
            sc_stage_discard(g_stage);
            g_stage = NULL;
            g_kind = EXPORT_FAILED;
        }
        sc_report_free(&r);
        g_phase.store(DONE, std::memory_order_release);
    } else {
        char backup[1100];
        sc_backup_path(save.c_str(), backup, sizeof backup);
        ScCode c = sc_backup(save.c_str(), backup, &r);
        g_code = c, g_detail = r.detail, g_files = r.n_written, g_backup = backup;
        g_kind = c == SC_OK ? BACKED_UP : BACKUP_FAILED;
        sc_report_free(&r);
        g_phase.store(DONE, std::memory_order_release);
    }
    delete w;
    return NULL;
}

// No worker takes g_lock or waits for the UI. Join without holding that lock, including on exit from the launcher.
void join_worker() {
    if (g_joinable) pthread_join(g_worker, NULL), g_joinable = false;
}

void drop_stage_at_exit() {
    g_cancel.store(true, std::memory_order_relaxed);  // conversion can stop between files; installation always finishes
    join_worker();
    if (g_stage) sc_stage_discard(g_stage), g_stage = NULL;
}

void start(int what, const std::string &src = "", const std::string &dst = "", ProfileOp op = PO_SWITCH) {
    static bool registered;
    if (!registered) registered = true, atexit(drop_stage_at_exit);
    join_worker();  // (the last job has published its result and can now be reaped)
    g_cancel.store(false, std::memory_order_relaxed);
    if (what == JOB_LIST) g_list_return_phase = g_phase.load();
    if (what != JOB_INSTALL && what != JOB_EXPORT_INSTALL && what != JOB_LIST) {
        sc_report_free(&g_rep);
        g_kind = NONE, g_code = 0, g_detail.clear(), g_backup.clear(), g_export_dst.clear(), g_warnings = 0, g_files = 0;
    }
    g_seen_done = false;
    g_phase.store(what == JOB_LIST || what == JOB_HISTORY_LIST ? LOADING : WORKING, std::memory_order_release);
    Work *w = new Work{what, src, dst, op};
    int err = pthread_create(&g_worker, NULL, worker, w);
    if (!err) g_joinable = true;
    else {
        delete w;
        if (g_stage) sc_stage_discard(g_stage), g_stage = NULL;
        g_code = SC_IO, g_detail = strerror(err);
        if (what == JOB_HISTORY_RESTORE) g_kind = HISTORY_FAILED;
        else g_kind = what == JOB_BACKUP ? BACKUP_FAILED : what == JOB_PROFILE ? PROFILE_FAILED :
                      (what == JOB_EXPORT_STAGE || what == JOB_EXPORT_INSTALL) ? EXPORT_FAILED : IMPORT_FAILED;
        g_pop = op, g_pcode = SP_IO, g_pdetail = strerror(err), g_pname_done = dst.empty() ? src : dst;
        g_phase.store(DONE, std::memory_order_release);
    }
}

void SDLCALL folder_picked_import(void *, const char *const *files, int) {
    if (files && files[0]) {
        pthread_mutex_lock(&g_lock);
        g_picked_import = files[0];
        pthread_mutex_unlock(&g_lock);
    }
    g_dialog = false;
}

void SDLCALL folder_picked_export(void *, const char *const *files, int) {
    if (files && files[0]) {
        pthread_mutex_lock(&g_lock);
        g_picked_export = files[0];
        pthread_mutex_unlock(&g_lock);
    }
    g_dialog = false;
}

void SDLCALL folder_picked_save_dir(void *, const char *const *files, int) {
    if (files && files[0]) {
        pthread_mutex_lock(&g_lock);
        g_picked_save_dir = files[0];
        pthread_mutex_unlock(&g_lock);
    }
    g_dialog = false;
}

// ------------------------------------------------------------------ text
// A folder as the player finds it: relative ones are inside the data folder
std::string shown_path(const std::string &p) {
    bool abs = !p.empty() && (p[0] == '/' || p[0] == '\\' || (p.size() > 1 && p[1] == ':'));
    std::string s = abs ? p : std::string(rt_data_root()) + "/" + p;
#ifdef _WIN32
    for (char &c : s)
        if (c == '/') c = '\\';
#endif
    return s;
}

// "2026-10-03 15:40", or just the day (the same in every language)
std::string fmt_time(time_t t, bool day_only = false, bool game_calendar = false) {
    struct tm tmv = {};
    // The caption timestamp already encodes the calendar shown on the native Load screen.
#ifdef _WIN32
    if (game_calendar) gmtime_s(&tmv, &t);
    else localtime_s(&tmv, &t);
#else
    if (game_calendar) gmtime_r(&t, &tmv);
    else localtime_r(&t, &tmv);
#endif
    char b[32];
    strftime(b, sizeof b, day_only ? "%Y-%m-%d" : "%Y-%m-%d %H:%M", &tmv);
    return b;
}

std::string fmt_play(int64_t sec) {
    char b[48];
    snprintf(b, sizeof b, tr("%d h %02d min"), (int)(sec / 3600), (int)(sec % 3600 / 60));
    return b;
}

std::string fmt(const char *en, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char *en, ...) {
    char b[1600];
    va_list ap;
    va_start(ap, en);
    vsnprintf(b, sizeof b, tr(en), ap);
    va_end(ap);
    return b;
}

std::string slot_list(const ScReport &r) {
    std::string s;
    for (int i = 0; i < r.nslots; i++) s += (i ? ", " : "") + std::string(r.slots[i]);
    return s;
}

// What went wrong: a headline and what to do about it (translated here, when it is shown)
void failure_text(int code, Kind kind, std::string *head, std::string *hint) {
    *hint = "";
    switch (code) {
    case SC_NO_SAVE:
        if (kind == BACKUP_FAILED) { *head = tr("There are no saves to back up yet"); break; }
        if (kind == EXPORT_FAILED) { *head = tr("There are no saves to export yet"); break; }
        *head = tr("No Breath of the Wild save found in that folder");
        *hint = tr("Choose the Cemu profile folder (.../user/80000001) or a folder above it.");
        break;
    case SC_SEARCH_LIMIT:
        *head = tr("The search took too long. Choose a folder closer to the save.");
        break;
    case SC_SWITCH_SAVE:
        *head = tr("That is a Switch save already");
        *hint = tr("Savage Wind uses those as they are: copy its files into the save folder instead.");
        break;
    case SC_WIIU_SAVE:
        *head = tr("That is a Wii U save already");
        *hint = tr("Only Switch saves can be exported to Wii U format.");
        break;
    case SC_BAD_SAVE: *head = tr("A save file is damaged or incomplete"); break;
    case SC_NO_BOOTUP:
        *head = tr("The game files weren't found");
        *hint = tr("Set up the game files first (Prelaunch tab).");
        break;
    case SC_BAD_BOOTUP:
        *head = tr("The game files can't be read");
        *hint = tr("Pack/Bootup.pack looks damaged or is not from version 1.9.0. Set up the game files again.");
        break;
    case SC_LINKED:
        *head = tr("The save folder is a link");
        *hint = tr("Savage Wind doesn't replace a linked folder. Use a normal save folder.");
        break;
    case SC_IN_USE:
        *head = tr("Savage Wind is running in a game");
        *hint = tr("Close the game first, then try again.");
        break;
    case SC_MOVED:
        *head = tr("The import stopped halfway");
        *hint = tr("Your previous saves are safe in the backup folder shown below. Rename that folder to save to get them back.");
        break;
    default:
        *head = tr("Files could not be read or written");
        *hint = tr("Close anything that is using the save folder and try again.");
    }
}

// A profile job that did not work: a headline and what to do about it
void profile_failure_text(int code, std::string *head, std::string *hint) {
    *hint = "";
    switch (code) {
    case SP_NAME_EMPTY: *head = tr("Type a name first"); break;
    case SP_NAME_LONG: *head = fmt("That name is too long (at most %d characters)", (int)SP_NAME_MAX); break;
    case SP_NAME_CHARS:
        *head = tr("That name has characters that can't be used");
        *hint = tr("Use letters, digits, spaces and - _ . ( ) only.");
        break;
    case SP_NAME_RESERVED: *head = tr("That name can't be used"); break;
    case SP_EXISTS: *head = tr("A profile with that name already exists"); break;
    case SP_NOT_FOUND: *head = tr("That profile is not there anymore"); break;
    case SP_IS_DEFAULT: *head = tr("The Default profile can't be renamed or deleted"); break;
    case SP_IS_ACTIVE:
        *head = tr("The profile in use can't be renamed or deleted");
        *hint = tr("Switch to another profile first.");
        break;
    case SP_IN_USE:
        *head = tr("Savage Wind is running in a game with that profile");
        *hint = tr("Close the game first, then try again.");
        break;
    case SP_NO_SPACE:
        *head = tr("Not enough free disk space for the copy");
        *hint = tr("Free some space and try again.");
        break;
    case SP_LINKED:
        *head = tr("That profile folder is a link");
        *hint = tr("Savage Wind doesn't delete linked folders. Remove it yourself if you want it gone.");
        break;
    default:
        *head = tr("Files could not be read or written");
        *hint = tr("Close anything that is using the save folders and try again.");
    }
}

// The last job's result, as lines in the rows' pane
void draw_result(int phase) {
    const ImVec4 gold = ImGui::ColorConvertU32ToFloat4(UI_ACCENT_LIGHT), bad(1, 0.5f, 0.4f, 1);
    ImGui::PushTextWrapPos(0);
    if (phase == WORKING) {
        ImGui::TextColored(gold, "%s", tr("Working..."));
    } else if (g_kind == IMPORTED) {
        ImGui::TextColored(gold, "%s", tr("Import finished"));
        ImGui::TextWrapped("%s", fmt("Slots imported: %s", slot_list(g_rep).c_str()).c_str());
        ImGui::TextDisabled("%s", fmt("From: %s", shown_path(g_rep.root).c_str()).c_str());
        ImGui::TextWrapped("%s", fmt("Flags: %u kept, %u set to defaults (not in the old save), %u dropped (not in this game "
                                     "version).", g_rep.kept, g_rep.defaulted, g_rep.dropped).c_str());
        for (int i = 0; i < g_rep.nslots; i++) {  // (per slot: what the older game did not have, and what the new one dropped)
            unsigned def = 0, drop = 0;
            for (int k = 0; k < g_rep.nfiles; k++) {
                const ScFlagFile &f = g_rep.files[k];
                size_t n = strlen(g_rep.slots[i]);
                if (!strncmp(f.file, g_rep.slots[i], n) && f.file[n] == '/') def += f.defaulted, drop += f.dropped;
            }
            ImGui::TextDisabled("%s", fmt("Slot %s: %u defaulted, %u dropped", g_rep.slots[i], def, drop).c_str());
        }
        ImGui::TextWrapped("%s", fmt("Hero's Path: %d files. Album: %d pictures. Compendium: %d pictures.", g_rep.n_tracker,
                                     g_rep.n_album, g_rep.n_pict).c_str());
        if (!g_backup.empty())
            ImGui::TextWrapped("%s", fmt("Your previous saves are kept in %s", shown_path(g_backup).c_str()).c_str());
        if (g_warnings)
            ImGui::TextColored(bad, "%s", fmt("%d files of the old save folder could not be copied over; they are in the backup.",
                                              g_warnings).c_str());
    } else if (g_kind == EXPORTED) {
        ImGui::TextColored(gold, "%s", tr("Export finished"));
        ImGui::TextWrapped("%s", fmt("Slots exported: %s", slot_list(g_rep).c_str()).c_str());
        ImGui::TextDisabled("%s", fmt("To: %s", shown_path(g_export_dst).c_str()).c_str());
        ImGui::TextWrapped("%s", fmt("Flags: %u kept, %u set to defaults (not in the old save), %u dropped (not in this game "
                                     "version).", g_rep.kept, g_rep.defaulted, g_rep.dropped).c_str());
        for (int i = 0; i < g_rep.nslots; i++) {
            unsigned def = 0, drop = 0;
            for (int k = 0; k < g_rep.nfiles; k++) {
                const ScFlagFile &f = g_rep.files[k];
                size_t n = strlen(g_rep.slots[i]);
                if (!strncmp(f.file, g_rep.slots[i], n) && f.file[n] == '/') def += f.defaulted, drop += f.dropped;
            }
            ImGui::TextDisabled("%s", fmt("Slot %s: %u defaulted, %u dropped", g_rep.slots[i], def, drop).c_str());
        }
        ImGui::TextWrapped("%s", fmt("Hero's Path: %d files. Album: %d pictures. Compendium: %d pictures.", g_rep.n_tracker,
                                     g_rep.n_album, g_rep.n_pict).c_str());
        if (g_warnings)
            ImGui::TextColored(bad, "%s", fmt("%d files could not be copied over.", g_warnings).c_str());
    } else if (g_kind == BACKED_UP) {
        ImGui::TextColored(gold, "%s", tr("Backup finished"));
        ImGui::TextWrapped("%s", fmt("%d files copied to %s", g_files, shown_path(g_backup).c_str()).c_str());
    } else if (g_kind == HISTORY_RESTORED) {
        ImGui::TextWrapped("%s", tr("Save restored. Start the game and select it from the Load screen."));
    } else if (g_kind == HISTORY_FAILED) {
        std::string head, hint;
        failure_text(g_code, g_kind, &head, &hint);
        ImGui::TextColored(bad, "%s", head.c_str());
        if (!hint.empty()) ImGui::TextWrapped("%s", hint.c_str());
        if (!g_detail.empty()) ImGui::TextDisabled("%s", g_detail.c_str());
    } else if (g_kind == PROFILE_DONE) {
        const char *n = g_pname_done.c_str();
        ImGui::TextColored(gold, "%s", g_pop == PO_SWITCH   ? fmt("Now using profile %s", n).c_str()
                                       : g_pop == PO_CREATE ? fmt("Profile %s created", n).c_str()
                                       : g_pop == PO_COPY   ? fmt("Profile copied to %s", n).c_str()
                                       : g_pop == PO_RENAME ? fmt("Profile renamed to %s", n).c_str()
                                                            : fmt("Profile %s deleted", n).c_str());
        if (g_pop == PO_SWITCH) ImGui::TextWrapped("%s", tr("The game uses this profile's saves the next time you play."));
    } else if (g_kind == PROFILE_FAILED) {
        std::string head, hint;
        profile_failure_text(g_pcode, &head, &hint);
        ImGui::TextColored(bad, "%s", head.c_str());
        if (!hint.empty()) ImGui::TextWrapped("%s", hint.c_str());
        if (!g_pdetail.empty() && (g_pcode == SP_IO || g_pcode == SP_NO_SPACE)) ImGui::TextDisabled("%s", g_pdetail.c_str());
        ImGui::TextWrapped("%s", tr("Your profiles were not changed."));
    } else if (g_kind == CANCELLED) {
        ImGui::TextColored(gold, "%s", g_export_dst.empty() ? tr("Import cancelled") : tr("Export cancelled"));
        ImGui::TextWrapped("%s", tr("Nothing was changed."));
    } else if (g_kind == IMPORT_FAILED || g_kind == EXPORT_FAILED || g_kind == BACKUP_FAILED) {
        std::string head, hint;
        failure_text(g_code, g_kind, &head, &hint);
        ImGui::TextColored(bad, "%s", head.c_str());
        if (!hint.empty()) ImGui::TextWrapped("%s", hint.c_str());
        if (!g_detail.empty() && g_code != SC_NO_SAVE && g_code != SC_SWITCH_SAVE && g_code != SC_WIIU_SAVE)
            ImGui::TextDisabled("%s", (g_code == SC_MOVED ? shown_path(g_detail) : g_detail).c_str());  // (that one is the backup folder)
        if (g_code != SC_MOVED) ImGui::TextWrapped("%s", tr("Nothing was changed."));
    }
    ImGui::PopTextWrapPos();
}

// "Import this save?" / "Export this save?": what comes in, and where the old saves go first
void draw_confirm(int phase) {
    if (phase == CONFIRM && !g_popup_shown) {
        ImGui::OpenPopup(g_export_dst.empty() ? "##importok" : "##exportok");
        g_popup_shown = true;
    }
    if (phase != CONFIRM) g_popup_shown = false;
    if (!g_export_dst.empty()) {
        if (!ImGui::BeginPopupModal("##exportok", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) return;
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_ACCENT_LIGHT), "%s", tr("Export this save?"));
        ImGui::PushTextWrapPos(fminf(ImGui::GetFontSize() * 34, ImGui::GetIO().DisplaySize.x * 0.7f));
        ImGui::TextWrapped("%s", fmt("Slots: %s", slot_list(g_rep).c_str()).c_str());
        ImGui::TextDisabled("%s", fmt("To: %s", shown_path(g_export_dst).c_str()).c_str());
        ImGui::Spacing();
        ImGui::TextWrapped("%s", tr("Your Savage Wind saves will stay as they are. Existing files in the destination are preserved with a dated .bak suffix."));
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        bool yes = ImGui::Button(tr("Export"), ImVec2(ImGui::GetFontSize() * 9, 0));
        ImGui::SetItemDefaultFocus();
        ImGui::SameLine();
        bool no = ImGui::Button(tr("Cancel"), ImVec2(ImGui::GetFontSize() * 9, 0)) ||
                  ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        if (yes) {
            ImGui::CloseCurrentPopup();
            start(JOB_EXPORT_INSTALL, "", g_export_dst);
        } else if (no) {
            ImGui::CloseCurrentPopup();
            sc_stage_discard(g_stage);
            g_stage = NULL;
            g_kind = CANCELLED;
            g_seen_done = true;
            g_phase.store(DONE, std::memory_order_release);
        }
        ImGui::EndPopup();
        return;
    }
    if (!ImGui::BeginPopupModal("##importok", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) return;
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_ACCENT_LIGHT), "%s", tr("Import this save?"));
    ImGui::PushTextWrapPos(fminf(ImGui::GetFontSize() * 34, ImGui::GetIO().DisplaySize.x * 0.7f));  // (a small window too)
    ImGui::TextWrapped("%s", fmt("Slots: %s", slot_list(g_rep).c_str()).c_str());
    ImGui::TextDisabled("%s", fmt("From: %s", shown_path(g_rep.root).c_str()).c_str());
    ImGui::Spacing();
    if (g_had_saves) {
        ImGui::TextWrapped("%s", tr("Your current saves are moved to this backup folder first. Nothing is deleted:"));
        ImGui::TextDisabled("%s", shown_path(g_backup).c_str());
    } else {
        ImGui::TextWrapped("%s", tr("You have no saves yet, so there is nothing to back up."));
    }
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    bool yes = ImGui::Button(tr("Import"), ImVec2(ImGui::GetFontSize() * 9, 0));
    ImGui::SetItemDefaultFocus();
    ImGui::SameLine();
    bool no = ImGui::Button(tr("Cancel"), ImVec2(ImGui::GetFontSize() * 9, 0)) ||
              ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    if (yes) {
        ImGui::CloseCurrentPopup();
        start(JOB_INSTALL);
    } else if (no) {
        ImGui::CloseCurrentPopup();
        sc_stage_discard(g_stage);  // (the converted copy: removed again, the saves were never touched)
        g_stage = NULL;
        g_kind = CANCELLED;
        g_seen_done = true;
        g_phase.store(DONE, std::memory_order_release);
    }
    ImGui::EndPopup();
}

// "Delete profile X?": the one place a profile's saves are removed for good
void draw_delete_confirm(int phase) {
    if (g_delete_open && !g_delete_popup_shown) ImGui::OpenPopup("##profdel"), g_delete_popup_shown = true;
    if (!g_delete_open) g_delete_popup_shown = false;
    if (!ImGui::BeginPopupModal("##profdel", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) return;
    ImGui::TextColored(ImVec4(1, 0.5f, 0.4f, 1), "%s", fmt("Delete profile %s?", g_delete_name.c_str()).c_str());
    ImGui::PushTextWrapPos(fminf(ImGui::GetFontSize() * 34, ImGui::GetIO().DisplaySize.x * 0.7f));
    ImGui::TextWrapped("%s", fmt("Its %d slots and everything else saved in it are deleted for good. Your other profiles are not touched.",
                                 g_delete_slots).c_str());
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    bool yes = ImGui::Button(tr("Delete"), ImVec2(ImGui::GetFontSize() * 9, 0));
    ImGui::SameLine();
    ImGui::SetItemDefaultFocus();  // (Cancel is the default: a stray A press keeps the profile)
    bool no = ImGui::Button(tr("Cancel"), ImVec2(ImGui::GetFontSize() * 9, 0)) ||
              ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    if (yes && (phase == IDLE || phase == DONE)) {
        ImGui::CloseCurrentPopup();
        g_delete_open = false;
        start(JOB_PROFILE, g_delete_name, "", PO_DELETE);
    } else if (no) {
        ImGui::CloseCurrentPopup();
        g_delete_open = false;
    }
    ImGui::EndPopup();
}

void draw_history_options(bool busy) {
    if (busy) opt_disable_next();
    bool changed = opt_toggle("Retain manual saves", &g_settings.retain_manual_saves, false,
                              "Keep every manual save for this profile. Autosaves keep rotating.");
    if (changed) fs_manual_history_set_retention(g_settings.retain_manual_saves);
    if (busy) opt_disable_next();
    changed |= opt_toggle("Include manual saves in native load screen", &g_settings.native_save_history, false,
                          "Show archived checkpoints the next time you open Continue or Load.");
    if (changed) settings_save();
}

void draw_history(bool busy, bool in_game = false, bool can_load = true) {
    if (g_history.empty()) {
        opt_disable_next();
        opt_action("No manual saves yet", "", "");
    }
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(g_history.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; i++) {
            const HistoryRow &row = g_history[i];
            const ScHistoryEntry &entry = row.save;
            std::string when = fmt_time(entry.saved, false, true);
            const std::string &place = row.location, &area = row.region;
            std::string play = entry.play_seconds >= 0 ? fmt_play(entry.play_seconds) : "";
            std::string summary = area.empty() ? place : area;
            std::string value = summary.empty() || play.empty() ? summary + play : summary + "   " + play;
            float room = ImGui::GetContentRegionAvail().x - 2 * ImGui::GetFontSize() - ImGui::CalcTextSize(when.c_str()).x;
            if (ImGui::CalcTextSize(value.c_str()).x > room) value = play;
            if (value.empty() && entry.master) value = tr("Master Mode");
            std::string desc = place;
            if (!area.empty() && area != place) desc += (desc.empty() ? "" : "\n") + area;
            if (entry.master) desc += (desc.empty() ? "" : "\n") + std::string(tr("Master Mode"));
            if (!desc.empty()) desc += "\n\n";
            desc += play.empty() ? fmt("Saved %s", when.c_str()) : fmt("Saved %s\nPlay time: %s", when.c_str(), play.c_str());
            if (!in_game) desc += "\n\n" + std::string(tr("Restore this checkpoint to the game's Load screen."));
            ImGui::PushID(entry.id);
            if (busy || !can_load) opt_disable_next();
            if (opt_action(when.c_str(), value.c_str(), desc.c_str()) && !busy && can_load) g_history_selected = entry.id;
            ImGui::PopID();
        }
    }
}

void draw_history_confirm() {
    if (g_history_selected.empty()) return;
    if (!ImGui::IsPopupOpen("##restore-history")) ImGui::OpenPopup("##restore-history");
    if (!ImGui::BeginPopupModal("##restore-history", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar))
        return;
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 28);
    ImGui::TextWrapped("%s", tr("Restore this checkpoint? Your current saves will be backed up first."));
    ImGui::PopTextWrapPos();
    bool yes = ImGui::Button(tr("Restore"), ImVec2(ImGui::GetFontSize() * 8, 0));
    ImGui::SameLine();
    bool no = ImGui::Button(tr("Cancel"), ImVec2(ImGui::GetFontSize() * 8, 0)) ||
              ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    ImGui::SetItemDefaultFocus();
    if (yes) start(JOB_HISTORY_RESTORE, g_history_selected);
    if (yes || no) {
        g_history_selected.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

const SpProfile *find_profile(const std::string &name) {
    for (const SpProfile &p : g_profiles)
        if (p.name == name) return &p;
    return NULL;
}

// The Profiles section: the list (the selected one has the filled ring), then what can be done with the selected one
void draw_profiles(bool busy) {
    opt_section("Profiles");
    if (sp_override_active()) {
        opt_disable_next();
        opt_action("Profiles are off", "",
                   "The SAVAGEWIND_SAVE_DIR setting chooses the save folder for this run, so profiles are not used. "
                   "Remove that setting to use profiles.");
        return;
    }
    const SpProfile *used = NULL;
    for (const SpProfile &p : g_profiles)
        if (p.active) used = &p;
    if (g_sel.empty() && used) g_sel = used->name;
    for (const SpProfile &p : g_profiles) {
        std::string label = p.is_default ? tr("Default") : p.name;
        if (p.active) label = fmt("%s (in use)", label.c_str());
        std::string desc = fmt("Slots: %d", p.slots);
        if (p.saved) desc += "\n" + fmt("Last saved %s", fmt_time(p.saved).c_str());
        if (p.is_default) desc += "\n" + std::string(tr("The saves Savage Wind has always used. This profile can't be renamed or deleted."));
        if (busy) opt_disable_next();
        if (opt_radio(label.c_str(), g_sel == p.name, desc.c_str()) && !busy) g_sel = p.name;
    }
    if (g_profiles.empty()) return;
    const SpProfile *sel = find_profile(g_sel);
    if (!sel) return;
    bool in_use = sel->active, locked = sel->is_default || sel->active;

    opt_section("Selected profile");
    if (busy || in_use) opt_disable_next();
    if (opt_action("Use this profile", "",
                   "The game starts with this profile's saves from now on. Close the game before you switch: a game that "
                   "is running keeps the profile it started with. Your other profiles are not touched.") && !busy && !in_use)
        start(JOB_PROFILE, sel->name, "", PO_SWITCH);
    if (busy) opt_disable_next();
    opt_text("Name for a new profile", g_pname, sizeof g_pname, tr("Type a name"),
             "The name for Create, Copy and Rename below: letters, digits, spaces and - _ . ( ), up to 32 characters.");
    if (busy) opt_disable_next();
    if (opt_action("Create empty profile", "", "Makes a new profile with no saves, named as typed above. The game starts a new "
                                                "adventure in it.") && !busy)
        start(JOB_PROFILE, "", g_pname, PO_CREATE);
    if (busy) opt_disable_next();
    if (opt_action("Copy this profile", "", "Makes a complete copy of the selected profile under the name typed above, "
                                            "with all its slots. Both profiles stay separate afterwards.") && !busy)
        start(JOB_PROFILE, sel->name, g_pname, PO_COPY);
    if (busy || locked) opt_disable_next();
    if (opt_action("Rename this profile", "", "Gives the selected profile the name typed above. Not for the Default "
                                              "profile or the one in use.") && !busy && !locked)
        start(JOB_PROFILE, sel->name, g_pname, PO_RENAME);
    if (busy || locked) opt_disable_next();
    if (opt_action("Delete this profile...", "", "Deletes the selected profile and its saves for good, after asking. Not for "
                                                "the Default profile or the one in use.") && !busy && !locked) {
        g_delete_open = true, g_delete_name = sel->name, g_delete_slots = sel->slots;
    }
    if (opt_action("Open this profile's folder", "", "Opens the selected profile's save folder in your file manager.") && !busy) {
        char dir[1100];
        if (sp_save_dir(NULL, sel->name, dir, sizeof dir)) {
            SDL_CreateDirectory(dir);
            reveal_folder(dir);
        }
    }
}

}  // namespace

unsigned long long ui_texture_rgba(const unsigned char *px, int w, int h) { return texture_rgba(px, w, h); }
void ui_texture_free(unsigned long long tex) { texture_free(tex); }

void saves_tab_set_game_files(const char *root) { g_game_root = root; }

bool saves_tab_busy(void) {
    int p = g_phase.load(std::memory_order_acquire);
    return p == WORKING || p == CONFIRM || p == LOADING || !g_history_selected.empty();
}

void saves_tab_unload(void) {
    drop_stage_at_exit();
    free_thumbs();
    g_slots.clear();
    g_loaded_slots.clear();
    g_history.clear();
    g_loaded_history.clear();
    g_history_selected.clear();
    g_history_ready = false;
    g_history_last_frame = -100;
    g_slots_ready = false;
    g_phase.store(IDLE);
    sc_report_free(&g_rep);
    g_kind = NONE;
    g_export_dst.clear();
    g_last_frame = -100;
}

bool saves_history_play_draw(void) {
    int frame = ImGui::GetFrameCount();
    int phase = g_phase.load(std::memory_order_acquire);
    if (phase != LOADING && g_history_ready) take_history();
    if (phase == IDLE && g_history_last_frame + 3 < frame) {
        std::string root = g_romfs_dir ? g_romfs_dir : "";
        size_t slash = root.find_last_of("/\\");
        root = slash == std::string::npos ? "." : root.substr(0, slash);
        start(JOB_HISTORY_LIST, sp_session_save_dir(), root);
        phase = g_phase.load(std::memory_order_acquire);
    }
    g_history_last_frame = frame;

    bool ready = fs_history_play_ready();
    HistoryPlayStatus status = fs_history_play_status();
    if (!ready) ImGui::TextWrapped("%s", tr("Open Continue on the title screen or System / Load in the game to load an archived checkpoint."));
    if (status == HISTORY_PLAY_BAD_SAVE || phase == DONE)
        ImGui::TextWrapped("%s", tr("This checkpoint could not be read."));
    if (status == HISTORY_PLAY_WRONG_MODE)
        ImGui::TextWrapped("%s", tr("Open Load in the same difficulty as the checkpoint."));
    if (status == HISTORY_PLAY_INTERRUPTED)
        ImGui::TextWrapped("%s", tr("The checkpoint could not be loaded."));

    opt_begin("##history", ImGui::GetFontSize() / 34);
    bool busy = status == HISTORY_PLAY_QUEUED || status == HISTORY_PLAY_LOADING || !g_history_selected.empty();
    draw_history_options(busy);
    if (phase == LOADING || status == HISTORY_PLAY_QUEUED || status == HISTORY_PLAY_LOADING) {
        opt_disable_next();
        opt_action("Working...", "", "");
    } else {
        draw_history(busy, true, ready);
    }
    opt_end();

    bool load = false;
    if (!g_history_selected.empty()) {
        if (!ImGui::IsPopupOpen("##load-history")) ImGui::OpenPopup("##load-history");
        if (ImGui::BeginPopupModal("##load-history", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 28);
            ImGui::TextWrapped("%s", tr("Load this checkpoint? Unsaved progress will be lost."));
            ImGui::PopTextWrapPos();
            ImGui::BeginDisabled(!ready);
            bool yes = ImGui::Button(tr("Load"), ImVec2(ImGui::GetFontSize() * 8, 0));
            ImGui::EndDisabled();
            ImGui::SameLine();
            bool no = ImGui::Button(tr("Cancel"), ImVec2(ImGui::GetFontSize() * 8, 0)) ||
                      ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
            ImGui::SetItemDefaultFocus();
            if (yes) load = fs_history_play_request(g_history_selected.c_str());
            if (yes || no) {
                g_history_selected.clear();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    }
    return load;
}

void saves_tab_draw(void) {
    int frame = ImGui::GetFrameCount();
    if (g_last_frame + 3 < frame) {  // first time, or back after another tab (files may have changed)
        int p = g_phase.load(std::memory_order_acquire);
        if (p == IDLE || p == DONE) start(JOB_LIST);
        pthread_mutex_lock(&g_lock);
        g_picked_import.clear();
        g_picked_export.clear();  // (a folder chosen while the tab was away: not started by surprise)
        pthread_mutex_unlock(&g_lock);
    }
    g_last_frame = frame;
    int phase = g_phase.load(std::memory_order_acquire);
    if (phase != WORKING && phase != LOADING && g_slots_ready) take_slots();
    if (phase == DONE && !g_seen_done) g_seen_done = true;
    std::string picked_import, picked_export, picked_save_dir;
    pthread_mutex_lock(&g_lock);
    picked_import.swap(g_picked_import);
    picked_export.swap(g_picked_export);
    picked_save_dir.swap(g_picked_save_dir);
    pthread_mutex_unlock(&g_lock);
    if (!picked_import.empty() && (phase == IDLE || phase == DONE) && !g_recovery.imported[0])
        start(JOB_CONVERT, picked_import), phase = WORKING;
    if (!picked_export.empty() && (phase == IDLE || phase == DONE) && !g_recovery.imported[0])
        start(JOB_EXPORT_STAGE, save_dir(), picked_export), phase = WORKING;
    if (!picked_save_dir.empty() && (phase == IDLE || phase == DONE) && !g_recovery.imported[0]) {
        snprintf(g_settings.save_dir, sizeof g_settings.save_dir, "%s", picked_save_dir.c_str());
        settings_save();
        start(JOB_LIST);
        phase = LOADING;
    }
    load_one_thumb();

    bool working = phase == WORKING || phase == CONFIRM || phase == LOADING;
    bool recovery = !working && g_recovery.imported[0];
    bool busy = working || recovery;
    opt_begin("##saves", ImGui::GetFontSize() / 34);
    draw_profiles(busy);
    opt_section("Import");
    if (busy) opt_disable_next();
    if (opt_action("Import from Wii U / Cemu...", "",
                   "Imports a Breath of the Wild save from the Wii U or from Cemu. Choose the Cemu profile folder "
                   "(.../user/80000001) or any folder above it. The Hero's Path, the album and the compendium pictures "
                   "come along. Nothing changes until you confirm, and your current saves are backed up first.") && !busy &&
        !g_dialog.exchange(true))
        SDL_ShowOpenFolderDialog(folder_picked_import, NULL, ui_window(), NULL, false);
    opt_section("Export");
    if (busy || g_slots.empty()) opt_disable_next();
    if (opt_action("Export to Wii U / Cemu...", "",
                   "Exports your current saves to Wii U / Cemu format. Choose the destination folder (such as a Cemu "
                   "profile folder, e.g. .../user/80000001). The Hero's Path, the album and the compendium pictures "
                   "are converted. Existing files in the destination are preserved with a dated .bak suffix.") && !busy &&
        !g_slots.empty() && !g_dialog.exchange(true))
        SDL_ShowOpenFolderDialog(folder_picked_export, NULL, ui_window(), NULL, false);
    opt_section("Backup");
    if (busy) opt_disable_next();
    if (opt_action("Back up saves", "",
                   "Copies the whole save folder to a new dated folder in save-backups, next to it. Your saves stay "
                   "where they are.") && !busy)
        start(JOB_BACKUP), phase = WORKING, working = busy = true;
    if (busy) opt_disable_next();
    if (opt_toggle("Back up at each start", &g_settings.save_backups, false,
                   "A copy of the save folder each time the game starts, if anything in it changed. The last 5 are kept "
                   "in save-backups; the ones you make yourself are never removed."))
        settings_save();
    opt_section("Folder");
    if (working) opt_disable_next();
    if (opt_action("Open save folder", "", "Opens the folder with your saves in your file manager.") && !working) {
        if (recovery) reveal_folder(g_recovery.imported);
        else {
            SDL_CreateDirectory(save_dir().c_str());  // (no save yet: the folder is made so there is something to open)
            reveal_folder(save_dir());
        }
    }
    if (busy || sp_override_active()) opt_disable_next();
    if (opt_action("Change save folder...", shown_path(save_dir()).c_str(),
                   "Choose a custom folder on another drive or SSD to store your saves. Existing saves in that folder "
                   "are loaded automatically.") && !busy && !sp_override_active() && !g_dialog.exchange(true))
        SDL_ShowOpenFolderDialog(folder_picked_save_dir, NULL, ui_window(), NULL, false);
    if (g_settings.save_dir[0] && !sp_override_active()) {
        if (busy) opt_disable_next();
        if (opt_action("Reset save folder to default", "",
                       "Revert to using the default save folder inside the game folder.") && !busy) {
            g_settings.save_dir[0] = 0;
            settings_save();
            start(JOB_LIST);
            phase = LOADING;
        }
    }
    if (recovery) {
        opt_section("Result");
        ImGui::TextWrapped("%s", tr("An earlier import was interrupted. The save folder is missing."));
        if (g_recovery.backup[0])
            ImGui::TextWrapped("%s", fmt("Previous saves (if any): %s", shown_path(g_recovery.backup).c_str()).c_str());
        ImGui::TextWrapped("%s", fmt("Imported saves: %s", shown_path(g_recovery.imported).c_str()).c_str());
        ImGui::TextWrapped("%s", tr("Close Savage Wind and rename one of these folders to save to recover it. These folders have been kept."));
    } else if (!working && g_cleanup_code != SC_OK) {
        opt_section("Result");
        ImGui::TextWrapped("%s", tr("Files could not be read or written"));
        ImGui::TextDisabled("%s", g_cleanup_detail.c_str());
    }
    if (phase == WORKING || phase == DONE) {  // (the worker's fields are read only once it has published them)
        opt_section("Result");
        draw_result(phase);
    }
    opt_section("Save History");
    draw_history_options(busy);
    draw_history(busy || !g_history_selected.empty());
    opt_section("Slots");
    if (phase == LOADING) {
        opt_disable_next();
        opt_action("Working...", "", "");
    } else if (g_slots.empty()) {
        opt_disable_next();
        opt_action("No saves yet", "",
                   "There are no saves in the save folder yet. They show up here once you have played, or imported one.");
    } else {
        int64_t best_play = -1;
        time_t best_saved = 0;
        for (const ScSlot &s : g_slots) {
            if (s.play_seconds < 0) continue;
            if (best_play < 0 || s.saved > best_saved ||
                (s.saved == best_saved && s.play_seconds > best_play)) {
                best_saved = s.saved;
                best_play = s.play_seconds;
            }
        }
        if (best_play >= 0) {
            opt_disable_next();
            opt_action("Total play time", fmt_play(best_play).c_str(),
                       "Total play time recorded in your most recent save slot.");
        }
    }
    for (size_t i = 0; i < g_slots.size(); i++) {
        const ScSlot &s = g_slots[i];
        std::string label = fmt("Slot %s", s.name), when = s.saved ? fmt_time(s.saved) : "";
        // the row shows the most of date, time and play time that fits beside the label (the pane has all of it)
        std::string options[] = {s.play_seconds >= 0 ? when + "   " + fmt_play(s.play_seconds) : when, when,
                                 s.saved ? fmt_time(s.saved, true) : ""};
        float room = ImGui::GetContentRegionAvail().x - 2 * ImGui::GetFontSize() - ImGui::CalcTextSize(tr_upper(label.c_str()).c_str()).x;
        std::string value = options[2];
        for (const std::string &o : options)
            if (ImGui::CalcTextSize(o.c_str()).x <= room) { value = o; break; }
        std::string desc = s.play_seconds >= 0 ? fmt("Saved %s\nPlay time: %s", when.c_str(), fmt_play(s.play_seconds).c_str())
                                               : fmt("Saved %s", when.c_str());
        opt_action(label.c_str(), value.c_str(), desc.c_str());
        if (g_thumbs[i].tex) opt_desc_image(g_thumbs[i].tex, g_thumbs[i].w, g_thumbs[i].h);
    }
    opt_end();
    draw_confirm(phase);
    draw_delete_confirm(phase);
    draw_history_confirm();
}
