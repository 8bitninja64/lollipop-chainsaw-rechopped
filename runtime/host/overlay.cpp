#include "host/overlay.h"

#include "host/gamepad.h"
#include "host/input.h"
#include "host/settings.h"
#include "host/settings_page.h"
#include "host/aspect.h"
#include "host/trainer.h"
#include "host/update_check.h"
#include "gpu/shader_prepare.h"
#include "kernel/kernel.h"
#include "kernel/control.h"

#include <imgui.h>
#include <backends/imgui_impl_dx11.h>
#ifdef _WIN32
#include <backends/imgui_impl_win32.h>
#else
#include <SDL3/SDL.h>
#include <backends/imgui_impl_sdl3.h>
#include "platform/window_sdl.h"
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
#endif

namespace lc::audio {
void setOutputVolume(float volume);
}

namespace lc::host::overlay {
namespace {

// ImGui is driven from two threads: the window thread feeds it messages, the
// command processor thread builds and draws frames. This lock serializes them. It is
// recursive: ImGui's message handler re-enters the window procedure (ReleaseCapture on a
// mouse button release sends WM_CAPTURECHANGED), which locked it twice and threw.
std::recursive_mutex g_mutex;
std::atomic<bool> g_open{false};
std::atomic<bool> g_holdInput{false};  // after closing: pads stay away from the game until released
// Opened by Back+Start on the title's thread: the menu's own pad poll (command processor
// thread) may see that same press as new, so closing waits until the combo is released.
std::atomic<bool> g_comboLatched{false};
std::atomic<bool> g_paused{false};  // the menu paused the game since the last frame time
std::atomic<bool> g_initialized{false};
HWND g_window = nullptr;
ID3D11DeviceContext* g_context = nullptr;

// Key capture for rebinding: the control waiting for a key (-1 none).
std::atomic<int> g_capture{-1};
// Controller capture: the game control waiting for a controller button (-1 none). The
// button that chose "Change" must be released first; Esc or 8 seconds cancel.
std::atomic<int> g_padCapture{-1};
bool g_padCaptureArmed = false;
ULONGLONG g_padCaptureSince = 0;
std::atomic<bool> g_popupOpen{false};

enum Section { kDisplay, kGraphics, kAudio, kControls, kTrainer, kUpdate, kAbout, kSectionCount };
const char* kSectionNames[kSectionCount] = {"Display", "Graphics", "Audio", "Controls", "Cheats", "Update", "About"};
int g_section = 0;
// Two panes: choosing a section moves the highlight into its options; B
// (Backspace) moves it back to the list. Only Esc or Back+Start close the menu.
enum class Focus { None, Sections, Content };
Focus g_focusTo = Focus::Sections;

// Tenchu colours: charcoal panels, crimson accents, gold highlights.
const ImVec4 kCrimson(0.72f, 0.09f, 0.12f, 1.0f);
const ImVec4 kSteel(0.33f, 0.40f, 0.52f, 1.0f);
const ImVec4 kGold(0.95f, 0.76f, 0.30f, 1.0f);
ImFont* g_fontBody = nullptr;
ImFont* g_fontTitle = nullptr;
constexpr float kFontPx = 40.0f;  // rasterized large, scaled down to the window (stays sharp)

void setOpen(bool open) {
    if (g_open.exchange(open) == open) return;
    if (open) g_paused = true;
    logf("[menu] %s", open ? "opened" : "closed");
    g_focusTo = Focus::Sections;
    g_capture = -1;
    g_padCapture = -1;
    g_holdInput = true;  // the game gets the pads back once everything is released
    if (g_initialized) {
        std::lock_guard lock(g_mutex);
        ImGui::GetIO().ClearInputKeys();
        ImGui::GetIO().ClearInputMouse();
    }
    if (g_window) PostMessageW(g_window, kMessageMenu, open, 0);
}

void applyStyle() {
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 10;
    s.ChildRounding = 8;
    s.FrameRounding = 6;
    s.GrabRounding = 6;
    s.PopupRounding = 6;
    s.WindowBorderSize = 0;
    s.FrameBorderSize = 0;
    s.WindowPadding = ImVec2(18, 16);
    s.FramePadding = ImVec2(10, 6);
    s.ItemSpacing = ImVec2(10, 9);
    s.ScrollbarSize = 14;
    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg] = ImVec4(0.06f, 0.06f, 0.07f, 0.96f);
    c[ImGuiCol_ChildBg] = ImVec4(0.10f, 0.10f, 0.12f, 1.0f);
    c[ImGuiCol_PopupBg] = ImVec4(0.09f, 0.09f, 0.11f, 0.98f);
    c[ImGuiCol_Text] = ImVec4(0.95f, 0.94f, 0.92f, 1.0f);
    c[ImGuiCol_TextDisabled] = ImVec4(0.58f, 0.58f, 0.62f, 1.0f);
    c[ImGuiCol_FrameBg] = ImVec4(0.17f, 0.17f, 0.20f, 1.0f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.24f, 0.24f, 0.28f, 1.0f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.30f, 0.30f, 0.35f, 1.0f);
    c[ImGuiCol_CheckMark] = kGold;
    c[ImGuiCol_SliderGrab] = kCrimson;
    c[ImGuiCol_SliderGrabActive] = ImVec4(0.92f, 0.20f, 0.22f, 1.0f);
    c[ImGuiCol_Button] = ImVec4(0.20f, 0.20f, 0.24f, 1.0f);
    c[ImGuiCol_ButtonHovered] = kSteel;
    c[ImGuiCol_ButtonActive] = kCrimson;
    c[ImGuiCol_Header] = ImVec4(0.22f, 0.22f, 0.27f, 1.0f);
    c[ImGuiCol_HeaderHovered] = kSteel;
    c[ImGuiCol_HeaderActive] = kCrimson;
    c[ImGuiCol_Separator] = ImVec4(0.30f, 0.30f, 0.36f, 1.0f);
    c[ImGuiCol_NavHighlight] = kGold;
    c[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
}

// The system UI font (nothing to ship), else ImGui's built-in one.
void loadFonts() {
    ImGuiIO& io = ImGui::GetIO();
    auto load = [&](std::initializer_list<const char*> paths, float px) -> ImFont* {
        for (const char* path : paths)
            if (std::filesystem::exists(path))
                if (ImFont* font = io.Fonts->AddFontFromFileTTF(path, px)) return font;
        return nullptr;
    };
#ifdef _WIN32
    g_fontBody = load({"C:/Windows/Fonts/segoeui.ttf"}, kFontPx);
#else
    g_fontBody = load({"/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf", "/usr/share/fonts/noto/NotoSans-Regular.ttf",
                       "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf",
                       "/usr/share/fonts/dejavu/DejaVuSans.ttf"},
                      kFontPx);
#endif
    if (!g_fontBody) {
        ImFontConfig config;
        config.SizePixels = 13;
        g_fontBody = io.Fonts->AddFontDefault(&config);
    }
#ifdef _WIN32
    g_fontTitle = load({"C:/Windows/Fonts/seguibl.ttf", "C:/Windows/Fonts/segoeuib.ttf"}, kFontPx * 1.4f);
#else
    g_fontTitle = load({"/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf", "/usr/share/fonts/noto/NotoSans-Bold.ttf",
                        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
                        "/usr/share/fonts/dejavu/DejaVuSans-Bold.ttf"},
                       kFontPx * 1.4f);
#endif
    if (!g_fontTitle) g_fontTitle = g_fontBody;
    io.FontDefault = g_fontBody;
}

// ---- Controllers --------------------------------------------------------------------
// Pads drive the menu as ImGui keyboard navigation; Back + Start toggles it.
constexpr uint16_t kUp = 0x0001, kDown = 0x0002, kLeft = 0x0004, kRight = 0x0008, kStart = 0x0010, kBack = 0x0020,
                   kShoulderL = 0x0100, kShoulderR = 0x0200, kA = 0x1000, kB = 0x2000;
uint16_t g_padHeld = 0, g_padPressed = 0;

// Assigns a controller button to a game control; the control that had it takes the old one.
void assignPadButton(int control, int input) {
    int count = 0;
    const char* const* names = controllerControls(count);
    if (control < 0 || control >= count || input < 0 || input >= count) return;
    auto& pad = editableSettings().pad;
    auto current = [&](int c) {
        const auto it = pad.find(names[c]);
        return it != pad.end() ? it->second : std::string(names[c]);
    };
    const std::string previous = current(control);
    for (int other = 0; other < count; ++other)
        if (other != control && current(other) == names[input]) pad[names[other]] = previous;
    pad[names[control]] = names[input];
    reloadControllerMapping();
    saveSettings();
}

// While capturing, the first controller button pressed after all were released.
void pollPadCapture(uint32_t pressedInputs) {
    const int control = g_padCapture;
    if (control < 0) return;
    if (GetTickCount64() - g_padCaptureSince > 8000) {
        g_padCapture = -1;
        return;
    }
    if (!g_padCaptureArmed) {
        g_padCaptureArmed = pressedInputs == 0;
        return;
    }
    for (int input = 0; input < 32; ++input)
        if (pressedInputs & (1u << input)) {
            assignPadButton(control, input);
            g_padCapture = -1;
            return;
        }
}

void pollPads() {
    uint16_t held = 0;
    // Automated runs drive controller 1 from the control file.
    if (control::active()) {
        const auto pad = control::pad();
        held = pad.buttons;
        if (pad.thumbs[1] > 16000) held |= kUp;
        if (pad.thumbs[1] < -16000) held |= kDown;
        if (pad.thumbs[0] < -16000) held |= kLeft;
        if (pad.thumbs[0] > 16000) held |= kRight;
    }
    // The menu reads the physical buttons: a remapping cannot lock it out.
    uint32_t inputs = 0;
    if (control::active()) {
        const auto pad = control::pad();
        VirtualPad scripted;
        scripted.buttons = pad.buttons;
        scripted.leftTrigger = pad.leftTrigger;
        scripted.rightTrigger = pad.rightTrigger;
        inputs |= controllerInputs(scripted);
    }
    for (uint32_t user = 0; user < 4; ++user) {
        VirtualPad pad;
        if (!gamepadRawState(user, pad)) continue;
        inputs |= controllerInputs(pad);
        uint16_t buttons = pad.buttons;
        // The left stick navigates like the D-pad.
        if (pad.thumbs[1] > 16000) buttons |= kUp;
        if (pad.thumbs[1] < -16000) buttons |= kDown;
        if (pad.thumbs[0] < -16000) buttons |= kLeft;
        if (pad.thumbs[0] > 16000) buttons |= kRight;
        held |= buttons;
    }
    // A button being assigned does not navigate, nor does it after the assignment until
    // every button is released (else the press also counted as B = back).
    static bool waitRelease = false;
    if (g_padCapture >= 0) {
        pollPadCapture(inputs);
        if (g_padCapture < 0) waitRelease = true;
        held = 0;
    } else if (waitRelease) {
        if (!held && !inputs) waitRelease = false;
        held = 0;
    }
    static uint16_t last = 0;
    const uint16_t pressed = held & ~last;
    last = held;
    if (g_holdInput && !held) g_holdInput = false;
    // Opening is handled where the game reads the pads (filterGamePad): the game must
    // not see the Start of the combo. Closing happens here, while the game is paused.
    if (g_comboLatched && !(held & (kBack | kStart))) g_comboLatched = false;
    if (g_open && !g_comboLatched && (held & (kBack | kStart)) == (kBack | kStart) && (pressed & (kBack | kStart))) {
        setOpen(false);
        g_padHeld = 0;
        return;
    }
    g_padPressed = g_open ? pressed : 0;
    g_padHeld = g_open ? held : 0;
}

void feedNavigation() {
    static uint16_t previous = 0;
    ImGuiIO& io = ImGui::GetIO();
    const uint16_t changed = g_padHeld ^ previous;
    auto key = [&](uint16_t bit, ImGuiKey imguiKey) {
        if (changed & bit) io.AddKeyEvent(imguiKey, (g_padHeld & bit) != 0);
    };
    key(kUp, ImGuiKey_UpArrow);
    key(kDown, ImGuiKey_DownArrow);
    key(kLeft, ImGuiKey_LeftArrow);
    key(kRight, ImGuiKey_RightArrow);
    key(kA, ImGuiKey_Space);   // activate / toggle
    key(kB, ImGuiKey_Escape);  // cancel
    previous = g_padHeld;
}

// ---- Sections ------------------------------------------------------------------------
// Entering a section's options focuses its first control: called right before it (text
// cannot take focus, so a request at the top of a page that starts with text was lost).
void focusFirstOption() {
    if (g_focusTo != Focus::Content) return;
    ImGui::SetKeyboardFocusHere();
    g_focusTo = Focus::None;
}
void drawFps(float fps) {
    ImGui::SetNextWindowPos(ImVec2(8, 8), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.45f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
    if (ImGui::Begin("##fps", nullptr, flags)) ImGui::Text("%.0f fps", fps);
    ImGui::End();
}

bool drawDisplay(Settings& st) {
    bool changed = false;
    bool fullscreen = st.fullscreen;
    focusFirstOption();
    if (ImGui::Checkbox("Fullscreen (Alt+Enter / F11)", &fullscreen)) {
        st.fullscreen = fullscreen;
        PostMessageW(g_window, kMessageFullscreen, fullscreen, 0);
        changed = true;
    }
    static const std::pair<int, const char*> rates[] = {{30, "30 (original)"}, {60, "60"},   {120, "120"},
                                                        {144, "144"},          {165, "165"}, {240, "240"},
                                                        {-1, "Match display"}, {0, "Unlimited"}};
    const char* current = "Custom";
    for (const auto& [value, label] : rates)
        if (value == st.frameRateLimit) current = label;
    static const int startRate = st.frameRateLimit;
    if (ImGui::BeginCombo("Frame rate limit", current)) {
        for (const auto& [value, label] : rates)
            if (ImGui::Selectable(label, value == st.frameRateLimit)) {
                st.frameRateLimit = value;
                changed = true;
            }
        ImGui::EndCombo();
    }
    if ((startRate == 30) != (st.frameRateLimit == 30))
        ImGui::TextColored(kGold, "Switching to or from 30 fps applies on the next start.");
    changed |= ImGui::Checkbox("VSync", &st.vsync);
    changed |= ImGui::Checkbox("Show FPS counter", &st.showFps);
    changed |= ImGui::SliderInt("Brightness", &st.brightness, 50, 150, st.brightness == 100 ? "100%% (original)" : "%d%%");
    ImGui::TextDisabled("F12 saves a screenshot to Pictures\\Lollipop Chainsaw.");
    // HDR10: switches live; needs Windows HDR ("Use HDR" in Display settings) on this monitor.
    changed |= ImGui::Checkbox("HDR", &st.hdr);
    if (st.hdr && !hdrAvailable())
        ImGui::TextColored(kGold, "This monitor is not in HDR mode: turn on \"Use HDR\" in Windows display settings.");
    if (st.hdr) {
        // 0 = auto: the display's peak and Windows' "SDR content brightness" (renderer.cpp).
        bool autoPeak = st.hdrPeakNits == 0;
        if (ImGui::Checkbox("Auto peak brightness", &autoPeak)) {
            st.hdrPeakNits = autoPeak ? 0 : std::clamp(hdrAutoPeakNits(), 400, 4000);
            changed = true;
        }
        if (autoPeak) {
            ImGui::SameLine();
            ImGui::TextDisabled("(display: %d nits)", hdrAutoPeakNits());
        } else {
            changed |= ImGui::SliderInt("Peak brightness (nits)", &st.hdrPeakNits, 400, 4000);
        }
        bool autoPaperWhite = st.hdrPaperWhiteNits == 0;
        if (ImGui::Checkbox("Auto paper white", &autoPaperWhite)) {
            st.hdrPaperWhiteNits = autoPaperWhite ? 0 : std::clamp(hdrAutoPaperWhiteNits(), 80, 400);
            changed = true;
        }
        if (autoPaperWhite) {
            ImGui::SameLine();
            ImGui::TextDisabled("(Windows SDR brightness: %d nits)", hdrAutoPaperWhiteNits());
        } else {
            changed |= ImGui::SliderInt("Paper white (nits)", &st.hdrPaperWhiteNits, 80, 400);
        }
        if (st.hdrPeakNits && st.hdrPaperWhiteNits > st.hdrPeakNits) st.hdrPaperWhiteNits = st.hdrPeakNits;
        // The 3D scene only: the HUD, menus and movies stay at paper white.
        changed |= ImGui::SliderInt("Highlights", &st.hdrHighlights, 0, 200, "%d%%");
    }
    // Enlarging the image to a bigger window (an internal resolution above it is averaged).
    static const char* const filters[] = {"Bicubic (sharper)", "Bilinear"};
    if (ImGui::BeginCombo("Upscaling filter", filters[st.upscaleBicubic ? 0 : 1])) {
        for (int i = 0; i < 2; ++i)
            if (ImGui::Selectable(filters[i], st.upscaleBicubic == (i == 0))) {
                st.upscaleBicubic = i == 0;
                changed = true;
            }
        ImGui::EndCombo();
    }
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextDisabled("Applied on the next start:");
    static const std::pair<float, const char*> scales[] = {
        {1.0f, "720p (1x)"}, {1.5f, "1080p (1.5x)"}, {2.0f, "1440p (2x)"}, {3.0f, "4K (3x)"}, {4.0f, "5K (4x)"}};
    const char* scale = scales[0].second;
    for (const auto& [value, label] : scales)
        if (value == st.resolutionScale) scale = label;
    if (ImGui::BeginCombo("Internal resolution", scale)) {
        for (const auto& [value, label] : scales)
            if (ImGui::Selectable(label, value == st.resolutionScale)) {
                st.resolutionScale = value;
                changed = true;
            }
        ImGui::EndCombo();
    }
    // Ultrawide (host/aspect.h): wider shapes show more at the sides; HUD and menus stay 16:9.
    static const std::pair<float, const char*> aspects[] = {
        {16.0f / 9.0f, "16:9 (original)"}, {21.0f / 9.0f, "21:9 (ultrawide)"}, {32.0f / 9.0f, "32:9 (super ultrawide)"},
        {0.0f, "Fit to screen"}};
    std::string aspectLabel = aspectRatioText(st.aspectRatio);
    for (const auto& [value, label] : aspects)
        if (aspectRatioText(value) == aspectLabel) aspectLabel = label;
    if (ImGui::BeginCombo("Aspect ratio", aspectLabel.c_str())) {
        for (const auto& [value, label] : aspects)
            if (ImGui::Selectable(label, aspectRatioText(value) == aspectRatioText(st.aspectRatio))) {
                st.aspectRatio = value;
                changed = true;
            }
        ImGui::EndCombo();
    }
    if (st.aspectRatio <= 0.0f) {
        const float monitor = monitorAspect();
        if (monitor > 0.0f)
            ImGui::TextDisabled("This screen: %.2f:1 (%s)", monitor,
                                monitor > 16.0f / 9.0f + 0.01f ? "wider than 16:9" : "16:9 picture");
    }
    static const int levels[] = {1, 2, 4, 8, 16};
    char anisotropy[16];
    snprintf(anisotropy, sizeof(anisotropy), st.anisotropy <= 1 ? "Off" : "%dx", st.anisotropy);
    if (ImGui::BeginCombo("Anisotropic filtering", anisotropy)) {
        for (int level : levels) {
            char label[16];
            snprintf(label, sizeof(label), level <= 1 ? "Off" : "%dx", level);
            if (ImGui::Selectable(label, level == st.anisotropy)) {
                st.anisotropy = level;
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

// Effects the original does not have (gpu/d3d11/post_effects.h): on the 3D scene only,
// before the HUD is drawn; they apply live.
// Compiling the disc's shaders ahead of play (gpu/shader_prepare.h).
void drawShaderPreparation() {
    namespace prep = gpu::shader_prepare;
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextColored(kGold, "Shader preparation");
    ImGui::TextWrapped("Compiles every shader on the disc once, so a stage does not stutter the first "
                       "time it shows new effects. About 15 minutes and 450 MB; it runs in the background "
                       "while you play (expect a little stutter until it finishes).");
    const auto p = prep::progress();
    const bool active = p.state == prep::State::Reading || p.state == prep::State::Compiling;
    if (active) {
        if (p.state == prep::State::Reading) {
            ImGui::ProgressBar(p.packages ? float(p.packagesRead) / float(p.packages) : 0.0f, ImVec2(-1, 0), "");
            ImGui::Text("Reading game packages: %zu of %zu (%zu shaders found)", p.packagesRead, p.packages, p.shaders);
        } else {
            char label[32];
            const float fraction = p.shaders ? float(p.done) / float(p.shaders) : 0.0f;
            std::snprintf(label, sizeof(label), "%d%%", int(fraction * 100));
            ImGui::ProgressBar(fraction, ImVec2(-1, 0), label);
            const double remaining = p.done ? p.seconds / double(p.done) * double(p.shaders - p.done) : 0.0;
            if (p.done > 100)
                ImGui::Text("Compiling: %zu of %zu shaders, about %d min left", p.done, p.shaders, int(remaining / 60 + 1));
            else
                ImGui::Text("Compiling: %zu of %zu shaders", p.done, p.shaders);
        }
        if (ImGui::Button("Cancel shader preparation")) prep::cancel();
        return;
    }
    if (p.state == prep::State::Done)
        ImGui::TextDisabled("Done in %d min: %zu compiled, %zu were already prepared%s.", int(p.seconds / 60 + 0.5),
                            p.compiled, p.cached, p.failed ? " (some failed)" : "");
    else if (p.state == prep::State::Cancelled)
        ImGui::TextDisabled("Cancelled. Starting again continues where it stopped.");
    else if (p.state == prep::State::Failed)
        ImGui::TextDisabled("The game's packages could not be read.");
    if (ImGui::Button(p.state == prep::State::Done ? "Prepare shaders again" : "Prepare shaders now")) prep::start(true);
}

bool drawGraphics(Settings& st) {
    bool changed = false;
    focusFirstOption();
    changed |= ImGui::Checkbox("Ambient occlusion", &st.ambientOcclusion);
    if (st.ambientOcclusion) {
        changed |= ImGui::SliderInt("Occlusion strength", &st.aoStrength, 0, 200, "%d%%");
        changed |= ImGui::SliderInt("Occlusion radius", &st.aoRadius, 10, 400, "%d units");
        changed |= ImGui::Checkbox("Indirect light (experimental)", &st.indirectLight);
    }
    ImGui::TextDisabled("Soft shadows in corners, under eaves and around objects on the ground.");
    changed |= ImGui::SliderInt("Sharpening", &st.sharpening, 0, 100, st.sharpening ? "%d%%" : "Off");
    changed |= ImGui::Checkbox("Stable bloom", &st.stableBloom);
    ImGui::TextDisabled("Above 720p internal resolution: bloom from the original footprint, no sparkle.");
    if (ImGui::SliderInt("Scene haze", &st.sceneHaze, 0, 100, st.sceneHaze == 100 ? "100%% (original)" : "%d%%")) {
        st.sceneHaze = (std::clamp)((st.sceneHaze + 5) / 10 * 10, 0, 100);  // 10% steps (one shader each)
        changed = true;
    }
    ImGui::TextDisabled("Lower shows more of the sharp picture under the stages' soft depth-of-field haze.");
    changed |= ImGui::SliderInt("Field of view", &st.fieldOfView, 75, 150,
                                st.fieldOfView == 100 ? "100%% (original)" : "%d%%");
    ImGui::TextDisabled("Gameplay camera only; cutscenes keep their framing.");
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextDisabled("Applied on the next start:");
    static const std::pair<int, const char*> msaa[] = {{2, "2x (original)"}, {4, "4x"}, {8, "8x"}};
    const char* samples = msaa[0].second;
    for (const auto& [value, label] : msaa)
        if (value == st.msaa) samples = label;
    if (ImGui::BeginCombo("Anti-aliasing (MSAA)", samples)) {
        for (const auto& [value, label] : msaa)
            if (ImGui::Selectable(label, value == st.msaa)) {
                st.msaa = value;
                changed = true;
            }
        ImGui::EndCombo();
    }
    if (st.msaa == 8 && st.resolutionScale >= 3) ImGui::TextDisabled("4x at internal resolutions of 4K and above.");
    drawShaderPreparation();
    return changed;
}

bool drawAudio(Settings& st) {
    bool changed = false;
    focusFirstOption();
    if (ImGui::SliderInt("Volume", &st.volume, 0, 100, "%d%%")) changed = true;
    if (ImGui::Checkbox("Mute", &st.mute)) changed = true;
    {
        int speakers = st.speakers == 2 ? 1 : 0;
        if (ImGui::Combo("Speakers", &speakers, "Auto (game's 5.1 mix)\0Stereo (headphones, TV)\0")) {
            st.speakers = speakers ? 2 : 0;
            changed = true;
        }
    }
    changed |= ImGui::Checkbox("Mute in background", &st.muteInBackground);
    changed |= ImGui::Checkbox("Pause in background", &st.pauseInBackground);
    if (changed) audio::setOutputVolume(st.mute ? 0.0f : st.volume / 100.0f);
    return changed;
}

const char* controlLabel(const char* name) {
    static const std::pair<const char*, const char*> labels[] = {
        {"move_up", "Move forward"}, {"move_down", "Move back"}, {"move_left", "Move left"},
        {"move_right", "Move right"}, {"walk", "Walk (hold)"}, {"a", "A (jump)"}, {"b", "B (draw sword)"},
        {"x", "X (attack)"}, {"y", "Y (reset view)"}, {"lb", "LB (item)"}, {"rb", "RB (crouch)"},
        {"lt", "LT (aid)"}, {"rt", "RT (strafe)"}, {"start", "Start"}, {"back", "Back"},
        {"dpad_up", "D-pad up"}, {"dpad_down", "D-pad down"}, {"dpad_left", "D-pad left"},
        {"dpad_right", "D-pad right"}, {"ls", "Left stick click"}, {"rs", "Right stick click"}};
    for (const auto& [key, label] : labels)
        if (!std::strcmp(key, name)) return label;
    return name;
}

bool drawControls(Settings& st) {
    bool changed = false;
    bool anyPad = false;
    for (uint32_t i = 0; i < 4; ++i) {
        const std::string name = gamepadName(i);
        if (name.empty()) continue;
        ImGui::Text("Controller %u: %s", i + 1, name.c_str());
        anyPad = true;
    }
    if (!anyPad) ImGui::TextDisabled("No controller connected (Xbox, PlayStation, Switch and most others work).");
    // Controller buttons (all controllers), by position on an Xbox pad.
    ImGui::TextUnformatted("Controller buttons:");
    int padCount = 0;
    const char* const* padControls = controllerControls(padCount);
    // Tables without their own scrolling: the pane scrolls, and every Change button is
    // a plain D-pad stop (a scrolling table is a child window the pad must enter first).
    if (ImGui::BeginTable("pad", 3, ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("control", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("button", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("change", ImGuiTableColumnFlags_WidthFixed);
        for (int i = 0; i < padCount; ++i) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(controlLabel(padControls[i]));
            ImGui::TableSetColumnIndex(1);
            if (g_padCapture == i) {
                ImGui::TextColored(kGold, "press a controller button (Esc cancels)");
            } else {
                const auto it = st.pad.find(padControls[i]);
                const std::string input = it != st.pad.end() ? it->second : padControls[i];
                int index = i;
                for (int j = 0; j < padCount; ++j)
                    if (input == padControls[j]) index = j;
                ImGui::TextUnformatted(controllerInputName(index));
            }
            ImGui::TableSetColumnIndex(2);
            ImGui::PushID(1000 + i);
            if (i == 0) focusFirstOption();
            if (ImGui::SmallButton("Change") && g_padCapture < 0) {
                g_padCaptureArmed = false;
                g_padCaptureSince = GetTickCount64();
                g_padCapture = i;
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (ImGui::Button("Reset controller to defaults")) {
        resetControllerDefaults();
        reloadControllerMapping();
        changed = true;
    }
    changed |= ImGui::SliderInt("Vibration", &st.rumble, 0, 100, st.rumble ? "%d%%" : "off");
    changed |= ImGui::SliderInt("Stick deadzone", &st.stickDeadzone, 0, 30, st.stickDeadzone ? "%d%%" : "off");
    ImGui::Separator();
    ImGui::TextUnformatted("Keyboard and mouse (player 1):");
    int count = 0;
    const char* const* controls = keyboardControls(count);
    if (ImGui::BeginTable("keys", 3, ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("control", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("keys", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("change", ImGuiTableColumnFlags_WidthFixed);
        for (int i = 0; i < count; ++i) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(controlLabel(controls[i]));
            ImGui::TableSetColumnIndex(1);
            const auto it = st.keys.find(controls[i]);
            if (g_capture == i) ImGui::TextColored(kGold, "press a key (Esc cancels)");
            else ImGui::TextUnformatted(it != st.keys.end() && !it->second.empty() ? it->second.c_str() : "-");
            ImGui::TableSetColumnIndex(2);
            ImGui::PushID(i);
            if (ImGui::SmallButton("Change")) g_capture = i;
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (ImGui::Button("Reset keyboard to defaults")) {
        resetKeyboardDefaults();
        reloadKeyBindings();
        changed = true;
    }
    changed |= ImGui::SliderFloat("Mouse sensitivity", &st.mouseSensitivity, 0.2f, 3.0f, "%.2f");
    changed |= ImGui::Checkbox("Invert mouse Y", &st.invertMouseY);
    ImGui::TextDisabled("F1 / Esc: menu   Alt+Enter / F11: fullscreen   Controller: Back + Start");
    ImGui::TextDisabled("The menu itself always uses the controller's own buttons.");
    return changed;
}

// Update: this version, the latest GitHub release, and installing it (update_check.h).
bool drawUpdate(Settings& st) {
    namespace update = lc::host::update;
    bool changed = false;
    const update::Release release = update::checkStatus();
    const update::Install install = update::installStatus();
    const ImVec4 kGreen(0.4f, 0.9f, 0.5f, 1);
    ImGui::Text("This version: %s", update::version());
    ImGui::Spacing();
    switch (release.state) {
    case update::Release::Idle: ImGui::TextDisabled("Not checked yet."); break;
    case update::Release::Checking: ImGui::Text("Checking GitHub for a new release..."); break;
    case update::Release::UpToDate: ImGui::TextColored(kGreen, "Up to date (latest release: %s).", release.latest.c_str()); break;
    case update::Release::NoReleases: ImGui::TextDisabled("No release has been published yet."); break;
    case update::Release::Failed: ImGui::TextColored(kCrimson, "Could not check: %s", release.error.c_str()); break;
    case update::Release::Available: ImGui::TextColored(kGold, "%s is available.", release.latest.c_str()); break;
    }
    ImGui::Spacing();
    const bool busy = install.state == update::Install::Downloading || install.state == update::Install::Verifying ||
                      install.state == update::Install::Extracting || install.state == update::Install::Installing;
    const bool done = install.state == update::Install::Done;
    // One action button whose label follows the state (one ID, so the controller's highlight
    // stays on it from "Download and install" to "Restart now").
    // canInstall probes the folder with a file: once per release found, not every frame.
    static std::string probedFor, why;
    static bool canInstall = false;
    const bool available = release.state == update::Release::Available && !done;
    if (available && probedFor != release.latest) {
        canInstall = update::canInstall(release, why);
        probedFor = release.latest;
    }
    const bool installable = available && canInstall;
    if (available && !installable) ImGui::TextWrapped("It cannot be installed here (%s).", why.c_str());
    const std::string label = done          ? std::string("Restart now")
                              : installable ? "Download and install " + release.latest
                              : available   ? std::string("Open the release page")
                                            : std::string("Check now");
    const bool disabled = busy || release.state == update::Release::Checking;
    ImGui::BeginDisabled(disabled);
    if (!disabled) focusFirstOption();  // a disabled button cannot take the focus: the checkbox does
    if (ImGui::Button((label + "###update_action").c_str())) {
        if (done) {
            if (update::restart()) ExitProcess(0);
        } else if (installable) {
            update::installStart(release);
        } else if (available) {
            update::openPage(release.page);
        } else {
            update::checkStart();
        }
    }
    ImGui::EndDisabled();
    if (available && !busy) {
        ImGui::SameLine();
        if (ImGui::Button("Check again")) update::checkStart();
    }
    if (busy) {
        const char* step = install.state == update::Install::Downloading  ? "Downloading"
                           : install.state == update::Install::Verifying  ? "Checking the download"
                           : install.state == update::Install::Extracting ? "Unpacking"
                                                                          : "Installing";
        ImGui::Text("%s...", step);
        ImGui::ProgressBar(install.state == update::Install::Downloading ? install.fraction : 1.0f, ImVec2(-1, 0));
    }
    if (install.state == update::Install::Failed) ImGui::TextColored(kCrimson, "The update failed: %s", install.error.c_str());
    if (done) ImGui::TextColored(kGreen, "%s is installed. Restart to play it.", release.latest.c_str());
    ImGui::Spacing();
    ImGui::Separator();
    focusFirstOption();
    changed |= ImGui::Checkbox("Check for updates when the game starts", &st.updateCheck);
    if (!release.notes.empty() && release.state == update::Release::Available) {
        ImGui::Spacing();
        ImGui::TextDisabled("Release notes");
        ImGui::TextWrapped("%s", release.notes.c_str());
    }
    return changed;
}

void drawAbout() {
    ImGui::TextWrapped("Lollipop Chainsaw for PC: the Xbox 360 executable from your own disc, statically recompiled to "
                       "native code, with its graphics on Direct3D 11.");
    ImGui::Spacing();
    ImGui::TextWrapped("Settings: %s", settingsFilePath().c_str());
    ImGui::TextWrapped("Saves: %s", lc::utf8(lc::userDataDirectory() / "content").c_str());
}

void hint(const char* button, ImVec4 color, const char* action) {
    ImGui::TextColored(color, "%s", button);
    ImGui::SameLine(0, 4);
    ImGui::TextDisabled("%s", action);
    ImGui::SameLine(0, 22);
}

void drawMenu() {
    Settings& st = editableSettings();
    ImGuiIO& io = ImGui::GetIO();
    // Any controller button shows the navigation cursor: A only activates where it is
    // visible, and moving focus from code (SetKeyboardFocusHere) does not show it.
    if (g_padPressed) ImGui::SetNavCursorVisible(true);
    // LB/RB switch sections (the highlight follows); B (Backspace) returns to the list.
    if (g_padPressed & (kShoulderL | kShoulderR)) {
        g_section = (g_section + ((g_padPressed & kShoulderL) ? kSectionCount - 1 : 1)) % kSectionCount;
        g_focusTo = Focus::Sections;
    }
    const bool back = (g_padPressed & kB) || ImGui::IsKeyPressed(ImGuiKey_Backspace, false);
    if (back && !g_popupOpen && !ImGui::IsAnyItemActive() && g_capture < 0) g_focusTo = Focus::Sections;

    const ImVec2 size(io.DisplaySize.x * 0.72f, io.DisplaySize.y * 0.80f);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(size, ImGuiCond_Always);
    if (!ImGui::Begin("##settings", nullptr,
                      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::End();
        return;
    }
    // Header: title over a crimson/steel stripe.
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetWindowPos();
    const float stripe = ImGui::GetFontSize() / 3.0f;
    draw->AddRectFilled(origin, ImVec2(origin.x + size.x, origin.y + stripe), ImGui::GetColorU32(kCrimson), 10,
                        ImDrawFlags_RoundCornersTop);
    draw->AddRectFilled(ImVec2(origin.x, origin.y + stripe), ImVec2(origin.x + size.x, origin.y + stripe * 1.6f),
                        ImGui::GetColorU32(kSteel));
    ImGui::Dummy(ImVec2(0, stripe));
    ImGui::PushFont(g_fontTitle);
    ImGui::TextColored(ImVec4(1, 1, 1, 1), "LOLLIPOP CHAINSAW RECOMP");
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + ImGui::GetTextLineHeight() * 0.35f);
    ImGui::TextDisabled("SETTINGS  -  game paused");
    ImGui::Spacing();

    const float footer = ImGui::GetFrameHeightWithSpacing() * 1.6f;
    bool changed = false;
    // Both panes take part in the window's navigation, so a pad or the arrow keys also
    // reach the Resume and Quit buttons below them.
    ImGui::BeginChild("##sections", ImVec2(size.x * 0.22f, -footer), ImGuiChildFlags_NavFlattened);
    ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.1f, 0.5f));
    for (int i = 0; i < kSectionCount; ++i) {
        const bool selected = g_section == i;
        if (selected) ImGui::PushStyleColor(ImGuiCol_Header, kCrimson);
        if (selected && g_focusTo == Focus::Sections) {
            ImGui::SetKeyboardFocusHere();
            g_focusTo = Focus::None;
        }
        if (ImGui::Selectable(kSectionNames[i], selected, 0, ImVec2(0, ImGui::GetTextLineHeight() * 1.8f))) {
            g_section = i;
            g_focusTo = Focus::Content;
        }
        if (selected) ImGui::PopStyleColor();
    }
    ImGui::PopStyleVar();
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##content", ImVec2(0, -footer),
                      ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened);
    ImGui::PushFont(g_fontTitle);
    ImGui::TextColored(kGold, "%s", kSectionNames[g_section]);
    ImGui::PopFont();
    ImGui::Separator();
    ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.45f);
    switch (g_section) {
    case kDisplay: changed |= drawDisplay(st); break;
    case kGraphics: changed |= drawGraphics(st); break;
    case kAudio: changed |= drawAudio(st); break;
    case kControls: changed |= drawControls(st); break;
    case kTrainer: {
        ImGui::TextWrapped("Cheat switches start OFF. Money, purchases and unlocks can persist through autosave.");
        focusFirstOption();
        auto toggle = [](const char* label, std::atomic<bool>& flag) {
            bool value = flag.load();
            if (ImGui::Checkbox(label, &value)) flag = value;
        };
        changed |= ImGui::Checkbox("Thong Mode (uniform with the seashell bikini bottoms; on by default)", &st.thongMode);
        toggle("Unlimited health (refill)", trainer::health);
        toggle("Always full special meter", trainer::special);
        toggle("Unlimited gold & platinum medals", trainer::money);
        toggle("Unlimited Nick tickets", trainer::tickets);
        toggle("One-hit kills (player damage)", trainer::oneHit);
        ImGui::TextDisabled("Invulnerable enemies and scripted boss phases still apply.");
        toggle("All stages available in level select", trainer::stages);
        const auto state = trainer::status();
        if (state.ready) ImGui::Text("Health %d/%d   Special %d/%d   Nick tickets %d", state.health, state.healthMax, state.special, state.specialMax, state.nick);
        else ImGui::TextDisabled("Waiting for active gameplay...");
        if (state.economy) ImGui::Text("Gold %d   Platinum %d", state.gold, state.platinum);
        ImGui::BeginDisabled(!state.ready);
        if (ImGui::Button("Refill health")) trainer::request(trainer::Heal);
        ImGui::SameLine();
        if (ImGui::Button("Fill special")) trainer::request(trainer::Special);
        ImGui::SameLine();
        if (ImGui::Button("Refill Nick tickets")) trainer::request(trainer::Tickets);
        ImGui::BeginDisabled(!state.economy);
        if (ImGui::Button("Max gold & platinum")) trainer::request(trainer::Funds);
        if (ImGui::Button("Max stat upgrades")) trainer::request(trainer::Upgrades);
        ImGui::SameLine();
        if (ImGui::Button("Unlock all techniques")) trainer::request(trainer::Techniques);
        if (ImGui::Button("Make all shop items available")) trainer::request(trainer::Shop);
        if (ImGui::Button("Unlock outfits, music & artwork")) trainer::request(trainer::Cosmetics);
        if (ImGui::Button("Grant resources, upgrades & unlocks")) trainer::request(trainer::Funds | trainer::Upgrades | trainer::Techniques | trainer::Shop | trainer::Cosmetics | trainer::Tickets);
        ImGui::TextWrapped("Upgrades use medals; there is no separate upgrade-point balance. Select unlocked outfits through the game's costume menu.");
        if (ImGui::Button("Go to level select...")) ImGui::OpenPopup("Return to level select?");
        if (ImGui::BeginPopupModal("Return to level select?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("Retire from the current stage using the game's normal menu flow?");
            if (ImGui::Button("Return to level select")) {
                trainer::request(trainer::StageSelect);
                ImGui::CloseCurrentPopup();
                setOpen(false);
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        if (ImGui::Button("Disable all cheats")) trainer::disable();
        ImGui::TextWrapped("Actions apply when gameplay resumes. Disable all stops switches; it does not undo money, purchases or unlocks.");
        break;
    }
    case kUpdate: changed |= drawUpdate(st); break;
    case kAbout: drawAbout(); break;
    }
    ImGui::PopItemWidth();
    if (g_focusTo == Focus::Content) g_focusTo = Focus::None;  // a page without controls (About)
    ImGui::EndChild();
    // Footer: controller hints, Resume and Quit game.
    ImGui::Spacing();
    hint("A", ImVec4(0.3f, 0.85f, 0.4f, 1), "select");
    hint("B", kCrimson, "back");
    hint("LB / RB", kSteel, "section");
    hint("F1 / Esc / Back+Start", kGold, "close");
    const ImGuiStyle& style = ImGui::GetStyle();
    auto width = [&](const char* text) { return ImGui::CalcTextSize(text).x + style.FramePadding.x * 2; };
    ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - width("Resume") - width("Quit game") - style.ItemSpacing.x);
    if (ImGui::Button("Resume")) setOpen(false);
    ImGui::SameLine();
    if (ImGui::Button("Quit game")) ImGui::OpenPopup("Quit?");
    if (ImGui::BeginPopupModal("Quit?", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
        ImGui::Text("Quit Lollipop Chainsaw?");
        ImGui::TextDisabled("Progress since your last save is lost.");
        ImGui::Spacing();
        if (ImGui::Button("Quit", ImVec2(width("Cancel") * 1.6f, 0))) ExitProcess(0);
        ImGui::SameLine();
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button("Cancel", ImVec2(width("Cancel") * 1.6f, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    g_popupOpen = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    ImGui::End();
    if (changed) saveSettings();
}

// A key or mouse button for the control waiting in g_capture (window thread).
void finishCapture(int virtualKey) {
    const int control = g_capture.exchange(-1);
    if (control < 0 || virtualKey == VK_ESCAPE) return;
    const std::string name = keyName(virtualKey);
    if (name.empty()) return;
    int count = 0;
    const char* const* controls = keyboardControls(count);
    if (control >= count) return;
    {
        std::lock_guard lock(g_mutex);  // the menu reads the bindings on the other thread
        editableSettings().keys[controls[control]] = name;
    }
    reloadKeyBindings();
    saveSettings();
}

}  // namespace

bool isOpen() { return g_open; }
void openFromGame(int section) {
    g_section = section >= 0 && section < kSectionCount ? section : 0;
    setOpen(true);
}
bool takePause() { return g_paused.exchange(false); }
void markPaused() { g_paused = true; }

bool filterGamePad(uint16_t buttons) {
    static bool comboHeld = false;
    // Back + Start on any pad's physical buttons (or the merged, mapped ones).
    bool combo = (buttons & (kBack | kStart)) == (kBack | kStart);
    for (uint32_t user = 0; user < 4 && !combo; ++user) {
        VirtualPad pad;
        if (gamepadRawState(user, pad)) combo = (pad.buttons & (kBack | kStart)) == (kBack | kStart);
    }
    if (combo && !comboHeld && !g_open) {
        g_comboLatched = true;
        setOpen(true);
    }
    comboHeld = combo;
    return combo || ownsInput();
}
bool ownsInput() { return g_open || g_holdInput; }

bool handleMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    g_window = window;
    if (message == kMessageMenu) {
        if (wParam) releaseMouse();  // free the cursor for the menu
        return true;
    }
    const bool keyDown = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
    const bool repeat = keyDown && (lParam & (1 << 30));
    // Reserve F1 for the native menu, including while rebinding a game control.
    if (wParam == VK_F1 && (keyDown || message == WM_KEYUP || message == WM_SYSKEYUP)) {
        if (keyDown && !repeat && !g_popupOpen) setOpen(!g_open.load());
        return true;
    }
    // F12: screenshot (PNG in Pictures\Lollipop Chainsaw).
    if (wParam == VK_F12 && (keyDown || message == WM_KEYUP || message == WM_SYSKEYUP)) {
        if (keyDown && !repeat) requestScreenshot();
        return true;
    }
    // Esc also opens the menu and frees the captured mouse cursor.
    if (keyDown && wParam == VK_ESCAPE && !g_open) {
        if (!repeat) setOpen(true);
        return true;
    }
    if (!g_open) return false;
    // Rebinding: the next key or mouse button.
    if (g_capture >= 0) {
        int key = 0;
        if (keyDown && !repeat) key = int(wParam);
        else if (message == WM_LBUTTONDOWN) key = VK_LBUTTON;
        else if (message == WM_RBUTTONDOWN) key = VK_RBUTTON;
        else if (message == WM_MBUTTONDOWN) key = VK_MBUTTON;
        else if (message == WM_XBUTTONDOWN) key = GET_XBUTTON_WPARAM(wParam) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2;
        if (key) {
            // A click on "Change" itself arrives first: only take a click after a short moment.
            static ULONGLONG armedAt = 0;
            static int armedFor = -1;
            if (armedFor != g_capture) {
                armedFor = g_capture;
                armedAt = GetTickCount64();
            }
            if (keyDown || GetTickCount64() - armedAt > 250) {
                finishCapture(key);
                armedFor = -1;
            }
            return true;
        }
    }
    if (keyDown && wParam == VK_ESCAPE && g_padCapture >= 0) {
        g_padCapture = -1;
        return true;
    }
    if (keyDown && wParam == VK_ESCAPE && !repeat && !g_popupOpen) {
        setOpen(false);
        return true;
    }
    if (g_initialized) {
        std::lock_guard lock(g_mutex);
#ifdef _WIN32
        ImGui_ImplWin32_WndProcHandler(window, message, wParam, lParam);
#else
        // The SDL event this message was translated from.
        if (const SDL_Event* event = platform::currentEvent()) ImGui_ImplSDL3_ProcessEvent(event);
#endif
    }
    // Keyboard and mouse belong to the menu while it is open.
    return (message >= WM_KEYFIRST && message <= WM_KEYLAST) || (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST);
}

void initialize(HWND window, ID3D11Device* device, ID3D11DeviceContext* context) {
    std::lock_guard lock(g_mutex);
    g_window = window;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    loadFonts();
    applyStyle();
#ifdef _WIN32
    ImGui_ImplWin32_Init(window);
#else
    ImGui_ImplSDL3_InitForD3D(static_cast<SDL_Window*>(window));
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, nullptr, 0);  // the menu reads pads itself
#endif
    ImGui_ImplDX11_Init(device, context);
    g_context = context;
    g_initialized = true;
}

void render(ID3D11RenderTargetView* target, float fps) {
    settings_page::applyPending(g_window);  // changes from the game's Options > Recomp Settings
    if (!g_initialized) return;
    pollPads();
    const bool showFps = settings().showFps;
    if (!g_open && !showFps) return;
    std::lock_guard lock(g_mutex);
    ImGui_ImplDX11_NewFrame();
#ifdef _WIN32
    ImGui_ImplWin32_NewFrame();
#else
    ImGui_ImplSDL3_NewFrame();
#endif
    // The fonts are rasterized at kFontPx: scale them to ~18 px per 540 lines of window.
    ImGuiIO& io = ImGui::GetIO();
    float px = 18.0f * io.DisplaySize.y / 540.0f;
    px = px < 15.0f ? 15.0f : px > 72.0f ? 72.0f : px;
    io.FontGlobalScale = px / (g_fontBody && g_fontBody->FontSize > 20 ? kFontPx : 13.0f);
    if (g_open) feedNavigation();
    ImGui::NewFrame();
    if (showFps) drawFps(fps);
    if (g_open) drawMenu();
    ImGui::Render();
    g_context->OMSetRenderTargets(1, &target, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    g_padPressed = 0;
}

}  // namespace lc::host::overlay
