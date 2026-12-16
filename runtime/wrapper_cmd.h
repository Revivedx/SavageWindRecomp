// Wrapper command parser for launching Savage Wind inside sandboxes or user tools (#1713).
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Splits `wrapper` on whitespace (supporting '...', "...", and \ escapes outside '...') and builds `out_argv` around
// `base_argv`. If `%command%` appears as a token in `wrapper`, `base_argv` replaces it; otherwise `base_argv` is
// appended. Returns total argc (> 0), 0 when `wrapper` has no tokens, or -1 on syntax/capacity error.
int wrapper_cmd_build_argv(const char *wrapper, char *const *base_argv, char *buf, size_t buf_cap,
                           char **out_argv, int max_argv);

#ifdef __cplusplus
}
#endif
