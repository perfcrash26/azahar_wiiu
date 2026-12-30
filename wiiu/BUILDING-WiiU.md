# Azahar Wii U: building and testing

Building from source, the SD card layout the app uses, and the battery (automated test) runs. For using the
app see [README-WiiU.md](README-WiiU.md).

## What the Wii U build uses by default

Experimental Wii U (wut) frontend for Azahar. Defaults (no settings needed):

- **GX2 renderer:** Citra's generated fragment shaders, compiled by CafeGLSL, with a shader cache
  on the SD card; GPU present (screens drawn straight from GPU surfaces); PICA vertex shaders
  decompiled to GLSL and run on the GPU, lit draws included; LUT texture cache, GX2 state cache,
  pipeline memo, vertex arrays read in place.
- **ARM -> PowerPC region JIT** on top of the dyncom interpreter, VFP natively (tier 2: `tier2=1`).
- **Split layout** (`gx2core2`): ProcUI on core 1; GX2, the GPU thread and present on core 2;
  emulation and the JIT on core 1. GPU interrupts are predicted on the emulation thread
  (`predictirq`), so it never waits for the GPU thread.
- **Parallel CPU vertex shading** on the spare cores (`vsthreads`, default 2).
- **SDL-free frontend:** GX2 output, VPAD/KPAD input, AX audio (`sdl=1` brings SDL2 back, without
  the split). TV and GamePad output.

The software renderer (`renderer=software`) and the plain interpreter (`jit=0`) are fallbacks.

## Build

You need Docker. From the repo root:

```
git submodule update --init --recursive
docker build -t azahar-wiiu wiiu
export GH_OWNER=<owner>     # optional: set variable GH_OWNER to <owner> (the SD folder owner, below)
docker run --rm -e GH_OWNER -v "$PWD":/src azahar-wiiu sh -c 'cmake --preset wiiu -DGH_OWNER=$GH_OWNER && cmake --build --preset wiiu'
```

The result is `build-wiiu/azahar_wiiu.wuhb`. A release is built with GH_OWNER set to the GitHub account that publishes
it (`<login>`) and zipped offline for that login (Python 3; on a Mac in Docker):

```
python3 wiiu/tools/release-zip.py build-wiiu/azahar_wiiu.wuhb Exp7 --owner <login>            # Azahar-WiiU-Exp7.zip
python3 wiiu/tools/release-zip.py build-wiiu-diag/azahar_wiiu.wuhb Exp7 --owner <login> --diag # ...-Exp7-diag.zip
```

The zip holds one top folder of the same name with `wiiu/apps/<login>_azahar/azahar.wuhb` (diag: `azdiag.wuhb`),
`README.txt` (`wiiu/RELEASE-README-WiiU.txt`), `LICENSE.TXT` (`license.txt`), `THIRD-PARTY-NOTICES.txt` and
`SHA256SUMS`. The script refuses the owner `githubdev`, a wuhb built for another owner (the wuhb records its owner in
`gh-owner.txt` in its content), a wuhb whose tile is not "Azahar Exp7" ("Azahar Exp7 diag") and a README whose first
line names another level or that still has `TODO` lines (`--draft` packs it anyway, for test zips), and checks the
result with `wiiu/tools/zip-layout.py`. Publishing is a separate step, run in the publishing container with that
account's token: `wiiu/tools/release-publish.sh <zip> <login>/<repo> <tag>` reads the token's login and refuses a zip,
wuhb or repo that is not the login's (`release-zip.py --check-publish`). Unit tests, offline with fake logins:
`wiiu/tests/release/test-zip-layout.py`. The earlier builds' READMEs are `wiiu/RELEASE-README-WiiU-Exp*.txt`.

- **The image** (`wiiu/Dockerfile`) is devkitPro's devkitPPC image, pinned to the version the Exp builds were made
  with (GCC 16.2, wut 1.9.1, `wuhbtool`, the wiiu-sdl2 portlib), plus cmake and ninja, and CafeGLSL's Wii U release
  (Exzap/CafeGLSL v1.0.0-rc1, SHA-256 checked), which compiles the emulator's GLSL shaders to GX2 on the console.
