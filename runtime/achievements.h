// Achievements (runtime/achievements.c, achievements_defs.c, achievements_watch.c).
//
// How it works: the game itself is never touched. A small thread (achievements_watch.c) looks at the game's
// game_data.sav files in the save folder; when one changes (the game saved) it is read and each achievement is checked
// against the flags in it (flag names are stored as crc32 hashes: see test_warp.c for the format). What has been
// earned is kept per save in achievements.txt in the data root: a new game starts with none, and each save shows its own. The overlay (ui/achievements_ui.mm) shows a toast on each unlock and has an "Achievements" tab.
//
// Adding one: a line in g_ach_defs (achievements_defs.c). `tools/ach_tool verify <game_data.sav>` says which of the flag
// names the table uses really are in a save.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ACH_FLAG,   // one flag: value >= min (booleans: min 1); `flag` may be "A,B": alternative names, the highest present counts
    ACH_COUNT,  // how many of flag pattern(first..last) are >= 1; `flag` is a printf pattern with one %d (e.g. "Clear_Dungeon%03d")
    ACH_ALL,    // every flag in the comma-separated list `flag` is >= 1
    ACH_SET,    // how many of the names in `list` are >= 1 (long lists: dishes, Compendium entries); min 0 = all of them
    ACH_SUM,    // the values of the names in `list` added up (enemy defeat counters): reach min
    ACH_STR,    // a string array in the save (horse names): how many of its slots are filled, or (with `list`) equal one of the
                // names in `list` (ignoring case); `flag` names the array (or "#<hex crc32>"), `first` = entries per slot
    ACH_ANY,    // one of the groups in `list` complete: each is a comma-separated list of names, all >= 1 (an armor set's
                // three pieces); progress is the most of one group
    ACH_META,   // every other achievement unlocked, bonus ones aside: not from the save, from what the playthrough has (ach_update)
    ACH_MASTER, // as ACH_FLAG, in a Master Mode save (AoC_HardMode_Enabled in its caption.sav, any slot): once met,
                // it is unlocked for every save, a new game's too (kept apart: "@<tab>*" in achievements.txt)
    ACH_FLAG_NONE,  // first comma-separated flag in `flag` >= min, and every remaining flag in `flag` == 0 (or missing);
                    // once met it stays, whatever the playthrough does later
} AchKind;

typedef struct {
    const char *id;    // stable, saved in achievements.txt: never change one that has shipped
    const char *name;  // English; the overlay runs it through tr()
    const char *desc;
    AchKind kind;
    const char *flag;
    int first, last;  // ACH_COUNT: the numbers the pattern runs over (inclusive); ACH_FLAG: `last` (when > 0) is the
                      // value's unit (MaxHartValue counts quarter hearts: 4, so progress and goal are in hearts)
    uint32_t min;     // ACH_FLAG: the value to reach; ACH_COUNT / ACH_SET: how many flags; ACH_SUM: the total; ACH_STR: slots
    const char *const *list;  // ACH_SET / ACH_SUM: the flag names; ACH_STR: the texts that count (none: any non-empty slot)
    int n_list;
    bool bonus;  // an extra challenge: not needed for ACH_META, and not in the counts (ach_total, ach_unlocked_total)
} AchDef;

extern const AchDef g_ach_defs[];
extern const int g_ach_count;

// The game's own picture for an achievement (achievements_defs.c): an inventory icon's name, or "@" and a Compendium
// photo's (runtime/ui/ach_icon.mm reads it from the player's RomFS)
typedef struct { const char *id, *icon; } AchGameIcon;
extern const AchGameIcon g_ach_game_icons[];
extern const int g_ach_game_icon_count;

// ---- the save image (game_data.sav: 0xC-byte header, then 8-byte entries: crc32 of the name, 32-bit value) ----
typedef struct {
    const uint8_t *data;
    size_t size;
    bool sorted;  // the entries in ascending hash order (the live image: achievements_live.c), looked up by bisection
} AchSave;

uint32_t ach_crc32(const char *s);
bool ach_save_ok(const AchSave *s);                                         // looks like a game_data.sav
// A copy of the image in hash order (the entries of one hash in file order), for ach_save_get to bisect; *out is it, or
// *s with no memory. Free the result.
uint8_t *ach_save_sort(const AchSave *s, AchSave *out);
bool ach_save_get(const AchSave *s, uint32_t hash, uint32_t *value);        // first entry with that hash
bool ach_save_get_named(const AchSave *s, const char *name, uint32_t *value);  // name, or "#<hex crc32>"
// A string array (the horse names): a run of entries with the same hash, 4 characters each; `per` entries make one slot
// (a horse name is 16 = 64 characters, 6 slots). Fills out[i] with the text of slot i ("" when empty; trailing/leading
// blanks cut; plain UTF-8, or ASCII stored as UTF-16LE) and returns how many slots the save holds (at most max).
#define ACH_STR_MAX 257
int ach_save_strings(const AchSave *s, uint32_t hash, int per, char (*out)[ACH_STR_MAX], int max);
// Progress of one achievement in a save: *cur of *target; true when reached.
bool ach_eval(const AchDef *d, const AchSave *s, uint32_t *cur, uint32_t *target);
// Calls cb for each flag name the achievement looks at (a pattern: every number of its range).
void ach_def_flags(const AchDef *d, void (*cb)(const char *name, void *user), void *user);

