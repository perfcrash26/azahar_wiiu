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
  Save state: press the GamePad TV button (its TV menu is off while Azahar runs), or hold the left
  stick click for about 1 second.
  New games: pixel shaders compile in the background the first time an effect shows, so the first minutes can
  stutter; later runs load them from the SD card.

SPEED (console; 60 fps = full speed)
  Gameplay, ~30 s from a new game's first playable scene:
  Zelda: Ocarina of Time 3D ~59 fps (99 %)
  Layton (Azran Legacy)     ~58 fps (97 %)
  Bravely Default           ~57 fps (95 %)
  New Super Mario Bros. 2   ~54 fps (90 %)
  Pokemon Ultra Moon        ~52 fps (86 %)
  Pokemon Omega Ruby        ~44 fps (73 %)
  Mario Kart 7              ~41 fps (68 %)
  Metal Gear Solid 3D       ~37 fps (62 %)
  Super Mario 3D Land       ~33 fps (56 %)
  Smash Bros.               ~33 fps (55 %)
  Monster Hunter Gen.       ~26 fps (43 %)
  Fire Emblem Echoes        ~17 fps (29 %)
  Monster Hunter Stories    ~5 fps (8 %)
  Luigi's Mansion           opening scene ~12 fps (19 %)
  Video and title scenes, from boot:
  Fire Emblem Echoes        opening video ~26 fps (43 %)
  Monster Hunter Gen.       intro video ~35 fps (58 %)
  Pokemon Ultra Moon        ~56 fps (94 %)
  Pokemon Omega Ruby        logo video ~28 fps (47 %)
  The first 20 s from boot: Omega Ruby, Mario Kart 7, Bravely Default, Ocarina of Time 3D, Super Mario 3D Land
  98-100 %; Smash Bros. 96 %; New Super Mario Bros. 2 92 %; Monster Hunter Stories 60 %; Layton (Azran Legacy) 47 %.

WHAT'S NEW SINCE EXP6
  - SD card folders moved (see above); the download is a zip whose wiiu folder goes to the SD root.
  - Video scenes much faster: Fire Emblem Echoes' opening video ~26 fps, Monster Hunter Generations' intro
    ~35 fps; Metal Gear Solid 3D faster too.
  - Pokemon Ultra Moon: the screen borders no longer flash.
  - Every change can be switched off in settings.txt (keys in wiiu/BUILDING-WiiU.md in the source).
  - No logging or profiling in this build (no log.txt on the SD, nothing on the network).
  Full notes: wiiu/BUILD-NOTES-WiiU.md in the source.

SETTINGS.TXT EXAMPLES (all optional; defaults are the tested ones)
  framelimit=0        run unthrottled (default 100 = 3DS speed)
  vspath=glsl         vertex shaders through CafeGLSL (vspath=cpu: on the CPU; default gx2)
  gsgpu=0             geometry shaders on the CPU
  splash=0            no splash screen
  waitskip=0;y2rfast=0;jitmedia=0;vfprz=0;shadowskip=0;invexact=0
                      each turns off one Exp7 change (all default 1; one per line also works)

KNOWN ISSUES
  - New games stutter for the first minutes while pixel shaders compile; objects can look simpler meanwhile.
  - Fire Emblem Echoes: menus are slow, and audio breaks up when advancing dialogue (music is fine).
  - Pokemon Sun / Moon: an ocean pattern shows after selecting the character.
  - Monster Hunter Stories: the field runs at ~6-7 fps.
  - Pokemon Omega Ruby / Alpha Sapphire: a single frame can flash in the intro's grass scene; the logo video
    runs at about half speed.
  - Super Mario 3D Land with vspath=cpu: stray stripes (the default path is fine).
  - Rarely, a game hangs at its first frames; close it and start it again.
  - Exit: HOME -> Close can hang on the transition screen (hold POWER).
  - Speed below full in 3D games; audio sounds slower when the game runs slow.
  - No networking, no camera/microphone.
