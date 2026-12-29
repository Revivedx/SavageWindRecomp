// See copy_update.h.
#include "copy_update.h"

#include "gamefs.h"
#include "platform.h"  // (Windows: POSIX mkdir)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct { char *rel; uint64_t size; int part; bool todo; } Item;
typedef struct { Item *f; size_t n, cap; } Items;
struct CopyUpdate {
    const CopyUpdateJob *job;
    CopyUpdateResult *out;
    Items want, gone;  // (what a fresh copy has; what is in the copy and wouldn't be)
    size_t todo;
    bool begun;
};

static int by_rel(const void *a, const void *b) { return strcmp(((const Item *)a)->rel, ((const Item *)b)->rel); }

typedef struct { Items *to; const char *name; int part; } Adding;
static void add(void *ctx, const char *rel, uint64_t size) {
    Adding *a = ctx;
    if (a->to->n == a->to->cap) a->to->f = realloc(a->to->f, sizeof *a->to->f * (a->to->cap = a->to->cap ? a->to->cap * 2 : 1024));
    size_t n = strlen(a->name) + strlen(rel) + 2;
    char *p = malloc(n);
    snprintf(p, n, "%s/%s", a->name, rel);
    a->to->f[a->to->n++] = (Item){p, size, a->part, false};
}
static Item *find(Items *l, const char *rel) {
    Item key = {.rel = (char *)rel};
    return l->n ? bsearch(&key, l->f, l->n, sizeof *l->f, by_rel) : NULL;
}
static void items_free(Items *l) {
    for (size_t i = 0; i < l->n; i++) free(l->f[i].rel);
    free(l->f);
}

static bool there(const char *p) {
    struct stat st;
    return !stat(p, &st);
}
static void copy_path(const CopyUpdate *u, const char *rel, char *out, size_t n) { snprintf(out, n, "%s/%s", u->job->root, rel); }
static void own_path(const CopyUpdate *u, const Item *f, char *out, size_t n) {
    const CopyPart *p = &u->job->parts[f->part];
    snprintf(out, n, "%s/%s", p->from, f->rel + strlen(p->name) + 1);
}

static bool same_contents(const CopyUpdate *u, const Item *f) {
    enum { N = 1 << 18 };
    char a[2048], b[2048];
    copy_path(u, f->rel, a, sizeof a), own_path(u, f, b, sizeof b);
    FILE *x = fopen(a, "rb"), *y = fopen(b, "rb");
    char *buf = malloc(2 * N);
    bool same = x && y;
    while (same) {
        size_t n = fread(buf, 1, N, x), m = fread(buf + N, 1, N, y);
        same = n == m && !memcmp(buf, buf + N, n) && !ferror(x) && !ferror(y);
        if (n < N) break;
    }
    free(buf);
    if (x) fclose(x);
    if (y) fclose(y);
    return same;
}

static void mark(CopyUpdate *u, Item *f) {
    if (f->todo) return;
    f->todo = true, u->todo++;
}
void copy_update_wrong(CopyUpdate *u, const char *rel, bool or_same) {
    Item *f = find(&u->want, rel);
    if (f && !(or_same && same_contents(u, f))) mark(u, f);
}

// The copy's file goes, only its name: it can be a hard link to the player's own, which stays as it is
static bool drop(const char *p) { return remove(p) == 0 || !there(p); }

// (is it one a program has open?)
static bool drop_failed(CopyUpdate *u, const char *p) {
    gf_held(p, u->out->held, sizeof u->out->held);
    return false;
}

// Something to be changed (and with it always last) is in a part that must stay as it is?
static bool kept(CopyUpdate *u) {
    if (!u->todo && !u->gone.n) return false;
    for (size_t i = 0; i < u->want.n + u->gone.n; i++) {
        const Item *f = i < u->want.n ? &u->want.f[i] : &u->gone.f[i - u->want.n];
        if (!u->job->parts[f->part].keep || !(f->todo || i >= u->want.n || !strcmp(f->rel, u->job->last))) continue;
        fprintf(stderr, "[copy] %s would be changed, behind a link: nothing was\n", f->rel);
        return u->out->kept = true;
    }
    return false;
}

static bool begin(CopyUpdate *u) { return u->begun || (u->begun = u->job->changing(u->job->ctx)); }
static bool copy_item(CopyUpdate *u, Item *f, uint64_t *done, uint64_t total) {
    char to[2048], from[2048];
    copy_path(u, f->rel, to, sizeof to), own_path(u, f, from, sizeof from);
    for (char *s = to + strlen(u->job->root) + 1; (s = strchr(s, '/')); s++) {  // (its folders)
        *s = 0;
        mkdir(to, 0755);
        *s = '/';
    }
    if (!romfs_copy_file(from, to, f->size, done, total, u->job->progress)) {  // (a new file put in place of the old one)
        snprintf(u->out->held, sizeof u->out->held, "%s", romfs_copy_held());
        fprintf(stderr, "[copy] %s can't be copied\n", f->rel);
        return false;
    }
    f->todo = false, u->todo--;
    u->out->copied++, u->out->bytes += f->size;
    return true;
}

