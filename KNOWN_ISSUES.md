# Known issues

- **First-time hitches:** the first time an effect appears, the graphics driver compiles its
  shader and the picture can hitch. Preparing the shaders first (offered by the launcher, or
  F1 > Graphics) removes most of it; that takes 15 to 20 minutes and up to 600 MB. Starting a level
  also has one slow frame (about 0.07 s).
- **Performance:** measured on one PC only (i7-10750H, RTX 3070 Laptop). With shaders prepared,
  all seven stages hold 60 FPS at 1080p; 120 FPS is limited by the processor and drops at times.
  4K60 worked in short tests, but this laptop slows down when hot. The game's own loading cards
  run at 30 FPS, as on the console.
- **Rendering:** exposure and fog have not been compared with a real Xbox 360. The optional
  ambient occlusion (off by default) can show faintly on glowing, see-through effects.
- **Progression:** every stage loads and plays, but nobody has finished the whole campaign on
  this port in one go. Keep more than one save.
- **Cheats:** grants/unlocks can affect saves permanently; scripted restrictions
  still apply. Cheat-assisted progress is not evidence of normal progression.
- **Installation:** the Windows package brings its own compiler and Python. The setup was tested with the
  installed developer tools hidden, but not on a PC that never had them.
- **Controllers:** remapping was tested without a physical controller.
- **Updates:** test versions marked "pre-release" on GitHub are not offered by the F1 menu's updater.
- **Linux:** tested only under WSL with a software renderer (title, menus, gameplay, settings and
  the first-start code build). Not yet tried on a real Linux PC or Steam Deck. Linux packages
  bring their own compiler, so Python is the only extra tool they need.

Fixed since earlier notes: the flickering box around the bus fire (December 17, 2026), black
Stages 3-5 and black distant objects.
