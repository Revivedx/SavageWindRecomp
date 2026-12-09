// cascade_blend_glsl on translated sun shadow masks: test_cascade_blend <in.glsl> <out.glsl> -> exit 0 and the blended
// source written when it applies, 2 when it leaves the shader as it is. The translations are the player's own game's
// (SAVAGEWIND dumps), never in the repository; the blended ones are then compiled with glslangValidator.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../runtime/nvn/vulkan/cascade_blend.h"

int main(int argc, char **argv) {
    if (argc != 3) return fprintf(stderr, "usage: test_cascade_blend <in.glsl> <out.glsl>\n"), 1;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return perror(argv[1]), 1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *s = malloc((size_t)n + 1);
    if (!s || fread(s, 1, (size_t)n, f) != (size_t)n) return 1;
    s[n] = 0;
    fclose(f);
    char *o = cascade_blend_glsl(s);
    if (!o) return printf("%s: left as it is\n", argv[1]), 2;
    FILE *g = fopen(argv[2], "wb");
    if (!g) return perror(argv[2]), 1;
    fputs(o, g);
    fclose(g);
    printf("%s: blended\n", argv[1]);
    return 0;
}
