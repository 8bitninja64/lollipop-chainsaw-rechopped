#include "host/overlay.h"

#include "host/gamepad.h"
#include "host/input.h"
#include "host/settings.h"
#include "host/settings_page.h"
#include "host/aspect.h"
#include "host/launcher_link.h"
#include "host/menu_look.h"
#include "host/pad_picture.h"
#include "host/trainer.h"
#include "host/update_check.h"
#include "gpu/shader_prepare.h"
#include "kernel/kernel.h"
#include "kernel/control.h"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <backends/imgui_impl_dx11.h>
#ifdef _WIN32
#include <backends/imgui_impl_win32.h>
#else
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

extern const unsigned char kCoffeeMugPng[];  // assets/ko-fi/rainbow-mug.png, built in by CMakeLists.txt
extern const size_t kCoffeeMugPngSize;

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

// Recomp Hub's look for this game (host/menu_look.h): its palette, rounded corners, the disc's
// logo and menu lettering. kGold = the accent (values, highlights), kCrimson = problems.
ImVec4 rgb(uint32_t color, float alpha = 1.0f) {
    return ImVec4(((color >> 16) & 255) / 255.0f, ((color >> 8) & 255) / 255.0f, (color & 255) / 255.0f, alpha);
}
const ImVec4 kGold = rgb(menu_look::kAccent);
const ImVec4 kCrimson = rgb(menu_look::kDanger);
ImFont* g_fontBody = nullptr;
ImFont* g_fontTitle = nullptr;
ImFont* g_fontPlain = nullptr;  // the system font: web addresses need lower case, which the disc's lettering lacks
ID3D11Device* g_device = nullptr;
ID3D11ShaderResourceView* g_logo = nullptr;  // the disc's logo, once read
float g_logoAspect = 0;
ID3D11ShaderResourceView* g_mug = nullptr;  // the coffee button's picture
bool g_lookApplied = false;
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
    using namespace menu_look;
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowBorderSize = 0;
    s.ChildBorderSize = 1;
    s.PopupBorderSize = 1;
    s.FrameBorderSize = 1;
    s.WindowPadding = ImVec2(18, 16);
    s.FramePadding = ImVec2(12, 8);
    s.ItemSpacing = ImVec2(10, 10);
    s.ScrollbarSize = 10;
    s.GrabMinSize = 14;
    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg] = rgb(kBg, 0.94f);
    c[ImGuiCol_ChildBg] = rgb(kSurface);
    c[ImGuiCol_PopupBg] = rgb(kSurface, 0.99f);
    c[ImGuiCol_ModalWindowDimBg] = rgb(kBg, 0.6f);
    for (const int title : {ImGuiCol_TitleBg, ImGuiCol_TitleBgActive, ImGuiCol_TitleBgCollapsed}) c[title] = rgb(kSurface2);
    c[ImGuiCol_Border] = rgb(kBorder);
    c[ImGuiCol_Text] = rgb(kText);
    c[ImGuiCol_TextDisabled] = rgb(kMuted);
    c[ImGuiCol_FrameBg] = rgb(kSurface2);
    c[ImGuiCol_FrameBgHovered] = rgb(kFocusSurface);
    c[ImGuiCol_FrameBgActive] = rgb(kFocusSurface);
    c[ImGuiCol_CheckMark] = rgb(kAccent);
    c[ImGuiCol_SliderGrab] = rgb(kAccent);
    c[ImGuiCol_SliderGrabActive] = rgb(kAccentFocus);
    c[ImGuiCol_Button] = rgb(kSurface2);
    c[ImGuiCol_ButtonHovered] = rgb(kFocusSurface);
    c[ImGuiCol_ButtonActive] = rgb(kFocusSurface);
    c[ImGuiCol_Header] = rgb(kSurface2);
    c[ImGuiCol_HeaderHovered] = rgb(kFocusSurface);
    c[ImGuiCol_HeaderActive] = rgb(kFocusSurface);
    c[ImGuiCol_Separator] = rgb(kBorder);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = rgb(kFocusSurface);
    c[ImGuiCol_ScrollbarGrabHovered] = rgb(kMuted);
    c[ImGuiCol_ScrollbarGrabActive] = rgb(kMuted);
    c[ImGuiCol_NavCursor] = rgb(0xFFFFFF);  // the launcher's white focus ring
    c[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
    c[ImGuiCol_TableHeaderBg] = rgb(kSurface2);
    c[ImGuiCol_TableBorderLight] = rgb(kBorder);
    c[ImGuiCol_TableBorderStrong] = rgb(kBorder);
}

