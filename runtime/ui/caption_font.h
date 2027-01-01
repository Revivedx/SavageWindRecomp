// A line for a pane whose font is Caption_00 (the game's Options screen: an option's name and its help line). That font
// has no % and a few more signs, and the game draws nothing for them ("100 is the game's own bloom"): the game's
// font tag (0x0e, group 0, tag 1, 2 bytes of font; 0xffff back to the pane's own) takes them from Normal_00.
#pragma once
#include <string>
#include <string_view>
#include <string.h>

// folder: the text language's (language_booted_folder). The Japanese Caption_00 lacks kanji of our texts too: the whole
// line there. The Korean, Chinese and Thai fonts are others (an outline font each), left as they are.
static inline std::u16string caption_text(const std::u16string &s, const char *folder) {
    const bool jp = folder && !strncmp(folder, "JP", 2);
    if (!folder || (!jp && strncmp(folder, "EU", 2) && strncmp(folder, "US", 2))) return s;
    static const char16_t normal[] = {0x0e, 0, 1, 2, 3}, own[] = {0x0e, 0, 1, 2, 0xffff};
    std::u16string o;
    bool in = false;
    for (char16_t c : s) {
        const bool want = jp || std::u16string_view(u"#$%@^`{|}~").find(c) != std::u16string_view::npos;
        if (want != in) o.append(want ? normal : own, 5), in = want;
        o.push_back(c);
    }
    if (in) o.append(own, 5);
    return o;
}
