Azahar (Citra) for Wii U - Exp6 (2026-12)
=========================================
An experimental Wii U (Aroma) build of the Azahar 3DS emulator, aimed at improving performance, stability and
fidelity. Not intended for end users in its current state.
The splash and the game picker show the exact build: "Version 2126.2  Exp6  (build NNNNN, xxxxxxxxx)".

INSTALL
  sd:/wiiu/apps/azahar/azahar-exp6.wuhb     the app (tile "Azahar Exp6"); delete azahar-exp5.wuhb
  sd:/wiiu/azahar/games/                    your own decrypted game dumps (.cci .cxi .3ds .3dsx)
  sd:/wiiu/azahar/sysdata/                  optional: your 3DS system files (fonts, shared data)
  sd:/wiiu/azahar/settings.txt              optional switches, one key=value per line (see below)
  sd:/wiiu/azahar/shadercache.bin           from Exp3: no longer used, can be deleted (Exp4 and later keep one
                                            file per game in sd:/wiiu/azahar/shadercache/)

USE
  Start "Azahar Exp6": a splash (A skips it), then the game picker (Up/Down, L/R page, A starts) with each
  game's title next to its file name, then a loading screen until the game draws.
  TV shows the top screen, the GamePad the bottom screen (touch works). Exit with HOME -> Close.
  Save state: hold the left stick click for about 1 second.
  New games: pixel shaders compile in the background the first time an effect shows, so the first minutes can
  stutter; later runs load them from the SD card.

SPEED (console; 60 fps = full speed)
  New Super Mario Bros. 2   ~53 fps (89 %) in the first level, ~50 fps (84 %) in a longer stretch
  Mario Kart 7              ~42 fps (70 %) in a race, ~48 fps (81 %) in a longer race
  Pokemon Omega Ruby        ~48 fps (81 %) at the title, ~47 fps (78 %) walking in gameplay
  Super Mario 3D Land       ~36 fps (60 %)
  Zelda: Ocarina of Time 3D ~59 fps (99 %)
  Zelda: A Link Between W.  ~34 fps (56 %)
  Fire Emblem Echoes        intro video at full speed
  Monster Hunter Stories    intro ~33 fps (56 %); the first field ~6-7 fps
  (Exp5: Pokemon title 75 %, Monster Hunter Stories intro 35 %; others within ~2 %.)

WHAT'S NEW SINCE EXP5
  - Monster Hunter Stories intro +58 % and Pokemon title +7 %: geometry-shader draws run on the Wii U GPU
    (key gsgpu) instead of on the CPU.
  - Fewer vertex array copies: byte-sized vertex data at odd offsets is read in place (key vtxwordfetch).
  - Splash: the Azahar team and Citra developers credited, the Exp level on the version line.
  - Every change can be switched off in settings.txt (keys in wiiu/BUILDING-WiiU.md in the source).
  - No logging or profiling in this build (no log.txt on the SD, nothing on the network).
  Full notes: wiiu/BUILD-NOTES-WiiU.md in the source.

SETTINGS.TXT EXAMPLES (all optional; defaults are the tested ones)
  framelimit=0        run unthrottled (default 100 = 3DS speed)
  vspath=glsl         vertex shaders through CafeGLSL (vspath=cpu: on the CPU; default gx2)
  gsgpu=0             geometry shaders on the CPU as in Exp5
  splash=0            no splash screen

KNOWN ISSUES
  - New games stutter for the first minutes while pixel shaders compile; objects can look simpler meanwhile.
  - Monster Hunter Stories: the field runs at ~6-7 fps.
  - Pokemon Omega Ruby / Alpha Sapphire: a single frame can flash in the intro's grass scene; the logo and
    volcano scenes run slowly.
  - Super Mario 3D Land with vspath=cpu: stray stripes (the default path is fine).
  - Exit: HOME -> Close can hang on the transition screen (hold POWER).
  - Speed below full in 3D games; audio sounds slower when the game runs slow.
  - No networking, no camera/microphone.
