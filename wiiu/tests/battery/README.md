# Battery harness (Azahar Wii U)

A battery is a list of runs the app does one per launch (battery mode, `src/azahar_wiiu/battery/`): each run boots a
game (or loads a save state), plays an input script, logs `HASH` lines at chosen frames and a `RESULT` line at the end.
The same `.cfg` runs on the console (from a staged kit) and in headless Cemu (Docker). No game data is in the repo:
game images and save states come from directories named in `local.env`.

SD folders (the release zip layout): kits and `cemu.sh` put the tile in `sd:/wiiu/apps/<owner>_azahar/`; the app's
data folder is `sd:/wiiu/<owner>/azahar/`. `<owner>` follows the build's rules (`wiiu/tools/gh-owner.sh`: GH_OWNER,
e.g. in `local.env`, else `git config gh.owner`, else `githubdev`; see BUILDING-WiiU.md) and must match the build's.
The batteries' `game=` and `loadstate=` paths name `wiiu/perfcrash26/azahar/`; for another owner they are moved to
its folder. Kit wuhb names differ from each other and from the release's `azahar.wuhb` in their first 6 characters
(FAT short names).

| File | Does |
|---|---|
| `batteries/*.cfg` | one battery per file: `battery=<id>` and `run=<name>;key=value;...` lines exactly as the app reads them, plus `#@` lines for the tools (below) |
| `inputs/*.txt` | input scripts (`input=` in a run) |
| `reference/ref-summary.txt` | the Cemu reference hashes of `ref.cfg` (build fa99a7500, pre-cleanup Exp4), first Cemu host |
| `reference/ref-summary-host2.txt` | the same on a second Cemu host: sm and al video hashes depend on the Cemu host, so compare against the host's own file |
| `kit.sh <battery> <build> [dir]` | stages a console kit: wuhb with the battery in its content, `COPY.txt`. Never writes to an SD card |
| `cemu.sh [-t tag] <battery> <build> [run...]` | the battery in headless Cemu, one run at a time, on one container |
| `compare.sh [-c battery] A B` | HASH lines of two results (equal / differing frames) and a RESULT time table; `--ab` for A/B rounds |
| `ab.sh <battery> <A> <B> [rounds] [run...]` | interleaved A/B speed rounds (order alternates per round) |
| `sheet.py` | contact sheets and difference images from `dump=1` frame files (python 3 stdlib; run it in Docker) |
| `local.env.example` | host settings: Docker context, container, claims, game / state / result / kit dirs. Copy to `local.env` (untracked) |

Tools are bash with grep / sed / sort only (no awk, python or perl), bash 3.2 or newer.

## Run a battery

```sh
cp wiiu/tests/battery/local.env.example wiiu/tests/battery/local.env   # once; fill it in
wiiu/tests/battery/cemu.sh ref /path/to/gpudata-<sha>                  # all 20 runs, ~25 min
wiiu/tests/battery/cemu.sh smoke /path/to/gpudata-<sha>                # ns, mk, pk
wiiu/tests/battery/cemu.sh ref /path/to/gpudata-<sha> ns mk pk         # chosen runs of a battery
wiiu/tests/battery/compare.sh -c ref wiiu/tests/battery/reference/ref-summary.txt $RESULTS_DIR/<tag>
wiiu/tests/battery/ab.sh perfab /path/to/build-A /path/to/build-B 2
wiiu/tests/battery/kit.sh e4c /path/to/gpudata-<sha>                   # console kit, then copy by hand per COPY.txt
```

