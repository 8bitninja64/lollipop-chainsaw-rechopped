#pragma once
// Xbox 360 disc images (XDVDFS; plain, XGD2 and XGD3 layouts), read in place: the game's
// files are served straight from the .iso (tools/extract_iso.py is the same format).
#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace lc {

class DiscImage {
public:
    struct Entry {
        uint64_t offset = 0;  // byte offset in the image
        uint64_t size = 0;
        bool directory = false;
        std::string name;  // last path component as stored on the disc
    };

    // Opens and indexes an image; null (with a reason in `error`) if it is not one.
    static std::shared_ptr<DiscImage> open(const std::filesystem::path& path, std::string& error);
    ~DiscImage();

    // Paths relative to the disc root, '/' or '\' separated, any case; "" is the root.
    const Entry* find(const std::string& path) const;
    // Reads up to `length` bytes of a file at `position`; returns the bytes read, or -1 when
    // the image cannot be read.
    int64_t read(const Entry& entry, uint64_t position, void* buffer, uint32_t length) const;
    bool readFile(const std::string& path, std::vector<uint8_t>& data) const;
    // The same through a private handle, in 1 MB pieces at low I/O priority, for background
    // jobs: Windows serves the reads of one synchronous handle one at a time, so a whole
    // package read on the shared handle held up the game's own loading for tens of ms.
    bool readFileBackground(const std::string& path, std::vector<uint8_t>& data) const;
    // The entries directly inside a directory ("" is the root), in name order.
    std::vector<const Entry*> list(const std::string& directory) const;
    const std::filesystem::path& path() const { return path_; }
    FILETIME fileTime() const { return time_; }

private:
    DiscImage() = default;
    bool index(uint64_t base, uint32_t sector, uint32_t size, const std::string& prefix, int depth);
    bool readAt(uint64_t offset, void* buffer, uint32_t length) const;

    std::filesystem::path path_;
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    FILETIME time_{};
    uint64_t size_ = 0;
    std::map<std::string, Entry> entries_;  // lower-case '/' paths
};

}  // namespace lc
