// Texture levels put in rows by helper threads (tex_async.c). Render thread only.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Queues a tegra_deswizzle into staging memory; false: not worth it, or no threads, so the caller does it. src must
// stay as it is, and dst unread, until tex_async_drain.
bool tex_async_deswizzle(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb,
                         uint32_t bh_log2, uint32_t bd_log2);
void tex_async_drain(void);  // every queued level is done
