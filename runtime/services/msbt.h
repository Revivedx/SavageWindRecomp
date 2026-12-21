// MSBT message reader (runtime/services/formats.c).
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Each message's label and UTF-8 text, in label order. Control tags are omitted.
void msbt_each(const uint8_t *d, size_t n, void (*fn)(void *ctx, const char *label, size_t label_len, const char *text),
               void *ctx);

#ifdef __cplusplus
}
#endif
