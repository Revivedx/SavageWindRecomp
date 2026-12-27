#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "wrapper_cmd.h"

static void check_append(void) {
    char *base[] = {"savagewind", "--play", NULL};
    char buf[256];
    char *out[16];
    int n = wrapper_cmd_build_argv("firejail --", base, buf, sizeof buf, out, 16);
    assert(n == 4);
    assert(strcmp(out[0], "firejail") == 0);
    assert(strcmp(out[1], "--") == 0);
    assert(strcmp(out[2], "savagewind") == 0);
    assert(strcmp(out[3], "--play") == 0);
    assert(out[4] == NULL);
}

static void check_placeholder(void) {
    char *base[] = {"savagewind", "--play", NULL};
    char buf[256];
    char *out[16];
    int n = wrapper_cmd_build_argv("bwrap --ro-bind / / %command% --extra", base, buf, sizeof buf, out, 16);
    assert(n == 7);
    assert(strcmp(out[0], "bwrap") == 0);
    assert(strcmp(out[1], "--ro-bind") == 0);
    assert(strcmp(out[2], "/") == 0);
    assert(strcmp(out[3], "/") == 0);
    assert(strcmp(out[4], "savagewind") == 0);
    assert(strcmp(out[5], "--play") == 0);
    assert(strcmp(out[6], "--extra") == 0);
    assert(out[7] == NULL);
}

static void check_quotes_and_escapes(void) {
    char *base[] = {"savagewind", NULL};
    char buf[256];
    char *out[16];
    int n = wrapper_cmd_build_argv("env 'FOO=a b' \"BAR=c\\\"d\" baz\\ qux", base, buf, sizeof buf, out, 16);
    assert(n == 5);
    assert(strcmp(out[0], "env") == 0);
    assert(strcmp(out[1], "FOO=a b") == 0);
    assert(strcmp(out[2], "BAR=c\"d") == 0);
    assert(strcmp(out[3], "baz qux") == 0);
    assert(strcmp(out[4], "savagewind") == 0);
    assert(out[5] == NULL);
}

static void check_empty_and_errors(void) {
    char *base[] = {"savagewind", NULL};
    char buf[16];
    char *out[4];
    assert(wrapper_cmd_build_argv("   \t\n ", base, buf, sizeof buf, out, 4) == 0);
    assert(wrapper_cmd_build_argv("firejail 'unterminated", base, buf, sizeof buf, out, 4) == -1);
    assert(wrapper_cmd_build_argv("too-long-token-exceeds-sixteen", base, buf, sizeof buf, out, 4) == -1);
    assert(wrapper_cmd_build_argv("a b c d", base, buf, sizeof buf, out, 4) == -1);
}

// the game started by the wrapper is told so on its command line, which a cleared environment doesn't lose
static void check_mark(void) {
    char *base[] = {"savagewind", "--play", NULL};
    char *once[8], *twice[8], buf[64], *out[16];
    assert(wrapper_cmd_add_mark(base, once, 8));
    assert(strcmp(once[2], WRAPPER_CMD_MARK) == 0 && once[3] == NULL);
    assert(wrapper_cmd_add_mark(once, twice, 8) && twice[3] == NULL);
    assert(!wrapper_cmd_add_mark(base, once, 3));
    assert(wrapper_cmd_build_argv("env -i %command% --extra", twice, buf, sizeof buf, out, 16) == 6);
    assert(strcmp(out[4], WRAPPER_CMD_MARK) == 0 && strcmp(out[5], "--extra") == 0);
}

int main(void) {
    check_append();
    check_placeholder();
    check_quotes_and_escapes();
    check_empty_and_errors();
    check_mark();
    puts("PASS: wrapper_cmd");
    return 0;
}