// Everything marked, and what is to go. last is away meanwhile, so that a copy stopped half-way isn't taken for whole
static bool change(CopyUpdate *u) {
    if (!u->todo && !u->gone.n) return true;
    char p[2048];
    if (kept(u)) return false;
    // Before the first change: every file to be replaced or deleted can be, or nothing is changed (Windows: a program has one open)
    for (size_t i = 0; i < u->want.n + u->gone.n; i++) {
        const Item *f = i < u->want.n ? &u->want.f[i] : &u->gone.f[i - u->want.n];
        copy_path(u, f->rel, p, sizeof p);
        if ((f->todo || i >= u->want.n || !strcmp(f->rel, u->job->last)) && gf_held(p, u->out->held, sizeof u->out->held)) return false;
    }
    if (!begin(u)) return false;
    copy_path(u, u->job->last, p, sizeof p);
    if (!drop(p)) return drop_failed(u, p);
    Item *last = find(&u->want, u->job->last);
    if (!last) return false;
    mark(u, last);
    for (size_t i = 0; i < u->gone.n; i++) {
        copy_path(u, u->gone.f[i].rel, p, sizeof p);
        if (!drop(p)) { fprintf(stderr, "[copy] %s can't be deleted\n", u->gone.f[i].rel); return drop_failed(u, p); }
        u->out->deleted++;
        for (char *s; (s = strrchr(p, '/')) && (size_t)(s - p) > strlen(u->job->root);) {  // (the folders left empty)
            *s = 0;
            if (rmdir(p) != 0) break;
        }
    }
    items_free(&u->gone);
    u->gone = (Items){0};
    uint64_t total = 0, done = 0;
    for (size_t i = 0; i < u->want.n; i++) total += u->want.f[i].todo ? u->want.f[i].size : 0;
    for (size_t i = 0; i < u->want.n; i++)
        if (u->want.f[i].todo && &u->want.f[i] != last && !copy_item(u, &u->want.f[i], &done, total)) return false;
    return copy_item(u, last, &done, total);
}

static bool run(CopyUpdate *u) {
    const CopyUpdateJob *job = u->job;
    Items have = {0};
    bool ok = true, links = false;
    for (int i = 0; ok && i < job->nparts; i++) {
        const CopyPart *p = &job->parts[i];
        char at[2048];
        copy_path(u, p->name, at, sizeof at);
        Adding want = {&u->want, p->name, i}, got = {&have, p->name, i};
        if (p->from) ok = romfs_list(p->from, p->skip, p->skip_ctx, add, &want, NULL);
        if (ok && there(at)) ok = romfs_list(at, NULL, NULL, add, &got, p->keep ? NULL : &links);  // (keep: nothing is written there)
    }
    if (!ok || links) fprintf(stderr, "[copy] %s\n", links ? "there is a link in the copy: not updated in place" : "a folder can't be read");
    ok &= !links;
    if (u->want.n) qsort(u->want.f, u->want.n, sizeof *u->want.f, by_rel);
    if (have.n) qsort(have.f, have.n, sizeof *have.f, by_rel);
    u->out->files = (unsigned)u->want.n;
    // By names and sizes: nothing is read yet
    for (size_t i = 0; ok && i < u->want.n; i++) {
        Item *f = find(&have, u->want.f[i].rel);
        if (!f || f->size != u->want.f[i].size) mark(u, &u->want.f[i]);
    }
    for (size_t i = 0; ok && i < have.n; i++)
        if (!find(&u->want, have.f[i].rel)) {
            const char *rel = have.f[i].rel + strlen(job->parts[have.f[i].part].name) + 1;
            add(&(Adding){&u->gone, job->parts[have.f[i].part].name, have.f[i].part}, rel, have.f[i].size);
        }
    items_free(&have);
    if (!ok || !change(u)) return false;
    // Then by contents: every file, the new ones too
    for (size_t i = 0; i < u->want.n; i++)
        if (!job->known(job->ctx, u->want.f[i].rel) && !same_contents(u, &u->want.f[i])) mark(u, &u->want.f[i]);
    u->out->checked = job->check(job->ctx, u) && !u->todo;
    return !kept(u) && (u->out->checked || begin(u)) && change(u);
}

bool copy_update(const CopyUpdateJob *job, CopyUpdateResult *out) {
    *out = (CopyUpdateResult){0};
    CopyUpdate u = {.job = job, .out = out};
    bool ok = run(&u);
    items_free(&u.want), items_free(&u.gone);
    return ok;
}