// ---- what has been earned ----
void ach_state_load(const char *path);         // reads path (missing = nothing earned yet); later changes are saved there (per save file)
bool ach_enabled(void);                        // false when the Achievements setting is turned off
void ach_set_enabled(bool on);                 // enables or disables tracking, unlock toasts, and rewards
void ach_set_blocked(bool blocked);            // true: progress is tracked but nothing unlocks (test warps, future assists)
bool ach_cheats_active(void);                  // true when a gameplay cheat / assist setting is currently enabled
bool ach_paused_by_cheats(void);               // true when cheat-pause is enabled and a cheat was used in this boot
void ach_cheat_used(void);                     // a cheat that is no setting was used (items, rupees, hearts, teleport, console)
bool ach_cheats_were_used(void);               // a cheat, an assist or a test warp was used in this boot
void ach_sync_blocked(void);                   // updates ach_set_blocked() from test_warp_active() + cheat latch
// Achievements belong to a save: each game_data.sav has those its contents meet (a playthrough's progress only adds up).
// What the menu and ach_info show is the save being played: the one the game loaded (opened to read) or saved last, or
// before it opens one, the one written last. A save the game writes is announced against the one that was being played:
// what it has that that one hadn't gets a notice. A new game's first save meets nothing; loading an older save shows its
// achievements again, without notices.
void ach_game_key(const char *save_path, char *out, size_t n);  // the profile folder of a game_data.sav
void ach_game_gone(const char *save_path);   // that save was deleted: its achievements go with it
void ach_set_active(const char *save_path);  // the game opened this game_data.sav to write it (it is being saved)
void ach_game_loaded(const char *save_path);  // ... to read it: loaded, it is the one being played now
// The watcher, for each game_data.sav it looks at: read it again even unchanged (a save the game has loaded: its next
// read is quiet)
bool ach_wants_reread(const char *save_path);
// While playing: the game's flags as they are now in its memory (achievements_live.c reads them, as a save image),
// so achievements unlock the moment they are met instead of at the next save. Each one met now that wasn't at the
// previous call unlocks for the save being played, with its notice. A load or a new game changes the flags all at
// once: for LIVE_SETTLE_S seconds after one (ach_game_loaded, or a flag going back) and after the first call, the
// calls take the flags as they are without notices. Horse names (ACH_STR) stay with the saves; Master Mode (ACH_MASTER) counts here when its flag goes up while playing in Master Mode. Returns the notices.
int ach_live_update(const AchSave *s, time_t now);
void ach_live_start(void);  // achievements_live.c: the thread that reads them (ach_start starts it)
void ach_live_stop(void);
// A game data flag's object in the game's memory by the crc32 of its name (bool: value at +0xb bit 0; s32: at +0x18)
bool ach_live_flag(uint32_t hash, uint64_t *obj, bool *s32);
// The object of the game's second value for the bool flag at `obj` (+0x10 bit 0), kept for one flag (COPIED_HASH there)
bool ach_live_copy(uint64_t obj, uint64_t *copy);
// The entries of a watched text flag (achievements_live.c k_texts) as they are now, in order; 0: not found
enum { ACH_TEXTS = 2, ACH_TEXT_MAX = 8 };
int ach_live_texts(int which, char out[ACH_TEXT_MAX][64]);
int64_t ach_live_play_seconds(void);  // live PlayReport_PlayTime in seconds, or -1 if unavailable / unset
// Checks every achievement against the contents of the save at save_path (time `now`): the save's own achievements, and
// when it is the play's save (the game opened it to write, or it is the one being played), toasts for what the save
// being played until now hadn't. Returns how many toasts that queued.
int ach_update(const char *save_path, const AchSave *s, time_t now);
// The same, given when the save was written (its file time: the save shown before the game opens one is the newest)
int ach_update_at(const char *save_path, const AchSave *s, time_t now, time_t written);
// ... a save the game has just written (runtime/services/fs.c, as it closes or renames it): played, whatever happens
// next (after Ganon's end the game loads it back at once, which would make the watcher's look a quiet one)
int ach_update_played(const char *save_path, const AchSave *s, time_t now, time_t written);
// Reads that save and calls ach_update_played (runtime/achievements_watch.c)
void ach_game_wrote(const char *save_path);

