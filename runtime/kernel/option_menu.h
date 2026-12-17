#pragma once
// Options > Recomp Settings: the recomp's settings as a page of the game's own Options screen
// (option_menu.cpp, tools/option_menu.as, host/settings_page.cpp).
#include <cstdint>

namespace lc::option_menu {

// Off with LOLLIPOP_RECOMP_OPTIONS=0 (the game's Options screen stays untouched).
bool enabled();

// The page's calls to the host: PlayMenuSoundCue with numbers no sound cue of the game's uses
// (tools/option_menu_as.py has the same values).
constexpr uint32_t kChangeCue = 0x40000000;  // + item * 256 + choice
constexpr uint32_t kActionCue = 0x41000000;  // + item
constexpr uint32_t kQueryCue = 0x42000000;   // + item: the next ASHUS_GetGameBGMVolume returns its choice

// UObject::ProcessEvent (script_trace.cpp) of the UnrealScript events the page uses.
// PlayMenuSoundCue(int) before it runs: true when the game's function must not run (a query).
// A change or an action is handled here and its number becomes the game's own move, select or
// cancel sound, which then plays.
bool beforeSoundCue(uint32_t params);
// ASHUS_GetGameBGMVolume() after it ran: answers a pending query in its int result.
void afterQueryAnswer(uint32_t params);

}  // namespace lc::option_menu
