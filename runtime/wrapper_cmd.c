// Wrapper command parser for launching Savage Wind inside sandboxes or user tools (#1713).
#include "wrapper_cmd.h"

#include <string.h>

static bool is_ws(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

int wrapper_cmd_build_argv(const char *wrapper, char *const *base_argv, char *buf, size_t buf_cap,
                           char **out_argv, int max_argv) {
    if (!wrapper || !base_argv || !base_argv[0] || !buf || !buf_cap || !out_argv || max_argv < 2)
        return -1;

    int n_base = 0;
    while (base_argv[n_base]) n_base++;

    enum { MAX_WRAP_TOKS = 64 };
    char *wrap_toks[MAX_WRAP_TOKS];
    bool is_cmd[MAX_WRAP_TOKS];
    int n_wrap = 0;
    size_t used = 0;
    const char *p = wrapper;
    bool has_cmd = false;

    while (*p) {
        while (*p && is_ws(*p)) p++;
        if (!*p) break;
        if (n_wrap >= MAX_WRAP_TOKS) return -1;

        char *tok = buf + used;
        char in_quote = 0;
        bool quoted = false;

        while (*p && (in_quote || !is_ws(*p))) {
            if (!in_quote) {
                if (*p == '\'' || *p == '"') {
                    in_quote = *p++;
                    quoted = true;
                    continue;
                }
                if (*p == '\\') {
                    if (!p[1]) return -1;
                    p++;
                }
            } else {
                if (*p == in_quote) {
                    in_quote = 0;
                    p++;
                    continue;
                }
                if (in_quote == '"' && *p == '\\' && (p[1] == '"' || p[1] == '\\')) {
                    p++;
                }
            }
            if (used + 1 >= buf_cap) return -1;
            buf[used++] = *p++;
        }
        if (in_quote) return -1;
        if (used >= buf_cap) return -1;
        buf[used++] = 0;

        bool cmd_tok = !quoted && strcmp(tok, "%command%") == 0;
        if (cmd_tok) has_cmd = true;
        wrap_toks[n_wrap] = tok;
        is_cmd[n_wrap] = cmd_tok;
        n_wrap++;
    }

    if (n_wrap == 0) return 0;

    int out_n = 0;
    for (int i = 0; i < n_wrap; i++) {
        if (is_cmd[i]) {
            if (out_n + n_base >= max_argv) return -1;
            for (int j = 0; j < n_base; j++) out_argv[out_n++] = base_argv[j];
        } else {
            if (out_n + 1 >= max_argv) return -1;
            out_argv[out_n++] = wrap_toks[i];
        }
    }
    if (!has_cmd) {
        if (out_n + n_base >= max_argv) return -1;
        for (int j = 0; j < n_base; j++) out_argv[out_n++] = base_argv[j];
    }
    out_argv[out_n] = NULL;
    return out_n;
}

bool wrapper_cmd_add_mark(char *const *base_argv, char **out_argv, int max_argv) {
    int n = 0;
    bool marked = false;
    for (; base_argv[n]; n++) {
        if (n + 1 >= max_argv) return false;
        out_argv[n] = base_argv[n];
        marked |= !strcmp(base_argv[n], WRAPPER_CMD_MARK);
    }
    if (!marked) {
        if (n + 1 >= max_argv) return false;
        out_argv[n++] = (char *)WRAPPER_CMD_MARK;
    }
    out_argv[n] = NULL;
    return true;
}
