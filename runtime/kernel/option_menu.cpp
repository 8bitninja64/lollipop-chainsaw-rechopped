// Options > Recomp Settings: the recomp's settings as a page of the game's own Options screen,
// the way the other recomps put theirs in the game's menu.
//
// The Options screen is a Scaleform movie (package UIScane_Option, ASH_UI_OptionMenu: GFX
// version 8, 67,628 bytes on this disc). Its rows live in sprite 88: each row is a label
// clip (but_*, sprite 30 for Subtitles: frames "def"/"focus"), a value clip (*_vol) and
// invisible CLIK buttons on a grid (hit_* at x -306, hit_*_1/_2 at -237/-375; rows 67 apart,
// Subtitles at y 70, Default/OK/Cancel at 203). CLIK moves focus between them spatially;
// each hit button's focusIn calls MovFocus_*, which sets mSelectCursor, A runs
// SelectButton_Push, and left/right move the focus to a side button whose focusIn changes
// a volume or puts the focus back.
//
// When Scaleform opens that movie (sub_82B0CF50 returns a GMemoryFile: +8 data, +12 size,
// +16 position), the file is pointed at a copy with one more DoAction in sprite 88's third
// frame, after the frame script that defines the row functions: rcsData (the settings,
// host/settings_page.cpp) and the page script (tools/option_menu.as, compiled into
// option_menu_script.inc). The script adds a "Recomp Settings" row; A on it turns the rows
// into the recomp's settings (row 0 picks the page) until OK, Back or B. Its calls come here
// through PlayMenuSoundCue (ProcessEvent, script_trace.cpp). Nothing changes on disc; the copy
// is made from the player's own data at run time.
#include "option_menu.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

#include "host/settings_page.h"
#include "kernel.h"
#include "memory.h"
#include "../guest/host.h"

using namespace lc;

namespace {

constexpr const char* kMovieUrl = "UIScane_Option/ASH_UI_OptionMenu";
constexpr uint16_t kRowsSprite = 88;
constexpr int kRowsFrame = 3;  // insert after this frame's actions (before its ShowFrame)

// DoAction body (ActionScript 2 bytecode) from tools/option_menu_as.py.
#include "option_menu_script.inc"

std::mutex g_mutex;
uint32_t g_original = 0, g_originalSize = 0;  // the movie the copy was made from
uint32_t g_patched = 0, g_patchedSize = 0, g_patchedCapacity = 0;  // guest copy (kernel heap)
std::atomic<int> g_query{-1};  // item whose value the next ASHUS_GetGameBGMVolume returns

uint32_t le32(const uint8_t* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
void putLe32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}

std::vector<uint8_t> pageScript() {
    if (const char* path = getenv("LOLLIPOP_OPTMENU_AS")) {  // development: compiler output
        if (FILE* in = fopen(path, "rb")) {
            std::vector<uint8_t> bytes;
            uint8_t buffer[4096];
            size_t n;
            while ((n = fread(buffer, 1, sizeof(buffer), in)) > 0) bytes.insert(bytes.end(), buffer, buffer + n);
            fclose(in);
            return bytes;
        }
    }
    return std::vector<uint8_t>(std::begin(kRowScript), std::end(kRowScript));
}

// The DoAction body: rcsData = "<settings>"; then the page script.
std::vector<uint8_t> actions() {
    std::string data = host::settings_page::encode();
    for (char& c : data)
        if (c == 0) c = ' ';
    std::vector<uint8_t> push = {0};  // Push: string "rcsData", string data
    const char* name = "rcsData";
    push.insert(push.end(), name, name + strlen(name) + 1);
    push.push_back(0);
    push.insert(push.end(), data.begin(), data.end());
    push.push_back(0);
    if (push.size() > 0xFFFF) return {};
    std::vector<uint8_t> out = {0x96, uint8_t(push.size()), uint8_t(push.size() >> 8)};
    out.insert(out.end(), push.begin(), push.end());
    out.push_back(0x1D);  // SetVariable
    const std::vector<uint8_t> script = pageScript();
    out.insert(out.end(), script.begin(), script.end());
    return out;
}
// Reads one tag header at `at`: code, body offset and body length. False past `end`.
bool readTag(const std::vector<uint8_t>& swf, size_t at, size_t end, uint16_t& code, size_t& body, size_t& length) {
    if (at + 2 > end) return false;
    const uint16_t header = uint16_t(swf[at] | swf[at + 1] << 8);
    code = header >> 6;
    length = header & 0x3F;
    body = at + 2;
    if (length == 0x3F) {
        if (body + 4 > end) return false;
        length = le32(&swf[body]);
        body += 4;
    }
    return body + length <= end;
}

// The movie with the row script inserted, or empty if its layout is not the expected one.
std::vector<uint8_t> patchMovie(std::vector<uint8_t> swf) {
    if (swf.size() < 32 || memcmp(swf.data(), "GFX", 3) != 0 || swf[3] != 8 || le32(&swf[4]) != swf.size()) return {};
    const size_t rectBytes = (5 + 4 * (swf[8] >> 3) + 7) / 8;
    size_t at = 8 + rectBytes + 4;
    uint16_t code;
    size_t body, length;
    while (readTag(swf, at, swf.size(), code, body, length) && code != 0) {
        if (code == 39 && length >= 4 && (swf[body] | swf[body + 1] << 8) == kRowsSprite && body - at == 6) {
            // Sprite 88 (long tag header): insert before its third ShowFrame.
            int frames = 0;
            size_t inner = body + 4;
            uint16_t innerCode;
            size_t innerBody, innerLength;
            while (readTag(swf, inner, body + length, innerCode, innerBody, innerLength) && innerCode != 0) {
                if (innerCode == 1 && ++frames == kRowsFrame) {
                    const std::vector<uint8_t> script = actions();
                    if (script.empty()) return {};
                    std::vector<uint8_t> tag = {uint8_t((12 << 6 | 0x3F) & 0xFF), uint8_t((12 << 6) >> 8), 0, 0, 0, 0};
                    putLe32(&tag[2], uint32_t(script.size()));
                    tag.insert(tag.end(), script.begin(), script.end());
                    swf.insert(swf.begin() + ptrdiff_t(inner), tag.begin(), tag.end());
                    putLe32(&swf[at + 2], uint32_t(length + tag.size()));
                    putLe32(&swf[4], uint32_t(swf.size()));
                    return swf;
                }
                inner = innerBody + innerLength;
            }
            return {};
        }
        at = body + length;
    }
    return {};
}

}  // namespace

