#pragma once
// character_prompt - plugin characters on the game's own character prompt (the Mission Menu's "costume" step after a
// difficulty or Bloody Palace row; RE: Vibed\RE\menus.md "Character prompt").
//
// The prompt is uMissionMenu::result's state 2 (+0x14), step +0x17 = 1: one 1-D cycle over 8 entries (character x
// Super x Automatic: 0-3 Dante, 4-7 Nero, odd = Automatic, 2 / 3 / 6 / 7 = Super, which need sSave +0xD0 & 0x400),
// cycled by getCursor2 0x4BBD80 against an enable table, kept in +0x8C, with a full-screen portrait per entry. Only
// Bloody Palace's row has the Dante / Nero choice; a difficulty row's own prompt offers the mission's character only
// (getCursor over 4), so while there are plugin characters every row goes through Bloody Palace's prompt (the row
// table 0x77955C, as CharacterSwap does) and, unless CharacterSwap is on, a difficulty enables only its mission's
// character's entries (missions 12-18 Dante, the rest Nero).
//
// The plugin characters come after the 8, one entry each, shown by their portrait (a character without one: its name in
// the label font). The
// game is handed its base's plain entry (Dante = 0: no Super, no Automatic), so its own flow starts a normal Dante
// mission / Bloody Palace; the pick itself goes to sdk/CharacterSelect on decide (the player's own pick, saved), and
// deciding a stock entry clears it. The portrait: the character file's <menu portrait=> (SE Vergil's id\mm\mm_v01), else
// the base's (hook 0x778EA9 puts it in the menu's +0x11C and skips the stock switch).
//
// Hooks: the input block 0x778E2B-0x778E97 (replaced: the stock rules, NoAutomaticCharacters' and CharacterSwap's
// included; it also prints the label: the menu's main doesn't run while the prompt is up), the decide 0x778D36.
// Installed when the first plugin
// character registers.
namespace character_prompt {

bool install();   // once (idempotent); false if a site isn't the game's

} // namespace character_prompt
