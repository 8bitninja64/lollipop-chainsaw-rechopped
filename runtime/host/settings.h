#pragma once
// User settings, read from LollipopChainsaw.ini next to the executable (created with
// documented defaults on first run).
#include <cstdint>
#include <map>
#include <string>

namespace lc::host {

struct Settings {
    // Display
    bool fullscreen = false;      // borderless fullscreen on the current monitor
    int windowWidth = 1280;
    int windowHeight = 720;
    bool vsync = true;
    float aspectRatio = 16.0f / 9.0f;  // picture shape, width / height (0 = auto: the monitor's; host/aspect.h)
    float resolutionScale = 1;    // internal resolution multiplier (1 = 720p, 1.5 = 1080p, 2 = 1440p, 3 = 4K)
    int anisotropy = 16;          // texture filtering, 1 = off
    int frameRateLimit = 60;      // 30 = original pacing, 0 = unlimited, -1 = the display's refresh rate
    bool showFps = false;         // frame rate counter in the top left corner
    int brightness = 100;         // picture brightness, percent (gamma curve; 100 = original)
    bool hdr = false;             // HDR10 output when Windows HDR is on for the monitor
    int hdrPeakNits = 0;          // brightest highlights (0 = the display's peak brightness)
    int hdrPaperWhiteNits = 0;    // mid tones and the menu (0 = Windows' SDR content brightness)
    int hdrHighlights = 100;      // highlight expansion of the 3D scene, percent (0 = none)
    bool upscaleBicubic = true;   // upscale_filter: bicubic (Catmull-Rom) or bilinear
    // Graphics: effects the original does not have, on the 3D scene only (post_effects.h)
    bool ambientOcclusion = false;  // screen-space ambient occlusion
    int aoStrength = 100;         // percent
    int aoRadius = 80;            // game units (about centimeters)
    bool indirectLight = false;   // experimental color bleeding with the ambient occlusion
    int sharpening = 0;           // contrast-adaptive sharpening, percent (0 = off)
    int msaa = 2;                 // samples of the title's 2x MSAA targets: 2, 4 or 8 (next start)
    bool stableBloom = true;      // bloom from the 720p footprint at resolution scales above 1
    int sceneHaze = 100;          // depth-of-field haze of the stages' composite, percent (100 = original)
    int fieldOfView = 100;        // gameplay camera field of view, percent of the original
    // Game
    std::string disc;             // the disc image chosen on the first start (UTF-8)
    bool updateCheck = true;      // look for a newer release on GitHub at startup (F1 > Update)
    bool skipIntro = true;        // skip the logo movies at startup (Movies/CL_*.bik)
    bool pauseInBackground = true;  // pause the game while its window is not in front
    bool muteInBackground = true;   // silence while its window is not in front
    bool thongMode = true;        // Thong Mode: the uniform's shorts become the seashell bikini bottoms
    // Audio
    int volume = 100;             // master volume, percent
    bool mute = false;
    int speakers = 0;  // 0 = the device's layout (the game's 5.1 mix), 2 = stereo fold-down
    // Input
    float mouseSensitivity = 1.0f;
    bool invertMouseY = false;
    int rumble = 100;             // controller vibration strength, percent (0 = off)
    int stickDeadzone = 0;        // extra radial deadzone of the controller sticks, percent (0 = the game's own)
    // The trainer switches as saved ([cheats]); while playing host/trainer.h holds them.
    bool cheatHealth = false, cheatSpecial = false, cheatMedals = false, cheatTickets = false;
    bool cheatOneHit = false, cheatStages = false;
    // Keyboard bindings: controller control -> key names ("w", "space", "mouse1", ...).
    std::map<std::string, std::string> keys;
    // Controller remapping: game control -> the physical button driving it (Xbox names).
    std::map<std::string, std::string> pad;
};

// Widest aspect_ratio accepted (three 16:9 monitors side by side).
constexpr float kMaxAspectRatio = 48.0f / 9.0f;
// "16:9", "21:9", "32:9", "auto" (0) or a number; false if the text is none of these.
bool parseAspectRatio(const std::string& text, float& aspect);
std::string aspectRatioText(float aspect);

const Settings& settings();
// The same settings for the F1 menu (command processor thread), and writing them
// back to LollipopChainsaw.ini: changed values replace their lines, comments are kept.
Settings& editableSettings();
void saveSettings();
// Restores the [keyboard] bindings of the default settings file.
void resetKeyboardDefaults();
// Restores the [controller] mapping of the default settings file (every button as itself).
void resetControllerDefaults();
std::string settingsFilePath();

// The frame rate limit in effect: frameRateLimit, except 30 while the front end (title
// screen and main menu, whose animations advance per frame) is showing.
int activeFrameRateLimit();
// The display's refresh rate (renderer), for frame_rate_limit -1 ("Match display"); 0 = unknown.
void setDisplayRefresh(int hertz);
// Called by the front end's per-frame code.
void noteFrontEndFrame();

// Whether the game window is in front (input.cpp); with pause_in_background the game pauses
// like under the F1 menu while it is not. gamePaused() is the menu or that.
void setWindowFocused(bool focused);
bool windowFocused();
bool gamePaused();
// F12: a PNG of the next presented frame in Pictures\Lollipop Chainsaw (renderer).
void requestScreenshot();
bool takeScreenshotRequest();

// Whether Windows HDR is on for the game window's monitor (the renderer updates it).
bool hdrAvailable();
void setHdrAvailable(bool available);
// What the HDR levels' "auto" (0) stands for on that monitor, in nits (the renderer updates it).
void setHdrAutoNits(int peak, int paperWhite);
int hdrAutoPeakNits();
int hdrAutoPaperWhiteNits();

}  // namespace lc::host
