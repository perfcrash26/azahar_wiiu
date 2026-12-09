# Azahar Wii U

An experimental native Wii U port of Azahar, the Nintendo 3DS emulator (based on Citra).

- **[README-WiiU.md](wiiu/README-WiiU.md)**: the Wii U build: installing, controls, features, what comes next
  - [BUILD-NOTES-WiiU.md](wiiu/BUILD-NOTES-WiiU.md): what's new in each build
  - [BENCHES-WiiU.md](wiiu/BENCHES-WiiU.md): speed per game, by build
  - [KNOWN-ISSUES-WiiU.md](wiiu/KNOWN-ISSUES-WiiU.md): known issues, by build
  - [DESIGN-WiiU.md](wiiu/DESIGN-WiiU.md): what makes the Wii U build fast, and what's next
  - [BUILDING-WiiU.md](wiiu/BUILDING-WiiU.md): building from source, SD card layout, test runs
  - [THIRD-PARTY-NOTICES-WiiU.md](wiiu/THIRD-PARTY-NOTICES-WiiU.md): third-party code and licences
- **[README-AZAHAR.md](README-AZAHAR.md)**: the original Azahar README, kept for reference. Its instructions and
  links are for the other platforms, not the Wii U build.

You need your own 3DS games, dumped from cartridges you own; none are included.

## Where the Wii U code is

- `src/citra_wiiu/`: the Wii U frontend (app, game picker, input, GX2 output, audio sink, test batteries).
- `src/video_core/renderer_gx2/`: the GX2 graphics backend.
- `src/core/arm/dyncom/jit_ppc/`: the ARM-to-PowerPC recompiler.
- `src/core/wiiu_fastmem.*`: the guest memory window; `src/common/wiiu_*`: Wii U paths, profiling, the watchdog.
- `wiiu/`: the Wii U documentation (above).

## Disclaimer

This is an independent build. It is **not supported by** the Azahar project or its developers.

- **Do not report bugs in this build to Azahar**: not on its GitHub, forums or Discord. Problems here are most
  likely caused by this build, not by Azahar.
- Report Wii U issues in this repository's [Issues](../../issues).
