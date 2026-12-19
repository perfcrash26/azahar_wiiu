Azahar (Citra) for Wii U - Exp2.1 (2026-12-02)
==============================================
An experimental Wii U (Aroma) build of the Azahar 3DS emulator. Not a finished build.
Exp2.1 is Exp2 plus fixes; speed is unchanged.

INSTALL
  sd:/wiiu/apps/citra/azahar-exp2.1.wuhb    the app (tile "Azahar Exp2.1")
  sd:/wiiu/azahar/games/                    your own decrypted game dumps (.cci .cxi .3ds .3dsx)
  sd:/wiiu/azahar/sysdata/                  optional: your 3DS system files (fonts, shared data)
  sd:/wiiu/azahar/settings.txt              optional switches, one key=value per line (see below)
  An existing sd:/wiiu/citra/ folder from Exp1/Exp2 keeps working: it is used when sd:/wiiu/azahar/
  does not exist.

USE
  Start "Azahar Exp2.1": the game picker lists the games folder (Up/Down, L/R page, A starts).
  The last game picked stays selected. TV shows the top screen, the GamePad the bottom screen
  (touch works). Exit with HOME -> Close.

SPEED (console, in play)
  Mario Kart 7 ~34.5 fps (58 %), 37 fps in steady racing; New Super Mario Bros. 2 ~47 fps (79 %).

WHAT'S NEW SINCE EXP2
  - Fixed: New Super Mario Bros. 2 intro, the Koopalings were mostly missing (console).
  - Fixed: HOME -> Close now returns to the Wii U Menu.
  - Fixed: games that grow their save/extra data files on the SD card (Pokemon's "SD card could not
    be recognized" on a first start).
  - Fixed: buttons and HOME were ignored while a game showed no new frames (black loading screens).
  - User data folder is now sd:/wiiu/azahar/ (sd:/wiiu/citra/ still used if it is the only one).

SETTINGS.TXT EXAMPLES (all optional; defaults are the tested ones)
  framelimit=0        run unthrottled (default 100 = 3DS speed)
  fastmem=1           experimental guest-memory window for the JIT (+1-2 % in MK7); off by default

KNOWN ISSUES
  - Pokemon Omega Ruby / Alpha Sapphire: very long loading pauses (minutes) and a GPU hang after
    the opening; not playable yet.
  - GamePad: the Mario icon can flash briefly in some menus.
  - A one-line artifact can show on the exit screen.
  - Speed below full in 3D games; audio crackles when the game runs slow.
  - No networking, no camera/microphone, no save-state UI.
