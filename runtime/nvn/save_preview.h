// Bounded NVN texture storage for native save thumbnails.
#pragma once
#include <stdint.h>

enum { NVN_SAVE_PREVIEW_COUNT = 12, NVN_SAVE_PREVIEW_WIDTH = 256, NVN_SAVE_PREVIEW_HEIGHT = 144 };
uint32_t nvn_save_preview_upload(unsigned index, const void *rgba);
