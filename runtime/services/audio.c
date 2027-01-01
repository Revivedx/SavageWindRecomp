// audren:u (audio renderer) and audout:u.
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <stdatomic.h>
#include <time.h>

#include <SDL3/SDL.h>

#include "../hle.h"
#include "../settings.h"
#include "../audio_mix.h"
#include "../audio_out.h"
#include "../benchmark.h"
#include "../input_bind.h"
#include "../ipc.h"
#include "../prof.h"
#include "../shrine_sensor.h"
#include "../music_volume.h"
#include "../dualsense_cinema.h"

// ------------------------------------------------------------------ audren: a CPU mixer modelled on
// Ryujinx's AudioRenderer (VoiceState / DataSourceHelper / StateUpdater, copies in notes/ryujinx_audio).
// Voices decode PCM16 / ADPCM wave buffers, resample to 48 kHz, and mix into their destination mix's
// buffers; sub mixes route into their destination; the final mix feeds the device sink, which we
// downmix to stereo and push to an SDL audio stream. Effects and splitters are not implemented.
#define WB_COUNT 4
#define MIXBUF_MAX 24
#define HIST 4

typedef struct {
    uint64_t addr, size, ctx;
    uint32_t start, end, loop_start, loop_end;
    int32_t loop_count;
    uint8_t loop, eos, sent;  // sent = IsSendToAudioProcessor
} WaveBuf;

typedef struct {  // per channel resource, "VoiceUpdateState"
    uint8_t valid[WB_COUNT];
    uint32_t wb_index, consumed;
    uint64_t played;
    int32_t offset, loop_count;
    float fraction;
    int16_t hist[HIST];
    int16_t pred_scale, h0, h1;
    float bq[2][2];  // biquad filter state per voice filter
} ChanState;

typedef struct {
    float mix[MIXBUF_MAX], prev[MIXBUF_MAX];
    uint8_t used;
} ChanRes;

typedef struct {
    uint8_t in_use, is_new, play_state;  // play_state: 0 started, 1 stopped, 2 stopping, 3 paused
    uint8_t fmt, chans, drop;
    uint8_t sensor;  // the Sheikah sensor's sound (runtime/shrine_sensor.c): scaled by its volume setting, live
    uint32_t rate, wb_count, flush;
    float pitch, volume, prev_volume;
    int32_t mix_id;
    uint32_t splitter_id;
    uint32_t chan_ids[6];
    uint64_t ds_addr;
    uint16_t behaviour;
    uint8_t bq_on[2], bq_reset[2];
    float bq[2][5];  // a0 a1 a2 b1 b2
    WaveBuf wb[WB_COUNT];
} Voice;

typedef struct {
    uint8_t used;
    float volume;
    uint32_t bufs;
    int32_t dest;
    uint32_t dest_splitter;
    float vol[MIXBUF_MAX * MIXBUF_MAX];
    float *buf;  // bufs * sample_count
} Mix;

typedef struct Effect Effect;

typedef struct {
    uint32_t sample_rate, sample_count, mix_buffers, submixes, voices, sinks, effects, perf_frames;
    uint32_t splitters, revision;
    uint64_t elapsed_frames;
    uint32_t event_r;
    KEvent *event;
    uint32_t state;  // 0 started, 1 stopped
    pthread_mutex_t lock;
    Voice *voice;
    ChanRes *chres;
    ChanState *chst;
    Mix *mix;
    uint32_t nmix;
    uint8_t sink_used, sink_inputs, sink_input[6];
    Effect *fx;
    uint32_t stream_ch;
    Audio3DState mix3d;
    float out[6 * 4096];
    SDL_AudioStream *stream;
    FILE *wav;
    uint32_t wav_bytes;
    pthread_t thread;
    volatile bool quit;  // reboot (audio_reset)
} Renderer;

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

// One sample of DSP ADPCM at absolute sample index s (frames of 8 bytes: header + 14 nibbles).
static int16_t adpcm_next(const uint8_t *data, uint64_t size, uint32_t s, const int16_t *coefs, ChanState *cs) {
    uint32_t frame = s / 14, n = s % 14;
    uint64_t hdr = (uint64_t)frame * 8;
    if (hdr + 1 + n / 2 >= size) return 0;
    uint8_t ps = data[hdr];
    int scale = ps & 15, ci = (ps >> 4) & 7;
    uint8_t b = data[hdr + 1 + n / 2];
    int nib = (n & 1) ? (int8_t)(b << 4) >> 4 : (int8_t)b >> 4;
    int pred = coefs[ci * 2] * cs->h0 + coefs[ci * 2 + 1] * cs->h1;
    int v = ((nib * (2048 << scale)) + pred + 1024) >> 11;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    cs->h1 = cs->h0;
    cs->h0 = (int16_t)v;
    return (int16_t)v;
}

static void mark_end(ChanState *cs, WaveBuf *wb, uint32_t *idx) {
    cs->valid[*idx] = 0;
    *idx = (*idx + 1) % WB_COUNT;
    cs->loop_count = 0;
    cs->consumed++;
    if (wb->eos) cs->played = 0;
}

static bool in_guest(uint64_t addr, uint64_t size) { return addr >= GUEST_LO && addr < GUEST_HI && size <= GUEST_HI - addr; }

// Decode up to `need` samples of channel `ch` into out; returns how many were produced.
static int decode_voice(Voice *v, int ch, ChanState *cs, int16_t *out, int need) {
    int y = 0;
    uint32_t idx = cs->wb_index;
    const int16_t *coefs = in_guest(v->ds_addr, 32) ? (const int16_t *)(uintptr_t)v->ds_addr : NULL;
    while (y < need) {
        if (!cs->valid[idx]) break;  // starving
        WaveBuf *wb = &v->wb[idx];
        if ((wb->addr && !in_guest(wb->addr, wb->size)) || (wb->ctx && !in_guest(wb->ctx, 6))) {
            static int logged;  // (a buffer outside guest memory: play nothing rather than read it)
            if (logged++ < 8)
                LOG("[audren] wave buffer %llx+%llx (context %llx, fmt %u) is outside guest memory: skipped\n",
                    (unsigned long long)wb->addr, (unsigned long long)wb->size, (unsigned long long)wb->ctx, v->fmt);
            mark_end(cs, wb, &idx);
            continue;
        }
        if (cs->offset == 0 && v->fmt == 6 && wb->ctx) {
            const int16_t *c = (const int16_t *)(uintptr_t)wb->ctx;
            cs->pred_scale = c[0]; cs->h0 = c[1]; cs->h1 = c[2];
        }
        uint32_t start = wb->start, end = wb->end;
        if (cs->loop_count > 0 && wb->loop_start && wb->loop_end && wb->loop_start <= wb->loop_end) {
            start = wb->loop_start;
            end = wb->loop_end;
        }
        int total = (int)end - (int)start, n = 0;
        int avail = total - cs->offset;
        if (avail < 0) avail = 0;
        int want = need - y < avail ? need - y : avail;
        const uint8_t *data = (const uint8_t *)(uintptr_t)wb->addr;
        if (data && wb->size) {
            if (v->fmt == 2) {  // PCM16 interleaved
                const int16_t *pcm = (const int16_t *)data;
                uint64_t nsamp = wb->size / 2 / v->chans;
                for (; n < want; n++) {
                    uint64_t s = (uint64_t)start + cs->offset + n;
                    if (s >= nsamp) break;
                    out[y + n] = pcm[s * v->chans + ch];
                }
            } else if (v->fmt == 6 && coefs) {
                for (; n < want; n++) out[y + n] = adpcm_next(data, wb->size, start + cs->offset + n, coefs, cs);
            } else if (v->fmt == 3) {  // PCM float
                const float *pcm = (const float *)data;
                uint64_t nsamp = wb->size / 4 / v->chans;
                for (; n < want; n++) {
                    uint64_t s = (uint64_t)start + cs->offset + n;
                    if (s >= nsamp) break;
                    out[y + n] = (int16_t)clampf(pcm[s * v->chans + ch] * 32767.f, -32768.f, 32767.f);
                }
            }
        }
        y += n;
        cs->offset += n;
        cs->played += n;
        if (cs->offset >= total || n == 0) {
            cs->offset = 0;
            if (wb->loop) {
                cs->loop_count++;
                if (wb->loop_count >= 0 && (n == 0 || cs->loop_count > wb->loop_count)) mark_end(cs, wb, &idx);
                if (n == 0) break;
                if (v->behaviour & 1) cs->played = 0;  // PlayedSampleCountResetWhenLooping
            } else {
                mark_end(cs, wb, &idx);
            }
        }
    }
    cs->wb_index = idx;
    return y;
}

// UpdateParametersForCommandGeneration: returns whether the voice should be played this frame.
static int voice_prepare(Renderer *r, Voice *v) {
    int nch = v->chans > 6 ? 6 : v->chans;
    if (v->is_new) {
        for (int c = 0; c < nch; c++) memset(&r->chst[v->chan_ids[c] % r->voices], 0, sizeof(ChanState));
        v->prev_volume = v->volume;
        v->is_new = 0;
    }
    if (v->flush) {
        uint32_t wi = 0;
        for (uint32_t i = 0; i < v->flush; i++) {
            for (int c = 0; c < nch; c++) {
                ChanState *cs = &r->chst[v->chan_ids[c] % r->voices];
                if (i == 0) wi = cs->wb_index;
                cs->valid[(wi + i) % WB_COUNT] = 0;
                cs->wb_index = (cs->wb_index + 1) % WB_COUNT;
                cs->consumed++;
            }
            v->wb[(wi + i) % WB_COUNT].sent = 1;
        }
        v->flush = 0;
    }
    if (v->play_state == 0) {
        for (int i = 0; i < WB_COUNT; i++) {
            if (v->wb[i].sent) continue;
            for (int c = 0; c < nch; c++) r->chst[v->chan_ids[c] % r->voices].valid[i] = 1;
            v->wb[i].sent = 1;
        }
        ChanState *p = &r->chst[v->chan_ids[0] % r->voices];
        for (int i = 0; i < WB_COUNT; i++) if (p->valid[i]) return 1;
        return 0;
    }
    if (v->play_state == 2) {  // stopping: drop everything queued
        for (int i = 0; i < WB_COUNT; i++) {
            v->wb[i].sent = 1;
            for (int c = 0; c < nch; c++) {
                ChanState *cs = &r->chst[v->chan_ids[c] % r->voices];
                if (cs->valid[i]) { cs->wb_index = (cs->wb_index + 1) % WB_COUNT; cs->consumed++; }
                cs->valid[i] = 0;
            }
        }
        for (int c = 0; c < nch; c++) {
            ChanState *cs = &r->chst[v->chan_ids[c] % r->voices];
            cs->offset = 0; cs->played = 0; cs->fraction = 0; cs->loop_count = 0;
            memset(cs->hist, 0, sizeof cs->hist);
            cs->pred_scale = cs->h0 = cs->h1 = 0;
        }
        v->play_state = 1;
    }
    return 0;
}

static Mix *find_mix(Renderer *r, int32_t id) { return id >= 0 && (uint32_t)id < r->nmix && r->mix[id].used ? &r->mix[id] : NULL; }

// ------------------------------------------------------------------ reverb (port of Ryujinx ReverbState/Command)
typedef struct { float *buf; uint32_t sr, cur, last, count, max; } DelayLine;

static void dl_set(DelayLine *d, float ms) {
    uint32_t n = (uint32_t)roundf(d->sr * ms);
    d->count = n < d->max ? n : d->max;
    d->cur = 0;
    d->last = d->count ? d->count - 1 : 0;
}
static void dl_init(DelayLine *d, uint32_t sr, float ms_max) {
    d->sr = sr;
    d->max = (uint32_t)roundf(sr * ms_max);
    free(d->buf);
    d->buf = calloc(d->max + 1, sizeof(float));
    dl_set(d, ms_max);
}
static float dl_read(DelayLine *d) { return d->buf[d->cur]; }
static float dl_update(DelayLine *d, float v) {
    float o = d->buf[d->cur];
    d->buf[d->cur++] = v;
    if (d->cur >= d->last) d->cur = 0;
    return o;
}
static float dl_tap_unsafe(DelayLine *d, uint32_t idx, int off) {
    int t = (int)d->cur - ((int)idx + off);
    if (t < 0) t += (int)d->count;
    if (t < 0 || (uint32_t)t > d->max) return 0;
    return d->buf[t];
}
static float dl_tap(DelayLine *d, uint32_t idx) {
    if (idx >= d->count) idx = d->count ? d->count - 1 : 0;
    return dl_tap_unsafe(d, idx, -1);
}

