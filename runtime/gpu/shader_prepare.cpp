// The shader preparation job (gpu/shader_prepare.h).
#include "gpu/shader_prepare.h"

#include "gpu/d3d11/xenos_backend.h"
#include "gpu/disc_shaders.h"
#include "gpu/xenos/ucode.h"
#include "kernel/kernel.h"
#include "kernel/xdvdfs.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace lc::gpu::shader_prepare {
namespace {

std::mutex sourceMutex;
std::shared_ptr<DiscImage> sourceDisc;
std::filesystem::path sourceFolder;

std::mutex jobMutex;  // the job thread
std::thread& job = *new std::thread;  // never destroyed: quitting mid-job must not terminate
std::atomic<bool> running{false}, cancelRequested{false};
std::atomic<State> state{State::Idle};
std::atomic<size_t> packages{0}, packagesRead{0}, shaders{0}, done{0}, compiled{0}, cached{0}, failed{0};
std::atomic<int64_t> startedAt{0}, finishedAt{0};

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool isShaderFile(std::string name) {
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return (name.size() > 4 && name.compare(name.size() - 4, 4, ".xxx") == 0) || name.rfind("globalshadercache", 0) == 0;
}

struct ShaderFile {
    std::string path;
    uint64_t size = 0;
};

std::vector<ShaderFile> listShaderFiles(const std::shared_ptr<DiscImage>& disc, const std::filesystem::path& folder) {
    std::vector<ShaderFile> files;
    if (disc) {
        std::vector<std::string> directories{""};
        while (!directories.empty()) {
            const std::string directory = directories.back();
            directories.pop_back();
            for (const auto* entry : disc->list(directory)) {
                const std::string path = directory.empty() ? entry->name : directory + "/" + entry->name;
                if (entry->directory) directories.push_back(path);
                else if (isShaderFile(entry->name)) files.push_back({path, entry->size});
            }
        }
    } else if (!folder.empty()) {
        std::error_code error;
        for (std::filesystem::recursive_directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
            if (it->is_regular_file(error) && isShaderFile(it->path().filename().string()))
                files.push_back({utf8(it->path()), uint64_t(it->file_size(error))});
        }
    }
    // Largest first: they take longest to decompress, so the readers finish together.
    std::sort(files.begin(), files.end(), [](const ShaderFile& a, const ShaderFile& b) { return a.size > b.size; });
    return files;
}

bool readShaderFile(const std::shared_ptr<DiscImage>& disc, const ShaderFile& file, std::vector<uint8_t>& data) {
    if (disc) return disc->readFileBackground(file.path, data);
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

void run(std::shared_ptr<DiscImage> disc, std::filesystem::path folder, bool background) {
    if (background) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    const unsigned cores = (std::max)(1u, std::thread::hardware_concurrency());
    const unsigned threads = background ? (std::max)(1u, cores > 2 ? cores - 2 : 1u) : cores;
    const auto files = listShaderFiles(disc, folder);
    packages = files.size();
    state = State::Reading;

    // Packages are decompressed whole; a few at a time keeps memory bounded. Pixel shaders
    // compile as they are, vertex shaders as templates (xenos/vertex_templates.h).
    std::vector<std::vector<uint32_t>> pixelPrograms, vertexPrograms;
    std::unordered_set<uint64_t> seenPixel, seenVertex;
    std::mutex found;
    std::atomic<size_t> next{0}, unreadable{0};
    auto scan = [&] {
        if (background) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        std::vector<uint8_t> data;
        for (size_t i; !cancelRequested && (i = next.fetch_add(1)) < files.size();) {
            if (!readShaderFile(disc, files[i], data)) {
                ++unreadable;
            } else {
                auto pixel = extractShaders(data, false);
                auto vertex = extractShaders(data, true);
                std::lock_guard lock(found);
                for (auto& words : pixel)
                    if (seenPixel.insert(hashWords(words)).second) pixelPrograms.push_back(std::move(words));
                for (auto& words : vertex)
                    if (seenVertex.insert(hashWords(words)).second) vertexPrograms.push_back(std::move(words));
                shaders = pixelPrograms.size() + vertexPrograms.size();
            }
            ++packagesRead;
        }
    };
    std::vector<std::thread> scanners;
    for (unsigned i = 1; i < (std::min)(threads, 4u); ++i) scanners.emplace_back(scan);
    scan();
    for (auto& thread : scanners) thread.join();
    logf("[prepare] %zu packages (%zu unreadable), %zu pixel and %zu vertex shaders in %.1f s", files.size(),
         size_t(unreadable), pixelPrograms.size(), vertexPrograms.size(), (nowMs() - startedAt) / 1000.0);
    // LOLLIPOP_DUMP_DISC_VS=<file>: the disc's vertex shaders, for analysis.
    if (const char* vertexDump = std::getenv("LOLLIPOP_DUMP_DISC_VS"); vertexDump && !cancelRequested) {
        if (std::FILE* out = std::fopen(vertexDump, "wb")) {
            for (const auto& words : vertexPrograms) {
                const uint32_t count = uint32_t(words.size());
                std::fwrite(&count, 4, 1, out);
                std::fwrite(words.data(), 4, words.size(), out);
            }
            std::fclose(out);
        }
    }
    // LOLLIPOP_PREPARE_LIMIT=N: only the first N shaders of each kind (measurements).
    if (const char* limit = std::getenv("LOLLIPOP_PREPARE_LIMIT")) {
        const size_t count = size_t(atoll(limit));
        if (count < pixelPrograms.size()) pixelPrograms.resize(count);
        if (count < vertexPrograms.size()) vertexPrograms.resize(count);
    }
    shaders = pixelPrograms.size() + vertexPrograms.size();

    if (!cancelRequested && shaders) {
        state = State::Compiling;
        // Vertex templates first: there are few, and they cover the stalls that are left
        // once pixel shaders are prepared.
        if (!vertexPrograms.empty()) XenosBackend::saveVertexTemplates(vertexPrograms);
        const size_t vertexCount = vertexPrograms.size();
        std::vector<std::string> warmed;
        for (const auto type : {xenos::ShaderType::Vertex, xenos::ShaderType::Pixel}) {
            const auto& programs = type == xenos::ShaderType::Vertex ? vertexPrograms : pixelPrograms;
            if (cancelRequested || programs.empty()) continue;
            const size_t base = type == xenos::ShaderType::Vertex ? 0 : vertexCount;
            const auto result = XenosBackend::prepareShaders(
                programs, type, threads, background, cancelRequested,
                [base](size_t count, size_t) { done = base + count; });
            compiled += result.compiled;
            cached += result.cached;
            failed += result.failed;
            warmed.insert(warmed.end(), result.warmed.begin(), result.warmed.end());
        }
        // Then the game's own compiles in the cache (shaders the disc pass does not produce).
        if (!cancelRequested) {
            const size_t others = XenosBackend::warmCachedShaders(warmed, threads, background, cancelRequested);
            logf("[prepare] %zu more cached shaders handed to the driver", others);
        }
        logf("[prepare] %zu compiled, %zu cached, %zu failed, %.1f s total%s", size_t(compiled), size_t(cached),
             size_t(failed), (nowMs() - startedAt) / 1000.0, cancelRequested ? " (cancelled)" : "");
    }
    finishedAt = nowMs();
    state = cancelRequested ? State::Cancelled
          : (!files.empty() && unreadable == files.size()) || files.empty() ? State::Failed
                                                                            : State::Done;
    running = false;
}

}  // namespace

void setSource(std::shared_ptr<DiscImage> disc, const std::filesystem::path& folder) {
    std::lock_guard lock(sourceMutex);
    sourceDisc = std::move(disc);
    sourceFolder = folder;
}

bool start(bool background) {
    std::lock_guard lock(jobMutex);
    if (running) return false;
    std::shared_ptr<DiscImage> disc;
    std::filesystem::path folder;
    {
        std::lock_guard source(sourceMutex);
        disc = sourceDisc;
        folder = sourceFolder;
    }
    if (!disc && folder.empty()) return false;
    if (job.joinable()) job.join();
    cancelRequested = false;
    packages = packagesRead = shaders = done = compiled = cached = failed = 0;
    startedAt = nowMs();
    finishedAt = 0;
    state = State::Reading;
    running = true;
    job = std::thread(run, std::move(disc), std::move(folder), background);
    return true;
}

void cancel() { cancelRequested = true; }

Progress progress() {
    Progress result;
    result.state = state;
    result.packages = packages;
    result.packagesRead = packagesRead;
    result.shaders = shaders;
    result.done = done;
    result.compiled = compiled;
    result.cached = cached;
    result.failed = failed;
    const int64_t end = finishedAt ? int64_t(finishedAt) : nowMs();
    result.seconds = startedAt ? (end - startedAt) / 1000.0 : 0.0;
    return result;
}

void wait() {
    std::lock_guard lock(jobMutex);
    if (job.joinable()) job.join();
}

}  // namespace lc::gpu::shader_prepare
