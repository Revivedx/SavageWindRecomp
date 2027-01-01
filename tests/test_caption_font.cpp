// The signs the game's Caption_00 font lacks (runtime/ui/caption_font.h). Run: make test-caption-font
#include <stdio.h>
#include "../runtime/ui/caption_font.h"

int main() {
    const std::u16string normal{0x0e, 0, 1, 2, 3}, own{0x0e, 0, 1, 2, 0xffff};
    int fails = 0;
    auto check = [&](const char *what, const char16_t *in, const char *folder, const std::u16string &want) {
        if (caption_text(in, folder) != want) fails++, printf("FAILED: %s\n", what);
    };
    check("nothing to do", u"Bloom, 100", "EUen", u"Bloom, 100");
    check("a percent sign", u"100% is", "EUen", u"100" + normal + u"%" + own + u" is");
    check("at the end", u"0%", "USes", u"0" + normal + u"%" + own);
    check("two in a row", u"~%", "EUde", normal + u"~%" + own);
    check("the Japanese font: the whole line", u"100%で", "JPja", normal + u"100%で" + own);
    check("an empty line", u"", "JPja", u"");
    check("the outline fonts", u"100%", "KRko", u"100%");
    puts(fails ? "caption font: failed" : "caption font: ok");
    return fails != 0;
}
