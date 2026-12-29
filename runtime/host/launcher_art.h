#pragma once
// Pictures and a font for the launcher (recomp-hub.toml [artwork.prepared]) and the F1 menu, made on
// the player's PC from the player's own disc by "LollipopChainsaw --launcher-art". Nothing of them is
// part of a release.
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace lc::host::launcher_art {

// Reads a file of the disc by its path there.
using ReadFile = std::function<bool(const std::string& path, std::vector<uint8_t>& bytes)>;

// Writes background.jpg (the disc's dashboard picture), logo.png (the title screen's logo) and
// menu.ttf (the lettering of the game's menus) into the folder. What can be made is made; false,
// with the reason, when something is missing.
bool write(const ReadFile& read, const std::filesystem::path& folder, std::string& problem);

}  // namespace lc::host::launcher_art
