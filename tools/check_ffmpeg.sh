#!/bin/bash
# tools/check_ffmpeg.sh <recipe> <libavcodec>: fails when the FFmpeg about to ship was built with other formats than its
# recipe (tools/build_deps_windows.sh, tools/build_deps_macos.sh, tools/linux/build_deps.sh) lists now. The recipes keep a
# library that is already there, so one built before a format was added (MP3, FLAC, WAV, OGG: My Music) would go into the
# package without an error. FFmpeg keeps its configure line inside the library: the lists are compared as written.
set -euo pipefail
RECIPE=$1
LIB=$2
[ -f "$LIB" ] || { echo "check_ffmpeg: no $LIB"; exit 1; }
if ! grep -a -c -e '--disable-everything' "$LIB" >/dev/null; then
    echo "check_ffmpeg: $LIB is a complete FFmpeg"  # (such as Homebrew's: no such lists, every format)
    exit 0
fi
bad=0
for what in demuxer decoder parser; do
    list=$(grep -oE -e "--enable-$what=[a-z0-9_,]+" "$RECIPE" | head -1 | cut -d= -f2)
    [ -n "$list" ] || { echo "check_ffmpeg: no --enable-$what in $RECIPE"; exit 1; }
    if ! grep -a -c -F -e "--enable-$what='$list'" "$LIB" >/dev/null; then
        echo "check_ffmpeg: $LIB is an old build, its ${what}s are not the ones in $RECIPE:"
        echo "  wanted $list"
        echo "  has    $(grep -aoE -e "--enable-$what='?[a-z0-9_,]+" "$LIB" | head -1 | cut -d= -f2 | tr -d "'")"
        bad=1
    fi
done
[ $bad = 0 ] || { echo "check_ffmpeg: delete the built FFmpeg libraries and run the recipe again"; exit 1; }
echo "check_ffmpeg: $(basename "$LIB") has the formats of $RECIPE"
