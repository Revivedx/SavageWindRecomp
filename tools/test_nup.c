// The NUP reader (runtime/nup.c). Without arguments: containers made here, good and broken, with no game files in them
// (the reader's own checks, not the game's table). With some: what a real one has, and its files written to a folder:
// test_nup <file.nup>... [--to <folder>] [--read <folder> [every]]: --read compares each file (one in every, by default all),
// read in place, whole and in pieces, with the same one extracted there
#include "../runtime/nup.c"
#ifdef _WIN32
#include <windows.h>
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

// ---- a container written by hand
typedef struct { uint8_t b[16384]; size_t n; } Buf;
static void w(Buf *b, uint64_t v, int bytes) { for (int i = 0; i < bytes; i++) b->b[b->n++] = i < 8 ? (uint8_t)(v >> 8 * i) : 0; }
static void set(uint8_t *p, uint64_t v, int bytes) { for (int i = 0; i < bytes; i++) p[i] = (uint8_t)(v >> 8 * i); }

typedef struct { const char *name; int first, n; } D;        // children: indexes into kids
typedef struct { const char *name; const void *data; size_t stored, size; int codec; } F;
typedef struct { int root, exefs, romfs, kind; } P;

static uint8_t file_bytes[65536];
static size_t file_size;
static uint8_t *toc_bytes;
static size_t toc_size, dirs_at, files_at, kids_at;

static void seal(void) {  // (the index's hash, after a test changed it)
    UcSha256 s;
    uc_sha256_init(&s), uc_sha256_update(&s, toc_bytes, toc_size), uc_sha256_final(&s, file_bytes + 0x18);
}

static void make(const P *p, int np, const D *d, int nd, const F *f, int nf, const uint32_t *kids, int nk) {
    Buf t = {0}, names = {0};
    uint64_t blob = 8192, at = blob;
    w(&t, 0x01434F54, 4), w(&t, (uint64_t)np, 4), w(&t, (uint64_t)nd, 8), w(&t, (uint64_t)nf, 8);
    dirs_at = TOC_HEAD + (size_t)np * PACKAGE, files_at = dirs_at + (size_t)nd * DIRECTORY, kids_at = files_at + (size_t)nf * FILE_RECORD;
    uint64_t pool = kids_at + (uint64_t)nk * 4, pool_n = 0;
    for (int i = 0; i < nd; i++) pool_n += strlen(d[i].name);
    for (int i = 0; i < nf; i++) pool_n += strlen(f[i].name);
    w(&t, pool, 8), w(&t, pool_n, 8), w(&t, 0, 8);
    for (int i = 0; i < np; i++) {
        size_t s = t.n;
        w(&t, 0x1234, 8), w(&t, (uint32_t)p[i].root, 4), w(&t, (uint32_t)p[i].exefs, 4), w(&t, (uint32_t)p[i].romfs, 4), w(&t, 0, 4);
        w(&t, (uint64_t)p[i].kind, 1);
        while (t.n < s + PACKAGE) w(&t, 0, 1);
    }
#define NAME(s) (memcpy(names.b + names.n, s, strlen(s)), names.n += strlen(s))
    for (int i = 0; i < nd; i++) w(&t, names.n, 4), w(&t, strlen(d[i].name), 4), w(&t, (uint32_t)d[i].first, 4), w(&t, (uint32_t)d[i].n, 4), w(&t, 0, 8), NAME(d[i].name);
    memset(file_bytes, 0, sizeof file_bytes);
    for (int i = 0; i < nf; i++) {
        size_t s = t.n;
        w(&t, names.n, 4), w(&t, strlen(f[i].name), 4), w(&t, f[i].size, 8), w(&t, f[i].stored ? at : 0, 8), w(&t, f[i].stored, 8);
        w(&t, 0, 32), w(&t, (uint64_t)f[i].codec, 1), NAME(f[i].name);
        while (t.n < s + FILE_RECORD) w(&t, 0, 1);
        memcpy(file_bytes + at, f[i].data, f[i].stored);
        at = (at + f[i].stored + 15) & ~15ull;
    }
    for (int i = 0; i < nk; i++) w(&t, kids[i], 4);
    memcpy(t.b + t.n, names.b, names.n), t.n += names.n;
    toc_size = t.n, toc_bytes = file_bytes + SUPERBLOCK, file_size = at;
    memcpy(toc_bytes, t.b, t.n);
    memcpy(file_bytes, "NUP\x01", 4);
    set(file_bytes + 4, SUPERBLOCK, 2), set(file_bytes + 6, 1, 2), set(file_bytes + 8, SUPERBLOCK, 8), set(file_bytes + 0x10, toc_size, 8);
    set(file_bytes + 0x38, blob, 8), set(file_bytes + 0x40, file_size, 8), set(file_bytes + 0x48, (uint64_t)np, 4);
    seal();
}

