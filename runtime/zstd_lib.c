// Zstandard (third_party/zstd, BSD: zstd 1.5.7's own single-file decoder, and its compressor in one file as well), for NUP
// files: runtime/nup.c reads them, runtime/nup_write.c writes them. Its symbols stay inside the program: a graphics driver that uses the system's libzstd must never find these instead.
// (the C library's headers first, outside of that: its own functions aren't ours to hide)
#include <assert.h>
#include <inttypes.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZSTDLIB_VISIBLE __attribute__((visibility("hidden")))
#define ZSTDERRORLIB_VISIBLE __attribute__((visibility("hidden")))
#pragma GCC visibility push(hidden)
#include "zstd/zstddeclib.c"
#include "zstd/zstdcomplib.c"
#pragma GCC visibility pop
