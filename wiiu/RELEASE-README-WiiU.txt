Azahar (Citra) for Wii U - Exp4 (2026-12)
=========================================
An experimental Wii U (Aroma) build of the Azahar 3DS emulator, aimed at improving performance, stability and
fidelity. Not intended for end users in its current state.
The splash and the game picker show the exact build: "Azahar Exp4 (build NNNNN, xxxxxxxxx)".

INSTALL
  sd:/wiiu/apps/azahar/azahar-exp4.wuhb     the app (tile "Azahar Exp4"); delete azahar-exp3.wuhb
  sd:/wiiu/azahar/games/                    your own decrypted game dumps (.cci .cxi .3ds .3dsx)
  sd:/wiiu/azahar/sysdata/                  optional: your 3DS system files (fonts, shared data)
  sd:/wiiu/azahar/settings.txt              optional switches, one key=value per line (see below)
  sd:/wiiu/azahar/shadercache.bin           from Exp3: no longer used, can be deleted (Exp4 keeps one file
                                            per game in sd:/wiiu/azahar/shadercache/)

USE
  Start "Azahar Exp4": a splash (A skips it), then the game picker (Up/Down, L/R page, A starts) with each
  game's title next to its file name, then a loading screen until the game draws.
  TV shows the top screen, the GamePad the bottom screen (touch works). Exit with HOME -> Close.
  Save state: hold the left stick click for about 1 second.
  New games: pixel shaders compile in the background the first time an effect shows, so the first minutes can
  stutter; later runs load them from the SD card.

SPEED (console; 60 fps = full speed)
  New Super Mario Bros. 2   ~53 fps (88 %) in the first level, ~50 fps (83 %) in a longer stretch
  Mario Kart 7              ~41 fps (69 %) in a race, ~48 fps (79 %) in a longer race
  Pokemon Omega Ruby        ~45 fps (76 %) at the title, ~46 fps (77 %) walking in gameplay
  Super Mario 3D Land       ~29 fps (48 %)
  Zelda: Ocarina of Time 3D ~59 fps (99 %)
  Zelda: A Link Between W.  ~17 fps (29 %)
  Fire Emblem Echoes        intro video at full speed; Monster Hunter Stories intro ~20 fps (33 %)
  (Exp3: New Super Mario Bros. 2 90 %, Mario Kart 7 70 %, Pokemon title 47 %, Super Mario 3D Land 17 %.)

WHAT'S NEW SINCE EXP3
  - Vertex shaders compiled straight to Wii U GPU code (CafeGLSL and CPU paths still selectable).
  - Pixel shaders compiled in the background with stand-ins; shader cache per game.
  - GPU texture decode, depth readback, light/fog table rings, vertex arrays read in place.
  - Fixed: Mario Kart 7 and A Link Between Worlds freezes; Pokemon "SD card could not be recognized" on the
    second start; Fire Emblem Echoes black screen and sky; Monster Hunter Stories scenes; A Link Between
    Worlds name entry and title screen; Super Mario 3D Land stray geometry.
  - Menu: splash, game titles in the picker, loading screen.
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
  - Fire Emblem Echoes and Monster Hunter Stories run slowly, the intro videos especially.
  - Exit: HOME -> Close can hang on the transition screen (hold POWER).
  - Speed below full in 3D games; audio sounds slower when the game runs slow.
  - No networking, no camera/microphone.
