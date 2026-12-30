# Deferred experiments

These files preserve research, not accepted runtime changes. CMake and packaging
do not consume this directory.

`shader-stall-timing.patch` records the opt-in `LOLLIPOP_PAUSE_SHADER_STALLS=1`
experiment described in [the project handoff](../history/PROJECT_HANDOFF.md). Inspect it
and use a separate checkout before applying it. `git apply --check` checks its
applicability; it does not establish correctness. It changes engine time accounting,
audio pause behavior and the normal foreground request. Audio sync, fixed-step
behavior, partial waits crossing a time sample and clock consumers still require
validation. It does not eliminate compilation stalls or precompile level shaders.

`compile_latency.cpp` compares FXC flags against a caller-supplied local pixel
shader. It contains no game shader. Build from a VS developer shell:

```powershell
clang-cl /nologo /std:c++20 /EHsc docs/experiments/compile_latency.cpp /Fe:build/compile_latency.exe /Fo:build/compile_latency.obj /link d3dcompiler.lib
build/compile_latency.exe <local-shader.hlsl>
```

One local sample measured approximately 1828 ms at optimization level 1, 1277 ms
at level 0 and 376 ms with optimization skipped. The skipped-optimization bytecode
was larger (88,004 versus 34,568 bytes); GPU execution cost was not validated.
This is not justification to change the shipping compiler flags.

`disc-shader-prefetch.patch` extracts pixel shader microcode from the game's
packages when they open (UE3 compressed chunks and SeekFreeShaderCache groups,
LZX through libmspack) and queues it as lowest-priority compiles. Extraction is
exact, but blind prefetch made cold waits worse or no better (measurements in the
patch header and the project handoff). It includes a synthetic-package unit test.

Follow-up (2026-12-16): the extractor is now in the runtime (runtime/gpu/disc_shaders.cpp),
used up front by `LollipopChainsaw.exe --prepare-shaders` (compile everything before play,
nothing competes with the game) instead of during play. See CLAUDE.md, Shader compilation.

`xenonrecomp-scratch-locals.patch` (2026-12-16) is a generator option `scratch_as_local`: r0,
r2, r11, r12 and f0 become function locals that start from ctx and are stored back before every
call (a marker replaced after the body is generated). Correct (Stage 5 combat, identical shots),
but 1x uncapped Stage 00 averaged 156.9 fps against 157.7 without it over 5+5 alternating runs
on a quiet machine: no gain, not adopted. Apply to ../_Tools/XenonRecomp on top of the patches in
tools/setup_generator.py, then add `scratch_as_local = true` to config/lollipop.toml.
