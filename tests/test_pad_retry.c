// A controller that can't be opened: when SDL's controllers start again (runtime/hle/pad_retry.h). Run: make test-pad-retry
#include <stdio.h>
#include "../runtime/hle/pad_retry.h"

static int fails;
#define CHECK(what, ok) do { if (!(ok)) fails++, printf("FAILED: %s\n", what); } while (0)
#define S 1000000000ull

int main(void) {
    PadRetry r = {0};
    CHECK("nothing failed", !pad_retry_due(&r, 100 * S, 0));

    pad_retry_failed(&r, 10 * S);
    CHECK("not at once: SDL may connect it again by itself", !pad_retry_due(&r, 11 * S, 0));
    pad_retry_failed(&r, 11 * S);
    CHECK("a second failure doesn't put it off", pad_retry_due(&r, 12 * S, 0));
    CHECK("once", !pad_retry_due(&r, 50 * S, 0));

    pad_retry_failed(&r, 50 * S);
    CHECK("then after twice as long", !pad_retry_due(&r, 53 * S, 0) && pad_retry_due(&r, 54 * S, 0));
    pad_retry_failed(&r, 60 * S);
    CHECK("the third", pad_retry_due(&r, 68 * S, 0));
    pad_retry_failed(&r, 70 * S);
    CHECK("and no more", !pad_retry_due(&r, 1000 * S, 0));

    pad_retry_opened(&r);
    pad_retry_failed(&r, 100 * S);
    CHECK("never while another controller is open", !pad_retry_due(&r, 110 * S, 1));
    pad_retry_opened(&r);
    CHECK("but when that one is gone", pad_retry_due(&r, 200 * S, 0));
    puts(fails ? "pad retry: failed" : "pad retry: ok");
    return fails != 0;
}
