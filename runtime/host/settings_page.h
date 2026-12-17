#pragma once
// The recomp's settings as rows of the game's own Options screen (Options > Recomp Settings,
// kernel/option_menu.cpp): pages of items, each with a fixed list of choices the player steps
// through with left/right, or an action run with A. The same values as the F1 menu's.
#include <string>

#include <windows.h>

namespace lc::host::settings_page {

// Every item for the Options movie: items separated by "|", fields by "~": page, label,
// kind (t toggle, c choice, a action), default choice, then the choices (an action's value text).
std::string encode();
int itemCount();

// Any thread (the game's, through the movie). change() takes effect at the next frame
// (applyPending); value() already returns it.
int value(int item);   // the current choice, -1 for an action or an unknown item
bool change(int item, int choice);
bool activate(int item);  // runs an action; false when it cannot run now (the cancel sound)

// Command processor thread, every frame (the F1 menu's thread): applies queued changes and
// writes the settings file.
void applyPending(HWND window);

}  // namespace lc::host::settings_page