static const char *const NUP_FILE = "test_nup.nup";
static NupResult open_it(Nup **n) {
    FILE *f = fopen(NUP_FILE, "wb");
    if (!f || fwrite(file_bytes, 1, file_size, f) != file_size) exit(2);
    fclose(f);
    char found[300];
    NupResult r;
    *n = nup_open(&NUP_FILE, 1, &r, found, sizeof found);
    CHECK(!*n == (r != NUP_OK), "no reader with result %d", r);
    return r;
}
static NupResult opened(void) {
    Nup *n;
    NupResult r = open_it(&n);
    nup_close(n);
    return r;
}
static NupResult planned(char *found, size_t cap, NupContents *c) {
    Nup *n;
    NupResult r = open_it(&n);
    if (r == NUP_OK) r = nup_plan(n, c, found, cap);
    nup_close(n);
    return r;
}

static bool count_visit(void *ctx, const char *path, uint32_t file) {
    (void)path, (void)file;
    ++*(int *)ctx;
    return true;
}
static bool walks(int *files) {  // (the first package's tree)
    Nup *n;
    *files = 0;
    if (open_it(&n) != NUP_OK) return false;
    bool ok = walk(&n->c[0], 0, count_visit, files);
    nup_close(n);
    return ok;
}

// A zstd frame of one run of a byte, with no content size in it, as streaming writers make them (nup's #23)
static size_t frame_rle(uint8_t *out, uint8_t byte, unsigned n, bool last) {
    static const uint8_t head[] = {0x28, 0xB5, 0x2F, 0xFD, 0x00, 0x58};
    memcpy(out, head, 6);
    unsigned h = (last ? 1 : 0) | 1 << 1 | n << 3;
    out[6] = (uint8_t)h, out[7] = (uint8_t)(h >> 8), out[8] = (uint8_t)(h >> 16), out[9] = byte;
    return 10;
}

