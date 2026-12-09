# Azahar Wii U

A native Wii U port of **Azahar**, the Nintendo 3DS emulator based on Citra, with an ARM-to-PowerPC recompiler and
a GX2 graphics backend.

NOTICE: this is an experimental build. Lighter 3DS games run close to full speed, the heaviest ones do not (see
[BENCHES-WiiU.md](BENCHES-WiiU.md)). It is primarily a test bed for driving performance, stability and usability
work across a suite of Wii U emulators.

This project only exists because of the work of the Azahar and Citra developers and everyone before them, the wut
toolchain and much more.

**Version Exp3** (experimental build; based on Azahar 2126.2). The title menu shows the exact build, e.g.
"Azahar Exp3 (build 11235, 1058003fb)".

See: AI / Claude Disclosure below

## Status as of Exp3

- **Target:** full speed in New Super Mario Bros. 2 and Mario Kart 7, then Pokemon Omega Ruby / Alpha Sapphire.

### Done

- New Super Mario Bros. 2 at ~90% in the tested level (~81% over free play), Mario Kart 7 at ~70% (~84% in a
  longer race), Pokemon Omega Ruby's title at ~47% (Exp2.1: 79% and 58%).
- An ARM-to-PowerPC recompiler on top of Citra's interpreter: native VFP, guest registers kept in host registers,
  a guest memory window (fastmem) with masked addresses.
- A GX2 graphics backend: Citra's fragment shaders compiled to GX2 on the console, PICA vertex shaders run on the
  GPU, GPU present; the GPU thread runs on its own core.
- GPU command work and audio results no longer stall the emulated CPU (worker threads, double-buffered audio).
- Pokemon Omega Ruby / Alpha Sapphire render correctly on the console (lighting, skinned models with aligned vertex
  fetch, depth passes, projected light).
- A save-state hotkey, and a watchdog that reports stalls over the network.

### Planned next

- The emulated CPU (core 1) in New Super Mario Bros. 2 and Mario Kart 7: the recompiler and the GPU-command path.
- Pokemon: the rasterizer cache on the GPU thread (core 2), its limit; gameplay benches from in-game states.
- Super Mario 3D Land: missing polygons and speed.
- A safe texture re-upload skip (Pokemon +9-11%, off since Exp3: see [KNOWN-ISSUES-WiiU.md](KNOWN-ISSUES-WiiU.md)).

See also:

- [Known issues](KNOWN-ISSUES-WiiU.md)
- [Build notes](BUILD-NOTES-WiiU.md)
- [Benches](BENCHES-WiiU.md)

## Installing

Requires a Wii U running the Aroma homebrew environment.

1. Copy `azahar-exp3.wuhb` to `sd:/wiiu/apps/citra/`.
2. Put your decrypted 3DS games (`.cci`, `.cxi`, `.3ds`, `.3dsx`) in `sd:/wiiu/azahar/games/`.
3. Launch **Azahar Exp3** from the Wii U Menu and pick a game.

The first time a game shows a new effect, its shader is compiled on the console, which pauses the game briefly;
compiled shaders are kept on the SD card.

Files under `sd:/wiiu/azahar/` (an existing `sd:/wiiu/citra/` is used when `sd:/wiiu/azahar/` doesn't exist):

| Path | Contents |
|---|---|
| `games/` | your games |
| `sysdata/` | optional: your 3DS system files (fonts, shared data) |
| `settings.txt` | optional switches, one `key=value` per line |
| `states/` | save states |
| `shadercache.bin` | compiled graphics shaders |

## Settings

Every switch has the console-tested default, so `settings.txt` is only for changes, e.g. `framelimit=0` (run
unthrottled). How settings and keys work is described in [BUILDING-WiiU.md](BUILDING-WiiU.md).

## Features

- **ARM-to-PowerPC recompiler** for the 3DS's CPU, with native VFP and a guest memory window
- **GX2 graphics**: the top screen on the TV, the bottom screen on the GamePad (touch works)
- **GamePad, Pro Controller and Classic Controller** input
- **Three cores:** the emulated CPU, the GPU thread and worker threads (audio, GPU commands, vertex shading)
- **Audio** through the console's audio hardware (AX)
- **Save states:** hold the left stick click for about 1 second

## Controls

| Action | GamePad |
|---|---|
| A B X Y | A B X Y |
| L / R | L / R |
| ZL / ZR | ZL / ZR |
| Start / Select | + / − |
| D-pad, Circle Pad | D-pad, left stick |
| C-Stick (New 3DS) | right stick |
| 3DS HOME button | right stick click |
| Touch screen | GamePad touch screen |
| Save state | hold the left stick click ~1 s |
| Quit to the Wii U Menu | HOME, then Close |

Pro Controllers and Classic Controllers use the same layout (no touch screen).

## Building for Wii U

See [BUILDING-WiiU.md](BUILDING-WiiU.md).

## Credits

- **Azahar** and **Citra** — the Azahar and Citra developers and contributors.
- **teakra** (DSP), **dynarmic** (ARM decoder front end) and the other libraries listed in the notices.
- **wut** (Wii U toolchain & library) — the devkitPro / wut team.
- **CafeGLSL** — Exzap; compiles the emulator's GLSL shaders to GX2 on the console.
- **Wii U port & optimizations** — perfcrash26, with Claude (see below).

Licences and notices for all of these: [THIRD-PARTY-NOTICES-WiiU.md](THIRD-PARTY-NOTICES-WiiU.md). This is an
independent build, not supported by the Azahar project: see the disclaimer in [README.md](../README.md).

## Known issues

See [KNOWN-ISSUES-WiiU.md](KNOWN-ISSUES-WiiU.md), by build, the latest first.

## More

- [BUILD-NOTES-WiiU.md](BUILD-NOTES-WiiU.md): what's new, by build
- [BENCHES-WiiU.md](BENCHES-WiiU.md): speed per game, by build
- [KNOWN-ISSUES-WiiU.md](KNOWN-ISSUES-WiiU.md): known issues, by build
- [DESIGN-WiiU.md](DESIGN-WiiU.md): what makes the Wii U build fast, and what's next
- [BUILDING-WiiU.md](BUILDING-WiiU.md): building from source, SD card layout, test runs
- [THIRD-PARTY-NOTICES-WiiU.md](THIRD-PARTY-NOTICES-WiiU.md): third-party code and its licences
- [README-AZAHAR.md](../README-AZAHAR.md): the original Azahar README (other platforms)

## AI / Claude Disclosure

This Wii U port — the ARM-to-PowerPC recompiler, the GX2 graphics backend, the threading and multi-core layout,
the big-endian fixes, the AX audio, and the build and test tooling — was developed by perfcrash26 working with
**Claude (Anthropic's AI coding assistant, via Claude Code)**. Claude wrote and edited the code, ran the
build-and-test cycles, and analyzed the profiling data; every change was directed and reviewed, and tested in an
emulator and on real hardware. The Azahar emulator is the work of its developers (see Credits).
