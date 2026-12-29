#pragma once
// The game's launcher (Recomp Hub, shipped as launcher(.exe) next to the game): opened first when the
// game is started on its own, and the way back from the game ("Open Launcher").

namespace lc::host::launcher_link {

// Recomp Hub started this game and waits for it (RECOMP_HUB_RETURN), or lies next to it.
bool available();
// Asks the waiting Recomp Hub to open its window once the game has closed, or starts the one next
// to the game. True: the caller saves and quits.
bool open();
// A restarted game is no longer the one Recomp Hub waits for, and starts as the game again (not
// the launcher): call before starting it.
void forgetWaitingLauncher();
// LollipopChainsaw started with no arguments by the player: starts the launcher next to it in place of the
// game and returns true (the caller exits). False when there is none, or when a launcher, a test or a
// restart (LOLLIPOP_NO_LAUNCHER) started the game.
bool openInsteadOfGame();

}  // namespace lc::host::launcher_link