typedef struct { DelayLine dl; float rate; } DecayDelay;
static float dd_update(DecayDelay *d, float v) {
    float p = v - d->rate * dl_read(&d->dl);
    return dl_update(&d->dl, p) + p * d->rate;
}

typedef struct {
    uint8_t input[6], output[6];
    uint16_t ch_max, ch;
    int32_t sample_rate, early_mode, early_gain, pre_delay, late_mode, late_gain, decay_time, hf_decay_ratio,
        coloration, reverb_gain, out_gain, dry_gain;
} ReverbParam;

typedef struct {
    int ready;
    uint8_t raw[0x44];  // last parameter bytes seen
    ReverbParam p;
    DelayLine fdn[4], pre, fc;
    DecayDelay decay[4];
    uint32_t early_time[10], pre_time;
    float early_gain[10], hf_direct[4], hf_prev[4], prev_fb[4];
} Reverb;

static const float rv_fdn_times[20] = {53.953247f, 79.192566f, 116.238770f, 130.615295f, 53.953247f, 79.192566f,
    116.238770f, 170.615295f, 5, 10, 5, 10, 47.03f, 71, 103, 170, 53.953247f, 79.192566f, 116.238770f, 170.615295f};
static const float rv_decay_times[20] = {7, 9, 13, 17, 7, 9, 13, 17, 1, 1, 1, 1, 7, 7, 13, 9, 7, 9, 13, 17};
static const float rv_early_times[50] = {0.0f, 3.5f, 2.8f, 3.9f, 2.7f, 13.4f, 7.9f, 8.4f, 9.9f, 12.0f,
    0.0f, 11.8f, 5.5f, 11.2f, 10.4f, 38.1f, 22.2f, 29.6f, 21.2f, 24.8f,
    0.0f, 41.5f, 20.5f, 41.3f, 0.0f, 29.5f, 33.8f, 45.2f, 46.8f, 0.0f,
    33.1f, 43.3f, 22.8f, 37.9f, 14.9f, 35.3f, 17.9f, 34.2f, 0.0f, 43.3f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static const float rv_early_gain[50] = {0.70f, 0.68f, 0.70f, 0.68f, 0.70f, 0.68f, 0.70f, 0.68f, 0.68f, 0.68f,
    0.70f, 0.68f, 0.70f, 0.68f, 0.70f, 0.68f, 0.68f, 0.68f, 0.68f, 0.68f,
    0.50f, 0.70f, 0.70f, 0.68f, 0.50f, 0.68f, 0.68f, 0.70f, 0.68f, 0.00f,
    0.93f, 0.92f, 0.87f, 0.86f, 0.94f, 0.81f, 0.80f, 0.77f, 0.76f, 0.65f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static const float rv_pre_times[5] = {12.5f, 40.0f, 50.0f, 50.0f, 0.0f};

static float q14(int32_t v) { return v / 16384.0f; }
static uint32_t rv_rate(const ReverbParam *p) {
    uint32_t sr = (uint32_t)q14(p->sample_rate);  // samples per millisecond
    return sr && sr <= 192 ? sr : 48;
}

static void reverb_update(Reverb *rv) {
    ReverbParam *p = &rv->p;
    uint32_t sr = rv_rate(p);
    float pre_ms = q14(p->pre_delay), early_gain = q14(p->early_gain), coloration = q14(p->coloration);
    float decay_time = q14(p->decay_time);
    int em = p->early_mode >= 0 && p->early_mode < 5 ? p->early_mode : 4;
    int lm = p->late_mode >= 0 && p->late_mode < 5 ? p->late_mode : 0;
    for (int i = 0; i < 10; i++) {
        uint32_t t = (uint32_t)roundf(sr * (rv_early_times[i] + pre_ms));
        rv->early_time[i] = (t < rv->pre.max ? t : rv->pre.max) + 1;
        rv->early_gain[i] = rv_early_gain[i] * early_gain;
    }
    if (p->ch == 2) { rv->early_gain[4] *= 0.5f; rv->early_gain[5] *= 0.5f; }
    uint32_t pt = (uint32_t)roundf(sr * (rv_pre_times[em] + pre_ms));
    rv->pre_time = pt < rv->pre.max ? pt : rv->pre.max;
    float hf_ratio = q14(p->hf_decay_ratio), hf_cos = cosf(1280.0f / sr);
    for (int i = 0; i < 4; i++) {
        dl_set(&rv->fdn[i], rv_fdn_times[lm * 4 + i]);
        dl_set(&rv->decay[i].dl, rv_decay_times[lm * 4 + i]);
        float a = -3.0f * (rv->decay[i].dl.count + rv->fdn[i].count);
        float b = decay_time > 0 ? a / (decay_time * sr) : -1000.0f;
        float c, d;
        if (hf_ratio < 0.995f && hf_ratio > 0) {
            float e = powf(10.0f, (((1.0f / hf_ratio) - 1.0f) * 2) / 100 * (b / 10));
            float f = 1.0f - e, g = 2.0f - (e * 2 * hf_cos);
            float h = sqrtf(fmaxf(0, g * g - f * f * 4));
            c = f != 0 ? (g - h) / (f * 2) : 0;
            d = 1.0f - c;
        } else {
            c = 0;
            d = 1;
        }
        rv->hf_direct[i] = powf(10.0f, b / 1000) * d * 0.7071f;
        rv->hf_prev[i] = c;
        rv->prev_fb[i] = 0;
        rv->decay[i].rate = 0.6f * (1.0f - coloration);
    }
}

static void reverb_init(Reverb *rv) {
    uint32_t sr = rv_rate(&rv->p);
    for (int i = 0; i < 4; i++) {
        dl_init(&rv->fdn[i], sr, rv_fdn_times[16 + i]);
        dl_init(&rv->decay[i].dl, sr, rv_decay_times[16 + i]);
    }
    dl_init(&rv->pre, sr, 150.0f);  // long pre-delay needs REV3+... 350 ms
    dl_init(&rv->fc, sr, 5.0f);
    reverb_update(rv);
    rv->ready = 1;
}

static void reverb_process(Reverb *rv, float *const *in, float *const *out, uint32_t n) {
    static const int8_t oe1[10] = {0}, te[10] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    static const int8_t o1[4] = {0}, tf1[4] = {0, 1, 2, 3};
    static const int8_t oe2[10] = {0, 0, 1, 1, 0, 1, 0, 0, 1, 1}, o2[4] = {0, 0, 1, 1}, tf2[4] = {2, 0, 3, 1};
    static const int8_t oe4[10] = {0, 0, 1, 1, 0, 1, 2, 2, 3, 3}, o4[4] = {0, 1, 2, 3}, tf4[4] = {0, 1, 2, 3};
    static const int8_t oe6[20] = {0, 5, 0, 5, 1, 5, 1, 5, 4, 5, 4, 5, 2, 5, 2, 5, 3, 5, 3, 5};
    static const int8_t te6[20] = {0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9};
    static const int8_t o6[6] = {0, 1, 2, 3, 4, 5}, tf6[6] = {0, 1, 2, 3, -1, 3};
    int ch = rv->p.ch;
    const int8_t *oe, *tel, *o, *tf;
    int ne, nf;
    switch (ch) {
    case 1: oe = oe1; tel = te; o = o1; tf = tf1; ne = 10; nf = 4; break;
    case 2: oe = oe2; tel = te; o = o2; tf = tf2; ne = 10; nf = 4; break;
    case 4: oe = oe4; tel = te; o = o4; tf = tf4; ne = 10; nf = 4; break;
    case 6: oe = oe6; tel = te6; o = o6; tf = tf6; ne = 20; nf = 6; break;
    default: return;
    }
    float reverb_gain = q14(rv->p.reverb_gain), late_gain = q14(rv->p.late_gain);
    float out_gain = q14(rv->p.out_gain), dry_gain = q14(rv->p.dry_gain);
    for (uint32_t s = 0; s < n; s++) {
        float ov[6] = {0}, fb[4], fo[4], cin[6];
        for (int i = 0; i < ne; i++) ov[oe[i]] += dl_tap_unsafe(&rv->pre, rv->early_time[tel[i]], 0) * rv->early_gain[tel[i]];
        if (ch == 6) ov[5] *= 0.2f;
        float pre = 0;
        for (int c = 0; c < ch; c++) { cin[c] = in[c][s] * 64; pre += cin[c] * reverb_gain; }
        dl_update(&rv->pre, pre);
        float late = dl_tap(&rv->pre, rv->pre_time) * late_gain;
        for (int i = 0; i < 4; i++) {
            fo[i] = dl_read(&rv->fdn[i]) * rv->hf_direct[i] + rv->prev_fb[i] * rv->hf_prev[i];
            rv->prev_fb[i] = fo[i];
        }
        fb[0] = fo[2] + fo[1];
        fb[1] = -fo[0] - fo[3];
        fb[2] = fo[0] - fo[3];
        fb[3] = fo[1] - fo[2];
        for (int i = 0; i < 4; i++) {
            fo[i] = dd_update(&rv->decay[i], fb[i] + late);
            dl_update(&rv->fdn[i], fo[i]);
        }
        for (int i = 0; i < nf; i++) if (tf[i] >= 0) ov[o[i]] += fo[tf[i]];
        if (ch == 6) ov[4] += dl_update(&rv->fc, (fo[2] - fo[3]) * 0.5f);
        for (int c = 0; c < ch; c++) out[c][s] = (ov[c] * out_gain + cin[c] * dry_gain) / 64;
    }
}

struct Effect {
    uint8_t type, enabled;
    int32_t mix_id;
    uint32_t order;
    Reverb rv;
};

// Effect slot update from EffectInParameterVersion1 (0xC0 bytes: type, is_new, enabled, mix, buffers, order, data).
static void effect_update(Effect *fx, const uint8_t *e) {
    if (fx->type != e[0]) memset(&fx->rv.p, 0, sizeof fx->rv.p), fx->rv.ready = 0;
    fx->type = e[0];
    fx->enabled = e[2];
    memcpy(&fx->mix_id, e + 4, 4);
    memcpy(&fx->order, e + 0x18, 4);
    if (fx->type != 4) return;
    const uint8_t *d = e + 0x20;
    uint16_t ch_max, ch;
    memcpy(&ch_max, d + 12, 2);
    memcpy(&ch, d + 14, 2);
    if (ch_max != 1 && ch_max != 2 && ch_max != 4 && ch_max != 6) return;
    if (ch != 1 && ch != 2 && ch != 4 && ch != 6) return;
    if (e[1] || !fx->rv.ready) {
        memcpy(fx->rv.raw, d, sizeof fx->rv.raw);
        memcpy(&fx->rv.p, d, sizeof fx->rv.p);
        if (getenv("SAVAGEWIND_AUDIO_LOG"))
            LOG("[audren] reverb init: ch %u rate %d early %d/%d pre %d late %d/%d decay %d hf %d col %d gains %d/%d/%d\n",
                ch, fx->rv.p.sample_rate, fx->rv.p.early_mode, fx->rv.p.early_gain, fx->rv.p.pre_delay,
                fx->rv.p.late_mode, fx->rv.p.late_gain, fx->rv.p.decay_time, fx->rv.p.hf_decay_ratio,
                fx->rv.p.coloration, fx->rv.p.reverb_gain, fx->rv.p.out_gain, fx->rv.p.dry_gain);
        reverb_init(&fx->rv);
    } else if (memcmp(fx->rv.raw, d, 0x40)) {  // parameters changed (status byte at 0x40 ignored)
        memcpy(fx->rv.raw, d, sizeof fx->rv.raw);
        memcpy(&fx->rv.p, d, sizeof fx->rv.p);
        reverb_update(&fx->rv);
    }
}

static void apply_effects(Renderer *r, int32_t mix_id, Mix *m) {
    uint32_t N = r->sample_count;
    for (uint32_t order = 0; order < r->effects; order++) {
        for (uint32_t i = 0; i < r->effects; i++) {
            Effect *fx = &r->fx[i];
            if (fx->type != 4 || fx->mix_id != mix_id || fx->order != order || !fx->rv.ready) continue;
            int ch = fx->rv.p.ch;
            float *in[6], *out[6];
            int ok = 1;
            for (int c = 0; c < ch; c++) {
                if (fx->rv.p.input[c] >= m->bufs || fx->rv.p.output[c] >= m->bufs) ok = 0;
                in[c] = m->buf + (fx->rv.p.input[c] % MIXBUF_MAX) * N;
                out[c] = m->buf + (fx->rv.p.output[c] % MIXBUF_MAX) * N;
            }
            if (!ok) continue;
            static int no_reverb = -1;
            if (no_reverb < 0) no_reverb = getenv("SAVAGEWIND_NO_REVERB") ? 1 : 0;
            static int toggle = -1;
            if (toggle < 0) toggle = getenv("SAVAGEWIND_REVERB_TOGGLE") ? atoi(getenv("SAVAGEWIND_REVERB_TOGGLE")) : 0;
            int off = no_reverb || !g_settings.reverb || (toggle && (r->elapsed_frames / toggle) % 2);
            if (fx->enabled && !off) reverb_process(&fx->rv, in, out, N);
            else
                for (int c = 0; c < ch; c++) if (in[c] != out[c]) memcpy(out[c], in[c], N * sizeof(float));
        }
    }
}

static int hf_log = -1;
static double hf[1024];

static void render_frame(Renderer *r, float *out, int mode) {
    if (hf_log < 0) hf_log = getenv("SAVAGEWIND_AUDIO_HF") ? 1 : 0;
    uint32_t N = r->sample_count;
    for (uint32_t m = 0; m < r->nmix; m++)
        if (r->mix[m].buf) memset(r->mix[m].buf, 0, sizeof(float) * MIXBUF_MAX * N);
    int16_t tmp[HIST + 4096];
    float smp[4096];
    for (uint32_t vi = 0; vi < r->voices; vi++) {
        Voice *v = &r->voice[vi];
        if (!v->in_use) continue;
        int play = voice_prepare(r, v);
        if (!play || v->wb_count == 0 || v->drop) continue;
        Mix *dst = find_mix(r, v->mix_id);
        float ratio = (float)v->rate / r->sample_rate * v->pitch;
        if (!(ratio > 0) || ratio > 8) ratio = 1;
        int nch = v->chans > 6 ? 6 : v->chans;
        for (int c = 0; c < nch; c++) {
            uint32_t rid = v->chan_ids[c] % r->voices;
            ChanState *cs = &r->chst[rid];
            ChanRes *cr = &r->chres[rid];
            int need = (int)(cs->fraction + ratio * N);
            if (need > 4096) need = 4096;
            memcpy(tmp, cs->hist, sizeof cs->hist);
            int got = decode_voice(v, c, cs, tmp + HIST, need);
            if (got < need) memset(tmp + HIST + got, 0, (need - got) * 2);
            float pos = cs->fraction;
            for (uint32_t i = 0; i < N; i++, pos += ratio) {
                int k = (int)pos;
                float f = pos - k;
                if (k + 3 > need + HIST - 1) k = need + HIST - 4;
                float y0 = tmp[k], y1 = tmp[k + 1], y2 = tmp[k + 2], y3 = tmp[k + 3];
                if (ratio == 1.0f && f == 0) { smp[i] = y1; continue; }
                // 4-point Hermite between y1 and y2
                float c1 = 0.5f * (y2 - y0), c2 = y0 - 2.5f * y1 + 2 * y2 - 0.5f * y3;
                float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
                smp[i] = ((c3 * f + c2) * f + c1) * f + y1;
            }
            for (int fi = 0; fi < 2; fi++) {
                if (!v->bq_on[fi]) continue;
                float *st = cs->bq[fi], *k = v->bq[fi];
                if (v->bq_reset[fi]) st[0] = st[1] = 0;
                for (uint32_t i = 0; i < N; i++) {
                    float in = smp[i], o = in * k[0] + st[0];
                    st[0] = in * k[1] + o * k[3] + st[1];
                    st[1] = in * k[2] + o * k[4];
                    smp[i] = o;
                }
            }
            cs->fraction = cs->fraction + ratio * N - need;
            if (cs->fraction < 0 || cs->fraction >= 1) cs->fraction = 0;
            memcpy(cs->hist, tmp + need, sizeof cs->hist);
            if (hf_log) {
                // Goertzel power around 19.6 kHz (scaled by volume)
                double w = 2 * M_PI * 19582.0 / r->sample_rate, cw = 2 * cos(w), q1 = 0, q2 = 0;
                for (uint32_t i = 0; i < N; i++) { double q0 = cw * q1 - q2 + smp[i]; q2 = q1; q1 = q0; }
                double e = (q1 * q1 + q2 * q2 - q1 * q2 * cw) * v->volume * v->volume / N;
                hf[vi] += e;
            }
            if (!dst) continue;
            static int solo = -2;
            if (solo == -2) solo = getenv("SAVAGEWIND_AUDIO_SOLO") ? atoi(getenv("SAVAGEWIND_AUDIO_SOLO")) : -1;
            if (solo >= 0 && (int)vi != solo) continue;
            float sg = v->sensor ? shrine_sensor_gain(g_settings.shrine_sensor_volume) : 1.0f;
            for (uint32_t b = 0; b < dst->bufs && b < MIXBUF_MAX; b++) {
                float g0 = v->prev_volume * cr->prev[b] * sg, g1 = v->volume * cr->mix[b] * sg;
                if (g0 == 0 && g1 == 0) continue;
                float *o = dst->buf + b * N, dg = (g1 - g0) / N;
                for (uint32_t i = 0; i < N; i++) o[i] += smp[i] * (g0 + dg * i);
            }
        }
        for (int c = 0; c < nch; c++) {
            ChanRes *cr = &r->chres[v->chan_ids[c] % r->voices];
            memcpy(cr->prev, cr->mix, sizeof cr->prev);
        }
        v->bq_reset[0] = v->bq_reset[1] = 0;
        v->prev_volume = v->volume;
    }
    if (hf_log && r->elapsed_frames % 200 == 0) {
        LOG("[audren] hf f%llu:", (unsigned long long)r->elapsed_frames);
        for (uint32_t k = 0; k < r->voices; k++)
            if (hf[k] > 1e6)
                LOG(" v%u=%.0f(%llx bq %d%d %.3f/%.3f fmt %u rate %u pitch %.3f)", k, hf[k] / 1e6,
                    (unsigned long long)r->voice[k].wb[0].addr, r->voice[k].bq_on[0], r->voice[k].bq_on[1],
                    r->voice[k].bq[1][0], r->voice[k].bq[1][3], r->voice[k].fmt, r->voice[k].rate, r->voice[k].pitch);
        LOG("\n");
        memset(hf, 0, sizeof hf);
    }
    // sub mixes, deepest first
    int depth[64] = {0};
    int maxd = 0;
    for (uint32_t m = 1; m < r->nmix && m < 64; m++) {
        if (!r->mix[m].used) continue;
        int d = 0;
        for (Mix *x = &r->mix[m]; x && d < 64; x = find_mix(r, x->dest)) { if (x == &r->mix[0]) break; d++; }
        depth[m] = d;
        if (d > maxd) maxd = d;
    }
    for (int d = maxd; d >= 1; d--) {
        for (uint32_t m = 1; m < r->nmix && m < 64; m++) {
            Mix *s = &r->mix[m];
            if (!s->used || depth[m] != d) continue;
            apply_effects(r, (int32_t)m, s);
            Mix *t = find_mix(r, s->dest);
            if (!t || t == s) continue;
            for (uint32_t i = 0; i < s->bufs; i++)
                for (uint32_t j = 0; j < t->bufs; j++) {
                    float g = s->volume * s->vol[i * MIXBUF_MAX + j];
                    if (g == 0) continue;
                    float *src = s->buf + i * N, *o = t->buf + j * N;
                    for (uint32_t k = 0; k < N; k++) o[k] += src[k] * g;
                }
        }
    }
    // final mix -> device sink (FL FR FC LFE BL BR) -> output (Stereo, Surround 5.1, or 3D Headphones)
    Mix *f = find_mix(r, 0);
    if (f) apply_effects(r, 0, f);
    uint32_t out_ch = audio_output_channels(mode);
    uint32_t inputs = f && r->sink_used ? (r->sink_inputs > 6 ? 6 : r->sink_inputs) : 2;
    bool cinema = dualsense_cinema_wanted();
    float c_fl[256], c_fr[256], c_lfe[256];
    uint32_t cn = 0;
    for (uint32_t i = 0; i < N; i++) {
        float ch[6] = {0};
        if (f && r->sink_used)
            for (uint32_t c = 0; c < inputs; c++)
                if (r->sink_input[c] < f->bufs) ch[c] = f->buf[r->sink_input[c] * N + i] * f->volume * (1.0f / 32768.0f);
        if (cinema) {
            c_fl[cn] = ch[0];
            c_fr[cn] = inputs >= 2 ? ch[1] : ch[0];
            c_lfe[cn] = inputs >= 4 ? ch[3] : 0.0f;
            if (++cn == 256) {
                dualsense_cinema_audio(c_fl, c_fr, c_lfe, cn, r->sample_rate ? r->sample_rate : 48000);
                cn = 0;
            }
        }
        audio_mix_sample(&r->mix3d, ch, inputs, mode, out + i * out_ch);
    }
    if (cn) dualsense_cinema_audio(c_fl, c_fr, c_lfe, cn, r->sample_rate ? r->sample_rate : 48000);
}

// Output gain: menu volume times SAVAGEWIND_AUDIO_GAIN (applied live), muted if unfocused.
static void apply_gain(SDL_AudioStream *st) {
    static double env = -1;
    if (env < 0) env = getenv("SAVAGEWIND_AUDIO_GAIN") ? atof(getenv("SAVAGEWIND_AUDIO_GAIN")) : 1.0;
    float vol = (g_settings.mute_unfocused && !input_window_focused()) || bench_muted() ? 0.0f : g_settings.volume;
    float g = (float)(env * vol);
    if (st && SDL_GetAudioStreamGain(st) != g) SDL_SetAudioStreamGain(st, g);
}

static void wav_header(FILE *f, uint32_t bytes, uint32_t ch) {
    if (!ch) ch = 2;
    uint32_t h[11] = {0x46464952, 36 + bytes, 0x45564157, 0x20746d66, 16, 0x00000003 | (ch << 16), 48000,
                      48000 * ch * 4, 0x00200000 | (ch * 4), 0x61746164, bytes};
    fseek(f, 0, SEEK_SET);
    fwrite(h, 4, 11, f);
    fseek(f, 0, SEEK_END);
}

// Bytes of float audio to keep queued ahead of the device: 4 frames of n samples, and at least 2 device periods.
static int output_target(SDL_AudioStream *st, uint32_t rate, uint32_t n, uint32_t ch) {
    if (!ch) ch = 2;
    int frame_sz = (int)(ch * sizeof(float));
    int target = 4 * (int)n * frame_sz;
    SDL_AudioSpec dev;
    int dev_frames = 0;
    if (st && SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(st), &dev, &dev_frames) && dev_frames > 0) {
        int t = (2 * dev_frames * (int)rate / (dev.freq ? dev.freq : 48000) + (int)n) * frame_sz;
        if (t > target) target = t;
        LOG("[audren] device %d Hz (%d ch), %d frames/period; queue target %d samples (%u ch)\n", dev.freq,
            dev.channels, dev_frames, target / frame_sz, ch);
    }
    return target;
}

// After a stream that came late (output_later): the first 10 ms rise from silence, as it starts in the middle of a sound
static void fade_in(float *out, uint32_t n, uint32_t ch, uint32_t rate, uint32_t *at) {
    const uint32_t len = rate / 100;
    for (uint32_t i = 0; i < n && *at < len; i++, ++*at)
        for (uint32_t k = 0; k < ch; k++) out[i * ch + k] *= (float)*at / (float)len;
}

static SDL_AudioStream *output_open(uint32_t rate, uint32_t ch, FILE **wav);
static SDL_AudioStream *output_later(uint32_t rate, uint32_t ch);
static void audio_notify_device_change(int mode);

static void *renderer_tick(void *arg) {
    Renderer *r = arg;
    prof_thread_name("audren");
    uint32_t N = r->sample_count > 4096 ? 4096 : r->sample_count;
    uint64_t next = 0;
    uint32_t fade = r->sample_rate;  // (past its end: no fade)
    struct timespec now;
    if (!r->stream_ch) r->stream_ch = audio_output_channels(g_settings.audio_output);
    int target = output_target(r->stream, r->sample_rate, N, r->stream_ch);
    while (!r->quit) {
        int mode = g_settings.audio_output;
        uint32_t ch = audio_output_channels(mode);
        audio_notify_device_change(mode);
        if (r->stream && r->stream_ch != ch) {
            SDL_DestroyAudioStream(r->stream);
            r->stream_ch = ch;
            r->stream = output_open(r->sample_rate, ch, NULL);
            target = output_target(r->stream, r->sample_rate, N, ch);
        }
        if (!r->stream && (r->stream = output_later(r->sample_rate, ch))) {
            r->stream_ch = ch, fade = 0, next = 0;
            target = output_target(r->stream, r->sample_rate, N, ch);
        }
        int frame_bytes = (int)(N * ch * sizeof(float));
        if (r->stream) {
            while (SDL_GetAudioStreamQueued(r->stream) >= target && !r->quit) {
                struct timespec ts = {0, 1000000};
                nanosleep(&ts, NULL);
            }
        } else {
            clock_gettime(CLOCK_MONOTONIC, &now);
            uint64_t t = now.tv_sec * 1000000000ull + now.tv_nsec;
            if (!next) next = t;
            if (next > t) { struct timespec ts = {0, (long)(next - t)}; nanosleep(&ts, NULL); }
            next += (uint64_t)N * 1000000000ull / r->sample_rate;
        }
        pthread_mutex_lock(&r->lock);
        if (r->state == 0) {
            render_frame(r, r->out, mode);
            r->elapsed_frames++;
        } else {
            memset(r->out, 0, frame_bytes);
        }
        pthread_mutex_unlock(&r->lock);
        if (r->stream) {
            fade_in(r->out, N, ch, r->sample_rate, &fade);
            apply_gain(r->stream);
            SDL_PutAudioStreamData(r->stream, r->out, frame_bytes);
        }
        if (r->wav && r->state == 0) {
            fwrite(r->out, 1, frame_bytes, r->wav);
            r->wav_bytes += frame_bytes;
            if ((r->elapsed_frames & 255) == 0) { wav_header(r->wav, r->wav_bytes, ch); fflush(r->wav); }
        }
        klock();
        kernel_signal(r->event);
        kunlock();
    }
    return NULL;
}

// s: 0 for VoiceInParameter (0x170 bytes), 0x18 for VoiceInParameter2 (0x188), whose float biquad filters move
// every later field 0x18 bytes on
static void update_voice(Renderer *r, Voice *v, const uint8_t *p, uint32_t s, uint8_t *out) {
    uint8_t is_new = p[8];
    if (is_new) {
        memset(v, 0, sizeof *v);
        v->play_state = 1;
        v->mix_id = -1;
        v->splitter_id = 0xFFFFFFFF;
        for (int i = 0; i < WB_COUNT; i++) v->wb[i].sent = 1;
        v->is_new = 1;
    }
    v->in_use = 1;
    uint8_t ps = p[10];
    if (ps == 0) v->play_state = 0;
    else if (ps == 1) { if (v->play_state != 1) v->play_state = 2; }
    else if (ps == 2) v->play_state = 3;
    v->fmt = p[11];
    memcpy(&v->rate, p + 12, 4);
    uint32_t ch;
    memcpy(&ch, p + 24, 4);
    v->chans = ch > 6 ? 6 : (uint8_t)ch;
    memcpy(&v->pitch, p + 28, 4);
    memcpy(&v->volume, p + 32, 4);
    memcpy(&v->wb_count, p + s + 60, 4);
    memcpy(&v->ds_addr, p + s + 72, 8);
    v->sensor = v->fmt == 6 && in_guest(v->ds_addr, 32) && shrine_sensor_voice((const int16_t *)(uintptr_t)v->ds_addr);
    memcpy(&v->mix_id, p + s + 88, 4);
    memcpy(&v->splitter_id, p + s + 92, 4);
    memcpy(v->chan_ids, p + s + 320, 24);
    v->flush += p[s + 345];
    memcpy(&v->behaviour, p + s + 348, 2);
    if (p[s + 344]) v->drop = 0;
    for (int f = 0; f < 2; f++) {  // BiquadFilterParameter: enable, reserved, s16 numerator[3], denominator[2] (Q14);
                                   // BiquadFilterParameter2: enable, 3 reserved, float numerator[3], denominator[2]
        const uint8_t *b = p + 36 + f * (s ? 0x18 : 12);
        float c[5];
        if (s) memcpy(c, b + 4, sizeof c);
        else {
            int16_t q[5];
            memcpy(q, b + 2, sizeof q);
            for (int k = 0; k < 5; k++) c[k] = q[k] / 16384.0f;
        }
        if (b[0] && !v->bq_on[f]) {
            v->bq_reset[f] = 1;
            if (getenv("SAVAGEWIND_AUDIO_LOG"))
                LOG("[audren] v%ld biquad%d on: %.4f %.4f %.4f / %.4f %.4f\n", (long)(v - r->voice), f, c[0], c[1], c[2],
                    c[3], c[4]);
        }
        v->bq_on[f] = b[0];
        memcpy(v->bq[f], c, sizeof c);
    }
    if (v->splitter_id != 0xFFFFFFFF && v->mix_id < 0) {
        static int warned;
        if (!warned++) LOG("[audren] splitter destinations not implemented\n");
    }
    ChanState *cs0 = &r->chst[v->chan_ids[0] % r->voices];
    if (is_new)
        for (int c = 0; c < v->chans; c++) memset(r->chst[v->chan_ids[c] % r->voices].valid, 0, WB_COUNT);
    for (int i = 0; i < WB_COUNT; i++) {
        const uint8_t *w = p + s + 96 + i * 0x38;
        WaveBuf *wb = &v->wb[i];
        if (!cs0->valid[i] && wb->sent) wb->addr = 0;
        if (!w[26]) {  // !SentToServer: a new buffer for the DSP
            memcpy(&wb->addr, w, 8);
            memcpy(&wb->size, w + 8, 8);
            memcpy(&wb->start, w + 16, 4);
            memcpy(&wb->end, w + 20, 4);
            wb->loop = w[24];
            wb->eos = w[25];
            memcpy(&wb->loop_count, w + 28, 4);
            memcpy(&wb->ctx, w + 32, 8);
            memcpy(&wb->loop_start, w + 48, 4);
            memcpy(&wb->loop_end, w + 52, 4);
            if ((r->revision >> 24) - '0' < 8) {  // WaveBuffer version 1: loop forever over [start, end)
                wb->loop_count = -1;
                wb->loop_start = wb->loop_end = 0;
            }
            wb->sent = 0;
            static int dumped;
            if (getenv("SAVAGEWIND_AUDIO_DUMPWB") && !dumped && wb->size > 0x100000 && v->fmt == 6 && v->ds_addr) {
                dumped = 1;
                FILE *f = fopen("build/wb_dump.bin", "wb");
                if (f) {
                    uint32_t hdr[4] = {(uint32_t)wb->size, wb->start, wb->end, (uint32_t)(wb->ctx != 0)};
                    fwrite(hdr, 4, 4, f);
                    fwrite((const void *)(uintptr_t)v->ds_addr, 1, 32, f);
                    int16_t ctx[3] = {0};
                    if (wb->ctx) memcpy(ctx, (const void *)(uintptr_t)wb->ctx, 6);
                    fwrite(ctx, 2, 3, f);
                    fwrite((const void *)(uintptr_t)wb->addr, 1, wb->size, f);
                    fclose(f);
                    LOG("[audren] dumped wave buffer %llx (%llx bytes) ds %llx ctx %d %d %d\n", (unsigned long long)wb->addr,
                        (unsigned long long)wb->size, (unsigned long long)v->ds_addr, ctx[0], ctx[1], ctx[2]);
                }
            }
            static int vlog = -1;
            if (vlog < 0) vlog = getenv("SAVAGEWIND_AUDIO_LOG") ? 1 : 0;
            if (vlog)
                LOG("[audren] f%llu v%ld wb%d fmt %u rate %u ch %u pitch %.3f vol %.3f mix %d res %u addr %llx size %llx "
                    "[%u,%u) loop %u/%d eos %u ctx %llx ds %llx\n", (unsigned long long)r->elapsed_frames,
                    (long)(v - r->voice), i, v->fmt, v->rate, v->chans, v->pitch, v->volume, v->mix_id, v->chan_ids[0],
                    (unsigned long long)wb->addr, (unsigned long long)wb->size, wb->start, wb->end, wb->loop,
                    wb->loop_count, wb->eos, (unsigned long long)wb->ctx, (unsigned long long)v->ds_addr);
            if (vlog && v->ds_addr) {
                const int16_t *k = (const int16_t *)(uintptr_t)v->ds_addr;
                LOG("[audren]   coefs v%ld:", (long)(v - r->voice));
                for (int j = 0; j < 19; j++) LOG(" %d", k[j]);
                LOG("\n");
            }
        }
    }
    // VoiceOutStatus
    if (is_new || v->is_new) {
        memset(out, 0, 0x10);
    } else {
        memcpy(out, &cs0->played, 8);
        memcpy(out + 8, &cs0->consumed, 4);
        out[12] = v->drop;
    }
}

static void update_mix(Renderer *r, const uint8_t *p, int id) {
    if (id < 0 || (uint32_t)id >= r->nmix) return;
    Mix *m = &r->mix[id];
    memcpy(&m->volume, p, 4);
    memcpy(&m->bufs, p + 8, 4);
    if (m->bufs > MIXBUF_MAX) m->bufs = MIXBUF_MAX;
    m->used = p[12];
    memcpy(&m->dest, p + 0x924, 4);
    memcpy(&m->dest_splitter, p + 0x928, 4);
    memcpy(m->vol, p + 0x24, sizeof m->vol);
    if (!m->buf) m->buf = calloc(MIXBUF_MAX * r->sample_count, sizeof(float));
    LOG("[audren] mix %d used %u vol %.3f bufs %u dest %d:", id, m->used, m->volume, m->bufs, m->dest);
    for (int i = 0; i < MIXBUF_MAX * MIXBUF_MAX; i++)
        if (m->vol[i] != 0) LOG(" %d>%d=%.3f", i / MIXBUF_MAX, i % MIXBUF_MAX, m->vol[i]);
    LOG("\n");
}

// RequestUpdate: input is an UpdateDataHeader + sections; write a matching output.
static void request_update(Renderer *r, IpcReq *req, IpcResp *resp) {
    IpcBuf *in = in_buf(req, 0), *out = out_buf(req, 0);
    if (!in || !out || !in->size || !out->size) return;
    const uint8_t *ip = (const uint8_t *)(uintptr_t)in->addr;
    uint8_t *op = (uint8_t *)(uintptr_t)out->addr;
    const uint32_t *h = (const uint32_t *)ip;
    uint32_t behavior_sz = h[1], pools_sz = h[2], voices_sz = h[3], chans_sz = h[4], effects_sz = h[5];
    uint32_t mixes_sz = h[6], sinks_sz = h[7], perf_sz = h[8];
    {
        static int dump_n = -1;
        static long count;
        if (dump_n < 0) dump_n = getenv("SAVAGEWIND_AUDIO_DUMP") ? 1 : 0;
        count++;
        if (dump_n && (count == 300 || count == 2000 || count == 6000 || count == 12000)) {
            char path[64];
            snprintf(path, sizeof path, "build/audren_in_%ld.bin", count);
            FILE *f = fopen(path, "wb");
            if (f) { fwrite(ip, 1, in->size, f); fclose(f); }
            LOG("[audren] dumped %s (%llu bytes, rev %08x)\n", path, (unsigned long long)in->size, r->revision);
        }
    }
    // (the SDK sends every voice; BOTW 1.9.0's, REV15, as VoiceInParameter2: 0x188 bytes, see update_voice)
    uint32_t vsz = r->voices && voices_sz == r->voices * 0x188 ? 0x188 : 0x170;
    uint32_t npools = pools_sz / 0x20, nvoices = voices_sz / vsz, neffects = effects_sz / 0xC0;
    uint32_t nchans = chans_sz / 0x70, nsinks = sinks_sz / 0x140;
    if (nvoices > r->voices) nvoices = r->voices;
    if (nchans > r->voices) nchans = r->voices;
    memset(op, 0, out->size);
    uint32_t *oh = (uint32_t *)op;
    oh[0] = h[0];
    uint32_t o = 0x40;
    pthread_mutex_lock(&r->lock);
    // memory pools: acknowledge attach/detach requests
    const uint8_t *pin = ip + 0x40 + behavior_sz;
    oh[2] = npools * 0x10;
    for (uint32_t i = 0; i < npools && o + 0x10 <= out->size; i++, o += 0x10) {
        uint32_t st = *(const uint32_t *)(pin + i * 0x20 + 0x10);
        *(uint32_t *)(op + o) = st == 4 ? 5 : st == 2 ? 3 : st;
    }
    // voice channel resources
    const uint8_t *cin = pin + pools_sz;
    for (uint32_t i = 0; i < nchans; i++) {
        const uint8_t *c = cin + i * 0x70;
        uint32_t id;
        memcpy(&id, c, 4);
        if (id >= r->voices) continue;
        r->chres[id].used = c[0x64];
        if (c[0x64]) memcpy(r->chres[id].mix, c + 4, sizeof r->chres[id].mix);
    }
    // voices
    const uint8_t *vin = cin + chans_sz;
    oh[3] = r->voices * 0x10;
    for (uint32_t i = 0; i < r->voices; i++) r->voice[i].in_use = 0;
    for (uint32_t i = 0; i < nvoices && o + 0x10 <= out->size; i++, o += 0x10) {
        const uint8_t *v = vin + i * vsz;
        if (v[9]) update_voice(r, &r->voice[i], v, vsz - 0x170, op + o);
    }
    // effects (not processed): report them as enabled/disabled per request. From REV9 on the SDK reads version 2
    // of the effect status, 0x90 bytes each (state, then 0x80 bytes of results for limiter/compressor types); BOTW
    // 1.8.2's SDK aborts the update (0x5299) when the section size doesn't match.
    const uint8_t *ein = vin + voices_sz;
    uint32_t rev = (r->revision >> 24) - '0';
    uint32_t estat = rev >= 9 ? 0x90 : 0x10;
    oh[5] = neffects * estat;
    for (uint32_t i = 0; i < neffects && o + estat <= out->size; i++, o += estat) {
        const uint8_t *e = ein + i * 0xC0;
        op[o] = e[2] ? 3 : 4;  // EffectState Enabled / Disabled
        if (i < r->effects) effect_update(&r->fx[i], e);
        static uint32_t seen_types;
        if (e[0] && e[0] < 32 && !(seen_types & (1u << e[0]))) {
            seen_types |= 1u << e[0];
            LOG("[audren] effect type %u used%s: slot %u mix %d enabled %u\n", e[0], e[0] == 4 ? "" : " (not implemented)", i,
                *(const int32_t *)(e + 4), e[2]);
        }
        if (e[0] && getenv("SAVAGEWIND_AUDIO_LOG")) {
            static uint8_t last[16][0xC0];
            if (i < 16 && memcmp(last[i], e, 0xC0)) {
                memcpy(last[i], e, 0xC0);
                LOG("[audren] f%llu effect %u:", (unsigned long long)r->elapsed_frames, i);
                for (int k = 0; k < 0x70; k += 4) LOG(" %08x", *(const uint32_t *)(e + k));
                LOG("\n");
            }
        }
    }
    const uint8_t *min = ein + effects_sz;
    if (r->splitters && *(const uint32_t *)min == 0x48444E53) {
        static int warned;
        if (!warned++) LOG("[audren] splitter section present (ignored)\n");
    }
    // mixes: the section ends right before the sinks
    const uint8_t *sin = ip + h[15] - perf_sz - sinks_sz;
    min = sin - mixes_sz;
    if ((r->revision >> 24) - '0' >= 7 && *(const uint32_t *)min == 0xCAFEBABE) {
        uint32_t n = *(const uint32_t *)(min + 4);
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t *m = min + 0x20 + i * 0x930;
            int32_t id;
            memcpy(&id, m + 16, 4);
            update_mix(r, m, id);
        }
    } else {
        for (uint32_t i = 0; i < mixes_sz / 0x930; i++) update_mix(r, min + i * 0x930, i);
    }
    // sinks
    oh[7] = nsinks * 0x20;
    for (uint32_t i = 0; i < nsinks; i++, o += 0x20) {
        const uint8_t *s = sin + i * 0x140;
        if (s[0] == 1) {  // device sink
            r->sink_used = s[1];
            uint32_t n;
            memcpy(&n, s + 0x20 + 0x100, 4);
            r->sink_inputs = n > 6 ? 6 : n;
            memcpy(r->sink_input, s + 0x124, 6);
        }
    }
    uint64_t elapsed = r->elapsed_frames;
    pthread_mutex_unlock(&r->lock);
    oh[8] = perf_sz || rev >= 9 ? 0x10 : 0;  // (the REV9+ SDK always reads a 0x10-byte performance status)
    o += oh[8];
    oh[1] = 0xB0;  // behavior / error info
    o += 0xB0;
    oh[10] = 0x10;  // render info: elapsed frame count
    if (o + 0x10 <= out->size) *(uint64_t *)(op + o) = elapsed;
    o += 0x10;
    oh[15] = o;
    (void)resp;
}

