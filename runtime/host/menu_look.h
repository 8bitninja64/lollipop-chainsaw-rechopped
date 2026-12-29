#pragma once
// The F1 menu's look, the same as Recomp Hub's for this game (recomp-hub.toml [theme] and
// [artwork.prepared]): its palette, and the logo and menu lettering of the player's own disc.
// The pictures are the ones "LollipopChainsaw --launcher-art" makes in <user dir>/launcher; when they are
// missing the game makes them there itself, on a worker thread. Without them the menu keeps the
// system font and shows its name in letters.
#include "host/launcher_art.h"

#include <cstdint>
#include <vector>

namespace lc::host::menu_look {

// The palette Recomp Hub builds from primary #7A1E5C and accent #F5A03C as 0xRRGGBB.
constexpr uint32_t kBg = 0x270A1D, kSurface = 0x33182A, kSurface2 = 0x3F2637, kFocusSurface = 0x55334A;
constexpr uint32_t kText = 0xF3F5F8, kMuted = 0xB6AFB6, kAccent = 0xF5A03C, kAccentFocus = 0xFFB343;
constexpr uint32_t kOnAccent = 0x10141C, kBorder = 0x4F3948, kOk = 0x5BD49A, kWarn = 0xF2C14E, kDanger = 0xFF8A80;

struct Art {
    std::vector<uint8_t> font;  // menu.ttf
    int logoWidth = 0, logoHeight = 0;
    std::vector<uint8_t> logo;  // RGBA
};

// Where missing pictures are made from: the files of the game that runs. Before start().
void setSource(launcher_art::ReadFile read);
// Starts reading (or making) the pictures; safe to call again (it runs once).
void start();
// The pictures once they are read; null before that and when there are none.
const Art* art();

}  // namespace lc::host::menu_look
