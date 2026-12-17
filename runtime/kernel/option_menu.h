#pragma once
// Options > Recomp Settings: a row added to the game's own Options screen (option_menu.cpp).
#include <cstdint>

namespace lc::option_menu {

// Off with LOLLIPOP_RECOMP_OPTIONS=0 (the game's Options screen stays untouched).
bool enabled();
// The row's script calls PlayMenuSoundCue(kOpenCue); no cue of the game's uses this number.
constexpr uint32_t kOpenCue = 24301;
// ProcessEvent of PlayMenuSoundCue (params: the int cue): for kOpenCue, plays the game's
// select sound instead and opens the recomp's settings menu.
void playMenuSoundCue(uint32_t params);

}  // namespace lc::option_menu
