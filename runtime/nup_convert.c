// Between the game files' folder and a NUP file (nup_convert.h)
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE  // (syncfs)
#endif
#include "nup_convert.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <sys/file.h>
#endif

#include "game_files.h"
#include "gamefs.h"
#include "nup_mount.h"
#include "paths.h"
#include "platform.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define PART ".part"  // after the .nup's name, until it is whole and checked

// ---- the note of what is being made (root/NUP_NOTE), there from before the first byte to after the last step. It is locked
// meanwhile: a note nobody has locked is of a run that didn't finish. Lines: "file <path>", "id <hex>", "index <hex>".
typedef struct { int fd; char path[1200], text[2600]; } Note;

static bool lock_fd(int fd) {
#ifdef _WIN32
    OVERLAPPED o = {.Offset = 1u << 30};  // (a byte past the text: the note itself can still be read)
    return LockFileEx((HANDLE)_get_osfhandle(fd), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &o);
#else
    return !flock(fd, LOCK_EX | LOCK_NB);
#endif
}

static bool note_write(Note *n) {
    size_t k = strlen(n->text);
    return pwrite(n->fd, n->text, k, 0) == (ssize_t)k && !fsync(n->fd);
}
static void hex_line(Note *n, const char *key, const uint8_t *b, int size) {
    size_t k = strlen(n->text);
    k += (size_t)snprintf(n->text + k, sizeof n->text - k, "%s ", key);
    for (int i = 0; i < size; i++) k += (size_t)snprintf(n->text + k, sizeof n->text - k, "%02x", b[i]);
    snprintf(n->text + k, sizeof n->text - k, "\n");
}
static bool note_open(Note *n, const char *root) {
    n->text[0] = 0;
    snprintf(n->path, sizeof n->path, "%s/" NUP_NOTE, root);
    n->fd = open(n->path, O_RDWR | O_CREAT | O_BINARY, 0644);
    if (n->fd >= 0 && lock_fd(n->fd)) return true;
    if (n->fd >= 0) close(n->fd);
    n->fd = -1;
    return false;
}
static void note_done(Note *n) {
#ifdef _WIN32
    close(n->fd), remove(n->path);
#else
    remove(n->path), close(n->fd);
#endif
}

static bool exists(const char *p) {
    struct stat st;
    return !stat(p, &st) || rt_is_link(p);
}

// Whether the file at path is the unfinished one of that note: it starts as one, with its id, or has its index
static bool ours(const char *path, const char *id, const char *index) {
    uint8_t h[0x80];
    char hex[65] = "";
    struct stat st;
    if (rt_is_link(path) || stat(path, &st) || !S_ISREG(st.st_mode)) return false;
    if (!st.st_size) return true;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    bool whole = fread(h, 1, sizeof h, f) == sizeof h, begun = whole && !memcmp(h, NUP_UNFINISHED, 8);
    fclose(f);
    if (!whole) return false;
    for (int i = 0; i < (begun ? 16 : 32); i++) snprintf(hex + 2 * i, 3, "%02x", h[(begun ? 8 : 0x18) + i]);
    return begun ? !strcmp(hex, id) : *index && !strcmp(hex, index);
}

void nup_convert_clean(const char *root) {
    char p[1200], line[1400], file[1100] = "", id[65] = "", index[65] = "";
    snprintf(p, sizeof p, "%s/" NUP_NOTE, root);
    if (!exists(p)) return;
    Note n;
    if (!note_open(&n, root)) return;  // (another Savage Wind is at it)
    FILE *f = fopen(p, "rb");
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "file ", 5)) snprintf(file, sizeof file, "%s", line + 5);
        else if (!strncmp(line, "id ", 3)) snprintf(id, sizeof id, "%s", line + 3);
        else if (!strncmp(line, "index ", 6)) snprintf(index, sizeof index, "%s", line + 6);
    }
    if (f) fclose(f);
    bool done = true;
    size_t k = strlen(file), part = strlen(PART);
    if (k > part && !strcmp(file + k - part, PART) && exists(file)) {
        if (!ours(file, id, index)) fprintf(stderr, "[nup] %s isn't the unfinished file it was: left alone\n", file);
        else {
            done = !remove(file);
            fprintf(stderr, "[nup] the unfinished %s: %s\n", file, done ? "deleted" : "can't be deleted");
        }
    } else if (k) {
        char dir[1100];
        snprintf(dir, sizeof dir, "%s", file);
        for (char *s = dir + k; s > dir; s--) if (*s == '/' || *s == '\\') { *s = 0; break; }
        done = exists(dir);  // (its disk isn't connected: the next time)
    }
    static const char *const left[] = {NUP_UNPACKED, NUP_UNUSED};
    for (int i = 0; i < 2; i++) {
        snprintf(p, sizeof p, "%s/%s", root, left[i]);
        if (exists(p)) done &= rt_remove_game_file(root, left[i]);
    }
    if (done) note_done(&n);
    else close(n.fd);
}

