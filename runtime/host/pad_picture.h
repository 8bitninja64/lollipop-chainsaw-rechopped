// The controller drawn on the F1 menu's Controls page (overlay.cpp).
#pragma once
#include <imgui.h>

namespace lc::host::pad_picture {

// The buttons, in the order of controllerControls().
enum Button { A, B, X, Y, LB, RB, LT, RT, Start, Back, LS, RS, Up, Down, Left, Right, Count };

constexpr float kHeight = 0.74f;  // the picture's height for a width of 1

// The name on an Xbox controller, short enough for a list beside the picture.
const char* shortName(int button);

// Draws it at `at`, `width` pixels wide, with one button lit (-1: none) and a line to it from
// `from`, on the picture's left or right.
void draw(ImDrawList* list, ImVec2 at, float width, int lit, ImVec2 from);

}  // namespace lc::host::pad_picture