static void synthetic(void) {
    char found[300];
    NupContents c;
    int count;
    uint8_t z[16];
    size_t zn = frame_rle(z, 'a', 5000, true);
    // 0: <root> {exefs, romfs}, exefs {main}, romfs {System {Version.txt}, big}
    D d[] = {{"root", 0, 2}, {"exefs", 2, 1}, {"romfs", 3, 2}, {"System", 5, 1}};
    uint8_t mod[0x80] = "NSO0";
    F f[] = {{"main", mod, sizeof mod, sizeof mod, 0}, {"big", z, zn, 5000, 1}, {"Version.txt", "1.9.0\r\n", 7, 7, 0}};
    uint32_t k[] = {1, 2, 4, 3, 5, 6};
    P p[] = {{0, 1, 2, 0}};
#define GOOD() make(p, 1, d, 4, f, 3, k, 6)
    GOOD();
    CHECK(opened() == NUP_OK, "a good one");
    CHECK(walks(&count) && count == 3, "its files: %d", count);
    CHECK(planned(found, sizeof found, &c) == NUP_OTHER_VERSION && !strcmp(found, "0000000000000000"), "another main: %s", found);

    // contents, raw and compressed
    Nup *n;
    GOOD();
    CHECK(open_it(&n) == NUP_OK, "open");
    char text[64], buf[65];
    size_t got;
    CHECK(version_text(&n->c[0], 2, text) && !strcmp(text, "1.9.0"), "version text: %s", text);
    CHECK(peek(&n->c[0], 1, buf, 64, &got) && got == 64 && buf[0] == 'a' && buf[63] == 'a', "compressed file");
    nup_close(n);
    f[1].size = 4999, GOOD(), open_it(&n);
    CHECK(!peek(&n->c[0], 1, buf, 64, &got), "more bytes than the index says");
    nup_close(n), f[1].size = 5001, GOOD(), open_it(&n);
    CHECK(!peek(&n->c[0], 1, buf, 64, &got), "fewer bytes than the index says");
    nup_close(n), f[1].size = 5000, zn = frame_rle(z, 'a', 5000, false), GOOD(), open_it(&n);
    CHECK(!peek(&n->c[0], 1, buf, 64, &got), "a frame without its end");
    nup_close(n), zn = frame_rle(z, 'a', 5000, true), z[0] = 0, GOOD(), open_it(&n);
    CHECK(!peek(&n->c[0], 1, buf, 64, &got), "not a frame");
    nup_close(n), z[0] = 0x28;
    f[1].codec = 3, GOOD(), open_it(&n);
    Extent e;
    CHECK(extent(&n->c[0], 1, &e) == NUP_VERSION, "a compression of a later version");
    nup_close(n), f[1].codec = 1;
    GOOD(), set(toc_bytes + files_at + FILE_RECORD + 0x10, file_size - 4, 8), seal(), open_it(&n);
    CHECK(extent(&n->c[0], 1, &e) == NUP_MALFORMED, "contents past the end of the file");
    nup_close(n), GOOD(), set(toc_bytes + files_at + FILE_RECORD + 0x10, ~0ull - 4, 8), seal(), open_it(&n);
    CHECK(extent(&n->c[0], 1, &e) == NUP_MALFORMED, "an offset that wraps");
    nup_close(n), GOOD(), set(toc_bytes + files_at + FILE_RECORD + 0x10, 0x80, 8), seal(), open_it(&n);
    CHECK(extent(&n->c[0], 1, &e) == NUP_MALFORMED, "contents inside the index");
    nup_close(n);

    // names that aren't names
    static const char *const bad[] = {"..", ".", "a/b", "a\\b", "C:", "x.", "x ", "a\nb", "", "a*", "\x7f"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        f[1].name = bad[i], GOOD();
        CHECK(!walks(&count), "file name \"%s\" taken", bad[i]);
        f[1].name = "big", d[3].name = bad[i], GOOD();
        CHECK(!walks(&count), "folder name \"%s\" taken", bad[i]);
        d[3].name = "System";
    }
    GOOD(), set(toc_bytes + files_at, 0xFFFFFFF0u, 4), seal();
    CHECK(!walks(&count), "a name outside the names");

    // trees that aren't trees
    k[5] = 0, GOOD(), k[5] = 6;
    CHECK(!walks(&count), "a folder inside itself");
    k[3] = 1, GOOD(), k[3] = 3;
    CHECK(!walks(&count), "a folder in two places");
    k[5] = 99, GOOD(), k[5] = 6;
    CHECK(!walks(&count), "a child that isn't there");
    d[3].n = 1000, GOOD(), d[3].n = 1;
    CHECK(!walks(&count), "more children than there are");
    d[3].first = 0, d[3].n = 6, GOOD(), d[3].first = 5, d[3].n = 1;
    CHECK(!walks(&count), "children of two folders at once");

    // headers
#define BAD(want, what, ...) do { GOOD(); __VA_ARGS__; NupResult got_ = opened(); CHECK(got_ == want, "%s: %d", what, got_); } while (0)
    BAD(NUP_NOT_NUP, "another file", memcpy(file_bytes, "PFS0", 4));
    BAD(NUP_VERSION, "version 2", file_bytes[3] = 2);
    BAD(NUP_VERSION, "the version 2 draft", memcpy(file_bytes, "HFS0", 4));
    BAD(NUP_VERSION, "unknown flags", file_bytes[0x4C] = 1);
    BAD(NUP_VERSION, "unknown kind", toc_bytes[TOC_HEAD + 0x18] = 9, seal());
    BAD(NUP_UNREADABLE, "cut short", file_size -= 16);
    BAD(NUP_UNREADABLE, "only a header", file_size = 0x20);
    BAD(NUP_NOT_NUP, "empty", file_size = 0);
    BAD(NUP_UNREADABLE, "damaged index", toc_bytes[dirs_at] ^= 1);
    BAD(NUP_MALFORMED, "no packages", set(file_bytes + 0x48, 0, 4));
    BAD(NUP_MALFORMED, "index size past the end", set(file_bytes + 0x10, 1ull << 40, 8));
    BAD(NUP_MALFORMED, "index size that wraps", set(file_bytes + 0x10, ~0ull, 8));
    BAD(NUP_MALFORMED, "contents before the index ends", set(file_bytes + 0x38, 0x90, 8));
    BAD(NUP_MALFORMED, "folder count", set(toc_bytes + 8, ~0ull / 8, 8), seal());
    BAD(NUP_MALFORMED, "file count", set(toc_bytes + 0x10, 1ull << 33, 8), seal());
    BAD(NUP_MALFORMED, "names past the end", set(toc_bytes + 0x20, 1ull << 60, 8), seal());
    BAD(NUP_MALFORMED, "names inside the files", set(toc_bytes + 0x18, files_at, 8), seal());
    BAD(NUP_MALFORMED, "package count", set(toc_bytes + 4, 7, 4), seal());
    BAD(NUP_MALFORMED, "package's folder", set(toc_bytes + TOC_HEAD + 12, 77, 4), seal());

    // what the game's needs: the supported main module, then every file of its table
    static const uint8_t id[8] = {0xcd, 0x57, 0xb2, 0x3f, 0xa4, 0xbb, 0xad, 0x65};
    memcpy(mod + 0x40, id, 8), GOOD();
    NupResult r = planned(found, sizeof found, &c);
    CHECK(r == NUP_DAMAGED && !strcmp(found, "exefs/main"), "a main of another size: %d %s", r, found);
    // main.npdm (#1847): one of another size is taken, within reason; the ExeFS's other files aren't
    static const struct { const char *name; int section; uint64_t size; NupResult want; } layers[] = {
        {"main.npdm", 0, 5000, NUP_OK}, {"main.npdm", 0, GFC_NPDM_MAX, NUP_OK}, {"main.npdm", 0, GFC_NPDM_MAX + 1, NUP_DAMAGED},
        {"rtld", 0, 5000, NUP_OK}, {"rtld", 0, GFC_RTLD_MAX + 1, NUP_DAMAGED}, {"sdk", 0, 5000, NUP_DAMAGED},
        {"Event/EventInfo.product.sbyml", 1, 5000, NUP_EXTRA}, {"Pack/AocMainField.pack", 1, 5000, NUP_EXTRA},
        {"main.npdm", 1, 5000, NUP_OK}, {"rtld", 1, 5000, NUP_OK}, {"Event/EventInfo.sbyml", 1, 5000, NUP_OK},  // (left out: gfc_unused)
    };
    for (size_t i = 0; i < sizeof layers / sizeof *layers; i++) {
        f[1].size = layers[i].size, GOOD(), open_it(&n);
        uint8_t have[41062] = {0};
        Layer l = {n, &n->c[0], "1.9.0", layers[i].section ? "romfs" : "exefs", layers[i].section, have, layers[i].section == 1, NUP_OK, found, sizeof found};
        bool on = layer_file(&l, layers[i].name, 1);
        CHECK(l.r == layers[i].want && on == (l.r == NUP_OK), "%s of %llu bytes: %d", layers[i].name, (unsigned long long)layers[i].size, l.r);
        if (layers[i].section) CHECK(!n->nitem, "%s taken from romfs/", layers[i].name);
        else CHECK(!on || (n->nitem == 1 && n->item[0].size == layers[i].size), "its own size kept");
        nup_close(n);
    }
    f[1].size = 5000;
    f[2].data = "1.8.2\r\n", GOOD(), r = planned(found, sizeof found, &c);
    CHECK(r == NUP_OTHER_VERSION && !strcmp(found, "romfs 1.8.2"), "another version's romfs: %d %s", r, found);
    f[2].data = "1.9.0\r\n", f[2].name = "AocVersion.txt", GOOD(), r = planned(found, sizeof found, &c);
    CHECK(r == NUP_DLC_MERGED, "the DLC in the game's romfs: %d", r);
    p[0].exefs = -1, f[2].data = "3.0\r\n", f[2].size = f[2].stored = 5, GOOD(), r = planned(found, sizeof found, &c);
    CHECK(r == NUP_ONE_DLC, "one DLC alone: %d", r);
    f[2].name = "hello.txt", GOOD(), r = planned(found, sizeof found, &c);
    CHECK(r == NUP_NO_GAME, "no game: %d", r);

    // anything else changed in the index: an answer, never a crash (run it with NUP_TEST_FLAGS=-fsanitize=address)
    uint32_t seed = 1;
    for (int i = 0; i < 3000; i++) {
        GOOD();
        for (int m = 0; m < 1 + i % 4; m++) {
            seed = seed * 1664525 + 1013904223;
            size_t at = (seed >> 8) % toc_size;
            toc_bytes[at] = i & 1 ? (uint8_t)(toc_bytes[at] ^ 1u << (seed & 7)) : i & 2 ? 0xFF : (uint8_t)(seed >> 24);
        }
        seal();
        planned(found, sizeof found, &c), walks(&count);
    }
    remove(NUP_FILE);

    const char *none = "there-is-no-such.nup";
    n = nup_open(&none, 1, &r, found, sizeof found);
    CHECK(!n && r == NUP_UNREADABLE, "a file that isn't there");
}