static SDL_AudioStream *output_start(SDL_AudioStream *st) {
    if (!st) return NULL;
    if (getenv("SAVAGEWIND_AUDIO_GAIN")) SDL_SetAudioStreamGain(st, (float)atof(getenv("SAVAGEWIND_AUDIO_GAIN")));
    SDL_ResumeAudioStreamDevice(st);
    return st;
}

static SDL_AudioStream *output_later(uint32_t rate, uint32_t ch) {
    return output_start(audio_out_later(&(SDL_AudioSpec){SDL_AUDIO_F32, (int)ch, (int)rate}));
}

// The renderer's output: a float SDL stream (NULL without a device or with SAVAGEWIND_NO_AUDIO), and with
// SAVAGEWIND_AUDIO_WAV=<file> a recording of it.
static SDL_AudioStream *output_open(uint32_t rate, uint32_t ch, FILE **wav) {
    if (!ch) ch = 2;
    if (wav && getenv("SAVAGEWIND_AUDIO_WAV")) {
        *wav = fopen(getenv("SAVAGEWIND_AUDIO_WAV"), "wb");
        if (*wav) wav_header(*wav, 0, ch);
        // (when the recording starts on plat_now_ns's clock, to line it up with other logs: the [clock] probe)
        LOG("[audren] recording %s (%u ch) from %.3f s\n", getenv("SAVAGEWIND_AUDIO_WAV"), ch, plat_now_ns() / 1e9);
    }
    return output_start(audio_out_open(&(SDL_AudioSpec){SDL_AUDIO_F32, (int)ch, (int)rate}));
}

