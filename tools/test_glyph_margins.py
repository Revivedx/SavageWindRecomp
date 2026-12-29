"""Host regression for icon-sheet gutters, using only synthetic coverage masks."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--source", type=Path, default=root / "runtime/nvn/glyphs.c")
args = parser.parse_args()
source = args.source.read_text(encoding="utf8")


def section(first, following):
    start = source.index(first)
    return source[start:source.index(following, start)]


# As in test_texture_sampler_memo: compile the private production functions.
# Only draw_glyph is substituted, to choose draw/keep/copy without devices or fonts.
code = section("#define PACK_CODES", "static const SheetFont k_sheet")
code += section("static uint16_t index_of(", "static uint64_t fnv1a(")
code += section("static uint16_t font_index(", "static uint16_t rd16(")
code += section("typedef struct { int k, n; float *a; } Canvas;", "static float unit(")
code += section("enum { DIR_U =", "\n")
code += "\n" + section("enum { G_KEEP,", "static const int k_dpad_slot")
code += section("static void cell_origin(", "// The sheet as already redrawn")
code += section("#define FACE_SLOTS", "\n") + "\n"
code += "static bool draw_glyph(Canvas *, Box, int, int, bool, int *, const int[2][FACE_SLOTS], int, bool);\n"
code += section("static int redraw_sheet(", "// SAVAGEWIND_GLYPH_DUMP:")

build = root / "build"
build.mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(prefix="glyph-margins-", dir=build) as folder:
    tmp = Path(folder)
    (tmp / "glyph_redraw.inc").write_text(code, encoding="utf8")
    exe = tmp / ("test.exe" if os.name == "nt" else "test")
    subprocess.run([os.environ.get("CC", "clang"), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-I" + str(root / "runtime"), "-I" + str(tmp),
                    str(root / "tools/test_glyph_margins.c"), str(root / "runtime/nvn/text_upscale.c"),
                    "-o", str(exe), "-lpthread", "-lm"], check=True)
    raise SystemExit(subprocess.run([str(exe)]).returncode)