A build is a folder with `azahar_wiiu.rpx` (or the pre-rename `citra_wiiu.rpx`); `cemu.sh` also takes a ready `.wuhb`.
Results land in `$RESULTS_DIR/<tag>/`: `summary.txt` (one line per run), `app-output.txt`, one folder per run
(`NN-<name>/`, Cemu's `app-output.txt`, `cemu-log.txt`, `summary.txt`, screenshot), `attempts/` for retried launches,
`harness.log`. `DUMPS=1` also copies each run's frame dumps.

On the console, each run keeps its log in its folder `sd:/wiiu/<owner>/azahar/battery/<id>/<run>/`; copy the battery folder off
the card and give it to `compare.sh` as is (it reads every `azahar_log.txt` / `log.txt` under it, in path order).

## Reading the lines

```
[battery] azref run 4/20: mk (fs:/vol/content/battery.cfg)      the run and its index; settings on the next lines
HASH frame=1925 v=10fc4155 a=2e415ede audio_frames=... tick=... video (both screens) and audio (DSP output) hashes
RESULT mk status=OK frames=2150 seconds=28.5 fps=... fps_play=- ...   status OK / CRASH / TIMEOUT, time of the run
```

`HASH` lines are the source of truth. On the console `RESULT` lines can be lost over UDP; read the run log on the
card. A run that never wrote its `RESULT` is reported as `RESULT <name> status=CRASH` at the start of the next run.
`compare.sh --summary <input>` prints the one-line-per-run form: `name status seconds fps_play frame=video/audio ...`.

`compare.sh` exits 1 when a compared hash differs, a run has no hashes, or a frame is missing; runs absent from B
(a subset) are listed, not failed (`--strict` fails them). Seconds differ by host: compare times on one host only,
and for speed use `ab.sh` (interleaved rounds), not two separate batteries.

## Batteries

| Battery | Where | Guards |
|---|---|---|
| `ref` | Cemu | the cleanup (no behaviour change): 6 games x vertex path (GX2 direct / CafeGLSL `gx2_vsdirect=0` / CPU `hwvs=0`), 250 frames from save states, every run twice; must equal `reference/ref-summary.txt` |
| `smoke` | Cemu, CI | ns, mk, pk of `ref` (battery id `azsmoke`, same hashes) |
| `perfab` | Cemu | speed A/B: CPU-vertex NSMB2, MK7, Pokemon, SM3DL (`fps_play`) |
| `e4c` | console | the Exp4 defaults: Pokemon outline at 3050 (`gx2_standin_rt`, `gx2_invmemo_valid`, `invmemo`), ALBW title text (GX2 direct vs CafeGLSL), NSMB2 cost of `gx2_invmemo_valid=0`, MK7 first boot / with save |
| `fx2` | console | `gx2_texdec_linear` (ALBW name-entry bands), `gx2_texdecode`, `gx2_standin_rt` (Pokemon 3050), `gx2_standin_log` |
| `nslong` | console | long-run stability: NSMB2 40000 frames from boot |

Console batteries use `gx2async=1` and, for some runs, `deterministic=0`: compare their runs with each other (pd vs
pd2) or with an earlier console result of the same battery, not with Cemu.

### `#@` lines (read by the tools, ignored by the app)

| Line | Used by |
|---|---|
| `#@ exclude: <glob> <frame>...` | `compare.sh -c`: frames that vary run to run. `4050` = video and audio, `4050v` / `4050a` = one. `pk* 4050v 4100v`: Pokemon OR's frames 4050 / 4100 are video frames whose picture differs between runs of the same build |
| `#@ title:` / `#@ wuhb:` | `kit.sh`: tile title and wuhb file name |
| `#@ copy:` | `kit.sh`: run notes for `COPY.txt` |

## What the Cemu runner handles

- Each launch's battery index is set in the SD folder's `next.txt` first. A Cemu start failure (no `[battery]` line,
  e.g. `result=exited exit_code=1` with no Cemu log) is retried (`RETRIES`, default 3) instead of shifting every
  later run by one; a run counts only when its `[battery] <id> run N/M: <name>` line matches.
- `cemu-run` is started detached and its `summary.txt` polled; every docker call has a bounded wait (a host-side
  `docker exec` sometimes never returns after the run ended, and a status check can hang too). A run with no
  `summary.txt` after `TIMEOUT` + 180 s is stopped.
- Run ids are unique (`<tag>-r<N>-<name>-a<attempt>`) and their folders cleared first: reused ids over old run folders
  gave stale `CRASH` results at t=0. `pending.txt` is cleared before each launch for the same reason.
- One battery at a time per container (a lock in the container); one Cemu container per person or agent. Claims go
  through `CLAIM_SH` when set; the claim is released and the container stopped (not removed) at the end.
- `TEST_FAIL_START=<run>` makes that run's first launch use a missing wuhb, to check the retry.

## CI (`.github/workflows/wiiu.yml`)

| Job | When | Does |
|---|---|---|
| `host-tests` | push / PR | `wiiu/tests/host/run-docker.sh`: ctest, native and big-endian; `wiiu/tests/release/test-zip-layout.py` |
| `wiiu-build` | push / PR | `wiiu` and `wiiu-diag` presets in the `wiiu/Dockerfile` image; rpx + wuhb as artifacts |
| `per-commit` | by hand (`job=per-commit`, `base=<sha>`) | builds every commit in `base..HEAD` (restacked branches) |
| `cemu-smoke` | by hand (`job=cemu-smoke`) | self-hosted runner labelled `azahar-cemu`: `cemu.sh smoke` on the diag artifact, then `compare.sh` against `reference/ref-summary.txt`. Its env file lives outside the checkout: `$HOME/azahar-battery.env` or the repository variable `AZ_BATTERY_ENV` |

Console batteries stay manual: `kit.sh`, copy by hand, then `compare.sh` on the copied-off results.

## sheet.py

```sh
DUMPS=1 wiiu/tests/battery/cemu.sh -t a ref <build A> pk; DUMPS=1 wiiu/tests/battery/cemu.sh -t b ref <build B> pk
docker run --rm -v "$RESULTS_DIR":/r -v "$PWD":/w -w /r python:3.12-alpine python /w/wiiu/tests/battery/sheet.py \
    pk.png 3 a/07-pk/dump@4050 b/07-pk/dump@4050 a/07-pk/dump~b/07-pk/dump@4050
```