static void renderer_open_output(Renderer *r) {
    r->stream_ch = audio_output_channels(g_settings.audio_output);
    r->stream = output_open(r->sample_rate, r->stream_ch, &r->wav);
}

static void audio_renderer(Service *s, IpcReq *req, IpcResp *resp) {
    Renderer *r = s->state;
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = r->sample_rate; resp_size(resp, 4); break;
    case 1: OUT(uint32_t, 0) = r->sample_count; resp_size(resp, 4); break;
    case 2: OUT(uint32_t, 0) = r->mix_buffers; resp_size(resp, 4); break;
    case 3: OUT(uint32_t, 0) = r->state; resp_size(resp, 4); break;
    case 4: case 10: request_update(r, req, resp); break;
    case 5: r->state = 0; break;
    case 6: r->state = 1; break;
    case 7: resp->copy_handles[resp->ncopy++] = r->event_r; break;
    case 8: break;
    case 9: OUT(uint32_t, 0) = 100; resp_size(resp, 4); break;
    default: LOG("[audren] IAudioRenderer cmd %u (ok)\n", req->cmd);
    }
}

static KEvent *g_dev_events[16];
static int g_ndev_events;
static int g_last_dev_mode = -1;
static pthread_mutex_t g_track_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t new_event_handle(void) {
    KEvent *ev;
    uint32_t r = kernel_create_event(&ev);
    pthread_mutex_lock(&g_track_lock);
    if (g_ndev_events < 16) g_dev_events[g_ndev_events++] = ev;
    pthread_mutex_unlock(&g_track_lock);
    return r;
}

