Azahar (Citra) for Wii U - Exp1 (2026-11-26)
============================================
An experimental Wii U (Aroma) build of the Azahar 3DS emulator. Not a finished build.

INSTALL
  sd:/wiiu/apps/citra/azahar-exp1.wuhb      the app (tile "Azahar Exp1")
  sd:/wiiu/citra/games/                     your own decrypted game dumps (.cci .cxi .3ds .3dsx)
  sd:/wiiu/citra/sysdata/                   optional: your 3DS system files (fonts, shared data)

USE
  Start "Azahar Exp1": the game picker lists sd:/wiiu/citra/games/ (Up/Down, L/R page, A starts).
  The last game picked stays selected. TV shows the top screen, the GamePad the bottom screen
  (touch works). Exit with HOME -> Close.

SPEED (console, in play)
  Mario Kart 7 ~30.5 fps (51 %), New Super Mario Bros. 2 ~45 fps (75 %).

KNOWN ISSUES
  - Some models render black and some text glyphs are missing (console only).
  - NSMB2: a vertical strip on the left during screen wipes.
  - HOME -> Close exits the app but may not return to the Wii U Menu; hold POWER if it stays black.
  - No networking, no camera/microphone, no save-state UI.