// What was written about folders themselves, out to the disk too (Windows writes that down by itself: NTFS' journal)
static void settle(const char *dir) {
#ifdef _WIN32
    (void)dir;
#else
    int fd = open(dir, O_RDONLY);
    if (fd < 0) return;
#ifdef __linux__
    syncfs(fd);
#else
    fsync(fd);
#endif
    close(fd);
#endif
}

// ---- a .nup among the files that get deleted would go with them
// The same folder, whatever it is called: another case, a short name, a link, a share of the same disk
static bool same_folder(const char *a, const char *b) {
#ifdef _WIN32
    const char *const p[2] = {a, b};
    BY_HANDLE_FILE_INFORMATION i[2];
    for (int k = 0; k < 2; k++) {
        wchar_t w[1200];
        if (MultiByteToWideChar(CP_UTF8, 0, p[k], -1, w, 1200) < 1) return false;
        HANDLE h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        bool ok = h != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h, &i[k]);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (!ok) return false;
    }
    if (i[0].nFileIndexLow | i[0].nFileIndexHigh)
        return i[0].dwVolumeSerialNumber == i[1].dwVolumeSerialNumber && i[0].nFileIndexLow == i[1].nFileIndexLow && i[0].nFileIndexHigh == i[1].nFileIndexHigh;
    char x[1100], y[1100];  // (a disk that doesn't number its files)
    return rt_real_path(a, x, sizeof x) && rt_real_path(b, y, sizeof y) && !_stricmp(x, y);
#else
    struct stat s, t;
    return !stat(a, &s) && !stat(b, &t) && s.st_dev == t.st_dev && s.st_ino == t.st_ino;
#endif
}
typedef enum { OUTSIDE, INSIDE, UNKNOWN } Where;  // (UNKNOWN: not there, or the system can't say)
static Where where_is(const char *path, const char *folder) {  // links followed; the folder itself counts as inside
    char at[1200];
    if (!rt_real_path(path, at, sizeof at - 2) || !same_folder(folder, folder)) return UNKNOWN;
    for (;;) {
        if (same_folder(at, folder)) return INSIDE;
        char *s = strrchr(at, '/');
#ifdef _WIN32
        char *b = strrchr(at, '\\');
        if (!s || (b && b > s)) s = b;
#endif
        if (!s || !s[1]) return OUTSIDE;  // (the top of the disk was the last one)
        if (s == at || s[-1] == ':') s++;
        *s = 0;
    }
}
static void folder_of(char *to, size_t cap, const char *file) {
    snprintf(to, cap, "%s", file);
    char *s = strrchr(to, '/');
#ifdef _WIN32
    char *b = strrchr(to, '\\');
    if (!s || (b && b > s)) s = b;
#endif
    if (!s) snprintf(to, cap, ".");
    else s[s == to || s[-1] == ':'] = 0;
}
// The .nup files of nup.txt and what is deleted: each one itself, and the folder of the name it is known by (a link in there)
static Where record_in(const char *root, const char *const *gone, int names) {
    static char path[NUP_RECORD_MAX][1100];
    int parts = nup_record_paths(root, path, NUP_RECORD_MAX);
    Where all = parts ? OUTSIDE : UNKNOWN;
    for (int k = 0; k < parts; k++) {
        char dir[1100], p[1200];
        folder_of(dir, sizeof dir, path[k]);
        for (int i = 0; i < names; i++) {
            if ((size_t)snprintf(p, sizeof p, "%s/%s", root, gone[i]) >= sizeof p) return UNKNOWN;
            if (!exists(p)) continue;
            Where a = where_is(path[k], p), b = where_is(dir, p);
            if (a == INSIDE || (a == OUTSIDE && b == INSIDE)) return INSIDE;
            if (a == UNKNOWN || b == UNKNOWN) all = UNKNOWN;
        }
    }
    return all;
}
static Where record_in_folders(const char *root) {
    static const char *const gone[] = {"romfs", "aoc1", "aoc2", NUP_UNPACKED, NUP_UNUSED};
    return record_in(root, gone, sizeof gone / sizeof *gone);
}
bool nup_inside_folder(const char *root) { return record_in_folders(root) == INSIDE; }
bool nup_inside_game_files(const char *root) { return record_in(root, GAME_FILES, sizeof GAME_FILES / sizeof *GAME_FILES) == INSIDE; }