static void audio_notify_device_change(int mode) {
    if (g_last_dev_mode == mode) return;
    int prev = g_last_dev_mode;
    g_last_dev_mode = mode;
    if (prev < 0 || audio_device_channels(prev) == audio_device_channels(mode)) return;
    klock();
    pthread_mutex_lock(&g_track_lock);
    for (int i = 0; i < g_ndev_events; i++)
        if (g_dev_events[i]) kernel_signal(g_dev_events[i]);
    pthread_mutex_unlock(&g_track_lock);
    kunlock();
}

static void audio_device(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: case 6: {  // ListAudioDeviceName(Auto)
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size >= 0x100) strcpy((char *)(uintptr_t)b->addr, "AudioTvOutput");
        OUT(uint32_t, 0) = 1;
        resp_size(resp, 4);
        break;
    }
    case 3: case 10: {  // GetActiveAudioDeviceName(Auto)
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size) strncpy((char *)(uintptr_t)b->addr, "AudioTvOutput", b->size);
        break;
    }
    case 4: case 11: case 12: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;
    case 5: case 13:  // GetActiveChannelCount(Auto)
        OUT(uint32_t, 0) = audio_device_channels(g_settings.audio_output);
        resp_size(resp, 4);
        break;
    case 8: OUT(float, 0) = 1.0f; resp_size(resp, 4); break;
    default: break;
    }
}

typedef struct AudioOut AudioOut;
static void audio_track(Renderer *r, AudioOut *a);

SERVICE("audren:u", audren_u) {
    (void)s;
    switch (req->cmd) {
    case 0: {  // OpenAudioRenderer(params, work size, aruid, pid, transfer mem, process)
        Renderer *r = calloc(1, sizeof *r);
        const uint32_t *p = (const uint32_t *)req->data;
        r->sample_rate = p[0]; r->sample_count = p[1]; r->mix_buffers = p[2]; r->submixes = p[3];
        r->voices = p[4]; r->sinks = p[5]; r->effects = p[6]; r->perf_frames = p[7];
        r->splitters = p[9];
        r->revision = p[12];
        r->state = 1;
        if (r->voices > 1024) r->voices = 1024;
        r->nmix = r->submixes + 1;
        pthread_mutex_init(&r->lock, NULL);
        r->voice = calloc(r->voices, sizeof(Voice));
        r->chres = calloc(r->voices, sizeof(ChanRes));
        r->chst = calloc(r->voices, sizeof(ChanState));
        r->mix = calloc(r->nmix, sizeof(Mix));
        r->fx = calloc(r->effects ? r->effects : 1, sizeof(Effect));
        renderer_open_output(r);
        r->event_r = kernel_create_event(&r->event);
        pthread_create(&r->thread, NULL, renderer_tick, r);
        audio_track(r, NULL);
        LOG("[audren] renderer %u Hz, %u samples/frame, %u voices, %u mixes, %u mix buffers, %u splitters, %u effects\n",
            r->sample_rate, r->sample_count, r->voices, r->nmix, r->mix_buffers, r->splitters, r->effects);
        ipc_return_object(resp, service_new("IAudioRenderer", audio_renderer, r));
        break;
    }
    case 1: OUT(uint64_t, 0) = 0x1000000; resp_size(resp, 8); break;  // GetWorkBufferSize: 16 MB
    case 2: case 4: ipc_return_object(resp, service_new("IAudioDevice", audio_device, NULL)); break;
    default: LOG("[audren] cmd %u (ok)\n", req->cmd);
    }
}

// ------------------------------------------------------------------ the sdk's own AudioRenderer, in process
// BOTW's sdk module carries the whole AudioRenderer: the server (nn::audio::server: voices, mixes, effects, command
// generation) and the DSP's command processor (nn::audio::dsp::CommandListProcessor), CPU code recompiled with the
// rest of the game. Its client reaches that server in process, by a direct call (CreateAudioRendererManagerByDfc,
// sdk 0x7100224d00), for the CPU rendering device: nn::audio::OpenAudioRenderer (sdk 0x7100220a70) takes that path
// when AudioRendererParameter +0x2c (rendering device) is 1, and when +0x30 (execution mode) is 1 too it opens the
// renderer for manual execution on the game's own work buffer; otherwise it opens audren:u (the mixer above). In
// manual execution the application renders each frame with nn::audio::ExecuteAudioRendererRendering (sdk
// 0x7100221380): command generation and the processor run on the calling thread, then the renderer's event is
// signaled. So InitializeAudioRendererParameter asks for CPU + manual, and two guest threads of ours do the ADSP's
// part, beside the game's cores: one renders a frame whenever the SDL stream runs low, the other signals the event.
// The final mix is a DeviceSink command, which the sdk's processor skips (DispatchCommand, sdk 0x710024aa40, has no
// case for its id 0x14; on the console the ADSP plays it): a hook after CommandListProcessor::Process takes its
// buffers. SuperMarioWonderRecomp (MIT, by BelmanteGu) runs Wonder's renderer this way; its PROGRESS.md was the
// lead, no code comes from it. SAVAGEWIND_AUDIO_DFC=0: the mixer above instead.
typedef struct {
    bool open;                   // the game's renderer is open
    _Atomic int threads;         // our render and event threads still running
    bool signal;                 // a frame was rendered: the event thread signals the game's event (g_sdk_lock)
    bool pulled;                 // the device took data from the stream since the render thread looked (g_sdk_lock)
    uint64_t renderer, context;  // the game's AudioRendererHandle
    uint32_t rate, samples;      // AudioRendererParameter +0x00, +0x04
    uint32_t stream_ch, out_ch;
    SDL_AudioStream *stream;
    FILE *wav;
    uint32_t wav_bytes;
    Audio3DState mix3d;
    float out[6 * 1024];  // the last frame (stereo or 5.1) from the device sink (sdk_take_sink)
    uint32_t out_n;
    uint64_t frames, render_ns, render_max, lock_max;  // (SAVAGEWIND_AUDIO_LOG)
    float peak;
} SdkRen;
static SdkRen g_sdkren;
// What our two threads wait for, instead of polling (the event thread's 0.5 ms poll kept a whole core busy): a
// rendered frame (g_sdk_frame_cv, from the render thread) and the device taking data from the stream (g_sdk_pull_cv,
// from SDL's device thread). Outside g_sdkren, which a reboot clears.
static pthread_mutex_t g_sdk_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_sdk_frame_cv = PTHREAD_COND_INITIALIZER, g_sdk_pull_cv = PTHREAD_COND_INITIALIZER;
static GuestFn g_sdk_process;  // the recompiled CommandListProcessor::Process, under our hook
static _Atomic uint32_t g_sdk_short;  // device requests the stream couldn't fill: underruns (SAVAGEWIND_AUDIO_LOG)

