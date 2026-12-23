// Back + Start opens the menu once per hold (runtime/ui/menu_chord.h, #1831).
#include "../runtime/ui/menu_chord.h"
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(what, x) do { if (!(x)) { printf("FAIL: %s\n", what); fails++; } } while (0)
#define B MENU_CHORD_BACK
#define S MENU_CHORD_START
static MenuChord c;
static int press(uint32_t id, unsigned b) { return menu_chord_button(&c, id, b, true); }
static int release(uint32_t id, unsigned b) { return menu_chord_button(&c, id, b, false); }

int main(void) {
    CHECK("one button alone", press(1, B) + release(1, B) + press(1, S) + release(1, S) == 0);
    CHECK("Back, then Start", press(1, B) == 0 && press(1, S) == 1);
    CHECK("the release", release(1, B) + release(1, S) == 0);
    CHECK("again, Start first", press(1, S) == 0 && press(1, B) == 1);
    CHECK("a bouncing button", release(1, B) + press(1, B) + release(1, S) + press(1, S) == 0);
    CHECK("then released", release(1, B) + release(1, S) == 0);

    CHECK("a controller listed twice, interleaved", press(1, B) + press(2, B) + press(1, S) + press(2, S) == 1);
    CHECK("its releases", release(1, B) + release(2, B) + release(1, S) + release(2, S) == 0);
    CHECK("listed twice, one after the other", press(1, B) + press(1, S) + press(2, B) + press(2, S) == 1);
    CHECK("released", release(1, B) + release(1, S) + release(2, B) + release(2, S) == 0);

    CHECK("two halves of a pair", press(3, B) + press(4, S) == 1);
    CHECK("released", release(3, B) + release(4, S) == 0);

    CHECK("a controller unplugged while held", press(5, B) + press(5, S) == 1);
    menu_chord_removed(&c, 5);
    CHECK("doesn't block the others", press(1, B) + press(1, S) == 1);
    memset(&c, 0, sizeof c);  // (the window's focus changed)
    CHECK("a release without its press", release(1, B) + release(1, S) + release(9, B) == 0);
    CHECK("and a new hold", press(1, B) + press(1, S) == 1);
    puts(fails ? "menu chord: failed" : "menu chord: ok");
    return fails != 0;
}
