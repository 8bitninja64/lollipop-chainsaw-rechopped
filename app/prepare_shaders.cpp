// LollipopChainsaw --prepare-shaders: compiles every pixel shader in the game's packages
// into the shader cache before play, so the first visit to a stage does not stop to
// compile them (vertex shaders still compile on first use; see gpu/disc_shaders.h).
#include "prepare_shaders.h"

#include "boot.h"
#include "gpu/d3d11/xenos_backend.h"
#include "gpu/disc_shaders.h"
#include "kernel/kernel.h"
#include "kernel/xdvdfs.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <unordered_set>

namespace lc {
namespace {

bool isShaderFile(std::string name) {
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return (name.size() > 4 && name.compare(name.size() - 4, 4, ".xxx") == 0) || name.rfind("globalshadercache", 0) == 0;
}

struct ShaderFile {
    std::string path;
    uint64_t size = 0;
};

std::vector<ShaderFile> listShaderFiles(const GameSource& game) {
    std::vector<ShaderFile> files;
    if (game.disc) {
        std::vector<std::string> directories{""};
        while (!directories.empty()) {
            const std::string directory = directories.back();
            directories.pop_back();
            for (const auto* entry : game.disc->list(directory)) {
                const std::string path = directory.empty() ? entry->name : directory + "/" + entry->name;
                if (entry->directory) directories.push_back(path);
                else if (isShaderFile(entry->name)) files.push_back({path, entry->size});
            }
        }
    } else {
        std::error_code error;
        for (std::filesystem::recursive_directory_iterator it(game.folder, error), end; !error && it != end;
             it.increment(error)) {
            if (it->is_regular_file(error) && isShaderFile(it->path().filename().string()))
                files.push_back({utf8(it->path()), uint64_t(it->file_size(error))});
        }
    }
    // Largest first: they take longest to decompress, so the threads finish together.
    std::sort(files.begin(), files.end(), [](const ShaderFile& a, const ShaderFile& b) { return a.size > b.size; });
    return files;
}

bool readShaderFile(const GameSource& game, const ShaderFile& file, std::vector<uint8_t>& data) {
    if (game.disc) return game.disc->readFile(file.path, data);
    std::FILE* handle = _wfopen(std::filesystem::u8path(file.path).c_str(), L"rb");
    if (!handle) return false;
    data.resize(size_t(file.size));
    const bool read = std::fread(data.data(), 1, data.size(), handle) == data.size();
    std::fclose(handle);
    return read;
}

uint64_t hashWords(const std::vector<uint32_t>& words) {  // the command processor's shader hash
    uint64_t hash = 1469598103934665603ull;
    for (uint32_t word : words) hash = (hash ^ word) * 1099511628211ull;
    return hash;
}

}  // namespace

int prepareShaders(const GameSource& game) {
    const auto start = std::chrono::steady_clock::now();
    auto seconds = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); };
    const unsigned cores = (std::max)(1u, std::thread::hardware_concurrency());
    const auto files = listShaderFiles(game);
    std::printf("Preparing shaders: reading %zu game packages...\n", files.size());

    // Packages are decompressed whole; a few at a time keeps memory bounded.
    const char* vertexDump = std::getenv("LOLLIPOP_DUMP_DISC_VS");
    std::vector<std::vector<uint32_t>> programs;
    std::unordered_set<uint64_t> seen;
    std::mutex found;
    std::atomic<size_t> next{0}, read{0}, unreadable{0};
    auto scan = [&] {
        std::vector<uint8_t> data;
        for (size_t i; (i = next.fetch_add(1)) < files.size();) {
            if (!readShaderFile(game, files[i], data)) {
                ++unreadable;
                continue;
            }
            auto extracted = gpu::extractShaders(data, vertexDump != nullptr);
            {
                std::lock_guard lock(found);
                for (auto& words : extracted)
                    if (seen.insert(hashWords(words)).second) programs.push_back(std::move(words));
            }
            const size_t count = ++read;
            if (count % 25 == 0 || count == files.size())
                std::printf("  %zu/%zu packages, %zu pixel shaders so far\n", count, files.size(), programs.size());
        }
    };
    std::vector<std::thread> scanners;
    for (unsigned i = 1; i < (std::min)(cores, 4u); ++i) scanners.emplace_back(scan);
    scan();
    for (auto& thread : scanners) thread.join();
    if (vertexDump) {  // LOLLIPOP_DUMP_DISC_VS=<file>: the disc's vertex shaders, for analysis
        if (std::FILE* out = std::fopen(vertexDump, "wb")) {
            for (const auto& words : programs) {
                const uint32_t count = uint32_t(words.size());
                std::fwrite(&count, 4, 1, out);
                std::fwrite(words.data(), 4, words.size(), out);
            }
            std::fclose(out);
        }
        std::printf("Wrote %zu vertex shaders to %s\n", programs.size(), vertexDump);
        return 0;
    }
    std::printf("Found %zu pixel shaders in %.1f s%s. Compiling on %u threads...\n", programs.size(), seconds(),
                unreadable ? " (some packages could not be read)" : "", cores);
    logf("[prepare] %zu packages (%zu unreadable), %zu unique pixel shaders in %.1f s", files.size(),
         size_t(unreadable), programs.size(), seconds());

    // LOLLIPOP_PREPARE_LIMIT=N: only the first N shaders (measurements).
    if (const char* limit = std::getenv("LOLLIPOP_PREPARE_LIMIT"); limit && size_t(atoll(limit)) < programs.size())
        programs.resize(size_t(atoll(limit)));
    int lastPercent = -1;
    const auto result = gpu::XenosBackend::preparePixelShaders(programs, cores, [&](size_t done, size_t total) {
        const int percent = int(done * 100 / (std::max)(total, size_t(1)));
        if (percent != lastPercent) {
            lastPercent = percent;
            std::printf("\r  %3d%%  %zu/%zu", percent, done, total);
        }
    });
    std::printf("\nDone in %.0f s: %zu compiled, %zu were already cached, %zu failed.\n", seconds(), result.compiled,
                result.cached, result.failed);
    logf("[prepare] %zu compiled, %zu cached, %zu failed, %.1f s total", result.compiled, result.cached, result.failed,
         seconds());
    return unreadable == files.size() && !files.empty() ? 1 : 0;
}

}  // namespace lc