// ---- reading in place: a file of many blocks, each of its own byte, in every order and from several threads
enum { BLOCK = 128 << 10, BLOCKS = 90, LAST = 777 };
static uint8_t block_byte(uint64_t at) { return (uint8_t)(at / BLOCK * 7 + 3); }
static size_t frame_blocks(uint8_t *out, int blocks, bool end) {
    memcpy(out, "\x28\xB5\x2F\xFD\x00\x58", 6);
    size_t n = 6;
    for (int i = 0; i <= blocks; i++) {
        unsigned h = (end && i == blocks) | 1 << 1 | (i == blocks ? LAST : BLOCK) << 3;
        out[n++] = (uint8_t)h, out[n++] = (uint8_t)(h >> 8), out[n++] = (uint8_t)(h >> 16), out[n++] = block_byte((uint64_t)i * BLOCK);
    }
    return n;
}
static bool piece_ok(Nup *n, int i, uint8_t *buf, uint64_t len, uint64_t off) {
    memset(buf, 0, (size_t)len + 1);
    buf[len] = 0xA5;
    if (!nup_read(n, i, buf, len, off) || buf[len] != 0xA5) return false;
    for (uint64_t k = 0; k < len; k++) if (buf[k] != (i ? "raw file"[off + k] : block_byte(off + k))) return false;
    return true;
}
static atomic_int bad_pieces;
static void *pieces(void *arg) {
    Nup *n = arg;
    static atomic_uint seeds;
    uint32_t seed = atomic_fetch_add(&seeds, 77) + 1;
    uint64_t size = nup_file_size(n, 0);
    uint8_t *buf = malloc((size_t)size + 1);
    for (int i = 0; i < 60; i++) {
        seed = seed * 1664525 + 1013904223;
        uint64_t off = (uint64_t)(seed >> 4) * 31 % size, len = (seed >> 9) % (i % 3 ? 400000 : 5000000);
        if (len > size - off) len = size - off;
        if (!piece_ok(n, 0, buf, len, off)) atomic_fetch_add(&bad_pieces, 1);
    }
    free(buf);
    return NULL;
}
static Nup *in_place(int blocks, uint64_t size, bool end) {  // (picked by hand: nup_plan takes only the game's files)
    static uint8_t z[BLOCKS * 4 + 16];
    size_t zn = frame_blocks(z, blocks, end);
    D d[] = {{"root", 0, 2}};
    F f[] = {{"big", z, zn, size, 1}, {"raw", "raw file", 8, 8, 0}};
    uint32_t k[] = {1, 2};
    P p[] = {{0, -1, -1, 0}};
    make(p, 1, d, 1, f, 2, k, 2);
    Nup *n;
    CHECK(open_it(&n) == NUP_OK, "open");
    add_item(n, &n->c[0], 0, "romfs", "big", size), add_item(n, &n->c[0], 1, "romfs", "raw", 8);
    return n;
}
static void reading(void) {
    const uint64_t size = (uint64_t)BLOCKS * BLOCK + LAST;
    uint8_t *buf = malloc((size_t)size + 1);
    Nup *n = in_place(BLOCKS, size, true);
    CHECK(piece_ok(n, 1, buf, 8, 0) && piece_ok(n, 1, buf, 3, 5) && !nup_read(n, 1, buf, 4, 5), "a file that isn't compressed");
    CHECK(piece_ok(n, 0, buf, size, 0), "whole");
    uint64_t at = 0;
    while (at < size && piece_ok(n, 0, buf, size - at < 524288 ? size - at : 524288, at)) at += 524288;
    CHECK(at >= size, "in pieces: stopped at %llu", (unsigned long long)at);
    for (int i = 0; i < 6; i++) CHECK(piece_ok(n, 0, buf, 393216, i & 1 ? 6542344 + i * 393216 : 0), "two places in turns, %d", i);
    CHECK(piece_ok(n, 0, buf, 1, size - 1) && piece_ok(n, 0, buf, 0, size) && !nup_read(n, 0, buf, 2, size - 1), "its end");
    CHECK(!nup_read(n, 0, buf, 1, ~0ull) && !nup_read(n, 2, buf, 1, 0) && !nup_read(n, -1, buf, 1, 0), "outside of it");
    pthread_t th[6];
    for (int t = 0; t < 6; t++) pthread_create(&th[t], NULL, pieces, n);
    for (int t = 0; t < 6; t++) pthread_join(th[t], NULL);
    CHECK(!bad_pieces, "from several threads: %d wrong", (int)bad_pieces);
    NupStats st;
    nup_stats(&st);
    CHECK(st.held <= HELD_MAX && st.held > 0, "memory held: %llu", (unsigned long long)st.held);
    nup_close(n);
    nup_stats(&st);
    CHECK(!st.held, "memory left behind: %llu", (unsigned long long)st.held);
    static const struct { int blocks; int64_t more; bool end; const char *what; } wrong[] = {
        {BLOCKS, 1, true, "shorter than the index says"}, {BLOCKS, -1, true, "longer than the index says"}, {BLOCKS, 0, false, "without its end"},
        {8, 1, true, "a small one shorter"}, {8, -1, true, "a small one longer"}, {8, 0, false, "a small one without its end"}};
    for (size_t i = 0; i < sizeof wrong / sizeof *wrong; i++) {
        uint64_t s = (uint64_t)((int64_t)wrong[i].blocks * BLOCK + LAST + wrong[i].more);
        n = in_place(wrong[i].blocks, s, wrong[i].end);
        CHECK(!nup_read(n, 0, buf, s, 0), "whole, %s", wrong[i].what);
        CHECK(!nup_read(n, 0, buf, 100, s - 100), "its end, %s", wrong[i].what);
        if (wrong[i].blocks == BLOCKS) CHECK(piece_ok(n, 0, buf, 100, 5), "its start, %s", wrong[i].what);  // (a small one is decoded whole)
        nup_close(n);
    }
    free(buf);
    remove(NUP_FILE);
}

