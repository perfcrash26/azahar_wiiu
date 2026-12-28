# Azahar Wii U: known issues

By build, the latest first. See [README-WiiU.md](README-WiiU.md) for installing and settings, and
[BENCHES-WiiU.md](BENCHES-WiiU.md) for speed.

## Exp7

As Exp6 (below), with these changes:
- **Fire Emblem Echoes:** menus are slow, and audio breaks up when advancing dialogue (music is fine). The opening
  video is much faster, but still below full speed.
- **Pokemon Sun / Moon:** an ocean pattern shows after selecting the character (seen on Exp6; Pokemon Ultra Moon's
  flashing screen borders are fixed in Exp7).
- **Pokemon Omega Ruby / Alpha Sapphire:** the logo video runs at about half speed (~28 fps); the Exp7 video changes
  do not help it. Next to be worked on.
- **Start-up:** rarely, a game hangs at its first frames (seen once in console tests); close it and start it again.

## Exp6

As Exp5 (below), with these changes:
- **Monster Hunter Stories:** the intro is faster (its geometry-shader draws now run on the GPU, ~33 fps), but the
  first field runs at ~6-7 fps: the GPU thread is the limit (vertex array copies and waits for the GPU). Next to be
  worked on.
- **Geometry shaders:** only point-mode geometry shaders with a straight-line program run on the GPU (`gsgpu`); the
  others stay on the CPU, as before. Per-instance streams other than 32-bit floats have not been tested on the GPU
  path yet.

## Exp5

As Exp4 (below), with these changes:
- **Monster Hunter Stories:** faster, but the dark stretch after the intro dialogue runs at ~19 fps
  (its geometry-shader draws are shaded on the CPU). Next to be worked on.
- **A Link Between Worlds, Super Mario 3D Land:** faster (see [BENCHES-WiiU.md](BENCHES-WiiU.md)); still below full
  speed.

## Exp4

- **Shader compiles:** the first minutes of a new game can stutter, and objects can show with a simpler look for a
  moment (the stand-in shader), while its pixel shaders compile in the background. Second and later runs load
  them from `shadercache/<title ID>.bin`. Pixel shaders are still compiled through CafeGLSL on the console; making
  them directly, as the vertex shaders now are, is the next step.
- **Pokemon Omega Ruby / Alpha Sapphire:** a single frame can flash (an outline or a dark shape over a character)
  in the grass scene of the intro; the logo and volcano scenes run slowly (~12 fps).
- **Super Mario 3D Land on the CPU vertex path (`vspath=cpu`):** stray stripes across the screen. The default GX2
  path and CafeGLSL are not affected.
- **Fire Emblem Echoes and Monster Hunter Stories:** run, but slowly, the intro videos especially (see
  [BENCHES-WiiU.md](BENCHES-WiiU.md)).
- **Mario Kart 7, longer race:** 47.5 fps against 50.2 in Exp3 (the short race and New Super Mario Bros. 2 are
  within 2 %); not yet looked into.
- **Exit (HOME -> Close):** the switch back to the Wii U Menu can still hang on the transition screen (hold POWER).
- **Speed below full in 3D games;** audio plays slower (stretched) when the game runs slow.
- **No networking, no camera or microphone.**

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
  the game briefly. Compiled shaders are kept in `shadercache/<title ID>.bin`, one file per game.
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
