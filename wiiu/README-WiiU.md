# Azahar Wii U

A native Wii U build of **Azahar**, the Nintendo 3DS emulator based on Citra.

NOTICE: this is an experimental build. Lighter 3DS games run close to full speed, the heaviest ones do not (see
[BENCHES-WiiU.md](BENCHES-WiiU.md)). It is primarily a test bed for driving performance, stability and usability
work across a suite of Wii U emulators.

This project only exists because of the work of the Azahar and Citra developers and everyone before them, the wut
toolchain, Homebrew community and much more.

**Version Exp7** (experimental build; based on Azahar 2126.2).

See: AI / Claude Disclosure below

## Status as of Exp7

- **Target:** full speed in New Super Mario Bros. 2 and Mario Kart 7, then Pokemon Omega Ruby / Alpha Sapphire.
- **Exp7:** video scenes much faster: Fire Emblem Echoes' opening video ~26 fps, Monster Hunter Generations' intro
  ~35 fps; Metal Gear Solid 3D faster too; Pokemon Ultra Moon's screen borders no
  longer flash. New SD card folders (see Installing). First gameplay figures for 14 games, boot / start menu /
  gameplay (Ocarina of Time 3D 99 %, Layton 97 %, Ultra Moon 86 %, Fire Emblem Echoes 29 %; see the benches).
- **Exp6:** geometry-shader draws on the Wii U GPU: Monster Hunter Stories intro +58 %, Pokemon title +7 %; fewer
  vertex array copies.
- **Exp5:** A Link Between Worlds about twice as fast and Super Mario 3D Land +24 % (fewer CPU waits on GPU-written
  memory), Monster Hunter Stories faster (more of its code recompiled: Thumb, doubles, register shifts).
- **Exp4:** vertex shaders compiled straight to Wii U GPU code, pixel shaders compiled in the background with
  stand-ins, freeze and graphics fixes in more games, and a splash, game titles and a loading screen in the menu.

See also:

- [Known issues](KNOWN-ISSUES-WiiU.md)
- [Build notes](BUILD-NOTES-WiiU.md)
- [Benches](BENCHES-WiiU.md)

## Installing

Requires a Wii U running the Aroma homebrew environment.

1. Unzip `Azahar-WiiU-Exp7.zip` and copy the `wiiu` folder from inside `Azahar-WiiU-Exp7/` to the root of the SD
   card (merge it with the `wiiu` folder already there). The app goes to
   `sd:/wiiu/apps/perfcrash26_azahar/azahar.wuhb`. The other files in the zip (release notes, licences, checksums)
   are not needed on the card. On a Mac, don't click **Replace** in Finder: it deletes everything in the card's
   `wiiu` folder. Hold Option and click **Merge**, or copy only `azahar.wuhb` into
   `wiiu/apps/perfcrash26_azahar/`.
2. Put your decrypted 3DS games (`.cci`, `.cxi`, `.3ds`, `.3dsx`) in `sd:/wiiu/perfcrash26/azahar/games/` (the app
   creates the folder on first start).
3. Launch **Azahar Exp7** from the Wii U Menu and pick a game.

**From Exp6 or older:** the folders moved and the old ones are no longer read. Move everything in `sd:/wiiu/azahar/`
(games, sysdata, settings, states, shader cache) to `sd:/wiiu/perfcrash26/azahar/`, then delete
`sd:/wiiu/apps/azahar/` (the old tile).

The folder names carry the publishing GitHub account (`perfcrash26` for this repository's releases). Local builds
use `githubdev` unless GH_OWNER or `git config gh.owner` is set ([BUILDING-WiiU.md](BUILDING-WiiU.md)).

The first time a game shows a new effect, its pixel shader is compiled on the console in the background; a simpler
stand-in draws meanwhile, so the first minutes of a new game can stutter. Compiled shaders are kept on the SD card.

Files under `sd:/wiiu/perfcrash26/azahar/`:

| Path | Contents |
|---|---|
| `games/` | your games |
| `sysdata/` | optional: your 3DS system files (fonts, shared data) |
| `settings.txt` | optional switches, one `key=value` per line |
| `states/` | save states |
| `shadercache/` | compiled graphics shaders, one file per game (title ID) |
| `titles.txt` | the game titles shown in the menu (made by the app; delete it to read them again) |

## Settings

Every switch has the console-tested default, so `settings.txt` is only for changes, e.g. `framelimit=0` (run
unthrottled), `vspath=glsl` or `vspath=cpu` (other vertex shader paths), `gsgpu=0` (geometry shaders on the CPU),
`splash=0` (no splash). Each Exp7 change can be turned off: `waitskip=0`, `y2rfast=0`, `jitmedia=0`, `vfprz=0`,
`shadowskip=0`, `invexact=0`. How settings and keys work is described in [BUILDING-WiiU.md](BUILDING-WiiU.md).

## Features

- **ARM-to-PowerPC recompiler** for the 3DS's CPU, with native VFP and a guest memory window
- **GX2 graphics**: the top screen on the TV, the bottom screen on the GamePad (touch works); 3DS vertex shaders
  compiled straight to Wii U GPU code, pixel shaders compiled in the background and cached per game
- **Menu**: splash screen, game picker with game titles, loading screen
- **GamePad, Pro Controller and Classic Controller** input
- **Three cores:** the emulated CPU, the GPU thread and worker threads (audio, GPU commands, vertex shading)
- **Audio** through the console's audio hardware (AX)
- **Save states:** press the GamePad TV button, or hold the left stick click for about 1 second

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
| Save state | TV button (GamePad), or hold the left stick click ~1 s |
| Quit to the Wii U Menu | HOME, then Close |

Pro Controllers and Classic Controllers use the same layout (no touch screen).

## Building for Wii U

See [BUILDING-WiiU.md](BUILDING-WiiU.md).

## Credits

- **Azahar** and **Citra** — the Azahar and Citra developers and contributors.
- **teakra** (DSP), **dynarmic** (ARM decoder front end) and the other libraries listed in the notices.
- **wut** (Wii U toolchain & library) — the devkitPro / wut team.
- **CafeGLSL** — Exzap; compiles the emulator's GLSL shaders to GX2 on the console.
- **Wii U build & optimizations** — perfcrash26, with Claude (see below).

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

This Wii U build — the ARM-to-PowerPC recompiler, the GX2 graphics backend, the threading and multi-core layout,
the big-endian fixes, the AX audio, and the build and test tooling — was developed by perfcrash26 working with
**Claude Opus 5.5 (Anthropic's AI model, via Claude Code)**. Claude wrote and edited the code, ran the
build-and-test cycles, and analyzed the profiling data; every change was directed and reviewed, and tested in an
emulator and on real hardware. The Azahar emulator is the work of its developers (see Credits).
