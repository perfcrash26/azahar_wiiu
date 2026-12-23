Azahar (Citra) for Wii U - Exp5 (2026-12)
=========================================
An experimental Wii U (Aroma) build of the Azahar 3DS emulator, aimed at improving performance, stability and
fidelity. Not intended for end users in its current state.
The splash and the game picker show the exact build: "Azahar Exp5 (build NNNNN, xxxxxxxxx)".

INSTALL
  sd:/wiiu/apps/azahar/azahar-exp5.wuhb     the app (tile "Azahar Exp5"); delete azahar-exp4.wuhb
  sd:/wiiu/azahar/games/                    your own decrypted game dumps (.cci .cxi .3ds .3dsx)
  sd:/wiiu/azahar/sysdata/                  optional: your 3DS system files (fonts, shared data)
  sd:/wiiu/azahar/settings.txt              optional switches, one key=value per line (see below)
  sd:/wiiu/azahar/shadercache.bin           from Exp3: no longer used, can be deleted (Exp4 keeps one file
                                            per game in sd:/wiiu/azahar/shadercache/)

USE
  Start "Azahar Exp5": a splash (A skips it), then the game picker (Up/Down, L/R page, A starts) with each
  game's title next to its file name, then a loading screen until the game draws.
  TV shows the top screen, the GamePad the bottom screen (touch works). Exit with HOME -> Close.
  Save state: hold the left stick click for about 1 second.
  New games: pixel shaders compile in the background the first time an effect shows, so the first minutes can
  stutter; later runs load them from the SD card.

SPEED (console; 60 fps = full speed)
  New Super Mario Bros. 2   ~53 fps (88 %) in the first level, ~50 fps (83 %) in a longer stretch
  Mario Kart 7              ~41 fps (69 %) in a race, ~47 fps (79 %) in a longer race
  Pokemon Omega Ruby        ~45 fps (75 %) at the title, ~46 fps (76 %) walking in gameplay
  Super Mario 3D Land       ~35 fps (59 %)
  Zelda: Ocarina of Time 3D ~59 fps (99 %)
  Zelda: A Link Between W.  ~33 fps (55 %)
  Fire Emblem Echoes        intro video at full speed; Monster Hunter Stories intro ~21 fps (35 %)
  (Exp4: Super Mario 3D Land 48 %, A Link Between Worlds 29 %, Monster Hunter Stories 33 %; others the same.)

WHAT'S NEW SINCE EXP4
  - A Link Between Worlds about 2x and Super Mario 3D Land +24 %: the CPU waits far less often for memory the
    GPU writes.
  - Monster Hunter Stories faster: more of the game's code runs recompiled (Thumb code, doubles, register shifts,
    LDRD/STRD, VMOV) and the system clock call is answered directly.
  - Every change can be switched off in settings.txt (keys in wiiu/BUILDING-WiiU.md in the source).
  - No logging or profiling in this build (no log.txt on the SD, nothing on the network).
  Full notes: wiiu/BUILD-NOTES-WiiU.md in the source.

SETTINGS.TXT EXAMPLES (all optional; defaults are the tested ones)
  framelimit=0        run unthrottled (default 100 = 3DS speed)
  vspath=glsl         vertex shaders through CafeGLSL (vspath=cpu: on the CPU; default gx2)
  splash=0            no splash screen

KNOWN ISSUES
  - New games stutter for the first minutes while pixel shaders compile; objects can look simpler meanwhile.
  - Pokemon Omega Ruby / Alpha Sapphire: a single frame can flash in the intro's grass scene; the logo and
    volcano scenes run slowly.
  - Super Mario 3D Land with vspath=cpu: stray stripes (the default path is fine).
  - Monster Hunter Stories runs slowly; the dark stretch after the intro dialogue ~19 fps.
  - Exit: HOME -> Close can hang on the transition screen (hold POWER).
  - Speed below full in 3D games; audio sounds slower when the game runs slow.
  - No networking, no camera/microphone.
