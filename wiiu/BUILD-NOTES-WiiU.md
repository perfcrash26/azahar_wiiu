# Azahar Wii U: build notes

By build, the latest first. Speed per game: [BENCHES-WiiU.md](BENCHES-WiiU.md); known issues: [KNOWN-ISSUES-WiiU.md](KNOWN-ISSUES-WiiU.md).

## Exp7 (not released yet)
- SD card folders: the owner's release layout. The app is `sd:/wiiu/apps/perfcrash26_azahar/azahar.wuhb`, its data
  folder `sd:/wiiu/perfcrash26/azahar/` (games, sysdata, settings, states, shader cache); `sd:/wiiu/azahar/` is no
  longer read. When updating, move everything in `sd:/wiiu/azahar/` to `sd:/wiiu/perfcrash26/azahar/` and delete
  `sd:/wiiu/apps/azahar/`.
- Release download: `Azahar-WiiU-Exp7.zip`, one top folder holding the `wiiu` folder to copy to the SD root, the
  release notes, licences and `SHA256SUMS`.

## Exp6 (2026-12)
- Speed (console, [BENCHES-WiiU.md](BENCHES-WiiU.md)): Monster Hunter Stories intro 33.4 fps (Exp5: 21.2), Pokemon
  Omega Ruby title 48.5 fps (45.2), New Super Mario Bros. 2 from boot 55.0 fps (45.8). Other games within ~2 %.
- Geometry shaders on the GPU (`gsgpu`, default on): point-mode geometry-shader draws with a straight-line program
  run as one GX2 shader (vertex and geometry stages together) drawn instanced, one instance per point, instead of
  on the CPU. 32-bit float per-instance streams are fetched from word-swapped copies, which fixed Pokemon's title
  smoke being drawn too thick. Tested against Azahar's CPU geometry pipeline on recorded draws (host tests) and by
  frame hashes in an emulator.
- Vertex word fetch (`vtxwordfetch`, default on): an unaligned byte attribute inside one aligned word is fetched
  from that word, so the array needs no repacked copy (New Super Mario Bros. 2's main vertex layout).
- Splash: "Azahar 3DS Emulator for Wii U", the version line with the Exp level, and a credit line for the Azahar
  team and the Citra developers.
- Code: the geometry-shader and hardware-vertex draws split into steps that share their parts; the diag build's
  counters are compiled out of the final build.

## Exp5 (2026-12)
- Speed (console, [BENCHES-WiiU.md](BENCHES-WiiU.md)): Zelda: A Link Between Worlds 33.0 fps (Exp4: 17.1), Super
  Mario 3D Land 35.4 fps (28.6), Monster Hunter Stories intro 21.2 fps (20.0; the intro's first 700 frames
  20.4 -> 26.7 fps). Other games unchanged within ~1 %.
- GPU write map: covers VRAM (`vrammap`), marks exact byte spans per page and exact display-transfer sizes
  (`markexact`), 32 pages per atomic (`markwords`): CPU reads of GPU-written memory wait far less often.
- Recompiler: Thumb code compiled (`jitthumb`), register-specified shifts (`jitregshift`), double multiply and
  single/double conversion (`jitvdbl`), LDRD/STRD (`jitdual`), VMOV between core and VFP registers (`jitvmovrr`).
- Kernel: GetSystemTick answered without the full HLE call (`svctick`).
- Each change has its own key (default on, each checked on the console against off with equal frame hashes) and a
  unit or differential test against the interpreter. `jitsvc` (the tick inside compiled regions) is in, default off.

## Exp4 (2026-12)
- Speed (console, [BENCHES-WiiU.md](BENCHES-WiiU.md)): Pokemon Omega Ruby title 45.4 fps (Exp3: 28.0) and 46.1 fps
  walking in gameplay; Super Mario 3D Land 28.6 fps; New Super Mario Bros. 2 53.0 fps in the first level, 50.1 fps
  in the longer stretch (Exp3: 43.1); Mario Kart 7 41.3 fps, 47.5 in a longer race (Exp3: 42.1, 50.2). Newly
  running well: Zelda: Ocarina of Time 3D 59.4 fps.
- Vertex shaders compiled straight to Wii U GPU code (`vspath=gx2`, the default): no GLSL step and no shader
  compiler wait for geometry. CafeGLSL (`vspath=glsl`) and the CPU (`vspath=cpu`) stay selectable. On the console,
  against CafeGLSL: New Super Mario Bros. 2 50.5 / 42.0 fps, Super Mario 3D Land 24.8 / 16.5, Pokemon Omega Ruby
  44.7 / 21.7.
- Pixel shaders compile in the background (`gx2async`) with a general stand-in shader drawing meanwhile
  (`gx2_standin`), so a new effect no longer stops the game; pipelines with the same pixel shader share one compile.
  Compiled shaders are kept per game: `sd:/wiiu/azahar/shadercache/<title ID>.bin` (the old shared
  `shadercache.bin` is no longer used and can be deleted).
- GPU work: textures decoded by the GPU (tiled and linear surfaces), depth read back on the GPU, light and fog
  tables as rings that no longer wait for the GPU, vertex arrays read in place, framebuffer lookups memoised.
- Graphics fixes: Fire Emblem Echoes sky (cube textures), Monster Hunter Stories scenes (shadow textures), A Link
  Between Worlds name-entry screen shown in bands, Super Mario 3D Land stray geometry (vertex data raced with the
  GPU thread).
- Fixed: Mario Kart 7 and A Link Between Worlds freezes (an interrupt was raised before the GPU work it reports had
  run); Pokemon Omega Ruby / Alpha Sapphire "SD card could not be recognized" on the second start (folder listings
  were read in the wrong byte order); Fire Emblem Echoes black screen (no Circle Pad Pro is attached by default any
  more; `cpp=1` attaches one); A Link Between Worlds now reaches its title screen.
- Menu: a splash screen (logo, version, Exp level), the game's title next to each file name in the picker, and a
  loading screen with the game's name until it draws (keys `splash`, `gametitles`, `loadscreen`).
- Every feature has its own key and can be switched off in `settings.txt` (see [BUILDING-WiiU.md](BUILDING-WiiU.md)).
- Code: the Wii U code is reorganised into modules (`src/azahar_wiiu/`, `video_core/renderer_gx2/`,
  `video_core/wiiu/`, the JIT under `core/arm/dyncom/jit_ppc/`), with host unit tests, a battery harness for Cemu
  and the console (`wiiu/tests/`) and a CI workflow. Measurement-only code moved to the diag branch.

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
  `CMakePresets.json` (`wiiu` final build, `wiiu-diag`); see [BUILDING-WiiU.md](BUILDING-WiiU.md).
- This build has no logging and no profiling (no UDP or SD log, no sampler, spinners or watchdog); the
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
- First build. Mario Kart 7 ~30.5 fps (51 %), New Super Mario Bros. 2 ~45 fps (75 %).
