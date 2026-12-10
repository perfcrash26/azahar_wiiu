# Azahar Wii U: benches

Speed measured on a Wii U with the build's automated battery (the app's `battery.cfg` runs, see
[BUILDING-WiiU.md](BUILDING-WiiU.md)), with the default settings. Each game starts from a save state (or from
boot), plays a scripted input file, and is measured over the played frames; the figure is the emulated screen's
frame rate, 60 fps = full speed (= 100%). Free-play figures are averages over a few minutes of play.

- Known problems per game: [KNOWN-ISSUES-WiiU.md](KNOWN-ISSUES-WiiU.md)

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