- **The presets** (`CMakePresets.json`): `wiiu` is the final build, `wiiu-diag` the diag build (below; output in
  `build-wiiu-diag/`). They hold every configure option; the `externals/wiiu/*.patch` fixes for the dynarmic,
  cryptopp and enet submodules are applied when configuring.
- **The tile** is "Azahar", or "Azahar ExpN" when the checkout is the tag `azahar-wiiu-expN` (or an older `citra-expN`); `-DCITRA_WIIU_APP_NAME=...`
  sets another. The splash and the picker show the base Azahar version, the Exp level (`-DAZAHAR_WIIU_LEVEL=ExpN`: give it for every Exp build, CMake caches it),
  the build number and the commit, taken from git (or from `GIT-COMMIT`,
  `GIT-TAG` and `GIT-BUILD` files in an exported source tree).
- **Memory:** the compiler can run out of memory with many jobs; add `-e CMAKE_BUILD_PARALLEL_LEVEL=2` to
  `docker run` to use fewer.

### Final and diag builds

The `wiiu` preset builds the **final** build (`CITRA_WIIU_RELEASE=ON`): the final, published "Exp#" build has
instrumentation and logging off - every log call compiles to nothing, there is no UDP log broadcast and no
`log.txt` on the SD, and no PC sampler, idle spinners or watchdog threads; no setting turns them back on.
The `wiiu-diag` preset builds the **diag** build of the same code ("Exp# diag" in the tile and the title menu), with
logging and instrumentation on; every build before the final one (candidate builds, speed batteries, test kits)
is a diag build, and diagnosing is done with it:

    docker run --rm -e GH_OWNER -v "$PWD":/src azahar-wiiu sh -c 'cmake --preset wiiu-diag -DGH_OWNER=$GH_OWNER && cmake --build --preset wiiu-diag'

For test builds, package `build-wiiu-diag/src/azahar_wiiu/azahar_wiiu.rpx` with `wuhbtool`; any files in its
`--content` folder (battery.cfg, input scripts, setting files) end up in `fs:/vol/content/` (see Battery runs below).

## SD card layout

| path | contents |
|---|---|
| `sd:/wiiu/apps/<owner>_azahar/*.wuhb` | the app (`azahar.wuhb`), test kits |
| `sd:/wiiu/<owner>/azahar/` | user data: sysdata, saves, config, `log.txt` |
| `sd:/wiiu/<owner>/azahar/games/` | game images (`.cci`, `.cxi`, `.3ds`, `.3dsx`) |
| `sd:/wiiu/<owner>/azahar/states/` | save states used by battery runs |
| `sd:/wiiu/<owner>/azahar/battery/<id>/` | battery state (`next.txt`, `pending.txt`, `last.txt`) and per-run output: dumps, `profile.txt` |

`<owner>` (`[a-z0-9_-]`; printed at configure; `CMakeModules/GhOwner.cmake`): GH_OWNER if set (`-DGH_OWNER=<owner>`;
our build scripts pass the GH_OWNER variable into the container), else `git config gh.owner <owner>`, else `githubdev`.
Local builds are `githubdev` unless you set one; release zips carry the publishing GitHub account's name (this repo's
releases: `sd:/wiiu/apps/perfcrash26_azahar/`, `sd:/wiiu/perfcrash26/azahar/`). The battery tools use the same rules
(`wiiu/tools/gh-owner.sh`, GH_OWNER). Paths in `game=`, `loadstate=`, `statefile=` and `game.txt` are relative to the
SD root (`wiiu/<owner>/azahar/games/...`). Since Exp7 only these folders are used; on a card set up for Exp6 or older,
move everything in `sd:/wiiu/azahar/` to `sd:/wiiu/<owner>/azahar/` and delete `sd:/wiiu/apps/azahar/`.

**Which game starts** (outside a battery run), in this order:
1. `game.txt`: one line, an `fs:/` path or a path relative to the SD root.
2. Otherwise the first of `boot.3dsx` (content), then `boot.3dsx`, `boot.cci`, `boot.cxi` or `boot.3ds` in `sd:/wiiu/<owner>/azahar/`.
3. Otherwise the game picker: the games in `sd:/wiiu/<owner>/azahar/games/` on the TV and GamePad.
   Up/Down (D-pad or left stick) chooses, L/R or Left/Right pages, A or + starts. The game
   picked last (`last_game.txt`) is selected at the next launch.