// SDL calls this with the stream locked, before the device's read: the render thread, woken here, sees the queue
// as the read left it once SDL_GetAudioStreamQueued gets the lock.
static void SDLCALL sdk_stream_get(void *u, SDL_AudioStream *st, int additional, int total) {
    (void)u, (void)st, (void)total;
    if (additional > 0 && g_sdkren.frames > 400) g_sdk_short++;
    pthread_mutex_lock(&g_sdk_lock);
    g_sdkren.pulled = true;
    pthread_cond_signal(&g_sdk_pull_cv);
    pthread_mutex_unlock(&g_sdk_lock);
}

// Our threads (guest threads off the cores, so no core is held) wait on cv until *flag is set or the renderer
// closes, taking the flag, at most timeout_ns: a reboot doesn't signal cv, so the wait is short and the thread
// unwinds after it (rt_unwind_point).
static bool sdk_wait(pthread_cond_t *cv, bool *flag, uint64_t timeout_ns) {
    pthread_mutex_lock(&g_sdk_lock);
    if (!*flag && g_sdkren.open) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += (time_t)(timeout_ns / 1000000000);
        ts.tv_nsec += (long)(timeout_ns % 1000000000);
        if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(cv, &g_sdk_lock, &ts);
    }
    bool got = *flag;
    *flag = false;
    pthread_mutex_unlock(&g_sdk_lock);
    rt_unwind_point();
    return got;
}

static bool sdk_renderer_on(void) {
    const char *e = ENV("SAVAGEWIND_AUDIO_DFC");
    return !e || strcmp(e, "0");
}

RT_ON_RESET(sdkren_reset) {
    SdkRen *r = &g_sdkren;
    if (r->stream) SDL_DestroyAudioStream(r->stream);
    if (r->wav) { wav_header(r->wav, r->wav_bytes, r->stream_ch); fclose(r->wav); }
    memset(r, 0, sizeof *r);
}

// The command list a processor ran (CommandListProcessor::Setup, sdk 0x710024a9fc): +0x04 command count, +0x14
// samples per buffer, commands from +0x20, each with +0x04 bit 0 enabled, +0x05 id, +0x06 size. DeviceSinkCommand
// (id 0x14, 0x148 bytes, written by sdk 0x71002333f0): +0x128 its sample buffers (int32 samples on the int16
// scale, as CircularBufferSinkCommand reads them), +0x130 the input count, +0x134 the input buffer indices (int16),
// FL FR FC LFE BL BR. Output goes to r->out (Stereo, Surround 5.1, or 3D Headphones).
static void sdk_take_sink(SdkRen *r, uint64_t list) {
    int mode = g_settings.audio_output;
    uint32_t out_ch = audio_output_channels(mode);
    r->out_ch = out_ch;
    r->out_n = 0;
    if (!in_guest(list, 0x20)) return;
    uint32_t count = *(const uint32_t *)(uintptr_t)(list + 4), n = *(const uint32_t *)(uintptr_t)(list + 0x14);
    if (!n || n > 1024) return;
    uint64_t cmd = list + 0x20;
    for (uint32_t i = 0; i < count && in_guest(cmd, 8); i++) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)cmd;
        int16_t size = *(const int16_t *)(p + 6);
        if (p[5] == 0x14 && (p[4] & 1) && in_guest(cmd, 0x148)) {
            uint64_t buf = *(const uint64_t *)(p + 0x128);
            uint32_t inputs = *(const uint32_t *)(p + 0x130);
            if (inputs > 6) inputs = 6;
            const int32_t *ch[6] = {0};
            for (uint32_t k = 0; k < inputs; k++) {
                int16_t idx = *(const int16_t *)(p + 0x134 + 2 * k);
                uint64_t a = buf + (uint64_t)idx * n * 4;
                if (idx >= 0 && in_guest(a, (uint64_t)n * 4)) ch[k] = (const int32_t *)(uintptr_t)a;
            }
            bool cinema = dualsense_cinema_wanted();
            float c_fl[256], c_fr[256], c_lfe[256];
            uint32_t cn = 0;
            for (uint32_t s = 0; s < n; s++) {
                float v[6] = {0};
                for (uint32_t k = 0; k < inputs; k++) v[k] = ch[k] ? (float)ch[k][s] * (1.0f / 32768.0f) : 0.0f;
                float *in = v;
                float m[6];
                if (g_settings.mirrored_world && inputs >= 2) {
                    memcpy(m, v, sizeof(float) * inputs);
                    float t = m[0]; m[0] = m[1]; m[1] = t;
                    if (inputs >= 6) {
                        t = m[4]; m[4] = m[5]; m[5] = t;
                    }
                    in = m;
                }
                if (cinema) {
                    c_fl[cn] = in[0];
                    c_fr[cn] = inputs >= 2 ? in[1] : in[0];
                    c_lfe[cn] = inputs >= 4 ? in[3] : 0.0f;
                    if (++cn == 256) {
                        dualsense_cinema_audio(c_fl, c_fr, c_lfe, cn, r->rate ? r->rate : 48000);
                        cn = 0;
                    }
                }
                audio_mix_sample(&r->mix3d, in, inputs, mode, r->out + s * out_ch);
            }
            if (cn) dualsense_cinema_audio(c_fl, c_fr, c_lfe, cn, r->rate ? r->rate : 48000);
            r->out_n = n;
            return;
        }
        if (size <= 0) break;
        cmd += (uint64_t)size;
    }
}

// The shrine sensor's volume (runtime/shrine_sensor.c), live: before a command list runs, each ADPCM data source
// command whose coefficients are the sensor's gets its samples brought to the setting's volume where they lie.
// AdpcmDataSourceCommand (id 6, 0x108 bytes): two wave buffers at +0x38 and +0x68 (each 0x30: +0x00 the samples'
// address, +0x08 the ADPCM context, +0x10 the samples' size, then start, end, loop start, loop end), +0x100 the
// voice's ADPCM parameter (the 16 coefficients, then the start context). The byte after the id is not an enabled
// flag here (it takes any value), so it is not looked at.
#define SDK_ADPCM_SOURCE 6
#define SDK_ADPCM_SOURCE_SIZE 0x108
static void sdk_sensor_volume(uint64_t list) {
    if (!in_guest(list, 0x20)) return;
    int vol = g_settings.shrine_sensor_volume;
    uint32_t count = *(const uint32_t *)(uintptr_t)(list + 4);
    uint64_t cmd = list + 0x20;
    for (uint32_t i = 0; i < count && in_guest(cmd, 0x10); i++) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)cmd;
        int16_t size = *(const int16_t *)(p + 6);
        if (size <= 0 || !in_guest(cmd, (uint64_t)size)) break;
        uint64_t coefs;
        memcpy(&coefs, p + 0x100, 8);
        if (p[5] == SDK_ADPCM_SOURCE && size == SDK_ADPCM_SOURCE_SIZE && in_guest(coefs, 32) &&
            shrine_sensor_voice((const int16_t *)(uintptr_t)coefs)) {
            for (int w = 0; w < 2; w++) {
                uint64_t samples;
                uint32_t bytes;
                memcpy(&samples, p + 0x38 + w * 0x30, 8);
                memcpy(&bytes, p + 0x38 + w * 0x30 + 0x10, 4);
                if (!samples || !in_guest(samples, bytes)) continue;
                if (shrine_sensor_render((const int16_t *)(uintptr_t)coefs, (uint8_t *)(uintptr_t)samples, bytes, vol)) {
                    static int logged;
                    if (logged++ < 8)
                        LOG("[audren-sdk] shrine sensor samples at %llx: volume %d%%\n", (unsigned long long)samples, vol);
                }
            }
        }
        cmd += (uint64_t)size;
    }
}

// Hook on nn::audio::dsp::CommandListProcessor::Process (x0: the processor, whose +0x00 is its command list).
static void sdk_process(Cpu *c) {
    uint64_t list = *(const uint64_t *)(uintptr_t)c->x[0], lr = c->x[30];
    sdk_sensor_volume(list);
    GUEST_CALL(g_sdk_process, c);
    c->x[30] = lr;
    sdk_take_sink(&g_sdkren, list);
}

// svcSleepThread: the core goes to other threads meanwhile, and a reboot stops the thread there.
static void sdk_sleep(Cpu *c, uint64_t ns) {
    c->x[0] = ns;
    rt_svc(c, 0x0B, 0);
}

// Our render thread (a guest thread: the sdk's code runs on it). One frame each time the stream drops below its
// target, or in real time without a device: AudioRenderSystem::ExecuteAudioRendererRendering, what the client's
// ExecuteAudioRendererRendering calls through the renderer object (whose vtable thunks add 0x70 for the system) before
// it signals the event. The renderer's mutex (AudioRenderSystem +0x2d0, which Update, Start and Stop take) keeps
// the game's RequestUpdate from changing voices while a frame is generated.
static void sdk_render_thread(Cpu *c) {
    SdkRen *r = &g_sdkren;
    uint64_t exec = guest_sym("_ZN2nn5audio6server17AudioRenderSystem29ExecuteAudioRendererRenderingEv");
    uint64_t lock = guest_sym("_ZN2nn2os12SdkMutexType4LockEv");
    uint64_t unlock = guest_sym("_ZN2nn2os12SdkMutexType6UnlockEv");
    uint32_t N = r->samples ? r->samples : 240;
    if (!r->stream_ch) r->stream_ch = audio_output_channels(g_settings.audio_output);
    int target = output_target(r->stream, r->rate, N, r->stream_ch);
    uint32_t fade = r->rate;  // (past its end: no fade)
    uint64_t next = plat_now_ns(), frame_ns = (uint64_t)N * 1000000000ull / (r->rate ? r->rate : 48000);
    kernel_thread_off_cores();       // (the DSP's work: beside the game's cores, not waiting for one)
    plat_thread_realtime(frame_ns);  // (the host thread under it: ahead of the game's when the CPU is busy)
    while (r->open) {
        if (*(volatile const uint32_t *)(uintptr_t)(r->context + 0x14)) {  // not started (StartAudioRenderer clears it)
            sdk_sleep(c, 5000000);
            next = plat_now_ns();
            continue;
        }
        int mode = g_settings.audio_output;
        uint32_t want_ch = audio_output_channels(mode);
        audio_notify_device_change(mode);
        if (r->stream && r->stream_ch != want_ch) {
            SDL_DestroyAudioStream(r->stream);
            r->stream_ch = want_ch;
            r->stream = output_open(r->rate, want_ch, NULL);
            if (r->stream) SDL_SetAudioStreamGetCallback(r->stream, sdk_stream_get, NULL);
            target = output_target(r->stream, r->rate, N, want_ch);
        }
        if (!r->stream && (r->stream = output_later(r->rate, want_ch))) {
            r->stream_ch = want_ch, fade = 0;
            SDL_SetAudioStreamGetCallback(r->stream, sdk_stream_get, NULL);
            target = output_target(r->stream, r->rate, N, want_ch);
        }
        if (r->stream) {
            // Full: until the device takes some (one read per device period), or 2 frames' time in case the
            // device stops reading.
            if (SDL_GetAudioStreamQueued(r->stream) >= target) { sdk_wait(&g_sdk_pull_cv, &r->pulled, 2 * frame_ns); continue; }
        } else {
            uint64_t now = plat_now_ns();
            if (now < next) { sdk_sleep(c, next - now); continue; }
            if (now - next > 100000000) next = now;  // (more than 100 ms late: don't catch up)
            next += frame_ns;
        }
        uint64_t mutex = r->renderer + 0x70 + 0x2d0, t0 = plat_now_ns();
        c->x[0] = mutex;
        guest_call(c, lock);
        uint64_t t1 = plat_now_ns();
        r->out_n = 0;
        if (r->open) {
            c->x[0] = r->renderer + 0x70;
            guest_call(c, exec);
        }
        c->x[0] = mutex;
        guest_call(c, unlock);
        uint64_t t2 = plat_now_ns();
        pthread_mutex_lock(&g_sdk_lock);
        r->signal = true;
        pthread_cond_signal(&g_sdk_frame_cv);
        pthread_mutex_unlock(&g_sdk_lock);
        uint32_t ch = r->out_ch ? r->out_ch : want_ch;
        uint32_t n = r->out_n ? r->out_n : N;
        if (!r->out_n) memset(r->out, 0, sizeof(float) * ch * n);
        int bytes = (int)(n * ch * sizeof(float));
        if (r->stream) {
            fade_in(r->out, n, ch, r->rate, &fade);
            apply_gain(r->stream);
            SDL_PutAudioStreamData(r->stream, r->out, bytes);
        }
        // SAVAGEWIND_AUDIO_LOG: every 10 s, the time a frame took (the renderer's mutex, then rendering) and the
        // times the device ran dry.
        r->frames++;
        r->render_ns += t2 - t1;
        if (t2 - t1 > r->render_max) r->render_max = t2 - t1;
        if (t1 - t0 > r->lock_max) r->lock_max = t1 - t0;
        for (uint32_t i = 0; i < ch * n; i++) r->peak = fmaxf(r->peak, fabsf(r->out[i]));
        if (ENV("SAVAGEWIND_AUDIO_LOG") && r->frames % 2000 == 0) {
            LOG("[audren-sdk] %llu frames: render %.0f us (max %.0f), mutex wait max %.0f us, %u underruns, peak %.3f\n",
                (unsigned long long)r->frames, r->render_ns / 2000 / 1e3, r->render_max / 1e3, r->lock_max / 1e3,
                atomic_exchange(&g_sdk_short, 0), r->peak);
            r->render_ns = r->render_max = r->lock_max = 0;
            r->peak = 0;
        }
        if (r->wav) {
            fwrite(r->out, 1, bytes, r->wav);
            r->wav_bytes += bytes;
            if ((r->frames & 255) == 0) { wav_header(r->wav, r->wav_bytes, ch); fflush(r->wav); }
        }
    }
    r->threads--;
}

