# Azahar Wii U: benches

Speed measured on a Wii U with the build's automated battery (the app's `battery.cfg` runs, see
[BUILDING-WiiU.md](BUILDING-WiiU.md)), with the default settings. Each game starts from a save state (or from
boot), plays a scripted input file, and is measured over the played frames; the figure is the emulated screen's
frame rate, 60 fps = full speed (= 100%). Free-play figures are averages over a few minutes of play.

- Known problems per game: [KNOWN-ISSUES-WiiU.md](KNOWN-ISSUES-WiiU.md)

## Exp3

Preliminary figures from the release candidate (rc2, the same code); the release battery on the tagged build
replaces them.

| Game | Scene | Speed | Notes |
|---|---|---|---|
| New Super Mario Bros. 2 | first level, from a save state | 92% (55.2 fps) | 55.0-55.3 fps over runs |
| New Super Mario Bros. 2 | free play, ~2 minutes | 81% (48.6 fps) | 57-98% per 5 s window |
| New Super Mario Bros. 2 | longer stretch of the level | 73% (43.9 fps) | |
| Mario Kart 7 | race, from a save state | 71% (42.6 fps) | |
| Mario Kart 7 | longer race | 85% (50.8 fps) | |
| Pokemon Omega Ruby | title screen | 46% (27.8 fps) | gameplay not measured yet |
| Super Mario 3D Land | free play | 17% (10.3 fps) | many missing polygons (known issue) |

## Exp2.1

| Game | Scene | Speed | Notes |
|---|---|---|---|
| New Super Mario Bros. 2 | in play | 79% (~47 fps) | |
| Mario Kart 7 | in play | 58% (~34.5 fps) | 37 fps in steady racing |

## Exp2

| Game | Scene | Speed | Notes |
|---|---|---|---|
| New Super Mario Bros. 2 | in play | 78% (~47 fps) | |
| Mario Kart 7 | in play | 58% (~34.5 fps) | |

## Exp1

| Game | Scene | Speed | Notes |
|---|---|---|---|
| New Super Mario Bros. 2 | in play | 75% (~45 fps) | |
| Mario Kart 7 | in play | 51% (~30.5 fps) | |
