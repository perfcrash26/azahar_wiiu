Azahar (Citra) for Wii U - Exp7 (2026-12)
=========================================
An experimental Wii U (Aroma) build of the Azahar 3DS emulator, aimed at improving performance, stability and
fidelity. Not intended for end users in its current state.
The splash and the game picker show the exact build: "Version 2126.2  Exp7  (build NNNNN, xxxxxxxxx)".

INSTALL
  Copy the wiiu folder from this zip's top folder (Azahar-WiiU-Exp7/) to the root of the SD card, merging it with
  the wiiu folder already there. On a Mac, don't click Replace in Finder: it deletes everything in the card's wiiu
  folder. Hold Option and click Merge, or copy only azahar.wuhb. Then:
  sd:/wiiu/apps/perfcrash26_azahar/azahar.wuhb   the app (tile "Azahar Exp7")
  sd:/wiiu/perfcrash26/azahar/games/             your own decrypted game dumps (.cci .cxi .3ds .3dsx); the app
                                                 creates the folder on first start
  sd:/wiiu/perfcrash26/azahar/sysdata/           optional: your 3DS system files (fonts, shared data)
  sd:/wiiu/perfcrash26/azahar/settings.txt       optional switches, one key=value per line (see below)

FROM EXP6 OR OLDER: THE FOLDERS MOVED
  Move everything in sd:/wiiu/azahar/ (games, sysdata, settings.txt, states, shadercache) to
  sd:/wiiu/perfcrash26/azahar/, then delete sd:/wiiu/apps/azahar/ (the old tile). The old folders are not read.

USE
  Start "Azahar Exp7": a splash (A skips it), then the game picker (Up/Down, L/R page, A starts) with each
  game's title next to its file name, then a loading screen until the game draws.
  TV shows the top screen, the GamePad the bottom screen (touch works). Exit with HOME -> Close.
  Save state: hold the left stick click for about 1 second.
  New games: pixel shaders compile in the background the first time an effect shows, so the first minutes can
  stutter; later runs load them from the SD card.

SPEED (console; 60 fps = full speed)
  TODO Exp7: from the Exp7 release kit.

WHAT'S NEW SINCE EXP6
  - SD card folders moved (see above); the download is a zip whose wiiu folder goes to the SD root.
  - TODO Exp7: the Exp7 changes.
  - No logging or profiling in this build (no log.txt on the SD, nothing on the network).
  Full notes: wiiu/BUILD-NOTES-WiiU.md in the source.

SETTINGS.TXT EXAMPLES (all optional; defaults are the tested ones)
  framelimit=0        run unthrottled (default 100 = 3DS speed)
  vspath=glsl         vertex shaders through CafeGLSL (vspath=cpu: on the CPU; default gx2)
  gsgpu=0             geometry shaders on the CPU
  splash=0            no splash screen

KNOWN ISSUES (TODO Exp7: recheck)
  - New games stutter for the first minutes while pixel shaders compile; objects can look simpler meanwhile.
  - Monster Hunter Stories: the field runs at ~6-7 fps.
  - Pokemon Omega Ruby / Alpha Sapphire: a single frame can flash in the intro's grass scene; the logo and
    volcano scenes run slowly.
  - Super Mario 3D Land with vspath=cpu: stray stripes (the default path is fine).
  - Exit: HOME -> Close can hang on the transition screen (hold POWER).
  - Speed below full in 3D games; audio sounds slower when the game runs slow.
  - No networking, no camera/microphone.
