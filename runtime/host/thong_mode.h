#pragma once
// Thong Mode ([game] thong_mode, on by default): Juliet's default cheerleader uniform with the
// shorts under the skirt replaced by the Sexy Seashell Bikini's bottoms.
//
// Nothing of the game ships with the recomp: at startup the uniform's package
// (AshGame/CookedXbox360/costume00.xxx) is rebuilt from the player's own disc, taking the
// bikini bottoms and the hip skin under them from the bikini outfit's package (costume22.xxx),
// and served in place of the disc file (kernel setFileOverride). See thong_mode.cpp.
#include <filesystem>
#include <memory>

namespace lc {
class DiscImage;
}

namespace lc::thong_mode {

// Builds the packages (cached in the user folder) and installs the overrides. Call once the
// disc is mounted, before the title reads its file tables (Xbox360TOC*.txt).
void prepare(std::shared_ptr<DiscImage> disc, const std::filesystem::path& folder);
// Serves the modified or the original uniform per the setting; takes effect the next time the
// game loads the outfit (a stage, the Costumes menu).
void refresh();

}  // namespace lc::thong_mode
