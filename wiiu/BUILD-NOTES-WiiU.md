# Azahar Wii U: build notes

By build, the latest first. Speed per game: [BENCHES-WiiU.md](BENCHES-WiiU.md); known issues: [KNOWN-ISSUES-WiiU.md](KNOWN-ISSUES-WiiU.md).

## Exp3 (2026-12)
- Speed: New Super Mario Bros. 2 ~54 fps (90 %) in the tested level, ~81 % over free play (Exp2.1: 47 fps,
  79 %); Mario Kart 7 ~42 fps (70 %), ~50 fps (84 %) in a long race (Exp2.1: ~34.5 fps, 58 %); Pokemon Omega
  Ruby title ~28 fps (47 %).
- Faster ARM JIT: VFP arithmetic straight on the FPU, smaller hot VFP code, fastmem (guest memory window,
  masked addresses, page-table check before the slow path) on by default.
- GPU commands off the emulation thread (GSP command work on core 0, recycled command-list copies),
  CPU-write invalidations of never-GPU-written pages queued instead of waited for, ETC1 textures decoded
  by the GPU.
- Audio: double-buffered DSP results (the emulation thread no longer waits for each audio frame), audio
  on core 0.
- Pokemon Omega/Alpha Sapphire on the console: lit scenes no longer black (light colours on big-endian
  hosts), models that are drawn twice keep their textures, the projected-light ground, and skinned
  models (characters, Pokemon) no longer garbled - vertex data is now fetched aligned, as the Wii U GPU
  requires.
- Save-state hotkey: hold the left stick click for about 1 s.
- The title menu shows the version, build number and commit.
- Building: one Docker image (`wiiu/Dockerfile`, with CafeGLSL) and one command with the CMake presets in
  `CMakePresets.json` (`wiiu` release, `wiiu-diag`); see [BUILDING-WiiU.md](BUILDING-WiiU.md).
- The release build has no logging and no profiling (no UDP or SD log, no sampler, spinners or watchdog); the
  "Exp3 diag" build of the same code keeps them for diagnosis.
- SD card folders: the app and its data now live only in `sd:/wiiu/apps/azahar/` and `sd:/wiiu/azahar/`; the old
  `sd:/wiiu/citra/` folders are no longer read. When updating, rename `sd:/wiiu/citra/` to `sd:/wiiu/azahar/` and
  `sd:/wiiu/apps/citra/` to `sd:/wiiu/apps/azahar/`.
- Fixed: a console freeze a few seconds after loading in some games (core 0 held by the system; the
  texture re-upload check that triggered it, which hashed texture data on the GPU thread, is now off).

## Exp2.1 (2026-12-02)
- Fixed: the New Super Mario Bros. 2 intro Koopalings (console), HOME -> Close returns to the Wii U Menu,
  games that grow their save data on the SD card (Pokemon's "SD card could not be recognized"), buttons
  ignored while a game showed no new frames. User data moved to sd:/wiiu/azahar/ (sd:/wiiu/citra/ still
  used when it is the only one).

## Exp2 (2026-12-01)
- Mario Kart 7 ~34.5 fps (58 %), New Super Mario Bros. 2 ~47 fps (78 %). Faster ARM JIT (fixed host
  registers, cheaper memory paths, native VFP), cheaper GPU thread, IRQ prediction without waiting.
  Fixed missing text glyphs and the NSMB2 wipe strip.

## Exp1
- First release. Mario Kart 7 ~30.5 fps (51 %), New Super Mario Bros. 2 ~45 fps (75 %).
