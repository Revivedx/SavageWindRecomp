# Arabic text packs

Savage Wind can load a user-supplied Arabic translation for 1.9.0. The game uses US English resources and voices by default. The launcher and overlay stay in English.

Each player builds the pack from their own copy of the game files. Savage Wind neither ships a pack nor links to one, and a pack must not be shared, because it contains game files.

The code is checked with synthetic tests, and in the game with a stand-in pack (Arabic letters in place of the English ones, without Arabic glyphs): item descriptions, quests, menus, the map's names and the load list. We have not tried a real translation ourselves; the author of this code tried theirs in a nightly build of 0.7.3 and it reads correctly.

Place these files in the data folder alongside savagewind.ini, with this layout.

    lang/ar/romfs/Pack/Bootup_USen.pack
    lang/ar/romfs/Font/Font_US.sbfarc
    lang/ar/romfs/System/Resource/ResourceSizeTable.product.srsizetable

Choose **Arabic** under Text and restart. The option appears when the three files and the 1.9.0 Thai pack are present. The saved value is `ar`, separate from `USen`. Changing the text language and restarting removes the language layer. Explicit mods and the environment overlay take priority. Disable conflicting replacements of these files. Only install trusted packs.

## Pack authors

Supply logical UTF-16 text with the original message controls. The reader combines lam-alef and consumes combining marks. Map the presentation forms the text needs in the bitmap fonts, including the banner font. Keep the sheet geometry and the button font intact. Keep the Latin letters in every font too: Savage Wind's own rows on the game's Options screen stay in English, and a font without those letters leaves them blank. Allow for the unpacked archive sizes in the resource table. Additional RomFS files in the language folder, such as translated layouts, are active for the same session.

The reader, print wrappers, glyph logger and TextBox patches are a single version-specific group. If it is absent the runtime leaves US English resources in place. Reader state and line layout scratch belong to each guest CPU until reset. The writer records at most 2048 glyphs and reorders up to 128 lines per print. A control code cut short at the end of a string ends the look-ahead there. Very long strings can retain the original layout.

## Host checks

Run the following from the repository root.

    make test-arabic test-mods
    python tools/test_game_sites.py
    python tools/i18n_check.py

The joining table is generated from Unicode character names by tools/arabic_tables.py. Keep all game files, translation archives and generated guest code outside contributions.
