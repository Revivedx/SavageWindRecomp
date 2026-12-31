// runtime/nvn/vulkan/pipe_left.h: what the pre-warm leaves out after a driver crashed in it (#1766).
#include <stdio.h>
#include "../runtime/nvn/vulkan/pipe_left.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void) {
    PipeLeft l[] = {
        {7, {10, 20}, PIPE_LEFT_CRASH, 0},  // this pair
        {7, {0, 30}, PIPE_LEFT_SETUP, 0},   // this fragment shader, whatever its vertex shader
        {7, {40, 0}, PIPE_LEFT_CRASH, 0},   // this vertex (or compute) shader
        {7, {0, 0}, PIPE_LEFT_CRASH, 0},    // a crash that named nothing leaves nothing out
        {8, {50, 60}, PIPE_LEFT_CRASH, 0},  // another driver's
        {7, {70, 80}, 9, 0},                // no such kind
    };
    int n = pipe_left_keep(l, 6, 7);
    CHECK(n == 4);
    CHECK(pipe_left_has(l, n, 10, 20));
    CHECK(!pipe_left_has(l, n, 10, 21));
    CHECK(!pipe_left_has(l, n, 11, 20));
    CHECK(pipe_left_has(l, n, 1, 30));
    CHECK(pipe_left_has(l, n, 40, 0));
    CHECK(pipe_left_has(l, n, 40, 99));
    CHECK(!pipe_left_has(l, n, 50, 60));
    CHECK(!pipe_left_has(l, n, 70, 80));
    CHECK(!pipe_left_has(l, n, 1, 2));
    CHECK(!pipe_left_has(l, 0, 10, 20));

    // Three in a row, and an end between them
    PipeLeft r[] = {{1, {1, 1}, PIPE_LEFT_CRASH, 0}, {1, {2, 2}, PIPE_LEFT_SETUP, 0}, {1, {3, 3}, PIPE_LEFT_CRASH, 0},
                    {1, {0, 0}, PIPE_LEFT_DONE, 0},  {1, {4, 4}, PIPE_LEFT_CRASH, 0}};
    CHECK(pipe_left_in_a_row(r, 0) == 0);
    CHECK(pipe_left_in_a_row(r, 3) == 2);
    CHECK(pipe_left_in_a_row(r, 4) == 0);
    CHECK(pipe_left_in_a_row(r, 5) == 1);
    CHECK(pipe_left_has(r, 5, 1, 1) && !pipe_left_has(r, 5, 0, 0));  // (an end forgets no pipeline and matches none)
    CHECK(sizeof(PipeLeft) == 32);

    printf("%d failures\n", fails);
    return fails != 0;
}
