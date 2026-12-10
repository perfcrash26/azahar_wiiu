Azahar (Citra) for Wii U - Exp3 (2026-12)
=========================================
An experimental port of the Azahar 3DS emulator to the Wii U (Aroma). Not a finished release.
The title menu shows the exact build: "Azahar Exp3 (build 11248, 8f244e32e)".

INSTALL
  sd:/wiiu/apps/azahar/azahar-exp3.wuhb     the app (tile "Azahar Exp3")
  sd:/wiiu/azahar/games/                    your own decrypted game dumps (.cci .cxi .3ds .3dsx)
  sd:/wiiu/azahar/sysdata/                  optional: your 3DS system files (fonts, shared data)
  sd:/wiiu/azahar/settings.txt              optional switches, one key=value per line (see below)
  Coming from Exp2.1 or older: rename sd:/wiiu/citra/ to sd:/wiiu/azahar/ and sd:/wiiu/apps/citra/ to
  sd:/wiiu/apps/azahar/ (Exp3 no longer reads the citra folders).

USE
  Start "Azahar Exp3": the game picker lists the games folder (Up/Down, L/R page, A starts).
  TV shows the top screen, the GamePad the bottom screen (touch works). Exit with HOME -> Close.
  Save state: hold the left stick click for about 1 second.

SPEED (console, in play; 60 fps = full speed)
  New Super Mario Bros. 2   ~54 fps (90 %) in the first level, ~81 % over free play
  Mario Kart 7              ~42 fps (70 %) in a race, ~50 fps (84 %) in a longer race
  Pokemon Omega Ruby        ~28 fps (47 %) at the title (gameplay not measured yet)
  Super Mario 3D Land       ~10 fps (17 %), many missing polygons
  (Exp2.1: New Super Mario Bros. 2 79 %, Mario Kart 7 58 %.)

WHAT'S NEW SINCE EXP2.1
  - Faster: ARM JIT (VFP on the FPU, smaller hot code, fastmem on by default), GPU command work off the
    emulation thread, queued CPU-write invalidations, ETC1 textures decoded on the GPU, double-buffered
    audio results.
  - Pokemon Omega Ruby / Alpha Sapphire now render correctly on the console: lit scenes, leaves and birds,
    the projected-light ground, and the skinned characters and Pokemon (vertex data fetched aligned).
  - Save-state hotkey (left stick click, held ~1 s).
  - Fixed: a console freeze a few seconds after loading in some games.
  - The title menu shows version, build number and commit.
  - No logging or profiling in the release build (no log.txt on the SD, nothing on the network).
  Full notes: wiiu/BUILD-NOTES-WiiU.md (and wiiu/README-WiiU.md) in the source.

SETTINGS.TXT EXAMPLES (all optional; defaults are the tested ones)
  framelimit=0        run unthrottled (default 100 = 3DS speed)

KNOWN ISSUES
  - Super Mario 3D Land: many missing polygons, ~17 % speed.
  - Pokemon Omega Ruby / Alpha Sapphire: ~46 % speed at the title; gameplay speed not measured yet.
  - Exit: after Mario Kart 7, HOME -> Close hung once on the transition screen (hold POWER). After normal
    closes a single black line can be left on the screen.
  - Speed below full in 3D games; audio sounds slower when the game runs slow.
  - No networking, no camera/microphone.