// The launcher's rounded corners, which grow with the window (`u` is the launcher's unit).
void applyRounding(float u) {
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = s.ChildRounding = 24 * u;
    s.FrameRounding = 16 * u;
    s.PopupRounding = 14 * u;
    s.GrabRounding = 10 * u;
    s.ScrollbarRounding = 5 * u;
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
    g_fontPlain = g_fontBody;
    io.FontDefault = g_fontBody;
}

ID3D11ShaderResourceView* makeTexture(const void* rgba, int width, int height, int pitch) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = UINT(width);
    desc.Height = UINT(height);
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{rgba, UINT(pitch), 0};
    ID3D11Texture2D* texture = nullptr;
    ID3D11ShaderResourceView* view = nullptr;
    if (SUCCEEDED(g_device->CreateTexture2D(&desc, &data, &texture))) {
        g_device->CreateShaderResourceView(texture, nullptr, &view);
        texture->Release();
    }
    return view;
}

// ---- Discord and Buy me a coffee ------------------------------------------------------
// The launcher's two buttons: a speech bubble (drawn here, not Discord's logo) and Ko-fi's mug
// (assets/ko-fi/README.md). Both show the address with its QR code before anything opens.
constexpr int kMugFrames = 29, kMugColumns = 6, kMugFrame = 72, kMugFrameMs = 40;
constexpr int kQrSide = 29;
struct Link {
    const char* label;       // the button and the title of its step
    const char* shortLabel;  // where the label does not fit
    const char* url;
    const char* note;
    // The address as a QR code: one row per value, the leftmost module in the highest of kQrSide bits.
    uint32_t qr[kQrSide];
};
constexpr Link kCoffee = {"Buy me a coffee", "Coffee", "https://ko-fi.com/8bitninja64", "Voluntary: the game is complete\nwithout it.", {
    0x1FD0E47F, 0x1051EB41, 0x1753C75D, 0x1744685D, 0x1754A65D, 0x1047CD41,
    0x1FD5557F, 0x00014300, 0x13F5F897, 0x180E4E36, 0x065641E4, 0x1BB46ED9,
    0x07D3C3E1, 0x002C0C7F, 0x12E36E35, 0x06B2D525, 0x0F632228, 0x1A810E36,
    0x1AF0DEC9, 0x180AB0EC, 0x1DC78DFE, 0x001C9118, 0x1FD0B358, 0x10539D13,
    0x1751B7F8, 0x175F5182, 0x174D11B7, 0x1047A4AD, 0x1FDE4F60}};
constexpr Link kDiscord = {"Join 8bitninja64 on Discord", "Discord", "https://discord.gg/sQuA4pDQE3", "The developer's Discord server.", {
    0x1FDAEE7F, 0x10492141, 0x175B8A5D, 0x174C395D, 0x1749385D, 0x1053D541,
    0x1FD5557F, 0x00008000, 0x1462B225, 0x0A2A1563, 0x01D2DE0D, 0x112B72C8,
    0x0367CA61, 0x062BC3E3, 0x10CE2AC1, 0x0D0E8340, 0x114FB941, 0x06071667,
    0x1B5ADE59, 0x04137710, 0x195ECBFA, 0x0014C11D, 0x1FDB2951, 0x104D8712,
    0x174AB7F8, 0x1747171E, 0x175F1593, 0x104575C8, 0x1FD19D99}};

void loadMug() {
    static bool tried = false;
    if (tried || !g_device) return;
    tried = true;
    SDL_Surface* surface = SDL_LoadPNG_IO(SDL_IOFromConstMem(kCoffeeMugPng, kCoffeeMugPngSize), true);
    SDL_Surface* rgba = surface ? SDL_ConvertSurface(surface, SDL_PIXELFORMAT_ABGR8888) : nullptr;  // bytes R, G, B, A
    if (rgba) g_mug = makeTexture(rgba->pixels, rgba->w, rgba->h, rgba->pitch);
    SDL_DestroySurface(rgba);
    SDL_DestroySurface(surface);
}

