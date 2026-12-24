// My Music, Tilink Beats' station of the player's own files (tilinkbeats.h): what they put in the "music" folder next to
// savagewind.ini, and in its folders, in random order. Nothing is bundled and nothing leaves the PC.
//
// FFmpeg reads and decodes them (the movies' library, runtime/hle/movie.c), and SDL takes each track at its own rate, so
// no resampler is needed. A thread keeps about a second queued on an audio stream of its own, as Hyrule FM's does.
#include "tilinkbeats.h"

#include <SDL3/SDL.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "benchmark.h"
#include "input_bind.h"
#include "paths.h"
#include "platform.h"
#include "rt.h"
#include "settings.h"

#define MAX_FILES 4096
#define MAX_DEPTH 4

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;   // the list and the names shown
static char **g_files;
static int g_nfiles;
static char g_title[160], g_artist[160];
static bool g_started;
static atomic_bool g_want, g_skip, g_back, g_playing;
static _Atomic uint64_t g_listed_ns;   // when the folder was last read (0: never)

const char *st_own_folder(void) {
    static char dir[1100];
    if (!dir[0]) snprintf(dir, sizeof dir, "%s/music", rt_data_root());
    return dir;
}

static bool music_file(const char *name) {
    static const char *const ext[] = {".mp3", ".ogg", ".opus", ".flac", ".wav", ".m4a", ".aac"};
    const char *x = strrchr(name, '.');
    for (size_t i = 0; x && name[0] != '.' && i < sizeof ext / sizeof *ext; i++)
        if (!SDL_strcasecmp(x, ext[i])) return true;
    return false;
}

typedef struct { char **files; int n, depth; } Scan;

static SDL_EnumerationResult SDLCALL scan_entry(void *user, const char *dir, const char *name) {
    Scan *s = user;
    char path[2048];
    if (name[0] == '.' || snprintf(path, sizeof path, "%s%s", dir, name) >= (int)sizeof path) return SDL_ENUM_CONTINUE;
    SDL_PathInfo info;
    if (!SDL_GetPathInfo(path, &info)) return SDL_ENUM_CONTINUE;
    if (info.type == SDL_PATHTYPE_DIRECTORY) {
        if (s->depth < MAX_DEPTH) {
            s->depth++;
            SDL_EnumerateDirectory(path, scan_entry, s);
            s->depth--;
        }
    } else if (info.type == SDL_PATHTYPE_FILE && music_file(name) && s->n < MAX_FILES) {
        char *copy = strdup(path);
        if (copy) s->files[s->n++] = copy;
    }
    return s->n < MAX_FILES ? SDL_ENUM_CONTINUE : SDL_ENUM_SUCCESS;
}

// The folder read again (made when missing, for the player to drop files into)
static void list_files(void) {
    Scan s = {.files = calloc(MAX_FILES, sizeof(char *))};
    if (!s.files) return;
    SDL_CreateDirectory(st_own_folder());
    SDL_EnumerateDirectory(st_own_folder(), scan_entry, &s);
    pthread_mutex_lock(&g_lock);
    char **old = g_files;
    int was = g_nfiles;
    g_files = s.files, g_nfiles = s.n;
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < was; i++) free(old[i]);
    free(old);
    if (s.n != was || !atomic_load(&g_listed_ns)) LOG("[tilinkbeats] My Music: %d file(s)\n", s.n);
    atomic_store(&g_listed_ns, plat_now_ns());
}

static void *list_thread(void *arg) {
    list_files();
    atomic_store((atomic_bool *)arg, false);
    return NULL;
}

// There is something to play. The folder is read again every few seconds while someone asks, off the asking thread (a big
// folder on a slow disk takes a while).
int st_own_count(void) {
    static atomic_bool busy;
    uint64_t at = atomic_load(&g_listed_ns);
    if ((!at || plat_now_ns() - at > 5000000000ull) && !atomic_exchange(&busy, true)) {
        pthread_t t;
        if (pthread_create(&t, NULL, list_thread, &busy)) atomic_store(&busy, false);
        else pthread_detach(t);
    }
    pthread_mutex_lock(&g_lock);
    int n = g_nfiles;
    pthread_mutex_unlock(&g_lock);
    return n;
}

// ---- one file
typedef struct {
    AVFormatContext *fmt;
    AVCodecContext *dec;
    AVPacket *pkt;
    AVFrame *frame;
    int stream;
    bool ended;                 // the file is read to its end: the decoder gives what it still has
} Track;

static void track_close(Track *t) {
    av_frame_free(&t->frame);
    av_packet_free(&t->pkt);
    avcodec_free_context(&t->dec);
    if (t->fmt) avformat_close_input(&t->fmt);
    memset(t, 0, sizeof *t);
}