NupResult nup_convert(const char *root, const char *version, const char *file, const NupRun *run, void (*step)(NupStep),
                      char *found, size_t cap, GfcEach each, void *ctx) {
    char part[1100];
    uint8_t id[16];
    NupResult r = NUP_OK;
    Note note;
    Nup *n = NULL;
    if (cap) *found = 0;
    if ((size_t)snprintf(part, sizeof part, "%s" PART, file) >= sizeof part || strpbrk(file, "\r\n")) return NUP_WRITE;
    char dir[1100];
    folder_of(dir, sizeof dir, file);
    Where in = where_is(dir, root);
    if (in != OUTSIDE) return in == INSIDE ? NUP_INSIDE : NUP_WRITE;
    if (step) step(NUP_STEP_LIST);
    NupFolder *f = nup_folder_open(root, version, &r, found, cap, each, ctx);
    if (!f) return r;
    if (exists(file) || exists(part)) { nup_folder_close(f); return NUP_EXISTS; }
    if (!note_open(&note, root)) { nup_folder_close(f); return NUP_BUSY; }
    for (int i = 0; i < 4; i++) { uint32_t v = arc4random(); memcpy(id + 4 * i, &v, 4); }
    snprintf(note.text, sizeof note.text, "file %s\n", part);
    hex_line(&note, "id", id, 16);
    if (!note_write(&note)) r = NUP_WRITE;
    bool made = r == NUP_OK;
    if (r == NUP_OK && step) step(NUP_STEP_PACK);
    if (r == NUP_OK && (r = nup_folder_write(f, part, id, run, found, cap)) == NUP_EXISTS) made = false;
    if (r == NUP_OK) {
        hex_line(&note, "index", nup_folder_index_sha(f), 32);
        r = note_write(&note) ? nup_folder_seal(f, part) : NUP_WRITE;
    }
    if (r == NUP_OK && step) step(NUP_STEP_COMPARE);
    if (r == NUP_OK) r = nup_folder_compare(f, part, run, found, cap);
    if (r == NUP_OK && exists(file)) r = NUP_EXISTS;
    if (r == NUP_OK && rename(part, file)) r = NUP_WRITE;
    bool named = r == NUP_OK;
    if (named) {
        settle(dir);
        if ((n = nup_open(&file, 1, &r, found, cap)) && !nup_record_write(root, n, true)) r = NUP_WRITE;
        nup_close(n);
    }
    if (r != NUP_OK && named) remove(file);  // (nup.txt couldn't be written: nothing would use it)
    else if (r != NUP_OK && made) remove(part);
    if (exists(part)) close(note.fd);  // (the next start's)
    else note_done(&note);
    nup_folder_close(f);
    return r;
}

static bool path_of(char *to, size_t cap, const char *root, const char *name) { return (size_t)snprintf(to, cap, "%s/%s", root, name) < cap; }

NupResult nup_back_to_folder(const char *root, const NupRun *run, void (*step)(NupStep), char *found, size_t cap) {
    static const char *const tops[] = {"aoc2", "aoc1", "romfs"};  // (romfs last: without it there are no game files there)
    static char path[NUP_RECORD_MAX][1100];
    const char *paths[NUP_RECORD_MAX];
    char p[2300], to[2300];
    NupResult r = NUP_UNREADABLE;
    NupContents c = {0};
    Note note;
    if (cap) *found = 0;
    int parts = nup_record_paths(root, path, NUP_RECORD_MAX);
    for (int k = 0; k < parts; k++) paths[k] = path[k];
    if (step) step(NUP_STEP_LIST);
    Nup *n = parts ? nup_open(paths, parts, &r, found, cap) : NULL;
    if (n && !nup_record_same(root, n)) r = NUP_DIFFERENT, snprintf(found, cap, "%s", path[0]);
    if (n && r == NUP_OK) r = nup_plan(n, &c, found, cap);
    if (r == NUP_OK && !c.game) r = NUP_NO_GAME;
    if (r == NUP_OK && nup_inside_folder(root)) r = NUP_INSIDE;
    uint8_t (*sha)[32] = r == NUP_OK ? malloc((size_t)nup_files(n) * sizeof *sha) : NULL;
    if (r == NUP_OK && !sha) r = NUP_NO_MEMORY;
    if (r == NUP_OK && !note_open(&note, root)) r = NUP_BUSY;
    if (r != NUP_OK) { free(sha), nup_close(n); return r; }

    path_of(p, sizeof p, root, "romfs");
    bool there = exists(p), swap = false;
    note_write(&note);
    if (there) {
        NupFolder *f = nup_folder_open(root, c.version, &r, found, cap, NULL, NULL);  // (nothing missing, nothing beside them)
        nup_folder_close(f);
        if (!f) r = r == NUP_NO_MEMORY ? r : NUP_DIFFERENT;
        if (r == NUP_OK && step) step(NUP_STEP_READ);
        if (r == NUP_OK) r = nup_extract(n, NULL, "!exefs", run, sha, found, cap);
        if (r == NUP_OK && step) step(NUP_STEP_COMPARE);
        if (r == NUP_OK) r = nup_extracted_compare(n, root, "!exefs", sha, run, found, cap);
    } else {
        rt_remove_game_file(root, NUP_UNPACKED);
        if (!path_of(to, sizeof to, root, NUP_UNPACKED) || mkdir(to, 0755)) r = NUP_WRITE;
        if (r == NUP_OK && step) step(NUP_STEP_UNPACK);
        if (r == NUP_OK) r = nup_extract(n, to, "!exefs", run, sha, found, cap);
        if (r == NUP_OK && step) step(NUP_STEP_COMPARE);
        if (r == NUP_OK) r = nup_extracted_compare(n, to, "!exefs", sha, run, found, cap);
        if (r == NUP_OK) settle(to);
        swap = r == NUP_OK;
    }
    for (int i = 0; i < 3 && swap && r == NUP_OK; i++) {
        path_of(p, sizeof p, to, tops[i]);
        char at[1200];
        path_of(at, sizeof at, root, tops[i]);
        if (!exists(p)) continue;  // (no DLC in it: one set up from its own folders stays)
        if (exists(at) && !rt_remove_game_file(root, tops[i])) r = NUP_WRITE;  // (a rest of a deleted copy: the .nup's is in use)
        else if (rename(p, at)) r = NUP_WRITE;
        if (r != NUP_OK) snprintf(found, cap, "%s", tops[i]);
    }
    if (r == NUP_OK) {
        settle(root);
        path_of(p, sizeof p, root, NUP_RECORD);
        if (remove(p)) r = NUP_WRITE;
        settle(root);
    }
    if (!there) rt_remove_game_file(root, NUP_UNPACKED);
    note_done(&note);
    free(sha);
    nup_close(n);
    return r;
}