void drawMug(ImVec2 at, float side) {
    loadMug();
    if (!g_mug) return;
    const int frame = int(SDL_GetTicks() / kMugFrameMs % kMugFrames);
    const float w = float(kMugColumns * kMugFrame), h = float((kMugFrames + kMugColumns - 1) / kMugColumns * kMugFrame);
    const float x = float(frame % kMugColumns * kMugFrame), y = float(frame / kMugColumns * kMugFrame);
    ImGui::GetWindowDrawList()->AddImage(ImTextureID(g_mug), at, ImVec2(at.x + side, at.y + side), ImVec2((x + 0.5f) / w, (y + 0.5f) / h),
                                         ImVec2((x + kMugFrame - 0.5f) / w, (y + kMugFrame - 0.5f) / h));
}

void drawBubble(ImVec2 at, float side) {
    const float k = side / 32;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImU32 fill = ImGui::GetColorU32(rgb(0x5865F2));
    draw->AddRectFilled(ImVec2(at.x + 3 * k, at.y + 4 * k), ImVec2(at.x + 29 * k, at.y + 23 * k), fill, 6 * k);
    draw->AddTriangleFilled(ImVec2(at.x + 9 * k, at.y + 22 * k), ImVec2(at.x + 9 * k, at.y + 28.5f * k), ImVec2(at.x + 17 * k, at.y + 22 * k), fill);
    for (int i = 0; i < 3; ++i) draw->AddCircleFilled(ImVec2(at.x + (10 + 6 * i) * k, at.y + 13.5f * k), 1.7f * k, IM_COL32_WHITE);
}

float linkWidth(const char* label, float u) { return (*label ? 50 + 14 : 52) * u + ImGui::CalcTextSize(label).x; }

