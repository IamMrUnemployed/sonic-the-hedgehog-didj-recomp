# Sonic the Hedgehog (Didj) - v2.0 source review

Original Windows port work by MrUnemployed. This is a source-review snapshot of the v2 launcher and native host-side runtime, recovered from the original development folders, not a complete independently reproducible release.

- launcher.cs: shared Windows Forms launcher, v2.0.
- lettersbuild.ps1: original final launcher compilation recipe, with its original resource references.
- Didj.txt: file validation manifest (names and SHA-256 checksums only).
- arm_cpu.h, brio_hle.cpp, elf_loader.cpp, vorbis_audio.cpp: host-side CPU state and platform/audio support.
- main_win32.cpp, gles_bridge.cpp, live.hpp, pixel3.hpp: v2 Windows frontend, graphics and display/upscale support.
- gen_arm_recomp.py: original translation tool; local development paths removed in this review copy.
- stb_vorbis.c: third-party audio decoder with its original license notice intact (Sean Barrett).

Original cartridge contents, firmware, game artwork, saved progress, translated game code, generated object code, embedded resource archives, and executables are intentionally not included. No game data is supplied by this directory.

Historical layout: the launcher source and launcher build recipe were in the project root. The platform sources were in sth/runtime; the final Windows frontend and OpenGL bridge were in Graphics/Didj, with live.hpp and pixel3.hpp in Graphics; the recompiler was in sth/tools. The object files and resource dependencies in the old build recipe were local build artifacts and are not in this export.

The public release is **v2.0**. The final generated-code patch and runtime packaging inputs have not yet been verified as a clean public build. This source review does not establish that the downloadable launcher is fully reproducible or satisfies RecompLauncher's listing criteria. No new license grant is made by this source snapshot; third-party license notices are retained.
