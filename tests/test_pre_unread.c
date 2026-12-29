// runtime/nvn/vulkan/pre_unread.h: starts one after another with a precompiled file the driver can't read, the numbers
// as they were with NVIDIA 621.47: it is made again once, never with another savagewind.exe open, and never a third time.
#include <stdio.h>
#include "nvn/vulkan/pre_unread.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

typedef struct { bool readable, remade_readable; PreNote note; int made; } Pc;

// One start, as device.c does it
static void start(Pc *p, bool alone) {
    if (pre_unread_leave_out(alone, p->note)) {  // (made again before the game; that start's pre-warm says nothing of it)
        p->made++;
        p->readable = p->remade_readable;
        p->note = PRE_NOTE_MADE;
        return;
    }
    bool answers = p->readable || !alone;  // (a second process works with the file's own dictionary)
    PreVerdict v = pre_unread_verdict(answers ? 5855 : 1382, answers ? 5855 : 6122, alone, p->note);
    if (v == PRE_READS) p->note = PRE_NOTE_NONE;
    if (v == PRE_ASK_AGAIN) p->note = PRE_NOTE_AGAIN;
}

int main(void) {
    // the first start, with the driver's cache empty of them: 431 of 6286. A good file. A short list
    CHECK(pre_unread_verdict(431, 6286, true, PRE_NOTE_NONE) == PRE_ASK_AGAIN);
    CHECK(pre_unread_verdict(431, 6286, false, PRE_NOTE_NONE) == PRE_WAIT);
    CHECK(pre_unread_verdict(5883, 5883, true, PRE_NOTE_NONE) == PRE_READS);
    CHECK(pre_unread_verdict(0, 120, true, PRE_NOTE_NONE) == PRE_SAYS_NOTHING);
    CHECK(pre_unread_verdict(0, 0, true, PRE_NOTE_MADE) == PRE_SAYS_NOTHING);

    Pc good = {.readable = true};
    for (int i = 0; i < 5; i++) start(&good, i != 2);
    CHECK(good.made == 0 && good.note == PRE_NOTE_NONE);

    Pc bad = {.remade_readable = true};
    start(&bad, true);
    CHECK(bad.note == PRE_NOTE_AGAIN && bad.made == 0);
    start(&bad, false);  // another one open: not made then, and the note stays for the next
    CHECK(bad.note == PRE_NOTE_AGAIN && bad.made == 0);
    start(&bad, true);
    CHECK(bad.made == 1);
    for (int i = 0; i < 5; i++) start(&bad, true);
    CHECK(bad.made == 1 && bad.readable && bad.note == PRE_NOTE_NONE);

    Pc never = {0};  // made again, and no better: once is all
    for (int i = 0; i < 10; i++) start(&never, i % 3 != 1);
    CHECK(never.made == 1 && never.note == PRE_NOTE_MADE);

    if (!fails) printf("pre_unread: ok\n");
    return fails != 0;
}