// Extracting over a file that is there: it can be the player's own under another name, so it is replaced and never written
static bool says(const char *path, const char *text) {
    char b[64] = "";
    FILE *f = fopen(path, "rb");
    if (f) b[fread(b, 1, sizeof b - 1, f)] = 0, fclose(f);
    return f && !strcmp(b, text);
}
static void over_a_file(void) {
#define TO_DIR "test_nup_out"
    static const char *const own = TO_DIR "/own", *const to = TO_DIR "/romfs/raw";
    char found[300] = "", part[300];
    remove(to), remove(own), remove(TO_DIR "/romfs/big");
    mkdir(TO_DIR, 0755), mkdir(TO_DIR "/romfs", 0755);
    FILE *f = fopen(own, "wb");
    fputs("the player's", f), fclose(f);
#ifdef _WIN32
    CHECK(CreateHardLinkA(to, own, NULL), "a hard link");
#else
    CHECK(!link(own, to), "a hard link");
#endif
    Nup *n = in_place(8, (uint64_t)8 * BLOCK + LAST, true);
#ifdef _WIN32
    FILE *held = fopen(to, "rb");
    NupResult h = nup_extract(n, TO_DIR, NULL, NULL, NULL, found, sizeof found);
    CHECK(h == NUP_HELD && !strcmp(found, "romfs/raw") && says(own, "the player's"), "over a file in use: %d %s", h, found);
    fclose(held);
    CHECK(says(to, "the player's"), "the file in use was changed");
#endif
    NupResult r = nup_extract(n, TO_DIR, NULL, NULL, NULL, found, sizeof found);
    CHECK(r == NUP_OK && says(to, "raw file") && says(own, "the player's"), "over a hard link: %d %s", r, found);
    nup_close(n);
    // a damaged one: the file there stays
    n = in_place(8, (uint64_t)8 * BLOCK + LAST, false);
    f = fopen(TO_DIR "/romfs/big", "wb"), fputs("older", f), fclose(f);
    r = nup_extract(n, TO_DIR, NULL, NULL, NULL, found, sizeof found);
    CHECK(r != NUP_OK && says(TO_DIR "/romfs/big", "older"), "a damaged one over a file: %d", r);
    nup_close(n);
    for (int i = 0; i < MAX_THREADS; i++) {
        gf_part(part, sizeof part, to, i);
        CHECK(remove(part), "a temporary file left, %d", i);
    }
    remove(to), remove(own), remove(TO_DIR "/romfs/big"), rmdir(TO_DIR "/romfs"), rmdir(TO_DIR), remove(NUP_FILE);
}

