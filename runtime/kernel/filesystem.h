#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace lc {

class DiscImage;

// Guest device roots ("game:", "save:") resolve to host directories, or to a disc image
// read in place (read-only).
void mountDevice(const std::string& root, const std::filesystem::path& directory);
void mountDevice(const std::string& root, std::shared_ptr<DiscImage> disc);
void unmountDevice(const std::string& root);
// Returns false if the path names no known device or escapes its root.
bool resolveGuestPath(const std::string& guestPath, std::filesystem::path& hostPath);
// Serve a host file in place of a game-disc file ("AshGame/CookedXbox360/x.xxx", any case, '/'
// separated); an empty host path removes the override. Applies to opens after the call.
void setFileOverride(const std::string& discPath, const std::filesystem::path& hostPath);

}  // namespace lc