**Settings:** a normal launch reads `settings.txt` from `sd:/wiiu/<owner>/azahar/` (or the WUHB content):
the same `key=value` syntax as battery keys (below), one per line or `;`-separated; `#` starts a
comment line. Every key has the console-proven default, so the file is only for changes, e.g.

    jit=0
    vsthreads=0

The other files there hold content: `game.txt`, `last_game.txt`, `input.txt` (input script), `log_filter.txt`,
`autoexit.txt`.

## Battery runs

A battery app runs a list of test runs unattended, one run per launch, and relaunches itself until the list is done. Then it returns to the Wii U Menu.

**battery.cfg** (in the WUHB content, or in `sd:/wiiu/<owner>/azahar/`) holds `key=value` lines that apply to every run, plus one `run=` line per run with `;`-separated keys:

    battery=mk7test
    deterministic=1
    run=mk7-vst;game=wiiu/<owner>/azahar/games/mk7.cci;input=mk7-play.txt;frames=2300;seconds=600;loadstate=wiiu/<owner>/azahar/states/mk7-1900.state;ffwd=1901;hash=1902,2300;vsthreads=2

`src/azahar_wiiu/battery/battery.h` documents the format and the state files. The harness in `wiiu/tests/battery/` (see its README) holds the batteries and input scripts, stages console kits (`kit.sh`), runs a battery in headless Cemu (`cemu.sh`, `ab.sh`) and compares HASH lines and times (`compare.sh`); `.github/workflows/wiiu.yml` runs the host tests and the build in CI.

**Keys:**

