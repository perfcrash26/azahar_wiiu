# Azahar Wii U: benches

Speed measured on a Wii U with the build's automated battery (the app's `battery.cfg` runs, see
[BUILDING-WiiU.md](BUILDING-WiiU.md)), with the default settings. Each game starts from a save state (or from
boot), plays a scripted input file, and is measured over the played frames; the figure is the emulated screen's
frame rate, 60 fps = full speed (= 100%). Free-play figures are averages over a few minutes of play.

To run a bench: `wiiu/tests/battery/kit.sh <battery> <diag build>` stages the tile for
`sd:/wiiu/apps/perfcrash26_azahar/` and a `COPY.txt`; the games and save states its runs name go in
`sd:/wiiu/perfcrash26/azahar/games/` and `states/` (since Exp7). Details: [the battery README](tests/battery/README.md).

- Known problems per game: [KNOWN-ISSUES-WiiU.md](KNOWN-ISSUES-WiiU.md)

## Exp7

Battery `e7c` (`wiiu/tests/battery/batteries/e7c.cfg`) on Exp7 (18/18 runs), with the default settings: the slow
video and title scenes, from boot (Omega Ruby's logo video from a save state), then other games for 20 s from boot.

| Game | Speed | Scene | Notes |
|---|---|---|---|
| Fire Emblem Echoes | 43% (25.6 fps) | opening video, from boot | 26.6 fps when repeated at the end |
| Monster Hunter Generations | 58% (35.0 fps) | intro video, from boot | |
| Metal Gear Solid 3D | 33% (19.7 fps) | title, from boot | |
| Luigi's Mansion: Dark Moon | 21% (12.6 fps) | from boot | |
| Pokemon Ultra Moon | 94% (56.4 fps) | from boot | screen borders no longer flash |
| Pokemon Omega Ruby | 47% (28.2 fps) | logo video, from a save state | |
| Pokemon Omega Ruby | 100% (60.0 fps) | 20 s from boot | |
| Mario Kart 7 | 99% (59.6 fps) | 20 s from boot | |
| Bravely Default | 99% (59.6 fps) | 20 s from boot | |
| Zelda: Ocarina of Time 3D | 99% (59.3 fps) | 20 s from boot | |
| Super Mario 3D Land | 98% (59.0 fps) | 20 s from boot | |
| Super Smash Bros. | 96% (57.9 fps) | 20 s from boot | |
| New Super Mario Bros. 2 | 92% (55.2 fps) | 20 s from boot | |
| Monster Hunter Stories | 60% (35.7 fps) | 20 s from boot | |
| Professor Layton and the Azran Legacy | 47% (28.0 fps) | 20 s from boot | |

## Exp6

Battery `bench6` (`wiiu/tests/battery/batteries/bench6.cfg`: the `bench5` runs, plus Monster Hunter Stories from boot
into the field) on Exp6 (18/18 runs), with the default settings. Frame hashes equal Exp5's at every checked frame,
except Pokemon's title at 5710 / 5800, where the geometry-shader draws now run on the GPU.

| Game | Speed | Scene | Exp5 | Notes |
|---|---|---|---|---|
| New Super Mario Bros. 2 | 89% (53.3 fps) | first level, from a save state | 88% (52.9) | 53.3 and 53.2 fps in two runs |
| New Super Mario Bros. 2 | 84% (50.3 fps) | longer stretch of the level | 83% (49.9) | from boot to frame 3850: 55.0 fps (Exp5 45.8) |
| Mario Kart 7 | 70% (41.8 fps) | race, from a save state | 69% (41.2) | 41.6 and 42.0 fps in two runs |
| Mario Kart 7 | 81% (48.4 fps) | longer race | 79% (47.3) | |
| Pokemon Omega Ruby | 81% (48.5 fps) | title screen | 75% (45.2) | 48.6 and 48.4 fps |
| Pokemon Omega Ruby | 78% (46.6 fps) | walking in gameplay, from a save state | 76% (45.6) | |
| Super Mario 3D Land | 60% (36.1 fps) | level, from a save state | 59% (35.4) | 36.2 and 36.1 fps in two runs |
| Zelda: Ocarina of Time 3D | 99% (59.4 fps) | from a save state | 99% (59.3) | |
| Zelda: A Link Between Worlds | 56% (33.5 fps) | from a save state | 55% (33.0) | |
| Fire Emblem Echoes | 100% (59.8 fps) | intro video, from boot | 100% (59.8) | |
| Monster Hunter Stories | 56% (33.4 fps) | intro video, from boot | 35% (21.2) | geometry-shader draws on the GPU |
| Monster Hunter Stories | 14% (8.5 fps) | from boot into the first field (title, menus, field) | - | new run; the field itself 5.7-7.5 fps |

## Exp5

Battery `bench5` (`wiiu/tests/battery/batteries/bench5.cfg`, the Exp4 `bench` runs) on Exp5 (15/15
runs), with the default settings and the shader cache of earlier runs. Frame hashes equal Exp4's at every checked
frame.

| Game | Speed | Scene | Exp4 | Notes |
|---|---|---|---|---|
| New Super Mario Bros. 2 | 88% (52.9 fps) | first level, from a save state | 88% (53.0) | 52.9 in both runs |
| New Super Mario Bros. 2 | 83% (49.9 fps) | longer stretch of the level | 83% (50.1) | |
| Mario Kart 7 | 69% (41.2 fps) | race, from a save state | 69% (41.3) | 41.1 and 41.2 fps in two runs |
| Mario Kart 7 | 79% (47.3 fps) | longer race | 79% (47.5) | |
| Pokemon Omega Ruby | 75% (45.2 fps) | title screen | 76% (45.4) | 45.1 and 45.2 fps in two runs |
| Pokemon Omega Ruby | 76% (45.6 fps) | walking in gameplay, from a save state | 77% (46.1) | |
| Super Mario 3D Land | 59% (35.4 fps) | level, from a save state | 48% (28.6) | 35.4 in both runs |
| Zelda: Ocarina of Time 3D | 99% (59.3 fps) | from a save state | 99% (59.4) | |
| Zelda: A Link Between Worlds | 55% (33.0 fps) | from a save state | 29% (17.1) | |
| Fire Emblem Echoes | 100% (59.8 fps) | intro video, from boot | 100% (59.8) | |
| Monster Hunter Stories | 35% (21.2 fps) | intro video, from boot | 33% (20.0) | first 700 frames 26.7 fps (Exp4 20.4); the dark stretch after the dialogue ~19 |

## Exp4

Battery `bench` (`wiiu/tests/battery/batteries/bench.cfg`) on Exp4 (15/15 runs), the Exp3 scenes and
save states plus the newly working games, with the default settings and the shader cache of earlier runs (a game
played before; a first run also compiles shaders, see [KNOWN-ISSUES-WiiU.md](KNOWN-ISSUES-WiiU.md)).

| Game | Speed | Scene | Exp3 | Notes |
|---|---|---|---|---|
| New Super Mario Bros. 2 | 88% (53.0 fps) | first level, from a save state | 90% (53.9) | 52.9 and 53.0 fps in two runs |
| New Super Mario Bros. 2 | 83% (50.1 fps) | longer stretch of the level | 72% (43.1) | |
| Mario Kart 7 | 69% (41.3 fps) | race, from a save state | 70% (42.1) | 41.2 and 41.3 fps in two runs |
| Mario Kart 7 | 79% (47.5 fps) | longer race | 84% (50.2) | |
| Pokemon Omega Ruby | 76% (45.4 fps) | title screen | 47% (28.0) | 45.4 and 45.3 fps in two runs |
| Pokemon Omega Ruby | 77% (46.1 fps) | walking in gameplay, from a save state | - | first gameplay figure |
| Super Mario 3D Land | 48% (28.6 fps) | level, from a save state | 17% (10.3, free play) | 28.6 in both runs; different scene from Exp3 |
| Zelda: Ocarina of Time 3D | 99% (59.4 fps) | from a save state | - | |
| Zelda: A Link Between Worlds | 29% (17.1 fps) | from a save state | - | |
| Fire Emblem Echoes | 100% (59.8 fps) | intro video, from boot | - | gameplay not measured |
| Monster Hunter Stories | 33% (20.0 fps) | intro video, from boot | - | gameplay not measured |

## Exp3

Battery on the tagged build (10/10 runs); free play on the candidate build before it (the same code).

| Game | Speed | Scene | Notes |
|---|---|---|---|
| New Super Mario Bros. 2 | 90% (53.9 fps) | first level, from a save state | 52.8 and 54.9 fps in two runs |
| New Super Mario Bros. 2 | 72% (43.1 fps) | longer stretch of the level | |
| New Super Mario Bros. 2 | 81% (48.6 fps) | free play, ~2 minutes | 57-98% per 5 s window |
| Mario Kart 7 | 70% (42.1 fps) | race, from a save state | 42.2 and 42.0 fps in two runs |
| Mario Kart 7 | 84% (50.2 fps) | longer race | |
| Pokemon Omega Ruby | 47% (28.0 fps) | title screen | 28.0 and 27.9 fps; gameplay not measured yet |
| Super Mario 3D Land | 17% (10.3 fps) | free play | many missing polygons (known issue) |

## Exp2.1

| Game | Speed | Scene | Notes |
|---|---|---|---|
| New Super Mario Bros. 2 | 79% (~47 fps) | in play | |
| Mario Kart 7 | 58% (~34.5 fps) | in play | 37 fps in steady racing |

## Exp2

| Game | Speed | Scene | Notes |
|---|---|---|---|
| New Super Mario Bros. 2 | 78% (~47 fps) | in play | |
| Mario Kart 7 | 58% (~34.5 fps) | in play | |

## Exp1

| Game | Speed | Scene | Notes |
|---|---|---|---|
| New Super Mario Bros. 2 | 75% (~45 fps) | in play | |
| Mario Kart 7 | 51% (~30.5 fps) | in play | |
