#include "host/settings_page.h"

#include "host/overlay.h"
#include "host/settings.h"
#include "host/trainer.h"
#include "kernel/kernel.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <functional>
#include <mutex>
#include <utility>
#include <map>
#include <vector>

namespace lc::audio {
void setOutputVolume(float volume);
}

namespace lc::host::settings_page {
namespace {

enum class Kind { Toggle, Choice, Action };

struct Item {
    const char* page;
    const char* label;
    Kind kind;
    std::vector<std::string> choices;
    std::function<int(const Settings&)> get;     // toggles and choices
    std::function<void(Settings&, int)> set;     // on the command processor thread
    std::function<bool()> run;                   // actions
    bool live = false;                           // set applies at once on any thread (cheats)
    int defaultChoice = 0;
};

// The choice closest to `value` among `values` (a value from the ini file may lie between).
template <typename T>
int nearest(const std::vector<T>& values, T value) {
    int best = 0;
    for (int i = 1; i < int(values.size()); ++i)
        if (std::fabs(double(values[i]) - double(value)) < std::fabs(double(values[best]) - double(value))) best = i;
    return best;
}

Item toggle(const char* page, const char* label, bool Settings::*field) {
    Item item{page, label, Kind::Toggle, {"Off", "On"}};
    item.get = [field](const Settings& s) { return (s.*field) ? 1 : 0; };
    item.set = [field](Settings& s, int v) { s.*field = v != 0; };
    return item;
}

template <typename T>
Item choice(const char* page, const char* label, T Settings::*field, std::vector<T> values, std::vector<std::string> labels) {
    Item item{page, label, Kind::Choice, std::move(labels)};
    item.get = [field, values](const Settings& s) { return nearest(values, s.*field); };
    item.set = [field, values](Settings& s, int v) { s.*field = values[size_t(v)]; };
    return item;
}

// Values from `first` to `last` in `step`s, labelled with `format` (one %d); with `zero`, a 0
// choice labelled so comes first (the HDR levels' "Auto").
Item range(const char* page, const char* label, int Settings::*field, int first, int last, int step, const char* format,
           const char* zero = nullptr) {
    std::vector<int> values;
    std::vector<std::string> labels;
    if (zero && first > 0) {
        values.push_back(0);
        labels.push_back(zero);
    }
    for (int v = first; v <= last; v += step) {
        values.push_back(v);
        char text[32];
        if (v == 0 && zero) std::snprintf(text, sizeof(text), "%s", zero);
        else std::snprintf(text, sizeof(text), format, v);
        labels.push_back(text);
    }
    return choice(page, label, field, std::move(values), std::move(labels));
}

Item cheat(const char* page, const char* label, std::atomic<bool>& flag) {
    Item item{page, label, Kind::Toggle, {"Off", "On"}};
    item.get = [&flag](const Settings&) { return flag.load() ? 1 : 0; };
    item.set = [&flag](Settings&, int v) { flag = v != 0; };
    item.live = true;
    return item;
}

Item action(const char* page, const char* label, const char* valueText, std::function<bool()> run) {
    Item item{page, label, Kind::Action, {valueText}};
    item.run = std::move(run);
    return item;
}

// A cheat that needs the game's economy data (a loaded save in gameplay).
bool request(uint32_t actions, bool needsEconomy) {
    const auto state = trainer::status();
    if (!state.ready || (needsEconomy && !state.economy)) return false;
    trainer::request(actions);
    return true;
}

bool openMenu(int section) {
    overlay::openFromGame(section);
    return true;
}

std::vector<Item> buildItems() {
    std::vector<Item> items;
    auto add = [&](Item item) { items.push_back(std::move(item)); };

    // Display.
    add(toggle("Display", "Fullscreen", &Settings::fullscreen));
    add(toggle("Display", "VSync", &Settings::vsync));
    add(choice<int>("Display", "Frame rate limit", &Settings::frameRateLimit, {30, 60, 120, 144, 165, 240, -1, 0},
                    {"30 (original)", "60", "120", "144", "165", "240", "Match display", "Unlimited"}));
    add(toggle("Display", "FPS counter", &Settings::showFps));
    add(choice<float>("Display", "Aspect ratio", &Settings::aspectRatio, {16.0f / 9.0f, 21.0f / 9.0f, 32.0f / 9.0f, 0.0f},
                      {"16:9", "21:9", "32:9", "Fit screen"}));
    add(choice<float>("Display", "Resolution (restart)", &Settings::resolutionScale, {1.0f, 1.5f, 2.0f, 3.0f, 4.0f},
                      {"720p", "1080p", "1440p", "4K", "5K"}));
    {
        Item filter{"Display", "Upscaling", Kind::Choice, {"Bicubic", "Bilinear"}};
        filter.get = [](const Settings& s) { return s.upscaleBicubic ? 0 : 1; };
        filter.set = [](Settings& s, int v) { s.upscaleBicubic = v == 0; };
        add(std::move(filter));
    }

    // Graphics.
    add(choice<int>("Graphics", "MSAA (restart)", &Settings::msaa, {2, 4, 8}, {"2x", "4x", "8x"}));
    add(choice<int>("Graphics", "Texture filtering", &Settings::anisotropy, {1, 2, 4, 8, 16}, {"Off", "2x", "4x", "8x", "16x"}));
    add(range("Graphics", "Sharpening", &Settings::sharpening, 0, 100, 10, "%d%%", "Off"));
    add(range("Graphics", "Scene haze", &Settings::sceneHaze, 0, 100, 10, "%d%%"));
    add(range("Graphics", "Brightness", &Settings::brightness, 50, 150, 5, "%d%%"));
    add(range("Graphics", "Field of view", &Settings::fieldOfView, 75, 150, 5, "%d%%"));
    add(toggle("Graphics", "Stable bloom", &Settings::stableBloom));

    // Lighting (ambient occlusion).
    add(toggle("Lighting", "Ambient occlusion", &Settings::ambientOcclusion));
    add(range("Lighting", "AO strength", &Settings::aoStrength, 0, 200, 10, "%d%%"));
    add(choice<int>("Lighting", "AO radius", &Settings::aoRadius, {10, 20, 40, 60, 80, 100, 120, 160, 200, 250, 300, 400},
                    {"10", "20", "40", "60", "80", "100", "120", "160", "200", "250", "300", "400"}));
    add(toggle("Lighting", "Indirect light", &Settings::indirectLight));

    // HDR.
    add(toggle("HDR", "HDR", &Settings::hdr));
    add(range("HDR", "HDR peak", &Settings::hdrPeakNits, 400, 4000, 200, "%d nits", "Auto"));
    add(range("HDR", "HDR paper white", &Settings::hdrPaperWhiteNits, 80, 400, 20, "%d nits", "Auto"));
    add(range("HDR", "HDR highlights", &Settings::hdrHighlights, 0, 200, 10, "%d%%"));

    // Sound and controls (at most 7 items per page: the movie has 7 rows).
    add(range("Sound & Controls", "Volume", &Settings::volume, 0, 100, 5, "%d%%"));
    add(toggle("Sound & Controls", "Mute", &Settings::mute));
    add(choice<int>("Sound & Controls", "Speakers", &Settings::speakers, {0, 2}, {"Auto (5.1)", "Stereo"}));
    add(range("Sound & Controls", "Rumble", &Settings::rumble, 0, 100, 10, "%d%%", "Off"));
    add(range("Sound & Controls", "Stick deadzone", &Settings::stickDeadzone, 0, 30, 5, "%d%%", "Off"));
    {
        std::vector<float> values;
        std::vector<std::string> labels;
        for (int tenth = 2; tenth <= 30; ++tenth) {
            values.push_back(tenth / 10.0f);
            char text[8];
            std::snprintf(text, sizeof(text), "%.1f", tenth / 10.0);
            labels.push_back(text);
        }
        add(choice<float>("Sound & Controls", "Mouse speed", &Settings::mouseSensitivity, values, labels));
    }
    add(toggle("Sound & Controls", "Invert mouse Y", &Settings::invertMouseY));

    // Game.
    add(toggle("Game", "Pause in background", &Settings::pauseInBackground));
    add(toggle("Game", "Mute in background", &Settings::muteInBackground));
    add(toggle("Game", "Skip intro movies", &Settings::skipIntro));
    add(toggle("Game", "Thong Mode", &Settings::thongMode));
    add(toggle("Game", "Update check", &Settings::updateCheck));

    // Cheats (kept in the ini; money, purchases and unlocks persist through autosave).
    add(cheat("Cheats", "Unlimited health", trainer::health));
    add(cheat("Cheats", "Full special meter", trainer::special));
    add(cheat("Cheats", "Unlimited medals", trainer::money));
    add(cheat("Cheats", "Unlimited tickets", trainer::tickets));
    add(cheat("Cheats", "One-hit kills", trainer::oneHit));
    add(cheat("Cheats", "All stages", trainer::stages));
    add(action("Cheats", "Disable all cheats", "Apply", [] {
        trainer::disable();
        return true;
    }));

    // Unlocks: applied when gameplay resumes, kept by the next autosave.
    add(action("Unlocks", "Max medals", "Apply", [] { return request(trainer::Funds, true); }));
    add(action("Unlocks", "Max upgrades", "Apply", [] { return request(trainer::Upgrades, true); }));
    add(action("Unlocks", "All techniques", "Apply", [] { return request(trainer::Techniques, true); }));
    add(action("Unlocks", "All shop items", "Apply", [] { return request(trainer::Shop, true); }));
    add(action("Unlocks", "Outfits, music & art", "Apply", [] { return request(trainer::Cosmetics, true); }));
    add(action("Unlocks", "Refill tickets", "Apply", [] { return request(trainer::Tickets, false); }));
    add(action("Unlocks", "Unlock everything", "Apply", [] {
        return request(trainer::Funds | trainer::Upgrades | trainer::Techniques | trainer::Shop | trainer::Cosmetics |
                           trainer::Tickets,
                       true);
    }));

    // The rest of the F1 menu (key bindings, shader preparation, updates).
    add(action("More", "Controls & keys", "Open", [] { return openMenu(3); }));
    add(action("More", "Shader preparation", "Open", [] { return openMenu(1); }));
    add(action("More", "Updates", "Open", [] { return openMenu(5); }));
    add(action("More", "All settings", "Open", [] { return openMenu(0); }));

    const Settings defaults;
    for (Item& item : items)
        if (item.kind != Kind::Action) item.defaultChoice = item.live ? 0 : item.get(defaults);
    // The movie has 7 rows per page: an eighth item would never show.
    std::map<std::string, int> perPage;
    for (const auto& item : items)
        if (++perPage[item.page] == 8) logf("[options] page %s has more than 7 items", item.page);
    return items;
}

const std::vector<Item>& items() {
    static const std::vector<Item> list = buildItems();
    return list;
}

std::mutex g_mutex;
std::atomic<bool> g_saveCheats{false};  // a cheat was switched: written to the ini by applyPending
std::vector<std::pair<int, int>> g_pending;  // item, choice (oldest first)

// Side effects the F1 menu also performs when these change.
void afterChange(const Item& item, const Settings& s, HWND window) {
    const std::string label = item.label;
    if (label == "Fullscreen" && window) PostMessageW(window, overlay::kMessageFullscreen, s.fullscreen, 0);
    if (label == "Volume" || label == "Mute") audio::setOutputVolume(s.mute ? 0.0f : s.volume / 100.0f);
}

std::string clean(const std::string& text) {
    std::string out = text;
    for (char& c : out)
        if (c == '|' || c == '~') c = '/';
    return out;
}

}  // namespace

int itemCount() { return int(items().size()); }

std::string encode() {
    std::string out;
    for (const Item& item : items()) {
        if (!out.empty()) out += '|';
        out += clean(item.page) + '~' + clean(item.label) + '~';
        out += item.kind == Kind::Toggle ? 't' : item.kind == Kind::Choice ? 'c' : 'a';
        out += '~' + std::to_string(item.defaultChoice);
        for (const std::string& c : item.choices) out += '~' + clean(c);
    }
    return out;
}

int value(int index) {
    if (index < 0 || index >= itemCount()) return -1;
    const Item& item = items()[size_t(index)];
    if (item.kind == Kind::Action) return -1;
    {
        std::lock_guard lock(g_mutex);
        for (auto it = g_pending.rbegin(); it != g_pending.rend(); ++it)
            if (it->first == index) return it->second;
    }
    return item.get(settings());
}

bool change(int index, int choice) {
    if (index < 0 || index >= itemCount()) return false;
    const Item& item = items()[size_t(index)];
    if (item.kind == Kind::Action || choice < 0 || choice >= int(item.choices.size())) return false;
    if (item.live) {
        item.set(editableSettings(), choice);  // touches only its own flag
        g_saveCheats = true;
        return true;
    }
    std::lock_guard lock(g_mutex);
    g_pending.emplace_back(index, choice);
    return true;
}

bool activate(int index) {
    if (index < 0 || index >= itemCount()) return false;
    const Item& item = items()[size_t(index)];
    const bool ran = item.kind == Kind::Action && item.run && item.run();
    if (ran && std::string(item.page) == "Cheats") g_saveCheats = true;  // Disable all cheats
    return ran;
}

void applyPending(HWND window) {
    const bool cheats = g_saveCheats.exchange(false);
    std::vector<std::pair<int, int>> pending;
    {
        std::lock_guard lock(g_mutex);
        if (g_pending.empty() && !cheats) return;
        pending.swap(g_pending);
    }
    Settings& s = editableSettings();
    for (const auto& [index, choice] : pending) {
        const Item& item = items()[size_t(index)];
        item.set(s, choice);
        afterChange(item, s, window);
        logf("[options] %s: %s", item.label, item.choices[size_t(choice)].c_str());
    }
    saveSettings();
}

}  // namespace lc::host::settings_page