| group | keys |
|---|---|
| content | `app` (a `.3dsx` in the content), `game` (path relative to the SD root), `input` (input script, see `input_script.h`) |
| length | `frames`, `seconds` |
| checks | `hash=<frames>` (video and audio hashes), `dump` (frame dumps at the hash frames), `audio_from` |
| start | `loadstate`, `savestate`, `statefile`, `stateanyrev`, `ffwd=N` (no draws before frame N), `play_from` |
| determinism | `deterministic` (default 1: fixed clock, ticks, entropy; scripted input only), `fresh` (default 1: empty user directory per run), `fsdelay` (RomFS delay in %, default 100) |
| renderer | `renderer` (`gx2` default, or `software`), `gx2present`, `hwvs` and `hwlit`, `vtxdirect`, `gx2async` (default 0 in batteries, 1 in play), `shadercache`, `frameskip=N`, `sdl` |
| GX2 per-draw work | `lutcache`, `lutsame`, `statecache`, `pipememo`, `vtxinplace`, `unidelta`, `unireuse` (all default 1) |
| vertex fetch | `vtxalign` (default 1: arrays with an unaligned stride or attribute offset get a repacked copy; Latte fetches at 4-byte aligned offsets only), `vtxwordfetch` (default 1: an unaligned byte attribute inside one aligned word is fetched as 8_8_8_8 from that word instead, so the array needs no repack and stays in place; NSMB2's u2@38, +25 % on console; 0: repack as before; counts in the diag build's `VTXWF` lines) |
| GPU vertex shaders | `intattr` and `hwaddr` (default 1: deep-stack programs on GX2), `flatjmp` (default 0: 1 miscompiles NSMB2's skinned lighting on the console), `hwmul` (default 0: plain multiplies), `mulsel` (default 1: one-select NaN-safe multiply); A/B and debug: `offreg`, `glsldump` (writes and overrides GLSL in `sd:/wiiu/<owner>/azahar/glsl/`), `glslvar` |
| geometry shaders | `gsgpu` (default 1; 0: all geometry-shader draws on the CPU as before; 1: point-mode geometry-shader draws with a straight-line GS run on the GPU, VS and GS in one shader drawn instanced, one instance per point; the rest stays on the CPU, reasons in the diag build's `HWVS gs` and `VSPATH` lines); `gsgpuskip` (test only, with `gsgpu=1`: covered GS draws are routed and counted but not drawn, a negative control for hash checks) |
| `gx2dbg=<mask>` | debug and A/B bits (see `core/util.h`, `core/rasterizer.h`, `vertex/hw_vertex.cpp`); e.g. `33554432` (0x2000000) turns the bind cache off |
| CPU and cores | `jit` (default 1), `jitdiag` (JIT bisect modes), `jitvldst`, `jitvcdp`, `jitvmov`, `jitvfast` (VFP in the JIT, default 1), `jitvcmp` (native VCMP, default 1), `jitvmla` (native VMLA with a zero operand, default 1), `jitvcvt` (native int<->float VCVT, default 1), `tier2`, `t2opt`, `vsthreads` (default 2), `vstgpucore`, `fastvs` (default 1), `gputhread`, `gx2core2` (default 1), `predictirq` (default 1), `predzero` (dcbz the predictor's list copies, default 1), `strzero` (dcbz the uniform and index streams, default 1), `pipedirty` (pipeline memo dirty flag, default 1), `jitldm` (one page check per LDM/STM/VLDM/VSTM, default 1), `jitcold` (memory slow paths out of line, default 1), `jitldcount` (JITLDST counts of single loads/stores by base, default 0), `jitdump=<hex pc>,...` (JITDUMP of regions covering them), `flushskip` (default 1), `vrammap` (default 1: the GPU write map covers VRAM, so CPU reads of VRAM wait once per page; ALBW about 2x), `markexact` (default 1: write-map marks are two byte spans per FCRAM page, and display transfers mark their exact size; SM3DL +26 %), `markwords` (default 1: write-map marks set 32 pages per atomic and skip what is already set) |
| visual fixes | `gx2_vs_gsel` (default 1: no data-dependent branch in GPU vertex shaders; uniform reads as clamped read + select, RCP/RSQ guards as selects, 0 = before I1), `gx2_vs_selmax` (default 0; n: IFs over <= n ALU ops as selects, A/B: Cemu lost NSMB2 particles with 32), `gx2_vs_predcpu` (default = `gx2_vs_gsel`: a compiled VS with a predicate-then-ALU site draws on the CPU, HWPRED lines), `gx2_vs_nofma` (default = `gx2_vs_gsel`: precise ordered dot products / products), `hwnest` (default = not `gx2_vs_gsel`; 1: vertex shaders with nested indexed uniform reads, the text and sprite shaders, run on the CPU; the console GPU dropped glyphs under the branchy reads), `rtflush` (default 1: colour-buffer flush before a rendered surface is sampled; the NSMB2 wipe strip) |
| texture uploads | `etcgpu` (default 1: ETC1/ETC1A4 textures decoded by a GX2 draw instead of on the CPU; NSMB2 +3.4 %, slow frames halved, frames identical) |
| memos | `fbmemo`, `invmemo`, `texmemo`, `vsmemo` (default 1: repeat framebuffer lookups, invalidations, texture-unit lookups, vertex-shader key hashes skipped), `fetchmemo` (default 0) |
| cores 0 and memory | `fastmem` (default 1: guest-memory window for JIT loads and stores, console only; Cemu falls back), `fmlayout` (default 1: 128 KB-aligned code and stack placement, needed for fastmem's coverage; affects new save states), `dspasync` (default 1: HLE audio frames computed on core 0, exact) |
| float maths | `vfprelaxed` (default 3: VFP add/sub/mul/div straight on the FPU, multiply-accumulate exact; bit-exact, NSMB2 +4.5 %; 1: also multiply-accumulate fused, faster but not bit-exact; 0: the exact checked path) |
| Exp7 (all default 1; 0 turns one off) | `waitskip` (uMovie player busy-wait found by code signature: the CPU slice ends when an iteration finds nothing to do), `y2rfast` (bit-exact table-driven Y2R conversion), `jitmedia` (ARMv6 media instructions compiled natively), `vfprz` (native VFP also under round-toward-zero / flush-to-zero / default-NaN; Cemu ignores the PowerPC rounding mode, so only the console is exact), `shadowskip` (shadow-pass draws that cannot draw anything dropped before vertex shading), `invexact` (after a CPU write, a GPU-written surface's end pages invalidated only outside its exact spans) |
| Exp7 test and measurement (default 0) | `seedhome` (copy the home `sdmc/`, `nand/`, `sysdata/` into a battery run's folder), `vsloop` (vertex shaders with backward jumps compiled straight to GX2 as a dispatch loop instead of through CafeGLSL; A/B), `vcache` (vertex array copy cache), `vcacheidx` (index buffers in the vertex cache too, alone or with `vcache`), `vcachemb=<MiB>` (vertex cache budget, 4-64, default 24), `streammb=<MiB>` (stream buffer size; 32 crashes NSMB2 on the console); diag build only (compiled out of the release build): `regcensus` (gpu_regs time by PICA register), `fbprof` (framebuffer / Y2R time per part), `cdpmode` (FPSCR mode at VFP fallbacks), `onepc` (JIT hand-backs by guest PC, operation and guest thread), `vcensus` (why vertex arrays are copied instead of read in place, and how often a copy repeats), `wcensus` (GPU waits by site: count and time), `vsdump=<1|2>` (the direct vertex compiler's input as VSDUMP lines: 1 = configurations it does not cover, 2 = all) |
| experimental | `fmdebug` (fastmem fault diagnostics), `d6` (default 0: PICA decode on core 0), `jitsb`, `relblank` (all default 0), `jitthumb` (default 1: Thumb code compiled too, MH Stories +7 %; 0: Thumb runs in dyncom), `jitthumbone` (default 1: inside a Thumb region, instructions without native code run through dyncom one at a time), `jitregshift` (default 1: data processing with a register-specified shift compiled natively, MH Stories +6 %; 0: handed back to dyncom), `jitvdbl` (default 1: VMUL/VNMUL.F64 and VCVT between single and double natively when exact, MH Stories +3 %; 0: dyncom's routines), `jitdual` (default 1: LDRD / STRD compiled, MH Stories +1.7 %; 0: handed back to dyncom), `jitvmovrr` (default 1: VMOV between two core registers and a double or two singles compiled, MH Stories +1.7 %; 0: handed back to dyncom), `svctick` (default 1: SVC GetSystemTick answered in the SWI without the HLE call; with markwords MH Stories +7 %), `jitsvc` (default 0: SVC GetSystemTick also inside JIT regions; flat on the console), `vtxguard` (default 1), `swapdepth` (default 2) |
| measurement | `jitdump`, `upmeas`, `xferlog=<first>,<last>`, `wipelog`, `scissorlog` |
| timing | `framelimit=<percent>` (Citra's limiter, default 100; 0 = off), `limitlag=<ms>` (how far behind it may fall and catch up) |
| Cemu tests | `cemuexit` (skip the menu/relaunch at exit), `noresize` (grow files by writing zeros: Cemu's Linux host FS cannot resize) |
| profiling | `spinners` and `sampler` (default 1), `instr_from=N` (sampler start frame), `steady=N`, `meas` (per-frame counters), `measrep` (draw repeats, Cemu), `fptest` (JIT FP exactness), `gpuscissor` (1-pixel scissor: Wii U GPU cost) |
| output | `tv_both`, `noaudio` |
| menu | `splash` (default 1: logo, version, Exp level and the experimental-build warning for 5 s before the picker; A skips), `gametitles` (default 1: SMDH titles next to the file names in the picker, cached in `titles.txt`), `loadscreen` (default 1: game name and loading stage after a game is picked, the load result if it fails) |

`sd:/wiiu/<owner>/azahar/battery-norelaunch` makes the app return to the menu after each run instead of relaunching (for the Cemu harness).

## Log lines

Everything logged goes to `sd:/wiiu/<owner>/azahar/log.txt` and, as UDP broadcast on port 4405, to any UDP log listener on the network, with each line tagged `[azahar]`. The lines worth reading:

| line | meaning |
|---|---|
| `RESULT <run> status=… fps_play=… v<frame>=… a<frame>=… build=…` | one per run: status, speed and the hashes |
| `HASH frame=… v=… a=…` | one per hash frame |
| `PERF incl/self …` | every stats window: time per subsystem bucket (cpu, svc, gpu, vsh, gx2_*) |
| `PERF-END …` | the same for the whole run: frame-time percentiles, core use, atomic64 callers |
| `PROF samples=… / PROF host … / PROF guest …` | 1 kHz sampler: share per bucket, then the hottest host and guest PCs. Full tables go to the run's `profile.txt`. Symbolize host PCs against the ELF using the `anchor main=` line. |
| `PROF wait …` | where the emulation thread waited while its core was idle (`idle=` samples); table `W` in `profile.txt` |
| `HWVS draws=… fallbacks=… gathered=…` | hardware vertex shader counters, every 2 s |
