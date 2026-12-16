#pragma once
// Ultrawide ([display] aspect_ratio): the main view's projection is made wider (Hor+: the vertical
// field of view stays, more is seen at the sides; kernel/script_trace.cpp) and the 3D scene is
// rendered that much wider (TenchuZ's design, from TenchuZ_Recomp).
// The HUD, menus and movies keep their 16:9 layout in the middle of the picture.

namespace lc::host {

// Picture aspect of this run (16:9 and wider); fixed at the first call, so changes apply at
// the next start. aspect_ratio = auto takes the primary monitor's shape.
float pictureAspect();
// pictureAspect() / (16 / 9): how much wider than the original the 3D scene is (1 = off).
float wideFactor();
// The primary monitor's width / height (0 if unknown).
float monitorAspect();

}  // namespace lc::host
