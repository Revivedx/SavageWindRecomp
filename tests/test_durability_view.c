// The equipment durability numbers: the option says how a menu opens, the button always flips them
// (runtime/durability_view.h, #1838).
#include "../runtime/durability_view.h"
#include <stdio.h>

static int fails;
#define CHECK(what, x) do { if (!(x)) { printf("FAIL: %s (option %d)\n", what, option); fails++; } } while (0)

int main(void) {
    for (int option = 0; option < 2; option++) {
        DurabilityView v = {0};
        uint64_t f = 100;
        durability_view_frame(&v, f, option);
        CHECK("the menu opens as the option says", durability_view_shown(&v) == option);
        for (int press = 1; press <= 4; press++) {
            durability_view_toggle(&v);
            CHECK("the button flips the numbers", durability_view_shown(&v) == (option ^ (press & 1)));
            for (int i = 0; i < 300; i++) durability_view_frame(&v, ++f, option);
            CHECK("and they stay so while the menu is open", durability_view_shown(&v) == (option ^ (press & 1)));
        }
        durability_view_toggle(&v);
        durability_view_frame(&v, f += DURABILITY_VIEW_GAP, option);
        CHECK("a few frames without the menu are not an opening", durability_view_shown(&v) == !option);
        durability_view_frame(&v, f += DURABILITY_VIEW_GAP + 1, option);
        CHECK("the next opening is as the option says again", durability_view_shown(&v) == option);
        durability_view_toggle(&v);
        durability_view_frame(&v, ++f, !option);
        durability_view_frame(&v, ++f, option);
        CHECK("the option changed with the menu open", durability_view_shown(&v) == option);
    }
    puts(fails ? "durability view: failed" : "durability view: ok");
    return fails != 0;
}
