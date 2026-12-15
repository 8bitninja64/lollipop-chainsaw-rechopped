# Windows alpha known issues

- **Bus engine fire:** a flickering rectangular effect remains around the front of
  the Stage 00 bus, affecting nearby surfaces and Juliet. Investigation is on hold.
  Camera position changes where the effect is visible. No confirmed fix is claimed.
- **Performance:** with a warm shader cache the Stage 00 checkpoint route holds 60 FPS
  at 1x (worst frame 17.8 ms over 60 s) on an i7-10750H / RTX 3070 Laptop; 120 FPS
  averages 119 with occasional drops (CPU-bound on the engine's main thread at 1x,
  GPU-bound at 3x). Other levels and hardware are not measured; a locked 4K60 has
  not been verified.
  A fresh shader cache can cause long black loading periods and multi-second
  first-use stalls (reduced in December 2026 from ~98 s to 14-19 s of blocking
  compiles on the Stage 00 checkpoint route; not eliminated). A warm-cache FPS result does not represent first-run performance.
- **Rendering:** exposure, fog, distant black objects and some effects still require
  comparison with original hardware. Experimental renderer changes are not approved
  merely because they compile or pass isolated tests.
- **Progression:** local Stage 00 gameplay and restored car/bus cinematics have been
  observed during development. Full campaign completion is not certified.
- **Cheats:** grants/unlocks can affect saves permanently; scripted restrictions
  still apply. Cheat-assisted progress is not evidence of normal progression.
- **Installation:** first launch needs Python and a C++/Clang toolchain. Clean-machine
  installation of the final candidate still needs validation.
- **Updates:** alpha discovery through the in-app updater is not implemented.
- **Platforms:** this release targets Windows x64. Linux remains untested.

Earlier development observations are not a substitute for testing the exact
release ZIP. See `RELEASE_READINESS.md` in the source tree for release gates.
