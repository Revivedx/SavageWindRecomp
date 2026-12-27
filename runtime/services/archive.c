// Yaz0 and SARC readers: see archive.h.
#include "archive.h"

#include <stdlib.h>
#include <string.h>

uint8_t *yaz0_unpack(const uint8_t *d, size_t n, size_t *out_n) {
    if (n < 16 || memcmp(d, "Yaz0", 4)) return NULL;
    size_t size = (size_t)d[4] << 24 | (size_t)d[5] << 16 | (size_t)d[6] << 8 | d[7], s = 16, w = 0;
    if (size / 100 > n) return NULL;  // (no stream expands that far: a damaged size)
    uint8_t *o = malloc(size ? size : 1);
    if (!o) return NULL;
    while (w < size && s < n) {
        uint8_t code = d[s++];
        for (int b = 0; b < 8 && w < size && s < n; b++) {
            if (code & (0x80 >> b)) { o[w++] = d[s++]; continue; }
            if (s + 1 >= n) break;
            size_t dist = (size_t)((d[s] & 0xF) << 8 | d[s + 1]) + 1, cnt = d[s] >> 4;
            s += 2;
            if (!cnt) cnt = s < n ? (size_t)d[s++] + 0x12 : 0;
            else cnt += 2;
            if (dist > w) { free(o); return NULL; }  // (damaged)
            for (size_t i = 0; i < cnt && w < size; i++, w++) o[w] = o[w - dist];
        }
    }
    if (w < size) { free(o); return NULL; }
    *out_n = size;
    return o;
}

// The longest match behind each byte (hash chains over the format's 4 KB window), then the cheapest way from each byte
// to the end, from the end back: 9 bits a byte as it is, 17 or 25 a match with its flag.
uint8_t *yaz0_pack_smallest(const uint8_t *d, size_t n, const uint8_t head[8], size_t *out_n) {
    enum { WIN = 0x1000, LONGEST = 0x111, HASH = 1 << 16 };
    if (n > 0x7fffffff / 9) return NULL;
    int32_t *first = malloc(sizeof *first * HASH), *prev = malloc(sizeof *prev * (n + 1));
    uint16_t *len = calloc(n + 1, sizeof *len), *dist = calloc(n + 1, sizeof *dist);
    uint32_t *cost = malloc(sizeof *cost * (n + 1));
    uint8_t *o = malloc(16 + n + n / 8 + 4);
    if (!first || !prev || !len || !dist || !cost || !o) { free(o), o = NULL; goto done; }
    memset(first, 0xff, sizeof *first * HASH);
    for (size_t s = 0; s + 2 < n; s++) {
        uint32_t h = (uint32_t)(((uint32_t)d[s] << 16 | (uint32_t)d[s + 1] << 8 | d[s + 2]) * 2654435761u) >> 16;
        size_t lim = n - s < LONGEST ? n - s : LONGEST, best = 2;
        for (int32_t c = first[h]; c >= 0 && s - (size_t)c <= WIN && best < lim; c = prev[c]) {
            size_t l = 0;
            if (d[(size_t)c + best] != d[s + best]) continue;
            while (l < lim && d[(size_t)c + l] == d[s + l]) l++;
            if (l > best) best = l, len[s] = (uint16_t)l, dist[s] = (uint16_t)(s - (size_t)c);
        }
        prev[s] = first[h], first[h] = (int32_t)s;
    }
    cost[n] = 0;
    for (size_t s = n; s-- > 0;) {
        uint32_t least = cost[s + 1] + 9, l = 1;
        for (uint32_t k = 3; k <= len[s]; k++) {
            uint32_t c = cost[s + k] + (k < 0x12 ? 17 : 25);
            if (c < least) least = c, l = k;
        }
        cost[s] = least, len[s] = (uint16_t)l;
    }
    memcpy(o, "Yaz0", 4), memcpy(o + 8, head, 8);
    for (int i = 0; i < 4; i++) o[4 + i] = (uint8_t)(n >> (24 - 8 * i));
    size_t w = 16;
    for (size_t s = 0; s < n;) {
        uint8_t *flag = &o[w++];
        *flag = 0;
        for (int b = 0; b < 8 && s < n; b++) {
            size_t l = len[s], back = (size_t)dist[s] - 1;
            if (l == 1) *flag |= (uint8_t)(0x80 >> b), o[w++] = d[s];
            else if (l < 0x12) o[w++] = (uint8_t)((l - 2) << 4 | back >> 8), o[w++] = (uint8_t)back;
            else o[w++] = (uint8_t)(back >> 8), o[w++] = (uint8_t)back, o[w++] = (uint8_t)(l - 0x12);
            s += l;
        }
    }
    *out_n = w;
done:
    free(first), free(prev), free(len), free(dist), free(cost);
    return o;
}

// SARC (little-endian): the node of `name` (its index; start and end in the data, which begins at *data_off), or -1
int sarc_find(const uint8_t *d, size_t n, const char *name, uint32_t *data_off, uint32_t *start, uint32_t *end) {
    if (n < 0x20 || memcmp(d, "SARC", 4) || d[6] != 0xFF || d[7] != 0xFE || memcmp(d + 0x14, "SFAT", 4)) return -1;
    uint32_t doff, cnt = d[0x1A] | d[0x1B] << 8;
    memcpy(&doff, d + 0xC, 4);
    size_t names = 0x20 + (size_t)cnt * 16 + 8;
    if (names > n || doff > n) return -1;
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t attr, s, e;
        memcpy(&attr, d + 0x20 + i * 16 + 4, 4);
        memcpy(&s, d + 0x20 + i * 16 + 8, 4);
        memcpy(&e, d + 0x20 + i * 16 + 12, 4);
        size_t at = names + (size_t)(attr & 0xFFFFFF) * 4;
        if (!(attr >> 24) || at >= n || strncmp((const char *)d + at, name, n - at)) continue;
        if (s > e || doff + (uint64_t)e > n) return -1;
        *data_off = doff, *start = s, *end = e;
        return (int)i;
    }
    return -1;
}

int sarc_count(const uint8_t *d, size_t n) {
    if (n < 0x20 || memcmp(d, "SARC", 4) || d[6] != 0xFF || d[7] != 0xFE || memcmp(d + 0x14, "SFAT", 4)) return -1;
    int cnt = d[0x1A] | d[0x1B] << 8;
    return 0x20 + (size_t)cnt * 16 + 8 > n ? -1 : cnt;
}

bool sarc_node(const uint8_t *d, size_t n, int i, const char **name, const uint8_t **data, size_t *size) {
    int cnt = sarc_count(d, n);
    uint32_t doff, attr, s, e;
    if (cnt < 0 || i < 0 || i >= cnt) return false;
    memcpy(&doff, d + 0xC, 4);
    memcpy(&attr, d + 0x20 + i * 16 + 4, 4);
    memcpy(&s, d + 0x20 + i * 16 + 8, 4);
    memcpy(&e, d + 0x20 + i * 16 + 12, 4);
    if (s > e || doff > n || doff + (uint64_t)e > n) return false;
    *name = NULL;
    if (attr >> 24) {
        size_t at = 0x20 + (size_t)cnt * 16 + 8 + (size_t)(attr & 0xFFFFFF) * 4;
        if (at >= n || !memchr(d + at, 0, n - at)) return false;
        *name = (const char *)d + at;
        if (**name == '/') (*name)++;
    }
    *data = d + doff + s;
    *size = e - s;
    return true;
}
