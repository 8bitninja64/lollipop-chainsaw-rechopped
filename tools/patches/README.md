# Generator patches

Applied in order to hedge-dev/XenonRecomp commit
`c5bfd90d87f2ed0db8cff5c19ea3aff0e161e527` by `tools/setup_generator.py`.

1. `xenonrecomp-darkness.patch` and
2. `xenonrecomp-corrections.patch`: copied unchanged from The Darkness Recomp
   (portingpete/The-Darkness-Recomp @ `98f0bcd`, GPLv3). Additional PowerPC/VMX
   translations, reachable-instruction and inline switch recovery, explicit
   semantic diagnostics, translation-unit counts, the guest timebase hook, and
   correctness fixes. See that repository's `tools/patches/README.md`.
3. `xenonrecomp-tenchuz.patch`: instructions Lollipop Chainsaw needs that the series
   lacked:
   - `vpkuwus` / `vpkuwus128` (58 sites, mostly in the `.embsec_` sections):
     unsigned word to halfword pack with unsigned saturation.
   - `vslo` / `vslo128` (2 sites): vector shift left by octet.
   - `vcmpbfp` / `vcmpbfp128` and their record forms (2 sites): bounds compare.
     Upstream emitted a debug trap here.

The VSCR saturation bit is not modelled, matching the existing pack instructions.

Last, after `xenonrecomp-lollipop.patch` and `xenonrecomp-lollipop-float16.patch` (see CLAUDE.md):
`xenonrecomp-lollipop-share-registers.patch`: `share_registers = [addresses]` in
   `[main]`. With `non_volatile_as_local`, those functions (and the register save/restore
   helpers) keep the non-volatile registers in ctx; a call to one stores the caller's
   locals into ctx, reloads them after it and restores ctx to the caller's entry values.
   Non-volatile locals start from ctx (`PPC_CONFIG_SHARE_REGISTERS` keeps the ctx fields),
   and setjmp stores and reloads them. Modeled on ReXGlue SDK's register sharing functions.