namespace lc::option_menu {

bool enabled() {
    static const bool on = [] {
        const char* value = getenv("LOLLIPOP_RECOMP_OPTIONS");
        return !(value && strcmp(value, "0") == 0);
    }();
    return on;
}

bool beforeSoundCue(uint32_t params) {
    if (!params) return false;
    const uint32_t cue = load32(params);
    const int item = int(cue & 0xFFFFFF);
    switch (cue & 0xFF000000) {
    case kChangeCue:
        // The game's move sound; a change it refuses, its cancel sound.
        store32(params, host::settings_page::change(item >> 8, item & 0xFF) ? 5 : 3);
        return false;
    case kActionCue: {
        const bool ran = host::settings_page::activate(item);
        logf("[options] action %d %s", item, ran ? "run" : "refused");
        store32(params, ran ? 1 : 3);  // select or cancel
        return false;
    }
    case kQueryCue:
        g_query = item;
        return true;
    default:
        return false;
    }
}

void afterQueryAnswer(uint32_t params) {
    const int item = g_query.exchange(-1);
    if (item < 0 || !params) return;
    // The result is the function's only property, at offset 0: a float (the volume, 10.0 =
    // full), which Scaleform hands to ActionScript as a number.
    const float answer = float(host::settings_page::value(item));
    uint32_t bits;
    memcpy(&bits, &answer, sizeof(bits));
    store32(params, bits);
}

}  // namespace lc::option_menu

// Scaleform's open-by-URL (GFxLoader through the UE3 file opener, vtable +12): returns the
// GFile the movie is parsed from (opened twice: format detection, then loading).
LC_OVERRIDE(82B0CF50) {
    const uint32_t url = ctx.r4.u32;
    __imp__sub_82B0CF50(ctx, base);
    const uint32_t file = ctx.r3.u32;
    if (!file || !url || !option_menu::enabled()) return;
    const std::string path = loadString(url, 256);
    const size_t suffix = strlen(kMovieUrl);
    if (path.size() < suffix || path.compare(path.size() - suffix, suffix, kMovieUrl) != 0) return;
    const uint32_t data = load32(file + 8), size = load32(file + 12);
    if (!data || size < 32 || size > 0x400000 || load32(file + 16) != 0) return;

    std::lock_guard<std::mutex> lock(g_mutex);
    static const bool development = getenv("LOLLIPOP_OPTMENU_AS") != nullptr;  // re-read on every open
    if (development || data != g_original || size != g_originalSize || !g_patched) {
        std::vector<uint8_t> movie(size);
        memcpy(movie.data(), lc::memory->host(data), size);
        const std::vector<uint8_t> patched = patchMovie(std::move(movie));
        if (patched.empty()) {
            static bool reported = false;
            if (!reported) logf("[options] %s: unexpected movie layout (%u bytes), no Recomp Settings page", path.c_str(), size);
            reported = true;
            return;
        }
        if (patched.size() > g_patchedCapacity) {
            g_patched = lc::memory->allocateKernel(uint32_t(patched.size()), 16);
            if (!g_patched) return;
            g_patchedCapacity = uint32_t(patched.size());
        }
        memcpy(lc::memory->host(g_patched), patched.data(), patched.size());
        g_patchedSize = uint32_t(patched.size());
        g_original = data;
        g_originalSize = size;
        logf("[options] Recomp Settings page added to the Options movie (%u -> %u bytes)", size, g_patchedSize);
    }
    store32(file + 8, g_patched);
    store32(file + 12, g_patchedSize);
}