// The game's event, signaled after each frame from a thread of its own: SignalSystemEvent takes the event's mutex,
// which the game's audio thread keeps while it waits for its core, and the next frame must not wait for that
// (it did: frames took up to 75 ms, and the sound broke up).
static void sdk_event_thread(Cpu *c) {
    SdkRen *r = &g_sdkren;
    uint64_t sig = guest_sym("_ZN2nn2os17SignalSystemEventEPNS0_15SystemEventTypeE");
    kernel_thread_off_cores();
    while (r->open) {
        if (!sdk_wait(&g_sdk_frame_cv, &r->signal, 50000000)) continue;
        c->x[0] = *(const uint64_t *)(uintptr_t)r->context;  // the event OpenAudioRenderer made (manual execution)
        guest_call(c, sig);
    }
    r->threads--;
}

// Our threads are nn::os threads: the sdk's code finds the current nn::os::ThreadType through TLS (+0x1f8), and
// its mutexes use it.
static void sdk_start_thread(Cpu *c, const char *name, HostFn fn) {
    enum { STACK = 0x40000 };
    uint64_t x[8];
    memcpy(x, c->x, sizeof x);
    uint64_t thread = (uint64_t)(uintptr_t)hle_alloc(0x400);  // nn::os::ThreadType (smaller than that)
    uint64_t stack = ((uint64_t)(uintptr_t)hle_alloc(STACK + 0x1000) + 0xfff) & ~0xfffull;  // (page aligned)
    char *gname = hle_alloc(strlen(name) + 1);
    strcpy(gname, name);
    c->x[0] = thread;
    c->x[1] = hle_register(name, fn);
    c->x[2] = 0;
    c->x[3] = stack;
    c->x[4] = STACK;
    c->x[5] = 0;  // the highest application priority: the ADSP's work
    c->x[6] = 3;  // (any core: the thread leaves core scheduling as it starts)
    guest_call(c, guest_sym("_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mii"));
    uint32_t res = (uint32_t)c->x[0];
    if (!res) {
        c->x[0] = thread;
        c->x[1] = (uint64_t)(uintptr_t)gname;
        guest_call(c, guest_sym("_ZN2nn2os20SetThreadNamePointerEPNS0_10ThreadTypeEPKc"));
        g_sdkren.threads++;
        c->x[0] = thread;
        guest_call(c, guest_sym("_ZN2nn2os11StartThreadEPNS0_10ThreadTypeE"));
    } else {
        LOG("[audren-sdk] nn::os::CreateThread failed: %#x\n", res);
    }
    memcpy(c->x, x, sizeof x);
}

#define SDK_AUDIO_CALL(sym)          \
    do {                             \
        static uint64_t a_;          \
        if (!a_) a_ = guest_sym(sym); \
        guest_call(c, a_);           \
    } while (0)

HLE_FUNC("_ZN2nn5audio32InitializeAudioRendererParameterEPNS0_22AudioRendererParameterE", hle_audren_param_init) {
    uint64_t p = c->x[0];
    SDK_AUDIO_CALL("_ZN2nn5audio32InitializeAudioRendererParameterEPNS0_22AudioRendererParameterE");
    if (!sdk_renderer_on()) return;
    *(uint32_t *)(uintptr_t)(p + 0x2c) = 1;  // rendering device: CPU
    *(uint32_t *)(uintptr_t)(p + 0x30) = 1;  // execution mode: manual
}

// OpenAudioRenderer(handle *, os::SystemEvent *, const AudioRendererParameter &, void *work, size_t size)
HLE_FUNC("_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleEPNS_2os11SystemEventERKNS0_22AudioRendererParameterEPvm",
         hle_audren_open) {
    uint64_t h = c->x[0], p = c->x[2], size = c->x[4];
    SDK_AUDIO_CALL("_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleEPNS_2os11SystemEventERKNS0_22AudioRendererParameterEPvm");
    const uint32_t *pp = (const uint32_t *)(uintptr_t)p;
    uint32_t res = (uint32_t)c->x[0];
    LOG("[audren-sdk] OpenAudioRenderer %u Hz, %u samples, %u mix buffers, %u voices, %u effects, device %u, "
        "mode %u, work %#llx -> %#x\n", pp[0], pp[1], pp[2], pp[4], pp[6], pp[11], pp[12],
        (unsigned long long)size, res);
    if (res || pp[11] != 1 || pp[12] != 1) return;
    SdkRen *r = &g_sdkren;
    if (r->open) { LOG("[audren-sdk] a second renderer: not rendered\n"); return; }
    uint64_t proc = guest_sym("_ZN2nn5audio3dsp20CommandListProcessor7ProcessEv");
    static uint64_t hooked;
    if (hooked != proc) {
        g_sdk_process = dispatch_lookup(proc);
        if (!g_sdk_process) FATAL("[audren-sdk] CommandListProcessor::Process %llx isn't recompiled\n", proc);
        hle_override(proc, sdk_process, "CommandListProcessor::Process");
        hooked = proc;
    }
    r->renderer = *(const uint64_t *)(uintptr_t)h;
    r->context = *(const uint64_t *)(uintptr_t)(h + 8);
    r->rate = pp[0];
    r->samples = pp[1];
    if (!r->stream && !r->wav) {
        r->stream_ch = audio_output_channels(g_settings.audio_output);
        r->stream = output_open(r->rate, r->stream_ch, &r->wav);
        if (r->stream) SDL_SetAudioStreamGetCallback(r->stream, sdk_stream_get, NULL);
    }
    r->open = true;
    if (!r->threads) {
        sdk_start_thread(c, "SavageWind.AudioRender", sdk_render_thread);
        sdk_start_thread(c, "SavageWind.AudioEvent", sdk_event_thread);
    }
}

HLE_FUNC("_ZN2nn5audio18CloseAudioRendererENS0_19AudioRendererHandleE", hle_audren_close) {
    SdkRen *r = &g_sdkren;
    if (r->open && c->x[0] == r->renderer) {
        uint64_t x0 = c->x[0], x1 = c->x[1];
        pthread_mutex_lock(&g_sdk_lock);
        r->open = false;
        pthread_cond_broadcast(&g_sdk_frame_cv);
        pthread_cond_broadcast(&g_sdk_pull_cv);
        pthread_mutex_unlock(&g_sdk_lock);
        while (r->threads) sdk_sleep(c, 1000000);  // (their frame and signal done: the renderer goes away next)
        c->x[0] = x0;
        c->x[1] = x1;
    }
    SDK_AUDIO_CALL("_ZN2nn5audio18CloseAudioRendererENS0_19AudioRendererHandleE");
}

// ------------------------------------------------------------------ music volume (runtime/music_volume.c)
// The game's own voice calls, on either renderer: a voice acquired with a music coefficient table (its AdpcmParameter,
// the 16 coefficients) is music, and the volume the game sets on it carries the music_volume setting's gain. Nothing
// else of the voice or its samples changes.
#define SDK_SAMPLE_ADPCM 6
static void music_acquired(Cpu *c, uint64_t voice, uint32_t fmt, uint64_t param, uint64_t psize) {
    if (!(c->x[0] & 0xff)) return;   // (not acquired)
    int adpcm = fmt == SDK_SAMPLE_ADPCM && psize >= 32 && in_guest(param, 32);
    music_voice_set(voice, adpcm ? (const int16_t *)(uintptr_t)param : NULL);
}

// AcquireVoiceSlot(config, voice, rate, channels, format, priority, parameter, size[, options])
HLE_FUNC("_ZN2nn5audio16AcquireVoiceSlotEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeEiiNS0_12SampleFormatEiPKvm",
         hle_acquire_voice) {
    uint64_t voice = c->x[1], param = c->x[6], psize = c->x[7];
    uint32_t fmt = (uint32_t)c->x[4];
    SDK_AUDIO_CALL("_ZN2nn5audio16AcquireVoiceSlotEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeEiiNS0_12SampleFormatEiPKvm");
    music_acquired(c, voice, fmt, param, psize);
}

HLE_FUNC("_ZN2nn5audio16AcquireVoiceSlotEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeEiiNS0_12SampleFormatEiPKvmPKNS3_15BehaviorOptionsE",
         hle_acquire_voice_opt) {
    uint64_t voice = c->x[1], param = c->x[6], psize = c->x[7];
    uint32_t fmt = (uint32_t)c->x[4];
    SDK_AUDIO_CALL("_ZN2nn5audio16AcquireVoiceSlotEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeEiiNS0_12SampleFormatEiPKvmPKNS3_15BehaviorOptionsE");
    music_acquired(c, voice, fmt, param, psize);
}

HLE_FUNC("_ZN2nn5audio16ReleaseVoiceSlotEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeE", hle_release_voice) {
    uint64_t voice = c->x[1];
    SDK_AUDIO_CALL("_ZN2nn5audio16ReleaseVoiceSlotEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeE");
    music_voice_drop(voice);
}

// SetVoiceVolume(voice, volume in s0)
HLE_FUNC("_ZN2nn5audio14SetVoiceVolumeEPNS0_9VoiceTypeEf", hle_set_voice_volume) {
    float asked, out;
    memcpy(&asked, &c->v[0], 4);
    if (music_voice_volume(c->x[0], asked, &out)) memcpy(&c->v[0], &out, 4);
    SDK_AUDIO_CALL("_ZN2nn5audio14SetVoiceVolumeEPNS0_9VoiceTypeEf");
}

// Before the game's renderer update: music voices whose volume no longer carries the setting's gain (the setting
// moved, a voice was acquired, or its table was noted after it) get it, through the game's own SetVoiceVolume.
HLE_FUNC("_ZN2nn5audio26RequestUpdateAudioRendererENS0_19AudioRendererHandleEPKNS0_19AudioRendererConfigE",
         hle_request_update) {
    uint64_t voice[256];
    float vol[256];
    int n = music_voice_changed(voice, vol, 256);
    if (n) {
        static uint64_t set;
        if (!set) set = guest_sym("_ZN2nn5audio14SetVoiceVolumeEPNS0_9VoiceTypeEf");
        Cpu saved = *c;
        for (int i = 0; i < n && set; i++) {
            c->x[0] = voice[i];
            memcpy(&c->v[0], &vol[i], 4);
            guest_call(c, set);
        }
        cpu_put_back(c, &saved);
    }
    SDK_AUDIO_CALL("_ZN2nn5audio26RequestUpdateAudioRendererENS0_19AudioRendererHandleEPKNS0_19AudioRendererConfigE");
}

