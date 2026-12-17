// The parts of SW Update that are plain logic (runtime/update_core.c; tools/test_update_core.c tests them on any OS):
// release versions, choosing a release from GitHub's list, the release's file list (sw-manifest.txt), safe paths.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// "0.5.1-alpha.5" (a leading v is accepted). Valid: three numbers, optionally -alpha.N / -beta.N / -rc.N, then
// optionally -nightly.<YYYYMMDDHHMM> (a nightly build of that version: Makefile NIGHTLY).
bool uc_version_valid(const char *v);
bool uc_version_nightly(const char *v);  // valid and a nightly build's
// <0, 0, >0 as a is older than, the same as or newer than b. A final version is newer than its own pre-releases, a
// nightly newer than the version it was built from and than the nightlies built before it.
int uc_version_cmp(const char *a, const char *b);

// The rolling release nightly builds come from (.github/workflows/nightly.yml): one, replaced at every build
#define UC_NIGHTLY_TAG "nightly"

typedef struct {
    char version[64];    // no leading v
    char tag[64];
    char page_url[512];  // the release's page
    char zip_name[256], zip_url[1024], sig_url[1024];
    char digest[65];     // sha256 of the zip as GitHub reports it (lowercase hex), "" if it didn't
    uint64_t zip_size;
} UcRelease;

typedef enum {
    UC_PICK_UPDATE,      // out: the newest release newer than current
    UC_PICK_CURRENT,     // nothing newer that can be installed
    UC_PICK_BAD_JSON,    // not the list of releases GitHub sends
} UcPick;

// json: GET /repos/<owner>/<repo>/releases (a JSON array, newest first or not). suffix: the end of this platform's
// asset ("-windows.zip", "-x86_64.AppImage"...). Drafts, tags that aren't versions and releases without both that asset
// and its ".sig" are passed over; *skipped_unsigned counts newer releases passed over for lack of a signature (may be NULL).
// current a nightly build's version: only the UC_NIGHTLY_TAG release, its version read from its asset's name; any
// other current: never a nightly.
UcPick uc_pick_release(const char *json, const char *current, const char *suffix, UcRelease *out, int *skipped_unsigned);

// The update channel (Configuration > General > Updates, settings update_channel; SW Update reads it from
// SAVAGEWIND_UPDATE_CHANNEL): the build's own (a nightly build nightly, a release build stable), or one chosen.
typedef enum { UC_CHANNEL_BUILD, UC_CHANNEL_STABLE, UC_CHANNEL_NIGHTLY } UcChannel;
UcChannel uc_channel_from_env(void);  // SAVAGEWIND_UPDATE_CHANNEL: "stable", "nightly", else the build's
// uc_pick_release on a channel. Nightly: the UC_NIGHTLY_TAG release only. Stable: releases only, and from a nightly
// build the newest release at least as new as the version the nightly was built from (back to stable).
UcPick uc_pick_release_on(const char *json, const char *current, const char *suffix, UcChannel channel, UcRelease *out,
                          int *skipped_unsigned);
bool uc_release_nightly(const UcRelease *r);  // the UC_NIGHTLY_TAG release's: checked with the nightly key

typedef struct {
    char sha256[65];
    uint64_t size;
    char *path;  // relative, forward slashes
} UcFile;

typedef struct {
    char version[64];
    UcFile *files;
    int count;
} UcManifest;

// text: sw-manifest.txt, NUL-terminated. false: why says what is wrong with it. Every path is checked by uc_path_safe.
bool uc_manifest_parse(const char *text, UcManifest *out, char *why, size_t why_size);
void uc_manifest_free(UcManifest *m);
const UcFile *uc_manifest_find(const UcManifest *m, const char *path);  // case-insensitive, as Windows' files are

// A relative path made only of ordinary names: nothing absolute, no "..", "." or empty parts, no drive or stream
// (":"), no backslashes, no name Windows reserves (CON, NUL, COM1...), none ending in a dot or a space.
bool uc_path_safe(const char *path);

// The folder a release's zip keeps everything in, "Savage Wind/": path without it, NULL if path isn't inside it.
const char *uc_strip_top(const char *zip_path);

// hex (2n digits, either case) to n bytes. false: anything else.
bool uc_hex_decode(const char *hex, uint8_t *out, size_t n);

// The launcher that installed this release and updates it from GitHub itself, or NULL: SW Update then stays out of
// its way (two updaters on one folder fight over its files). dir: the release's folder (the exe's, the AppImage's);
// up: the one above it ("" when there is none - a launcher may keep the zip's top folder); has(dir, name): whether
// that file is there; recomplauncher: $RECOMPLAUNCHER. Either path separator.
const char *uc_launcher_installed(const char *dir, const char *up, bool (*has)(const char *dir, const char *name),
                                  const char *recomplauncher);

// Whether that launcher (NULL: none) updates a copy of this version. RecompLauncher tells releases apart only by their
// tag (its lib.rs offered_update) and every nightly build is the "nightly" release: it shows the newest one as installed
// and never offers it, so a nightly build keeps its own update check (#1598).
bool uc_launcher_updates(const char *launcher, const char *version);

// Whether the program at exe (a real path) is inside the folder appdir (a real path): an AppImage's own program runs
// from its runtime's mount ($APPDIR). Another AppImage's $APPIMAGE / $APPDIR, inherited, fail it.
bool uc_path_inside(const char *exe, const char *appdir);

#ifdef __cplusplus
}
#endif