// ---- a real one against the files extracted from it
typedef struct { Nup *n; const char *dir; int every; atomic_int next, files, bad; _Atomic uint64_t bytes; } Real;
static void *real_thread(void *arg) {
    Real *j = arg;
    for (int i; (i = atomic_fetch_add(&j->next, j->every)) < nup_files(j->n);) {
        char p[1200];
        snprintf(p, sizeof p, "%s/%s", j->dir, nup_file_path(j->n, i));
        uint64_t size = nup_file_size(j->n, i);
        uint8_t *a = malloc((size_t)size + 1), *b = malloc((size_t)size + 1);
        FILE *f = fopen(p, "rb");
        bool ok = f && fread(a, 1, (size_t)size + 1, f) == size && nup_read(j->n, i, b, size, 0) && !memcmp(a, b, (size_t)size);
        const uint64_t piece = 1 + (i % 3 ? 524287 : 99999);
        for (uint64_t at = 0; ok && at < size; at += piece) {
            uint64_t k = size - at < piece ? size - at : piece;
            ok = nup_read(j->n, i, b, k, at) && !memcmp(a + at, b, (size_t)k);
        }
        for (uint32_t q = 1; ok && q < 5 && size; q++) {
            uint64_t at = (uint64_t)q * 2654435761u % size, k = size - at < 70000 ? size - at : 70000;
            ok = nup_read(j->n, i, b, k, at) && !memcmp(a + at, b, (size_t)k);
        }
        if (!ok) atomic_fetch_add(&j->bad, 1), printf("different: %s\n", p);
        atomic_fetch_add(&j->files, 1), atomic_fetch_add(&j->bytes, size);
        if (f) fclose(f);
        free(a), free(b);
    }
    return NULL;
}
static bool real(Nup *n, const char *dir, int every) {
    Real j = {.n = n, .dir = dir, .every = every > 0 ? every : 1};
    pthread_t th[6];
    for (int t = 0; t < 6; t++) pthread_create(&th[t], NULL, real_thread, &j);
    for (int t = 0; t < 6; t++) pthread_join(th[t], NULL);
    NupStats s;
    nup_stats(&s);
    printf("read in place: %d files, %llu MB, %d different; decoded %llu MB at %.0f MB/s a thread, at most %.1f MB held\n", (int)j.files,
           (unsigned long long)(j.bytes >> 20), (int)j.bad, (unsigned long long)(s.decoded >> 20), s.decoded / 1048576.0 / (s.ns / 1e9), s.held_max / 1048576.0);
    return !j.bad;
}