static const char *tag(const Track *t, const char *key) {
    AVDictionaryEntry *e = av_dict_get(t->fmt->metadata, key, NULL, 0);
    if (!e) e = av_dict_get(t->fmt->streams[t->stream]->metadata, key, NULL, 0);   // (Ogg keeps them there)
    return e && e->value[0] ? e->value : NULL;
}

static bool track_open(Track *t, const char *path) {
    memset(t, 0, sizeof *t);
    if (avformat_open_input(&t->fmt, path, NULL, NULL) < 0 || avformat_find_stream_info(t->fmt, NULL) < 0) goto bad;
    t->stream = av_find_best_stream(t->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (t->stream < 0) goto bad;
    for (unsigned i = 0; i < t->fmt->nb_streams; i++)
        if ((int)i != t->stream) t->fmt->streams[i]->discard = AVDISCARD_ALL;   // (a cover picture)
    const AVCodecParameters *p = t->fmt->streams[t->stream]->codecpar;
    const AVCodec *codec = avcodec_find_decoder(p->codec_id);
    t->dec = codec ? avcodec_alloc_context3(codec) : NULL;
    t->pkt = av_packet_alloc(), t->frame = av_frame_alloc();
    if (!t->dec || !t->pkt || !t->frame || avcodec_parameters_to_context(t->dec, p) < 0 || avcodec_open2(t->dec, codec, NULL) < 0)
        goto bad;
    return true;
bad:
    LOG("[tilinkbeats] My Music: can't play %s\n", SDL_strrchr(path, '/') ? SDL_strrchr(path, '/') + 1 : path);
    track_close(t);
    return false;
}

// The next decoded piece in t->frame; false at the end of the file (or of what can be read of it)
static bool track_frame(Track *t) {
    for (int bad = 0; bad < 200;) {
        int r = avcodec_receive_frame(t->dec, t->frame);
        if (r >= 0) return true;
        if (r != AVERROR(EAGAIN) || t->ended) return false;
        r = av_read_frame(t->fmt, t->pkt);
        if (r < 0) {
            t->ended = true;
            avcodec_send_packet(t->dec, NULL);
            continue;
        }
        if (t->pkt->stream_index == t->stream && avcodec_send_packet(t->dec, t->pkt) < 0) bad++;
        av_packet_unref(t->pkt);
    }
    return false;
}

static float sample(const AVFrame *f, int ch, int i) {
    int n = f->ch_layout.nb_channels;
    bool planar = av_sample_fmt_is_planar(f->format);
    const uint8_t *p = planar ? f->extended_data[ch] : f->extended_data[0];
    int k = planar ? i : i * n + ch;
    switch (av_get_packed_sample_fmt(f->format)) {
    case AV_SAMPLE_FMT_U8: return (float)(p[k] - 128) / 128.0f;
    case AV_SAMPLE_FMT_S16: return (float)((const int16_t *)p)[k] / 32768.0f;
    case AV_SAMPLE_FMT_S32: return (float)((const int32_t *)p)[k] / 2147483648.0f;
    case AV_SAMPLE_FMT_FLT: return ((const float *)p)[k];
    case AV_SAMPLE_FMT_DBL: return (float)((const double *)p)[k];
    default: return 0;
    }
}

// The frame as stereo floats, into the stream at the track's own rate. More than two channels: the front pair, with the
// centre in both.
static bool frame_put(SDL_AudioStream *out, const AVFrame *f, int *rate) {
    static float *buf;
    static int cap;
    int n = f->nb_samples, ch = f->ch_layout.nb_channels;
    if (n <= 0 || ch <= 0 || f->sample_rate <= 0) return true;
    if (n > cap) {
        float *b = realloc(buf, (size_t)n * 2 * sizeof *b);
        if (!b) return false;
        buf = b, cap = n;
    }
    for (int i = 0; i < n; i++) {
        float l = sample(f, 0, i), r = ch > 1 ? sample(f, 1, i) : l;
        if (ch > 4) {
            float c = sample(f, 2, i) * 0.7f;
            l = (l + c) * 0.6f, r = (r + c) * 0.6f;
        }
        buf[i * 2] = l, buf[i * 2 + 1] = r;
    }
    if (f->sample_rate != *rate) {
        SDL_AudioSpec spec = {SDL_AUDIO_F32, 2, f->sample_rate};
        if (!SDL_SetAudioStreamFormat(out, &spec, NULL)) return false;
        *rate = f->sample_rate;
    }
    return SDL_PutAudioStreamData(out, buf, n * 2 * (int)sizeof *buf);
}

// The next file's path (malloc'd): a shuffle dealt again when it runs out or the folder changes. back: the one before.
static char *pick(bool back) {
    static int *order, n, at;
    static uint64_t rng;
    pthread_mutex_lock(&g_lock);
    if (n != g_nfiles || at >= n) {
        int last = order && n == g_nfiles && n ? order[n - 1] : -1;
        free(order);
        n = g_nfiles, at = 0, back = false;
        order = n ? malloc((size_t)n * sizeof *order) : NULL;
        if (!order) n = 0;
        if (!rng) rng = plat_now_ns() | 1;
        for (int i = 0; i < n; i++) order[i] = i;
        for (int i = n - 1; i > 0; i--) {
            rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
            int j = (int)(rng % (uint64_t)(i + 1)), t = order[i];
            order[i] = order[j], order[j] = t;
        }
        if (n > 1 && order[0] == last) order[0] = order[n - 1], order[n - 1] = last;
    }
    if (back) at = at >= 2 ? at - 2 : 0;   // (`at` is already past the one that plays)
    char *path = at < n ? strdup(g_files[order[at]]) : NULL;
    at++;
    pthread_mutex_unlock(&g_lock);
    return path;
}

static void show(const Track *t, const char *path) {
    const char *title = tag(t, "title"), *artist = tag(t, "artist"), *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    pthread_mutex_lock(&g_lock);
    snprintf(g_title, sizeof g_title, "%s", title ? title : base);
    char *x = title ? NULL : strrchr(g_title, '.');
    if (x) *x = 0;
    snprintf(g_artist, sizeof g_artist, "%s", artist ? artist : "");
    pthread_mutex_unlock(&g_lock);
}

static void *own_thread(void *arg) {
    (void)arg;
    SDL_AudioSpec spec = {SDL_AUDIO_F32, 2, 48000};
    SDL_AudioStream *out = SDL_InitSubSystem(SDL_INIT_AUDIO)
                               ? SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL) : NULL;
    if (!out) {
        LOG("[tilinkbeats] My Music: no audio stream (%s)\n", SDL_GetError());
        return NULL;
    }
    av_log_set_level(AV_LOG_ERROR);
    Track t = {0};
    int rate = spec.freq, failed = 0;
    float fade = 0;
    bool device_on = false;
    for (;;) {
        bool want = atomic_load(&g_want);
        if (want && !device_on) SDL_ResumeAudioStreamDevice(out), device_on = true, failed = 0;
        fade += want ? 0.04f : -0.05f;   // (20 ms steps, as Hyrule FM's)
        fade = fade < 0 ? 0 : fade > 1 ? 1 : fade;
        if (!want && fade == 0 && device_on) SDL_PauseAudioStreamDevice(out), device_on = false;
        float vol = (g_settings.mute_unfocused && !input_window_focused()) || bench_muted() ? 0.0f : g_settings.volume;
        SDL_SetAudioStreamGain(out, vol * tilinkbeats_level() * fade);
        if (atomic_exchange(&g_skip, false) && t.fmt) track_close(&t), SDL_ClearAudioStream(out), failed = 0;
        while (device_on && SDL_GetAudioStreamQueued(out) < rate * 8 / 2) {   // half a second ahead
            if (!t.fmt) {
                atomic_store(&g_playing, false);
                if (failed >= 50) break;   // (nothing in the folder plays: tried again at the next play or skip)
                char *path = pick(atomic_exchange(&g_back, false));
                if (!path) break;
                if (track_open(&t, path)) show(&t, path), atomic_store(&g_playing, true), failed = 0;
                else failed++;
                free(path);
                continue;
            }
            if (!track_frame(&t) || !frame_put(out, t.frame, &rate)) track_close(&t);
        }
        SDL_Delay(20);
    }
    return NULL;
}

void st_own_play(bool on) {
    atomic_store(&g_want, on);
    if (!on) return;
    pthread_mutex_lock(&g_lock);
    if (!g_started) {
        pthread_t t;
        g_started = !pthread_create(&t, NULL, own_thread, NULL);
        if (g_started) pthread_detach(t);
    }
    pthread_mutex_unlock(&g_lock);
}

void st_own_next(void) { atomic_store(&g_skip, true); }
void st_own_prev(void) { atomic_store(&g_back, true), atomic_store(&g_skip, true); }

bool st_own_now(char *title, size_t tcap, char *artist, size_t acap) {
    if (!atomic_load(&g_playing)) return false;
    pthread_mutex_lock(&g_lock);
    snprintf(title, tcap, "%s", g_title);
    snprintf(artist, acap, "%s", g_artist);
    pthread_mutex_unlock(&g_lock);
    return true;
}
