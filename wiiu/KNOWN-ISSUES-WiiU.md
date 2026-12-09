# Azahar Wii U: known issues

By build, the latest first. See [README-WiiU.md](README-WiiU.md) for installing and settings, and
[BENCHES-WiiU.md](BENCHES-WiiU.md) for speed.

## Exp3

- **Super Mario 3D Land:** many missing polygons and other glitches on the console, and ~17% speed (the GPU thread
  and core 0 are the limits). Not yet worked on.
- **Pokemon Omega Ruby / Alpha Sapphire:** ~47% at the title; gameplay speed is not measured yet. The GPU thread
  (core 2) is the limit: the rasterizer cache's texture and framebuffer work (see [DESIGN-WiiU.md](DESIGN-WiiU.md)).
- **Texture re-upload skip off:** hashing each texture upload's source data on the GPU thread (the check behind
  the `texskip` speed-up, Pokemon +9-11%) made the console hold core 0 with interrupts disabled a few seconds
  after loading, for ~5.5 s or until power-off, in about 40% of New Super Mario Bros. 2 test runs. Reading the same
  bytes without hashing them did not. It is off by default (`texskip=1` turns it back on); the cause in the
  hardware is not understood yet.
- **Shader compiles:** the first time a game shows a new effect, its shader is compiled on the console, which pauses
  the game briefly. Compiled shaders are kept in `shadercache.bin`.
- **Exit (HOME -> Close):** after Mario Kart 7, the switch back to the Wii U Menu hung once on the transition screen
  (hold POWER); the app itself had exited normally. After normal closes a single black line can be left on the
  screen (seen since Exp2; not seen in the hanging case). Both are being looked at together.
- **Speed below full in 3D games;** audio plays slower (stretched) when the game runs slow.
- **No networking, no camera or microphone.**

## Exp2.1

- Pokemon Omega Ruby / Alpha Sapphire: very long loading pauses and a GPU hang after the opening; not playable.
- GamePad: the Mario icon can flash briefly in some menus.
- A one-line artifact can show on the exit screen.

## Exp2

- Some models may render black on the console.
- GamePad: the Mario icon can flash briefly in some menus.
- A one-line artifact can show on the exit screen.

## Exp1

- Some models render black and some text glyphs are missing (console only).
- New Super Mario Bros. 2: a vertical strip on the left during screen wipes.
- HOME -> Close exits the app but may not return to the Wii U Menu.