typedef struct {
    const AchDef *def;
    bool unlocked;
    time_t at;  // when (unlocked only)
    uint32_t cur, target;  // progress from the latest save looked at (0 / 0 before the first)
} AchInfo;
void ach_info(int index, AchInfo *out);
int ach_total(void);           // how many there are, and how many the save has: bonus ones aside
int ach_unlocked_total(void);
// Gameplay > Autosave after an achievement (achievements_autosave.c, #1275): an unlock asks for a save; each save write
// is noted (services/fs.c)
void ach_autosave_wanted(void);
void ach_autosave_note_write(void);
// ---- the sound of an unlock ----
// A short "ya-ha-ha!" made from sine waves into out (at most max samples, mono 16-bit at `rate`); returns the sample count.
size_t ach_synth_jingle(int16_t *out, size_t max, int rate);
// The sound `name` of a game sound bank (.bars, `n` bytes at b), decoded to mono 16-bit (malloc'd, `*count` samples at
// `*rate` Hz), or NULL when the bank has no such sound or it isn't DSP-ADPCM (runtime/achievements_bars.c).
int16_t *ach_bars_sound(const uint8_t *b, size_t n, const char *name, int *rate, size_t *count);
// Plays the notice's sound on the default output: the hidden Korok's "Yahaha!" from the player's RomFS, else
// achievement.wav from the data root, else the made-up jingle; render thread (runtime/achievements_sound.c).
void ach_sound_play(void);
void ach_sound_play_final(void);  // ... the last achievement's (ACH_META): a quest completed's jingle from the RomFS

int ach_toast_pending(void);          // unlocks not yet shown
bool ach_toast_take(int *index);      // the oldest one not yet shown: an achievement's index, or an ACH_TOAST_* code
// Notices about an achievement's reward (achievements_rewards.c): ACH_TOAST_REWARD + index, the reward is in the pouch
// (an achievement met before, whose own notice didn't show it); ACH_TOAST_WAITING + index, the pouch has no room for it
#define ACH_TOAST_REWARD 1000
#define ACH_TOAST_WAITING 2000
#define ACH_TOAST_CHEST 3000  // (+ index: no room in the pouch, the reward is in a chest in front of Link)
#define ACH_TOAST_REPORT 4000  // this session reports to RecompLauncher (achievements_report.c); no achievement's
// With the popup style "None" (ACH_POPUP_NONE) an unlock and its reward go by without a notice. The others stay: what
// the player has to act on, and the report's, which it waits for. Taken from the queue all the same: a full one holds
// back unlocks.
static inline bool ach_toast_kept(int code) { return code >= ACH_TOAST_WAITING; }
bool ach_toast_push(int code);  // false: not queued (achievements off, or the queue is full)
// Told of each achievement announced (its index) and of each save the game loads; set before the threads start
// (achievements_report.c). Called with the achievements' lock held: they only take a note.
extern void (*ach_announce_hook)(int index);
extern void (*ach_load_hook)(void);
bool ach_announced(int index);  // its notice was queued since the game last loaded a save
// The save being played has it: its record, or the game's flags in memory (settled after a load)
bool ach_met_in_play(int index);
// The game's flags are still settling after a load or a new game (their values may be the last save's)
bool ach_live_settling(void);
// The save being played (its key, ach_game_key's), once the game has loaded or saved one this run and its flags have
// settled after a load (LIVE_SETTLE_S); false at the start, before that
bool ach_play_save(char *key, size_t n);
// The playthrough a save slot (ach_play_save's key) belongs to: its save_0 folder, which holds every slot of it,
// autosaves included, with Master Mode's slots apart (" (Master Mode)" added)
void ach_save_run(const char *slot_key, char *out, size_t n);

// ---- rewards (achievements_rewards.c): items some achievements give, once per save, through the game's own item get
// (runtime/items.c, as Cheats > Add items), recorded in achievement-rewards.txt in the data root
// Its reward's names in the text language, joined with ", " (0: none, or the item list isn't read yet)
size_t ach_reward_text(int index, char *out, size_t n);
bool ach_has_reward(int index);
bool ach_reward_claimable(int index);
void ach_reward_claim(int index);
// Gives what the save being played has earned and hasn't got yet (the live thread, every LIVE_POLL_MS)
void ach_rewards_tick(void);

// ---- the watcher thread ----
void ach_start(void);  // loads achievements.txt (data root) and starts watching the save folder
void ach_stop(void);

#ifdef __cplusplus
}
#endif