// ------------------------------------------------------------------ audout (buffers released in real time)
typedef struct AudioOut {
    uint32_t rate, channels, state;
    uint64_t tags[64], sizes[64], datas[64];
    SDL_AudioStream *stream;
    FILE *wav;
    uint32_t wav_bytes;
    Audio3DState mix3d;
    int queued, released_n;
    uint64_t released[64];
    uint32_t ev_r;
    KEvent *event;
    uint64_t played;
    pthread_mutex_t lock;
    pthread_t thread;
    volatile bool quit;  // reboot (audio_reset)
} AudioOut;

// Every renderer / audio out of this boot: a reboot stops their threads (they read guest memory and signal this
// boot's kernel events) and closes their output streams.
static Renderer *g_rens[8];
static AudioOut *g_outs[8];
static void audio_track(Renderer *r, AudioOut *a) {
    pthread_mutex_lock(&g_track_lock);
    for (int i = 0; i < 8; i++) {
        if (r && !g_rens[i]) { g_rens[i] = r; r = NULL; }
        if (a && !g_outs[i]) { g_outs[i] = a; a = NULL; }
    }
    pthread_mutex_unlock(&g_track_lock);
}

static void audout_free(AudioOut *a) {
    a->quit = true;
    pthread_join(a->thread, NULL);
    if (a->stream) SDL_DestroyAudioStream(a->stream);
    if (a->wav) fclose(a->wav);
    free(a);
}

// The game closes its IAudioOut after every movie (the title's attract loop opens one per showing): stop the
// thread and the output stream then, or each showing leaves both running and fills g_outs.
static void audout_close(Service *s) {
    AudioOut *a = s->state;
    bool mine = false;
    pthread_mutex_lock(&g_track_lock);
    for (int i = 0; i < 8; i++) if (g_outs[i] == a) { g_outs[i] = NULL; mine = true; }
    pthread_mutex_unlock(&g_track_lock);
    if (!mine) return;  // (a reboot already closed it)
    s->state = NULL;
    audout_free(a);
    LOG("[audout] closed\n");
}

RT_ON_RESET(audio_reset) {
    int n = 0;
    pthread_mutex_lock(&g_track_lock);
    memset(g_dev_events, 0, sizeof g_dev_events);
    g_ndev_events = 0;
    g_last_dev_mode = -1;
    pthread_mutex_unlock(&g_track_lock);
    for (int i = 0; i < 8; i++) {
        Renderer *r = g_rens[i];
        if (r) {
            r->quit = true;
            pthread_join(r->thread, NULL);
            if (r->stream) SDL_DestroyAudioStream(r->stream);
            if (r->wav) { wav_header(r->wav, r->wav_bytes, r->stream_ch); fclose(r->wav); }
            for (uint32_t m = 0; m < r->nmix; m++) free(r->mix[m].buf);
            free(r->voice), free(r->chres), free(r->chst), free(r->mix), free(r->fx);  // (reverb delay lines leak)
            free(r);
            g_rens[i] = NULL;
            n++;
        }
        if (g_outs[i]) { audout_free(g_outs[i]); g_outs[i] = NULL; n++; }
    }
    LOG("[audio] reboot: %d outputs closed\n", n);
}

// Buffers are copied into an SDL stream and released once the stream has drained below its target, so the
// stream plays the role of the hardware queue. Without a device, buffers are released in real time.
static void *audout_thread(void *arg) {
    AudioOut *a = arg;
    prof_thread_name("audout");
    uint32_t ch = a->channels ? a->channels : 2;
    int target = 0;
    if (a->stream) {
        SDL_AudioSpec dev;
        int dev_frames = 0;
        if (!SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(a->stream), &dev, &dev_frames) || dev_frames <= 0)
            dev_frames = 1024;
        target = 2 * dev_frames * 2 * (int)ch;  // bytes of s16 at the source rate (close enough at 48 kHz)
    }
    while (!a->quit) {
        pthread_mutex_lock(&a->lock);
        uint64_t size = 0, tag = 0, data = 0;
        if (a->state == 0 && a->queued) { size = a->sizes[0]; tag = a->tags[0]; data = a->datas[0]; }
        pthread_mutex_unlock(&a->lock);
        if (!size) { struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL); continue; }
        uint64_t frames = size / (2 * ch);
        if (a->stream) {
            apply_gain(a->stream);
            if (data) {
                if (ch == 6 && g_settings.audio_output == AUDIO_OUT_HEADPHONES_3D) {
                    const int16_t *src = (const int16_t *)(uintptr_t)data;
                    int16_t buf[6 * 512];
                    uint64_t rem = frames;
                    while (rem > 0) {
                        uint32_t chunk = rem > 512 ? 512 : (uint32_t)rem;
                        for (uint32_t i = 0; i < chunk; i++) {
                            float in[6], lr[2];
                            for (int k = 0; k < 6; k++) in[k] = src[i * 6 + k] * (1.0f / 32768.0f);
                            audio_mix_sample(&a->mix3d, in, 6, AUDIO_OUT_HEADPHONES_3D, lr);
                            buf[i * 6 + 0] = (int16_t)(lr[0] * 32767.0f);
                            buf[i * 6 + 1] = (int16_t)(lr[1] * 32767.0f);
                            buf[i * 6 + 2] = buf[i * 6 + 3] = buf[i * 6 + 4] = buf[i * 6 + 5] = 0;
                        }
                        SDL_PutAudioStreamData(a->stream, buf, (int)(chunk * 6 * sizeof(int16_t)));
                        src += chunk * 6;
                        rem -= chunk;
                    }
                } else {
                    SDL_PutAudioStreamData(a->stream, (const void *)(uintptr_t)data, (int)size);
                }
            }
            while (SDL_GetAudioStreamQueued(a->stream) > target && !a->quit) { struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL); }
        } else {
            uint64_t ns = frames * 1000000000ull / (a->rate ? a->rate : 48000);
            struct timespec ts = {(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)};
            nanosleep(&ts, NULL);
        }
        if (a->wav && data) { fwrite((const void *)(uintptr_t)data, 1, size, a->wav); a->wav_bytes += (uint32_t)size; }
        pthread_mutex_lock(&a->lock);
        if (a->queued && a->tags[0] == tag) {
            if (a->released_n < 64) a->released[a->released_n++] = a->tags[0];
            memmove(a->tags, a->tags + 1, (a->queued - 1) * 8);
            memmove(a->sizes, a->sizes + 1, (a->queued - 1) * 8);
            memmove(a->datas, a->datas + 1, (a->queued - 1) * 8);
            a->queued--;
            a->played += frames;
        }
        pthread_mutex_unlock(&a->lock);
        klock();
        kernel_signal(a->event);
        kunlock();
    }
    return NULL;
}

static void audio_out(Service *s, IpcReq *req, IpcResp *resp) {
    AudioOut *a = s->state;
    if (getenv("SAVAGEWIND_AUDIO_LOG") && req->cmd != 3 && req->cmd != 7) {
        IpcBuf *ob = out_buf(req, 0);
        LOG("[audout] cmd %u out %llx/%llx\n", req->cmd, ob ? (unsigned long long)ob->addr : 0ull,
            ob ? (unsigned long long)ob->size : 0ull);
    }
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = a->state; resp_size(resp, 4); break;   // GetAudioOutState
    case 1: a->state = 0; break;                                      // Start
    case 2: a->state = 1; break;                                      // Stop
    case 3: case 7: {  // AppendAudioOutBuffer(tag) <- AudioOutBuffer {next, samples, capacity, size, offset}
        IpcBuf *b = in_buf(req, 0);
        uint64_t tag = IN(uint64_t, 0);
        uint64_t size = b && b->size >= 0x28 ? ((uint64_t *)(uintptr_t)b->addr)[3] : 0;
        if (getenv("SAVAGEWIND_AUDIO_LOG") && b)
            LOG("[audout] append tag %llx buf %llx size %llx: %llx %llx %llx %llx %llx\n", (unsigned long long)tag,
                (unsigned long long)b->addr, (unsigned long long)b->size, ((unsigned long long *)(uintptr_t)b->addr)[0],
                ((unsigned long long *)(uintptr_t)b->addr)[1], ((unsigned long long *)(uintptr_t)b->addr)[2],
                ((unsigned long long *)(uintptr_t)b->addr)[3], ((unsigned long long *)(uintptr_t)b->addr)[4]);
        pthread_mutex_lock(&a->lock);
        // AudioOutBuffer {next, samples, capacity, size, offset}
        uint64_t data = b && b->size >= 0x28 ? ((uint64_t *)(uintptr_t)b->addr)[1] + ((uint64_t *)(uintptr_t)b->addr)[4] : 0;
        if (a->queued < 64) {
            a->tags[a->queued] = tag;
            a->sizes[a->queued] = size ? size : 4096;
            a->datas[a->queued] = size ? data : 0;
            a->queued++;
        }
        pthread_mutex_unlock(&a->lock);
        break;
    }
    case 4: resp->copy_handles[resp->ncopy++] = a->ev_r; break;  // RegisterBufferEvent
    case 5: case 8: {  // GetReleasedAudioOutBuffers -> tags
        IpcBuf *b = out_buf(req, 0);
        pthread_mutex_lock(&a->lock);
        int n = a->released_n;
        int max = b ? (int)(b->size / 8) : 0;
        if (n > max) n = max;
        if (b && b->size) memset((void *)(uintptr_t)b->addr, 0, b->size);  // SDK reads entry 0 even when n == 0
        for (int i = 0; i < n; i++) ((uint64_t *)(uintptr_t)b->addr)[i] = a->released[i];
        if (getenv("SAVAGEWIND_AUDIO_LOG") && n) LOG("[audout] released %d (first %llx)\n", n, (unsigned long long)a->released[0]);
        memmove(a->released, a->released + n, (a->released_n - n) * 8);
        a->released_n -= n;
        pthread_mutex_unlock(&a->lock);
        OUT(uint32_t, 0) = (uint32_t)n;
        resp_size(resp, 4);
        break;
    }
    case 6: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;
    case 9: OUT(uint32_t, 0) = (uint32_t)a->queued; resp_size(resp, 4); break;
    case 10: OUT(uint64_t, 0) = a->played; resp_size(resp, 8); break;
    case 11: OUT(uint8_t, 0) = 1; resp_size(resp, 1); break;
    case 12: break;
    case 13: OUT(float, 0) = 1.0f; resp_size(resp, 4); break;
    default: LOG("[audout] IAudioOut cmd %u (ok)\n", req->cmd);
    }
}

SERVICE("audout:u", audout_u) {
    (void)s;
    switch (req->cmd) {
    case 0: case 2: {  // ListAudioOuts
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size >= 0x100) strcpy((char *)(uintptr_t)b->addr, "DeviceOut");
        OUT(uint32_t, 0) = 1;
        resp_size(resp, 4);
        break;
    }
    case 1: case 3: {  // OpenAudioOut(rate, channels, aruid, name) -> rate, channels, format, state + IAudioOut
        AudioOut *a = calloc(1, sizeof *a);
        a->rate = IN(uint32_t, 0) ? IN(uint32_t, 0) : 48000;
        a->channels = IN(uint16_t, 4) ? IN(uint16_t, 4) : 2;
        if (a->channels != 1 && a->channels != 2 && a->channels != 6) a->channels = 2;
        a->state = 1;
        pthread_mutex_init(&a->lock, NULL);
        a->ev_r = kernel_create_event(&a->event);
        if (getenv("SAVAGEWIND_AUDOUT_WAV")) a->wav = fopen(getenv("SAVAGEWIND_AUDOUT_WAV"), "wb");
        a->stream = output_start(audio_out_open(&(SDL_AudioSpec){SDL_AUDIO_S16, (int)a->channels, (int)a->rate}));
        pthread_create(&a->thread, NULL, audout_thread, a);
        audio_track(NULL, a);
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size) strncpy((char *)(uintptr_t)b->addr, "DeviceOut", b->size);
        OUT(uint32_t, 0) = a->rate;
        OUT(uint32_t, 4) = a->channels;
        OUT(uint32_t, 8) = 2;  // PCM16
        OUT(uint32_t, 12) = 1; // stopped
        resp_size(resp, 16);
        Service *svc = service_new("IAudioOut", audio_out, a);
        svc->on_close = audout_close;
        ipc_return_object(resp, svc);
        LOG("[audout] opened %u Hz, %u ch\n", a->rate, a->channels);
        break;
    }
    default: LOG("[audout] cmd %u (ok)\n", req->cmd);
    }
}
