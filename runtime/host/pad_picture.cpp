#include "host/pad_picture.h"

#include "host/menu_look.h"

namespace lc::host::pad_picture {
namespace {

// All measures are parts of the picture's width.
constexpr float kFace = 0.034f, kStick = 0.066f, kSmall = 0.020f, kArm = 0.021f, kReach = 0.064f;
constexpr ImVec2 kPad{0.365f, 0.415f};  // the middle of the D-pad

ImU32 color(uint32_t rgb, float alpha = 1.0f) {
    return ImGui::GetColorU32(ImVec4(((rgb >> 16) & 255) / 255.0f, ((rgb >> 8) & 255) / 255.0f, (rgb & 255) / 255.0f, alpha));
}

ImVec2 center(int button) {
    switch (button) {
    case A: return {0.755f, 0.330f};
    case B: return {0.820f, 0.265f};
    case X: return {0.690f, 0.265f};
    case Y: return {0.755f, 0.200f};
    case LB: return {0.250f, 0.105f};
    case RB: return {0.750f, 0.105f};
    case LT: return {0.250f, 0.035f};
    case RT: return {0.750f, 0.035f};
    case Start: return {0.565f, 0.255f};
    case Back: return {0.435f, 0.255f};
    case LS: return {0.245f, 0.265f};
    case RS: return {0.635f, 0.415f};
    case Up: return {kPad.x, kPad.y - kReach * 0.65f};
    case Down: return {kPad.x, kPad.y + kReach * 0.65f};
    case Left: return {kPad.x - kReach * 0.65f, kPad.y};
    case Right: return {kPad.x + kReach * 0.65f, kPad.y};
    default: return {0.5f, 0.3f};
    }
}

// Half the button's width, so that a line ends at its edge.
float halfWidth(int button) {
    switch (button) {
    case A: case B: case X: case Y: return kFace;
    case LS: case RS: return kStick;
    case LB: case RB: return 0.110f;
    case LT: case RT: return 0.075f;
    case Left: case Right: return kReach * 0.35f;
    default: return kSmall;
    }
}

}  // namespace

const char* shortName(int button) {
    static const char* const names[Count] = {"A",  "B",  "X",     "Y",    "LB",    "RB",   "LT",   "RT",
                                             "Start", "Back", "LS", "RS", "Up", "Down", "Left", "Right"};
    return button >= 0 && button < Count ? names[button] : "-";
}

void draw(ImDrawList* list, ImVec2 at, float width, int lit, ImVec2 from) {
    using namespace menu_look;
    const auto p = [&](float x, float y) { return ImVec2(at.x + x * width, at.y + y * width); };
    const float line = width * 0.005f < 1.0f ? 1.0f : width * 0.005f;
    const ImU32 edge = color(kMuted), dark = color(kBg), accent = color(kAccent);
    const auto fill = [&](int button) { return button == lit ? accent : dark; };

    // Triggers and bumpers stand out from behind the body.
    for (const int button : {LT, RT, LB, RB}) {
        const ImVec2 c = center(button);
        const float w = halfWidth(button), h = 0.045f;
        const ImVec2 low = p(c.x - w, c.y - h * 0.8f), high = p(c.x + w, c.y + h);
        list->AddRectFilled(low, high, fill(button), 0.03f * width, ImDrawFlags_RoundCornersTop);
        list->AddRect(low, high, edge, 0.03f * width, ImDrawFlags_RoundCornersTop, line);
    }

    // The body: the left half's outline, then the same mirrored.
    const auto outline = [&] {
        list->PathClear();
        list->PathLineTo(p(0.300f, 0.125f));
        list->PathLineTo(p(0.700f, 0.125f));
        list->PathBezierCubicCurveTo(p(0.860f, 0.105f), p(0.915f, 0.170f), p(0.940f, 0.290f));
        list->PathBezierCubicCurveTo(p(0.965f, 0.400f), p(0.990f, 0.500f), p(0.990f, 0.590f));
        list->PathBezierCubicCurveTo(p(0.990f, 0.740f), p(0.870f, 0.760f), p(0.810f, 0.650f));
        list->PathBezierCubicCurveTo(p(0.775f, 0.580f), p(0.755f, 0.535f), p(0.700f, 0.535f));
        list->PathLineTo(p(0.300f, 0.535f));
        list->PathBezierCubicCurveTo(p(0.245f, 0.535f), p(0.225f, 0.580f), p(0.190f, 0.650f));
        list->PathBezierCubicCurveTo(p(0.130f, 0.760f), p(0.010f, 0.740f), p(0.010f, 0.590f));
        list->PathBezierCubicCurveTo(p(0.010f, 0.500f), p(0.035f, 0.400f), p(0.060f, 0.290f));
        list->PathBezierCubicCurveTo(p(0.085f, 0.170f), p(0.140f, 0.105f), p(0.300f, 0.125f));
    };
    outline();
    list->PathFillConcave(color(kSurface2));
    outline();
    list->PathStroke(edge, 0, line);

    // The line passes under the other buttons.
    if (lit >= 0 && lit < Count) {
        const float side = from.x < at.x + width * 0.5f ? 1.0f : -1.0f;
        const ImVec2 points[] = {from, ImVec2(from.x + side * width * 0.05f, from.y),
                                 p(center(lit).x - side * halfWidth(lit), center(lit).y)};
        list->AddPolyline(points, 3, accent, 0, line * 1.5f);
    }

    for (const int button : {LS, RS}) {
        const ImVec2 c = p(center(button).x, center(button).y);
        list->AddCircleFilled(c, kStick * width, fill(button));
        list->AddCircle(c, kStick * width, edge, 0, line);
        list->AddCircle(c, kStick * 0.66f * width, button == lit ? dark : edge, 0, line);
    }
    for (const int button : {Back, Start}) {
        const ImVec2 c = p(center(button).x, center(button).y);
        list->AddCircleFilled(c, kSmall * width, fill(button));
        list->AddCircle(c, kSmall * width, edge, 0, line);
    }

    // The D-pad: a cross, with the lit arm over it.
    const float a = kArm, r = kReach, x = kPad.x, y = kPad.y;
    const ImVec2 cross[] = {p(x - a, y - r), p(x + a, y - r), p(x + a, y - a), p(x + r, y - a), p(x + r, y + a), p(x + a, y + a),
                            p(x + a, y + r), p(x - a, y + r), p(x - a, y + a), p(x - r, y + a), p(x - r, y - a), p(x - a, y - a)};
    list->AddConcavePolyFilled(cross, IM_ARRAYSIZE(cross), dark);
    if (lit == Up) list->AddRectFilled(p(x - a, y - r), p(x + a, y - a), accent);
    if (lit == Down) list->AddRectFilled(p(x - a, y + a), p(x + a, y + r), accent);
    if (lit == Left) list->AddRectFilled(p(x - r, y - a), p(x - a, y + a), accent);
    if (lit == Right) list->AddRectFilled(p(x + a, y - a), p(x + r, y + a), accent);
    list->AddPolyline(cross, IM_ARRAYSIZE(cross), edge, ImDrawFlags_Closed, line);

    const float size = kFace * 1.25f * width;
    ImFont* font = ImGui::GetFont();
    for (const int button : {A, B, X, Y}) {
        const ImVec2 c = p(center(button).x, center(button).y);
        list->AddCircleFilled(c, kFace * width, fill(button));
        list->AddCircle(c, kFace * width, edge, 0, line);
        const ImVec2 text = font->CalcTextSizeA(size, 1000.0f, 0.0f, shortName(button));
        list->AddText(font, size, ImVec2(c.x - text.x * 0.5f, c.y - text.y * 0.5f), color(button == lit ? kOnAccent : kText),
                      shortName(button));
    }
}

}  // namespace lc::host::pad_picture