static void show(uint64_t done, uint64_t total) {
    static _Atomic int last = -1;
    int pc = (int)(done * 100 / (total ? total : 1));
    if (pc / 10 != atomic_exchange(&last, pc / 10)) fprintf(stderr, "%d%%\n", pc);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        synthetic();
        reading();
        over_a_file();
        printf(fails ? "NUP reader: %d failed\n" : "NUP reader: ok\n", fails);
        return fails != 0;
    }
    const char *paths[MAX_FILES], *to = NULL, *read_dir = NULL;
    int np = 0, every = 1;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--to") && i + 1 < argc) to = argv[++i];
        else if (!strcmp(argv[i], "--read") && i + 1 < argc) {
            read_dir = argv[++i];
            if (i + 1 < argc && isdigit((unsigned char)*argv[i + 1])) every = atoi(argv[++i]);
        }
        else if (np < MAX_FILES) paths[np++] = argv[i];
    char found[1200];
    NupResult r;
    NupContents c = {0};
    Nup *n = nup_open(paths, np, &r, found, sizeof found);
    if (n) r = nup_plan(n, &c, found, sizeof found);
    printf("result %d %s: game %d dlc %d version %s, %u files, %llu bytes\n", r, found, c.game, c.dlc, c.version ? c.version : "-",
           c.files, (unsigned long long)c.bytes);
    if (r == NUP_OK && to) {
        mkdir(to, 0755);
        r = nup_extract(n, to, NULL, &(NupRun){.progress = show}, NULL, found, sizeof found);
        printf("extracted: %d %s\n", r, found);
    }
    if (r == NUP_OK && read_dir && !real(n, read_dir, every)) r = NUP_DAMAGED;
    nup_close(n);
    return r != NUP_OK;
}
