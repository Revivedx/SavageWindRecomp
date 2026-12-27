// Tilink Beats: the Master Cycle Zero's radio (runtime/tilinkbeats.c). Experimental. SheikaTunes is the name of its
// playlist station (ST_LIST).
//
// While Link rides the cycle, holding R (the Switch layer's R: Throw's button) shows a selector of the stations the
// player turned on in the options; the right stick or the d-pad picks one and letting go tunes it. A short press of R
// skips to the next track. The radio pauses when Link gets off (unless tilinkbeats_on_foot), in cutscenes and in
// dialogues, and the game's own music is silent while a station plays.
//
// Stations:
//   Hyrule FM      the game's own music streams, shuffled, decoded from the player's game files (tilinkbeats_fm.c);
//   YouTube Music  the player's YouTube Music, in a window of their own browser, started minimized and controlled
//                  through the system's media sessions (tilinkbeats_media.c). Savage Wind never touches the audio;
//   SheikaTunes    a playlist link from the options, played the same way; its picture is the playlist's;
//   My Music       the player's own files, in the "music" folder next to savagewind.ini (tilinkbeats_files.c).
// Every station is off by default.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { ST_OFF = 0, ST_FM, ST_YTM, ST_LIST, ST_OWN, ST_COUNT };
enum { ST_NOTE_NONE = 0, ST_NOTE_TUNING, ST_NOTE_STARTING, ST_NOTE_WAITING };

// runtime/hle/input.c, at every controller poll: takes R (and, while the selector is up, the right stick and the
// d-pad's left and right) away from the game when the radio uses them.
void tilinkbeats_input(uint64_t *buttons, int32_t *rx, int32_t *ry, bool in_play, uint64_t r_bit, uint64_t left_bit,
                       uint64_t right_bit);
// runtime/music_volume.c: 0 while a station plays (the game's music gives way), else 1
float tilinkbeats_music_gain(void);

// What the overlay draws (runtime/ui/tilinkbeats_ui.mm)
typedef struct {
    bool selector;           // the selector is up
    int count;               // its entries, the last one is ST_OFF
    int entry[ST_COUNT];
    int cursor;              // the highlighted entry
    int station;             // the tuned station (ST_OFF: none)
    bool sounding;           // it plays right now
    float toast;             // 0..1: the now-playing notice's visibility
    char title[160], artist[160];
    int note;
    int volume;      // 0..100, shown in the notice for a moment after a volume key (-1: not shown)                // ST_NOTE_*: instead of a track, what the station waits for
    unsigned cover_gen;      // changes when the picture does (0: none)
} TilinkBeatsView;
void tilinkbeats_view(TilinkBeatsView *v);
// The mouse wheel (notches, up positive): moves the selector while it is open. True: taken.
bool tilinkbeats_wheel(float notches);
// A radio key while a station sounds (the keyboard: numpad + and -, 5 and 6). True: taken.
enum { ST_KEY_VOL_UP, ST_KEY_VOL_DOWN, ST_KEY_PREV, ST_KEY_NEXT };
bool tilinkbeats_key(int key);
// A voice the game acquired, by its ADPCM coefficients (runtime/music_volume.c): the cycle's vanishing sound turns
// its radio off (tilinkbeats_cycle.c)
void tilinkbeats_voice(const int16_t *coefs);
void st_cycle_load(void);
enum { ST_CYCLE_GONE = 1, ST_CYCLE_NO_ENERGY, ST_CYCLE_CHARGED };
int st_cycle_voice(const int16_t *coefs);   // which of those the voice's sound says, or 0
void tilinkbeats_shutdown(void);   // the game ends: the player's music stops and the window we opened closes
bool tilinkbeats_draws(void);   // the selector or the notice is on screen
const char *tilinkbeats_name(int station);
// The tuned station's picture as malloc'd RGBA (the caller frees it), or NULL
uint8_t *tilinkbeats_cover(int *w, int *h);

// ---- Hyrule FM (runtime/tilinkbeats_fm.c)
bool st_fm_available(void);                 // the game's music files are there
void st_fm_play(bool on);                   // fades in / out; the thread starts at the first play
void st_fm_next(void);
void st_fm_prev(void);                     // the track before this one
float tilinkbeats_level(void);              // the radio's volume now, 0..1: the setting and the distance to the cycle
bool st_fm_now(char *title, size_t cap);    // the track's name; false while nothing plays

// ---- My Music (runtime/tilinkbeats_files.c)
const char *st_own_folder(void);            // where the player puts them
int st_own_count(void);                     // the files there (the folder is read again now and then, in the background)
void st_own_play(bool on);
void st_own_next(void);
void st_own_prev(void);
bool st_own_now(char *title, size_t tcap, char *artist, size_t acap);

// ---- the player's media app (runtime/tilinkbeats_media.c)
bool st_media_supported(void);
// What should be on: url NULL means nothing of ours (pause it); a new url closes the window we opened and opens that one
void st_media_want(const char *url, bool playing);
void st_media_next(void);
void st_media_prev(void);
void st_media_volume(float level);          // 0..1, of the browser that plays (its own volume comes back afterwards)
// 0 no session, 1 starting, 2 paused, 3 playing; the texts are the session's track
int st_media_now(char *title, size_t tcap, char *artist, size_t acap, unsigned *cover_gen);
uint8_t *st_media_cover(int *w, int *h);    // the track's picture, malloc'd RGBA
// A playlist's own picture and title (its service's public oEmbed answer), fetched once per link in the background
uint8_t *st_media_playlist_cover(const char *url, int *w, int *h, unsigned *gen);
void st_media_shutdown(void);               // closes the window we opened

#ifdef __cplusplus
}
#endif
