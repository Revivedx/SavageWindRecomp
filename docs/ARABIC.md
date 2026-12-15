# Arabic text packs

Savage Wind can load a user-supplied Arabic translation for 1.9.0. The game uses US English resources and voices by default. The launcher and overlay stay in English.

Place these files in the data folder alongside savagewind.ini, with this layout.

    lang/ar/romfs/Pack/Bootup_USen.pack
    lang/ar/romfs/Font/Font_US.sbfarc
    lang/ar/romfs/System/Resource/ResourceSizeTable.product.srsizetable

Choose **Arabic** under Text and restart. The option appears when the three files and the 1.9.0 Thai pack are present. The saved value is `ar`, separate from `USen`. Changing the text language and restarting removes the language layer. Explicit mods and the environment overlay take priority. Disable conflicting replacements of these files. Only install trusted packs.

## Pack authors

Supply logical UTF-16 text with the original message controls. The reader combines lam-alef and consumes combining marks. Map the presentation forms the text needs in the bitmap fonts, including the banner font. Keep the sheet geometry and the button font intact. Allow for the unpacked archive sizes in the resource table. Additional RomFS files in the language folder, such as translated layouts, are active for the same session.

The reader, print wrappers, glyph logger and TextBox patches are a single version-specific group. If it is absent the runtime leaves US English resources in place. Reader state and line layout scratch belong to each guest CPU until reset. The writer records at most 2048 glyphs and reorders up to 128 lines per print. Very long strings can retain the original layout.

## Host checks

Run the following from the repository root.

    make test-arabic test-mods
    python tools/test_game_sites.py
    python tools/i18n_check.py

The joining table is generated from Unicode character names by tools/arabic_tables.py. Keep all game files, translation archives and generated guest code outside contributions.
