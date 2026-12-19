Azahar (Citra) for Wii U - Exp2 (2026-12-01)
============================================
An experimental Wii U (Aroma) build of the Azahar 3DS emulator. Not a finished build.

INSTALL
  sd:/wiiu/apps/citra/azahar-exp2.wuhb      the app (tile "Azahar Exp2")
  sd:/wiiu/citra/games/                     your own decrypted game dumps (.cci .cxi .3ds .3dsx)
  sd:/wiiu/citra/sysdata/                   optional: your 3DS system files (fonts, shared data)
  sd:/wiiu/citra/settings.txt               optional switches, one key=value per line (see below)

USE
  Start "Azahar Exp2": the game picker lists sd:/wiiu/citra/games/ (Up/Down, L/R page, A starts).
  The last game picked stays selected. TV shows the top screen, the GamePad the bottom screen
  (touch works). Exit with HOME -> Close.

SPEED (console, in play)
  Mario Kart 7 ~34.5 fps (58 %), 37 fps in steady racing; New Super Mario Bros. 2 ~47 fps (78 %).

WHAT'S NEW SINCE EXP1
  - Fixed: missing text glyphs (console), the NSMB2 wipe strip.
  - Faster ARM JIT (fixed host registers, cheaper memory paths, native VFP), cheaper GPU thread
    (memos, uniform tracking, fewer uploads), IRQ prediction without waiting.

SETTINGS.TXT EXAMPLES (all optional; defaults are the tested ones)
  framelimit=0        run unthrottled (default 100 = 3DS speed)
  fastmem=1           experimental guest-memory window for the JIT (+1-2 % in MK7); off by default

KNOWN ISSUES
  - Some models may render black on the console (reported in earlier builds, not yet confirmed fixed).
  - GamePad: the Mario icon can flash briefly in some menus.
  - A one-line artifact can show on the exit screen.
  - HOME -> Close exits the app but may not return to the Wii U Menu; hold POWER if it stays black.
  - Speed below full in 3D games; audio crackles when the game runs slow.
  - No networking, no camera/microphone, no save-state UI.
