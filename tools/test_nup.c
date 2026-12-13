// The NUP reader (runtime/nup.c). Without arguments: containers made here, good and broken, with no game files in them
// (the reader's own checks, not the game's table). With some: what a real one has, and its files written to a folder:
// test_nup <file.nup>... [--to <folder>]
#include "../runtime/nup.c"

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

static void show(uint64_t done, uint64_t total) {
    static _Atomic int last = -1;
    int pc = (int)(done * 100 / (total ? total : 1));
    if (pc / 10 != atomic_exchange(&last, pc / 10)) fprintf(stderr, "%d%%\n", pc);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        synthetic();
        printf(fails ? "NUP reader: %d failed\n" : "NUP reader: ok\n", fails);
        return fails != 0;
    }
    const char *paths[MAX_FILES], *to = NULL;
    int np = 0;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--to") && i + 1 < argc) to = argv[++i];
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
        r = nup_extract(n, to, show, found, sizeof found);
        printf("extracted: %d %s\n", r, found);
    }
    nup_close(n);
    return r != NUP_OK;
}
