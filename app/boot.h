#pragma once
// First start and every start: choose the game (a disc image or an extracted folder),
// check that it is the supported Lollipop Chainsaw disc, and load a game module translated from
// it, building one from the disc when there is none (tools/make_module.ps1), as the NFL
// Blitz 2003 port does.
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

#include "host/launcher_art.h"

namespace lc {

class DiscImage;

struct GameSource {
    std::shared_ptr<DiscImage> disc;  // a disc image read in place, or
    std::filesystem::path folder;     // an extracted disc (development)
    std::vector<uint8_t> xex;         // default.xex
};

// Returns false when the player cancelled or the game cannot start (already reported).
bool prepareGame(int argc, wchar_t** argv, GameSource& source);
// Reads the disc's files by their path there, in any letter case as on the console.
host::launcher_art::ReadFile gameFileReader(const GameSource& source);

// The launcher's steps (recomp-hub.toml): no window and no questions, "progress <0-1> <text>" lines
// on the output, and the process exit code as the result.
// LollipopChainsaw --prepare <disc>: checks the disc and builds the game code.
int prepareForLauncher(int argc, wchar_t** argv);
// LollipopChainsaw --launcher-art <disc>: <user dir>/launcher/ logo, background and menu font, made
// from the player's disc (host/launcher_art.h), then launcher/ready.
int writeLauncherArt(int argc, wchar_t** argv);
// LollipopChainsaw --compile-shaders <disc>: fills the shader cache (gpu/shader_prepare.h).
int compileShaders(int argc, wchar_t** argv);

}  // namespace lc
