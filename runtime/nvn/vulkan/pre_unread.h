// A vk_precompiled.bin that is whole and loads, and still answers almost nothing. NVIDIA packs the entries of a pipeline
// cache with a dictionary, and a process works with one: the one in the driver's own cache if that is there, else the
// first file's. Entries packed with another are refused without a word. The driver gives its own cache, one per program
// name, to one process at a time, so a file made while another savagewind.exe was open can have a dictionary of its own,
// and a later start compiles all of it again: ~6000 shaders and 38 s of pre-warm instead of 10 on an RTX 3060, and the
// rest where first drawn (a start like that: #1803). What a start does about it is decided here (device.c keeps the
// note, cache/vk_precompiled_unread.txt). tests/test_pre_unread.c.
#pragma once
#include <stdbool.h>

typedef enum { PRE_NOTE_NONE, PRE_NOTE_AGAIN, PRE_NOTE_MADE } PreNote;  // none, to be made again, made again already
typedef enum {
    PRE_SAYS_NOTHING,  // too few to tell
    PRE_READS,         // the file answers: no note any more
    PRE_READS_NOW,     // ... with another savagewind.exe open, when it would answer anyway: the note stays
    PRE_ASK_AGAIN,     // it doesn't: the note for the next start
    PRE_WAIT,          // it doesn't, with another one open: what would be made then is no better
    PRE_GIVE_UP,       // it doesn't, and was made again for it already: not a third time, or each start would take minutes
} PreVerdict;

// At the end of the pre-warm: of asked shaders looked up in the file, answered came from it. alone: no other
// savagewind.exe was open as this start loaded it
static inline PreVerdict pre_unread_verdict(int answered, int asked, bool alone, PreNote note) {
    if (asked < 500) return PRE_SAYS_NOTHING;
    // (a file it can't read answers 7%, those packed without a dictionary, and the ones this start asked for before: 22%
    //  in all when the driver's own cache has the rest. One it can: all of them but the few it doesn't have)
    if (answered >= asked / 2) return alone ? PRE_READS : PRE_READS_NOW;
    return note == PRE_NOTE_MADE ? PRE_GIVE_UP : alone ? PRE_ASK_AGAIN : PRE_WAIT;
}

// At load: whether the file is left out, so that it is made again
static inline bool pre_unread_leave_out(bool alone, PreNote note) { return alone && note == PRE_NOTE_AGAIN; }