static bool freed_in(const char *dir, bool (*stop)(void), uint64_t *bytes, int depth) {
    char p[4096];
    DIR *d = depth < 40 ? opendir(dir) : NULL;
    if (!d) return false;
    bool ok = true;
    for (struct dirent *e; ok && (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (stop && stop()) { ok = false; break; }
        if ((size_t)snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= sizeof p) { ok = false; break; }
#ifdef _WIN32
        BY_HANDLE_FILE_INFORMATION i;
        HANDLE h = CreateFileA(p, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        ok = h != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h, &i);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (!ok || i.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        if (i.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ok = freed_in(p, stop, bytes, depth + 1);
        else if (i.nNumberOfLinks < 2) *bytes += (uint64_t)i.nFileSizeHigh << 32 | i.nFileSizeLow;
#else
        struct stat st;
        ok = !lstat(p, &st);
        if (ok && S_ISDIR(st.st_mode)) ok = freed_in(p, stop, bytes, depth + 1);
        else if (ok && S_ISREG(st.st_mode) && st.st_nlink < 2) *bytes += (uint64_t)st.st_size;
#endif
    }
    closedir(d);
    return ok;
}
bool nup_folder_freed(const char *root, bool (*stop)(void), uint64_t *bytes) {
    static const char *const tops[] = {"romfs", "aoc1", "aoc2"};
    char p[1200];
    bool ok = true;
    *bytes = 0;
    for (int i = 0; i < 3 && ok; i++) {
        path_of(p, sizeof p, root, tops[i]);
        if (exists(p) && !rt_is_link(p)) ok = freed_in(p, stop, bytes, 0);
    }
    return ok;
}

bool nup_delete_folder(const char *root) {
    char p[1200], q[1200];
    Note note;
    path_of(p, sizeof p, root, "aoc1");
    bool dlc = gf_mounted(p), ok = true;
    path_of(p, sizeof p, root, "romfs");
    // (these are what the game is played from, or the .nup would go with them)
    if (!gf_mounted(p) || record_in_folders(root) != OUTSIDE || !note_open(&note, root)) return false;
    note_write(&note);
    // Out of its place first, in one step: half a romfs/ must never be taken for the game's
    static const char *const tops[] = {"romfs", "aoc1", "aoc2"};
    for (int i = 0; i < (dlc ? 3 : 1); i++) {
        path_of(p, sizeof p, root, tops[i]), path_of(q, sizeof q, root, NUP_UNUSED);
        if (!exists(p)) continue;
        ok &= !rt_is_link(p) && rt_remove_game_file(root, NUP_UNUSED) && !rename(p, q) && rt_remove_game_file(root, NUP_UNUSED);
    }
    if (exists(q)) close(note.fd);
    else note_done(&note);
    return ok;
}
