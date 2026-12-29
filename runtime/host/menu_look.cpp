#include "host/menu_look.h"

#include "kernel/kernel.h"

#include <SDL3/SDL.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>
#include <utility>

namespace lc::host::menu_look {
namespace {

std::once_flag g_started;
std::atomic<const Art*> g_art{nullptr};
launcher_art::ReadFile g_read;

std::vector<uint8_t> readAll(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void load() {
    const auto folder = userDataDirectory() / "launcher";
    std::error_code error;
    if (g_read &&
        (!std::filesystem::exists(folder / "logo.png", error) || !std::filesystem::exists(folder / "menu.ttf", error))) {
        // The same step as "LollipopChainsaw --launcher-art", from the disc the game is running.
        std::string problem;
        const bool made = launcher_art::write(g_read, folder, problem);
        std::ofstream marker(folder / "ready", std::ios::binary | std::ios::trunc);
        marker << (made ? "complete" : problem) << '\n';
        logf("[menu] launcher look %s", made ? "made from the disc" : problem.c_str());
    }
    auto* result = new Art;
    result->font = readAll(folder / "menu.ttf");
    const auto logoText = (folder / "logo.png").u8string();
    const std::string logoPath(logoText.begin(), logoText.end());
    if (SDL_Surface* surface = SDL_LoadPNG(logoPath.c_str())) {
        if (SDL_Surface* rgba = SDL_ConvertSurface(surface, SDL_PIXELFORMAT_ABGR8888)) {  // bytes R, G, B, A
            result->logoWidth = rgba->w;
            result->logoHeight = rgba->h;
            result->logo.resize(size_t(rgba->w) * rgba->h * 4);
            for (int y = 0; y < rgba->h; ++y)
                std::memcpy(result->logo.data() + size_t(y) * rgba->w * 4,
                            static_cast<const uint8_t*>(rgba->pixels) + size_t(y) * rgba->pitch, size_t(rgba->w) * 4);
            SDL_DestroySurface(rgba);
        }
        SDL_DestroySurface(surface);
    }
    logf("[menu] launcher look: font %zu bytes, logo %dx%d", result->font.size(), result->logoWidth, result->logoHeight);
    g_art = result;
}

}  // namespace

void setSource(launcher_art::ReadFile read) { g_read = std::move(read); }

void start() {
    std::call_once(g_started, [] { std::thread(load).detach(); });
}

const Art* art() { return g_art.load(); }

}  // namespace lc::host::menu_look
