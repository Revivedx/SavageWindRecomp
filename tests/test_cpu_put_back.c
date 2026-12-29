// cpu_put_back (runtime/rt.h): every register comes back, and what the kernel asked for meanwhile stays (#1947).
// usage: test_cpu_put_back
#include "../runtime/rt.h"
#include <stdio.h>

static int fails, checks;
#define CHECK(x) (checks++, (x) ? 0 : (fails++, printf("FAILED line %d: %s\n", __LINE__, #x)))

int main(void) {
    static Cpu c, keep;
    for (size_t i = 0; i < sizeof c; i++) ((uint8_t *)&c)[i] = (uint8_t)(i * 7 + i / 256 + 1);
    // a request made while the game's function ran, and one the kernel took back
    for (int during = 0; during < 2; during++) {
        c.preempt = !during;
        keep = c;
        memset((void *)&c, 0xEE, sizeof c);
        c.preempt = during;
        cpu_put_back(&c, &keep);
        CHECK(c.preempt == (uint32_t)during);
        CHECK(!memcmp(&c, &keep, offsetof(Cpu, preempt)));  // (x0-x30, sp, pc, flags, thread pointers, fpcr, fpsr)
        CHECK(!memcmp(c.v, keep.v, sizeof c.v));
    }
    // nothing but padding is between preempt and the vector registers: a field added there needs a line in cpu_put_back
    CHECK(offsetof(Cpu, _pad) == offsetof(Cpu, preempt) + 4 && offsetof(Cpu, _pad) + sizeof c._pad == offsetof(Cpu, v));
    CHECK(offsetof(Cpu, v) + sizeof c.v == sizeof c);
    printf("%d checks, %d failures\n", checks, fails);
    return fails != 0;
}