// A button with its left edge at `x`, centered on `middle`, and the step behind it.
void drawLink(const Link& link, const char* label, void (*picture)(ImVec2, float), float x, float middle, float u) {
    const float height = 44 * u, side = 32 * u;
    ImGui::PushID(link.url);
    ImGui::SetCursorScreenPos(ImVec2(x, middle - height * 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(50 * u, 0));
    const std::string title = std::string(link.label) + "###" + link.url;
    if (ImGui::Button(label, ImVec2(linkWidth(label, u), height))) ImGui::OpenPopup(title.c_str());
    ImGui::PopStyleVar(2);
    picture(ImVec2(x + 10 * u, middle - side * 0.5f), side);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::PushStyleColor(ImGuiCol_TitleBgActive, rgb(menu_look::kSurface2));
    if (ImGui::BeginPopupModal(title.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
        ImGui::TextUnformatted("This opens the following address in your web browser:");
        ImGui::PushFont(g_fontPlain);
        ImGui::TextColored(kGold, "%s", link.url);
        ImGui::PopFont();
        ImGui::Spacing();
        // Black on white with the standard's border of four modules, on whole pixels: phone cameras read that best.
        const float module = (std::max)(2.0f, std::floor(150 * u / (kQrSide + 8)));
        const float code = module * (kQrSide + 8);
        const ImVec2 corner(std::floor(ImGui::GetCursorScreenPos().x), std::floor(ImGui::GetCursorScreenPos().y));
        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(corner, ImVec2(corner.x + code, corner.y + code), IM_COL32_WHITE);
        for (int row = 0; row < kQrSide; ++row)
            for (int column = 0; column < kQrSide; ++column)
                if (link.qr[row] >> (kQrSide - 1 - column) & 1) {
                    const ImVec2 p(corner.x + module * (column + 4), corner.y + module * (row + 4));
                    draw->AddRectFilled(p, ImVec2(p.x + module, p.y + module), IM_COL32_BLACK);
                }
        ImGui::Dummy(ImVec2(code, code));
        ImGui::SameLine(0, 16 * u);
        ImGui::BeginGroup();
        ImGui::TextDisabled("Or scan this code with your phone\nto open the page there.");
        ImGui::Spacing();
        ImGui::TextDisabled("%s", link.note);
        ImGui::EndGroup();
        ImGui::Spacing();
        if (ImGui::Button("Open in your browser")) {
            update::openPage(link.url);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        const bool back = ImGui::Button("Back", ImVec2(140 * u, 0));
        ImGui::SetItemDefaultFocus();  // opening the page takes a deliberate move, as in the launcher
        if (back || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor();
    ImGui::PopID();
}

// Once the disc's lettering and logo are read (host/menu_look.h): the menu font becomes the
// game's, with the system font filling in the characters the game's alphabet lacks.
void applyLook() {
    const menu_look::Art* art = menu_look::art();
    if (g_lookApplied || !art) return;
    g_lookApplied = true;
    if (!art->font.empty()) {
        ImGuiIO& io = ImGui::GetIO();
        io.Fonts->Clear();
        loadFonts();  // g_fontPlain stays the system font
        auto add = [&](float px, std::initializer_list<const char*> fallbacks) {
            ImFontConfig config;
            config.FontDataOwnedByAtlas = false;
            ImFont* font = io.Fonts->AddFontFromMemoryTTF(const_cast<uint8_t*>(art->font.data()), int(art->font.size()), px,
                                                          &config);
            ImFontConfig merge;
            merge.MergeMode = true;
            for (const char* path : fallbacks)
                if (std::filesystem::exists(path) && io.Fonts->AddFontFromFileTTF(path, px, &merge)) break;
            return font;
        };
#ifdef _WIN32
        g_fontBody = add(kFontPx, {"C:/Windows/Fonts/segoeui.ttf"});
        g_fontTitle = add(kFontPx * 1.4f, {"C:/Windows/Fonts/segoeuib.ttf", "C:/Windows/Fonts/segoeui.ttf"});
#else
        g_fontBody = add(kFontPx, {"/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
                                   "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf"});
        g_fontTitle = add(kFontPx * 1.4f, {"/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf",
                                           "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
                                           "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf"});
#endif
        if (!g_fontBody || !g_fontTitle) {  // the file did not load: the system font again
            io.Fonts->Clear();
            loadFonts();
        }
        io.FontDefault = g_fontBody;
        ImGui_ImplDX11_InvalidateDeviceObjects();  // the font texture is made again at the next frame
    }
    if (!art->logo.empty() && g_device) {
        g_logo = makeTexture(art->logo.data(), art->logoWidth, art->logoHeight, art->logoWidth * 4);
        if (g_logo) g_logoAspect = float(art->logoWidth) / float(art->logoHeight);
    }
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
                       "time it shows new effects. About 15 to 20 minutes and up to 600 MB; it runs in the background "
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
    ImGui::TextDisabled("Soft shadows in corners and around objects on the ground.");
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
        {"move_right", "Move right"}, {"walk", "Walk (hold)"}, {"a", "A button"}, {"b", "B button"},
        {"x", "X button"}, {"y", "Y button"}, {"lb", "Left bumper"}, {"rb", "Right bumper"},
        {"lt", "Left trigger"}, {"rt", "Right trigger"}, {"start", "Start"}, {"back", "Back"},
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
    // Controller buttons (all controllers), by position on an Xbox pad: the picture in the middle,
    // the controls beside it, as on the launcher's page. Choosing one waits for its new button.
    int padCount = 0;
    const char* const* padControls = controllerControls(padCount);
    using namespace pad_picture;
    static const int kLeftSide[] = {LB, LT, Back, LS, Up, Down, Left, Right};
    static const int kRightSide[] = {A, B, X, Y, RB, RT, Start, RS};
    constexpr int kRows = IM_ARRAYSIZE(kLeftSide);
    auto assigned = [&](int control) {
        const auto it = st.pad.find(padControls[control]);
        if (it != st.pad.end())
            for (int j = 0; j < padCount; ++j)
                if (it->second == padControls[j]) return j;
        return control;
    };
    if (padCount == Count) {
        const ImGuiStyle& style = ImGui::GetStyle();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float avail = ImGui::GetContentRegionAvail().x, em = ImGui::GetFontSize();
        const float rowHeight = em * 1.55f, step = rowHeight + em * 0.3f;
        const bool roomy = avail > em * 32;  // a narrow window: the two lists only
        const float side = roomy ? (std::max)(avail * 0.29f, em * 11.0f) : (avail - em) * 0.5f;
        ImDrawList* list = ImGui::GetWindowDrawList();
        int lit = -1;
        bool litLeft = false;
        float litY = 0;
        for (int column = 0; column < 2; ++column) {
            for (int row = 0; row < kRows; ++row) {
                const int i = column ? kRightSide[row] : kLeftSide[row];
                const ImVec2 at(column ? origin.x + avail - side : origin.x, origin.y + row * step);
                ImGui::SetCursorScreenPos(at);
                ImGui::PushID(1000 + i);
                if (!column && !row) focusFirstOption();
                if (ImGui::Button("##change", ImVec2(side, rowHeight)) && g_padCapture < 0) {
                    g_padCaptureArmed = false;
                    g_padCaptureSince = GetTickCount64();
                    g_padCapture = i;
                }
                ImGui::PopID();
                // The pad's or keyboard's choice counts before the mouse's.
                const bool focused = ImGui::IsItemFocused() && ImGui::GetIO().NavVisible;
                if (g_padCapture == i || (g_padCapture < 0 && (focused || (lit < 0 && ImGui::IsItemHovered())))) {
                    lit = i;
                    litLeft = !column;
                    litY = at.y + rowHeight * 0.5f;
                }
                const char* value = g_padCapture == i ? "..." : shortName(assigned(i));
                const float textY = at.y + (rowHeight - em) * 0.5f;
                list->AddText(ImVec2(at.x + style.FramePadding.x, textY), ImGui::GetColorU32(ImGuiCol_Text), controlLabel(padControls[i]));
                list->AddText(ImVec2(at.x + side - style.FramePadding.x - ImGui::CalcTextSize(value).x, textY), ImGui::GetColorU32(kGold), value);
            }
        }
        const char* hint = g_padCapture >= 0 ? "Press the new button on your controller. Esc cancels."
                                             : "Choose a control, then press its new button on your controller.";
        const float bottom = origin.y + kRows * step;
        if (roomy) {
            // Between the lists, and with the hint's three lines no taller than them (ultrawide).
            const float middle = origin.x + side + em * 0.9f, space = avail - (side + em * 0.9f) * 2;
            const float width = (std::min)(space, (kRows * step - em * 4.0f) / kHeight);
            const ImVec2 at(middle + (space - width) * 0.5f, origin.y + em * 0.3f);
            pad_picture::draw(list, at, width, lit < 0 ? -1 : assigned(lit),
                              ImVec2(litLeft ? origin.x + side : origin.x + avail - side, litY));
            const float hintTop = at.y + width * kHeight + em * 0.4f;
            list->AddText(ImGui::GetFont(), em, ImVec2(at.x, hintTop), ImGui::GetColorU32(g_padCapture >= 0 ? kGold : rgb(menu_look::kMuted)),
                          hint, nullptr, width);
        }
        ImGui::SetCursorScreenPos(ImVec2(origin.x, bottom));
        if (!roomy) ImGui::TextWrapped("%s", hint);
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
    const bool managed = update::launcherManaged();  // the launcher updates the game (update_check.h)
    if (managed) ImGui::TextWrapped("The launcher installs updates: open it for a newer version.");
    const bool disabled = managed || busy || release.state == update::Release::Checking;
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

    // Laid out as Recomp Hub: the paused game under a scrim, the logo at the top left, a column
    // with Resume and the sections, the page in a card, the prompt bar at the bottom.
    using namespace menu_look;
    const float u = io.DisplaySize.y / 800.0f;  // the launcher's unit
    const ImVec2 screen = io.DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(screen, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    const bool shown = ImGui::Begin("##settings", nullptr,
                                    ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                        ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    if (!shown) {
        ImGui::End();
        return;
    }
    // Never without a focused window (a click outside drops it): keys and the pad would do nothing.
    if (!ImGui::IsWindowFocused(ImGuiFocusedFlags_AnyWindow)) ImGui::SetWindowFocus();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilledMultiColor(ImVec2(0, 0), screen, ImGui::GetColorU32(rgb(kBg, 0.62f)), ImGui::GetColorU32(rgb(kBg, 0.80f)),
                                  ImGui::GetColorU32(rgb(kBg, 0.94f)), ImGui::GetColorU32(rgb(kBg, 0.90f)));
    const float margin = 56 * u;
    const float promptHeight = 56 * u;
    // Header: the disc's logo (or the name in the game's letters) and what this menu is.
    float y = margin * 0.55f;
    const float logoHeight = 64 * u;
    if (g_logo) {
        draw->AddImage(ImTextureID(g_logo), ImVec2(margin, y), ImVec2(margin + logoHeight * g_logoAspect, y + logoHeight));
        y += logoHeight + 6 * u;
    } else {
        ImGui::SetCursorScreenPos(ImVec2(margin, y));
        ImGui::PushFont(g_fontTitle);
        ImGui::TextUnformatted("Lollipop Chainsaw");
        ImGui::PopFont();
        y = ImGui::GetCursorScreenPos().y;
    }
    ImGui::SetCursorScreenPos(ImVec2(margin, y));
    ImGui::TextDisabled("Recomp Settings  -  game paused");
    const float top = ImGui::GetCursorScreenPos().y + 14 * u;
    const float bottom = screen.y - promptHeight - 8 * u;
    const float columnWidth = std::clamp(screen.x * 0.24f, 240 * u, 400 * u);
    bool changed = false;
    const ImGuiStyle& style = ImGui::GetStyle();
    const bool launcher = launcher_link::available();  // back to the launcher, also when it was skipped
    static bool launcherFailed = false;

    // The column: Resume (the main action, in the accent), the sections, then Launcher and Quit.
    // Both panes take part in the window's navigation, so the pad reaches everything.
    ImGui::SetCursorScreenPos(ImVec2(margin, top));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##sections", ImVec2(columnWidth, bottom - top), ImGuiChildFlags_NavFlattened);
    ImGui::PopStyleColor();
    {
        ImGui::PushStyleColor(ImGuiCol_Button, rgb(kAccent));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, rgb(kAccentFocus));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, rgb(kAccentFocus));
        ImGui::PushStyleColor(ImGuiCol_Text, rgb(kOnAccent));
        ImGui::PushFont(g_fontTitle);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 26 * u);  // a pill, as the launcher's Play
        if (ImGui::Button("Resume", ImVec2(-1, 52 * u))) setOpen(false);
        ImGui::PopStyleVar();
        ImGui::PopFont();
        ImGui::PopStyleColor(4);
    }
    ImGui::Dummy(ImVec2(0, 6 * u));
    ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.0f, 0.5f));
    ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));  // drawn below, rounded
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(style.ItemSpacing.x, 4 * u));
    const float entryHeight = ImGui::GetTextLineHeight() * 1.5f;
    const float entryWidth = ImGui::GetContentRegionAvail().x;  // beside the scroll bar, if there is one
    // Fills go under the entries' words: channel 0 for the fills, 1 for the entries.
    ImDrawList* column = ImGui::GetWindowDrawList();
    column->ChannelsSplit(2);
    for (int i = 0; i < kSectionCount; ++i) {
        column->ChannelsSetCurrent(1);
        const bool selected = g_section == i;
        if (selected && g_focusTo == Focus::Sections) {
            // Forget the page's focused control: drawn later in this frame, it would take the
            // focus back and cancel the request (B did nothing).
            ImGui::GetCurrentContext()->NavId = 0;
            ImGui::SetKeyboardFocusHere();
            g_focusTo = Focus::None;
        }
        // The launcher's menu entries: rounded buttons, the chosen one lighter with an accent
        // border, the one in focus outlined in white.
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::SetCursorScreenPos(ImVec2(at.x + 18 * u, at.y));
        ImGui::PushStyleColor(ImGuiCol_Text, selected ? rgb(kText) : rgb(kMuted));
        if (ImGui::Selectable(kSectionNames[i], selected, 0, ImVec2(entryWidth - 18 * u, entryHeight))) {
            g_section = i;
            g_focusTo = Focus::Content;
        }
        ImGui::PopStyleColor();
        const bool outlined = ImGui::IsItemFocused() && io.NavVisible;
        const bool lit = outlined || ImGui::IsItemHovered();
        const ImVec2 end(at.x + entryWidth, at.y + entryHeight);
        const float round = (std::min)(16 * u, entryHeight * 0.5f);
        column->ChannelsSetCurrent(0);
        column->AddRectFilled(at, end, ImGui::GetColorU32(selected || lit ? rgb(kFocusSurface) : rgb(kSurface, 0.92f)), round);
        const float line = outlined ? 2.5f * u : (std::max)(1.0f, 1.2f * u);
        column->AddRect(ImVec2(at.x + line * 0.5f, at.y + line * 0.5f), ImVec2(end.x - line * 0.5f, end.y - line * 0.5f),
                        ImGui::GetColorU32(outlined ? rgb(0xFFFFFF) : selected ? rgb(kAccent) : rgb(kBorder)), round, 0, line);
    }
    column->ChannelsMerge();
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar(2);
    ImGui::Dummy(ImVec2(0, 6 * u));
    if (launcher) {
        if (ImGui::Button("Open Launcher", ImVec2(-1, 0))) {
            launcherFailed = false;
            ImGui::OpenPopup("Launcher?");
        }
    }
    if (ImGui::Button("Quit game", ImVec2(-1, 0))) ImGui::OpenPopup("Quit?");
    // Down from the last entry goes to the links below, not into the middle of the page.
    const bool toLinks = ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_DownArrow);
    auto width = [&](const char* text) { return ImGui::CalcTextSize(text).x + style.FramePadding.x * 2; };
    if (ImGui::BeginPopupModal("Launcher?", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
        ImGui::Text(launcherFailed ? "The launcher could not be opened." : "Close the game and open the launcher?");
        ImGui::TextDisabled("Progress since your last save is lost.");
        ImGui::Spacing();
        if (ImGui::Button("Open Launcher")) {
            saveSettings();
            if (launcher_link::open()) ExitProcess(0);
            launcherFailed = true;
        }
        ImGui::SameLine();
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button("Cancel", ImVec2(width("Cancel") * 1.6f, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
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
    ImGui::EndChild();

    // The page: a card with the section's heading and what it is about.
    static const char* const kSectionHints[kSectionCount] = {
        "Window, resolution, frame rate and HDR.",
        "Effects of the 3D scene. The HUD and menus are not affected.",
        "Volume and speakers.",
        "Controller and keyboard buttons, vibration, mouse.",
        "Switches stay as you set them; what they give you stays in your save.",
        "Newer versions of the port.",
        "About this port and where its files are."};
    const float cardX = margin + columnWidth + 36 * u;
    const ImVec2 cardEnd(screen.x - margin, bottom);
    const float cardRound = style.ChildRounding, inset = 14 * u;
    draw->AddRectFilled(ImVec2(cardX, top), cardEnd, ImGui::GetColorU32(rgb(kSurface)), cardRound);
    draw->AddRect(ImVec2(cardX, top), cardEnd, ImGui::GetColorU32(rgb(kBorder)), cardRound);
    // The page scrolls inside the card, so its scroll bar stays clear of the round corners.
    ImGui::SetCursorScreenPos(ImVec2(cardX, top + inset));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(32 * u, 12 * u));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##content", ImVec2(cardEnd.x - cardX - 8 * u, bottom - top - inset * 2),
                      ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    ImGui::PushFont(g_fontTitle);
    ImGui::TextUnformatted(kSectionNames[g_section]);
    ImGui::PopFont();
    ImGui::TextDisabled("%s", kSectionHints[g_section]);
    ImGui::Dummy(ImVec2(0, 8 * u));
    ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.45f);
    switch (g_section) {
    case kDisplay: changed |= drawDisplay(st); break;
    case kGraphics: changed |= drawGraphics(st); break;
    case kAudio: changed |= drawAudio(st); break;
    case kControls: changed |= drawControls(st); break;
    case kTrainer: {
        focusFirstOption();
        auto toggle = [&](const char* label, std::atomic<bool>& flag) {
            bool value = flag.load();
            if (!ImGui::Checkbox(label, &value)) return;
            flag = value;
            changed = true;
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
        if (ImGui::Button("Disable all cheats")) {
            trainer::disable();
            changed = true;
        }
        ImGui::TextWrapped("Actions apply when gameplay resumes. Disable all stops switches; it does not undo money, purchases or unlocks.");
        break;
    }
    case kUpdate: changed |= drawUpdate(st); break;
    case kAbout: drawAbout(); break;
    }
    ImGui::PopItemWidth();
    if (g_focusTo == Focus::Content) g_focusTo = Focus::None;  // a page without controls (About)
    g_popupOpen = g_popupOpen || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    ImGui::EndChild();

    // The prompt bar: key caps as the launcher draws them, the version on the right.
    draw = ImGui::GetWindowDrawList();
    float x = margin;
    const float capY = screen.y - promptHeight * 0.5f;
    auto prompt = [&](const char* cap, const char* action) {
        const ImVec2 capText = ImGui::CalcTextSize(cap);
        const ImVec2 pad(9 * u, 5 * u);
        const ImVec2 a(x, capY - capText.y * 0.5f - pad.y), z(x + capText.x + pad.x * 2, capY + capText.y * 0.5f + pad.y);
        draw->AddRectFilled(a, z, ImGui::GetColorU32(rgb(kText)), 5 * u);
        draw->AddText(ImVec2(a.x + pad.x, a.y + pad.y), ImGui::GetColorU32(rgb(kOnAccent)), cap);
        draw->AddText(ImVec2(z.x + 8 * u, capY - capText.y * 0.5f), ImGui::GetColorU32(rgb(kText)), action);
        x = z.x + 8 * u + ImGui::CalcTextSize(action).x + 30 * u;
    };
    prompt("A", "Select");
    prompt("B", "Back");
    prompt("LB / RB", "Section");
    prompt("F1 / Esc", "Close");
    char footer[96];
    std::snprintf(footer, sizeof(footer), "Lollipop Chainsaw Rechopped %s", update::version());
    const ImVec2 footerSize = ImGui::CalcTextSize(footer);
    // The two links on the right; a narrow window shortens Discord's label, then both, then shows
    // only their pictures.
    const float gap = 10 * u, right = screen.x - margin;
    const bool shortDiscord = right - linkWidth(kCoffee.label, u) - gap - linkWidth(kDiscord.label, u) < x;
    const bool shortCoffee = shortDiscord && right - linkWidth(kCoffee.label, u) - gap - linkWidth(kDiscord.shortLabel, u) < x;
    const bool pictures = shortCoffee && right - linkWidth(kCoffee.shortLabel, u) - gap - linkWidth(kDiscord.shortLabel, u) < x;
    const char* coffeeLabel = pictures ? "" : shortCoffee ? kCoffee.shortLabel : kCoffee.label;
    const char* discordLabel = pictures ? "" : shortDiscord ? kDiscord.shortLabel : kDiscord.label;
    const float coffee = right - linkWidth(coffeeLabel, u);
    const float discord = coffee - gap - linkWidth(discordLabel, u);
    if (toLinks) {
        ImGui::GetCurrentContext()->NavId = 0;
        ImGui::SetKeyboardFocusHere();
    }
    drawLink(kDiscord, discordLabel, drawBubble, discord, capY, u);
    drawLink(kCoffee, coffeeLabel, drawMug, coffee, capY, u);
    g_popupOpen = g_popupOpen || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    if (discord - 24 * u - footerSize.x >= x)  // a narrow window has no room for the version
        draw->AddText(ImVec2(discord - 24 * u - footerSize.x, capY - footerSize.y * 0.5f), ImGui::GetColorU32(rgb(kMuted)), footer);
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
    g_device = device;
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
    if (g_open) menu_look::start();  // the disc's logo and lettering, read once
    applyLook();
    ImGui_ImplDX11_NewFrame();
#ifdef _WIN32
    ImGui_ImplWin32_NewFrame();
#else
    ImGui_ImplSDL3_NewFrame();
#endif
    // The fonts are rasterized at kFontPx: scale them to the launcher's text, 22 units (a unit is
    // 1/800 of the window's height).
    ImGuiIO& io = ImGui::GetIO();
    float px = 22.0f * io.DisplaySize.y / 800.0f;
    px = px < 15.0f ? 15.0f : px > 72.0f ? 72.0f : px;
    io.FontGlobalScale = px / (g_fontBody && g_fontBody->FontSize > 20 ? kFontPx : 13.0f);
    if (g_open) feedNavigation();
    applyRounding(io.DisplaySize.y / 800.0f);
    ImGui::NewFrame();
    if (showFps && !g_open) drawFps(fps);  // the menu's logo is in that corner
    if (g_open) drawMenu();
    ImGui::Render();
    g_context->OMSetRenderTargets(1, &target, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    g_padPressed = 0;
}

}  // namespace lc::host::overlay
