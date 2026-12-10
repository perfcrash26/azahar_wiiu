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
docker run --rm -v "$PWD":/src azahar-wiiu wiiu/build-wiiu.sh
```

`wiiu/Dockerfile` is devkitPro's devkitPPC image, pinned to the version this build was made with (devkitPPC with
GCC 16.2, wut 1.9.1, `wuhbtool` and the wiiu-sdl2 portlib), plus cmake and ninja. `wiiu/build-wiiu.sh`:

1. downloads **CafeGLSL**'s Wii U release (Exzap/CafeGLSL v1.0.0-rc1) into `wiiu/build/` and checks its SHA-256;
   the app uses it to compile the emulator's GLSL shaders to GX2 on the console;
2. applies `externals/dynarmic-wiiu-32bit.patch` to the dynarmic submodule, once (the cryptopp and enet fixes in
   `externals/wiiu/` are applied by CMake);
3. configures Azahar with the Wii U toolchain (`powerpc-eabi-cmake`, the options below) and builds
   `build-wiiu/src/citra_wiiu/citra_wiiu.rpx`;
4. collects the files to publish in `wiiu/dist/`: `azahar_wiiu.wuhb` (tile "Azahar", or "Azahar Exp3" when the
   checkout is the tag `citra-exp3`), `license.txt`, `THIRD-PARTY-NOTICES-WiiU.md` and `SHA256SUMS`.

Step 1 is skipped when CafeGLSL is already in `wiiu/build/`. `BUILD_DIR` sets the build folder, `JOBS` the number
of compile jobs (lower it if the compiler runs out of memory), `APP_NAME` the tile name. The title menu shows the
version, build number and commit, taken from git (or from `GIT-COMMIT`, `GIT-TAG` and `GIT-BUILD` files in an
exported source tree). Install the `.wuhb` as described in [Installing](README-WiiU.md#installing).

### Release and diag builds

`wiiu/build-wiiu.sh` builds a **release** by default (`-DCITRA_WIIU_RELEASE=ON`): the final "Exp#" build has no
logging and no profiling - no UDP log broadcast, no `log.txt` on the SD, no PC sampler, idle spinners, watchdog
or periodic performance lines. `RELEASE=OFF` builds the **diag** build of the same code ("Exp# diag" in the tile
and the title menu), with all of it on; every build before the final one (release candidates, speed batteries,
test kits) is a diag build. Battery runs keep their logging in both.

For diagnosing a release build, settings keys turn parts back on: `udplog=1` (UDP log), `watchdog=1`,
`sampler=1`, `spinners=1`, and a `log_filter.txt` with e.g. `*:Info` (log level).

The configure options `wiiu/build-wiiu.sh` uses:

    -DCMAKE_BUILD_TYPE=Release -DENABLE_WIIU=ON -DENABLE_QT=OFF -DENABLE_TESTS=OFF -DENABLE_ROOM=OFF
    -DENABLE_WEB_SERVICE=OFF -DENABLE_SCRIPTING=OFF -DENABLE_GDBSTUB=OFF -DENABLE_CUBEB=OFF -DENABLE_OPENAL=OFF
    -DENABLE_LIBUSB=OFF -DENABLE_OPENGL=OFF -DENABLE_VULKAN=OFF -DUSE_SYSTEM_SDL2=ON
    -DCITRA_USE_PRECOMPILED_HEADERS=OFF -DCITRA_WARNINGS_AS_ERRORS=OFF -DENABLE_LTO=OFF -DCITRA_WIIU_RELEASE=ON
    -DCAFEGLSL_ROOT=<CafeGLSL's Wii U release>

For test builds, package the `.rpx` with `wuhbtool`; any files in its `--content` folder (battery.cfg, input
scripts, setting files) end up in `fs:/vol/content/` (see Battery runs below).

Wii U-only CMake options:
- `CITRA_WIIU_NOFMA`: `-ffp-contract=off` everywhere.
- `CITRA_WIIU_OPHIST`: ARM instruction histogram.

The two reference builds below are development tools; their Docker images are not part of this repository.

**Linux reference** (`build-ref`, image `citra-ref`): the same flags plus `-DENABLE_WIIU=ON -DCITRA_WIIU_REF=ON -DENABLE_GENERIC=ON`, built with the host compiler.
- It builds `citra_ref`, a headless runner for battery entries.
- It uses the same settings, input scripts and hashes as the console, so the console and the PC can be compared frame for frame.

**Big-endian PowerPC reference** (`build-ppcref`, image `citra-ppcref`):
- It is the reference build cross-compiled with `-DCMAKE_TOOLCHAIN_FILE=docker/citra-ppcref/toolchain-ppc.cmake -DENABLE_SDL2=OFF` and run under `qemu-ppc`.
- It tests big-endian behaviour without a console.

## SD card layout

| path | contents |
|---|---|
| `sd:/wiiu/apps/azahar/*.wuhb` | the app(s) |
| `sd:/wiiu/azahar/` | user data: sysdata, saves, config, `log.txt` |
| `sd:/wiiu/azahar/games/` | game images (`.cci`, `.cxi`, `.3ds`, `.3dsx`) |
| `sd:/wiiu/azahar/states/` | save states used by battery runs |
| `sd:/wiiu/azahar/battery/<id>/` | battery state (`next.txt`, `pending.txt`, `last.txt`) and per-run output: dumps, `profile.txt` |

Since Exp3 the app uses only `sd:/wiiu/azahar/`; paths in `game=`, `loadstate=`, `statefile=` and `game.txt` start with `wiiu/azahar/...`. Cards set up for Exp1-Exp2.1 move by renaming `sd:/wiiu/citra/` to `sd:/wiiu/azahar/` and `sd:/wiiu/apps/citra/` to `sd:/wiiu/apps/azahar/`.

**Which game starts** (outside a battery run), in this order:
1. `game.txt`: one line, an `fs:/` path or a path relative to the SD root.
2. Otherwise the first of `boot.3dsx` (content), then `boot.3dsx`, `boot.cci`, `boot.cxi` or `boot.3ds` in `sd:/wiiu/azahar/`.
3. Otherwise the game picker: the games in `sd:/wiiu/azahar/games/` on the TV and GamePad.
   Up/Down (D-pad or left stick) chooses, L/R or Left/Right pages, A or + starts. The game
   picked last (`last_game.txt`) is selected at the next launch.

**Settings:** a normal launch reads `settings.txt` from `sd:/wiiu/azahar/` (or the WUHB content):
the same `key=value` syntax as battery keys (below), one per line or `;`-separated; `#` starts a
comment line. Every key has the console-proven default, so the file is only for changes, e.g.

    jit=0
    vsthreads=0

The other files there hold content: `game.txt`, `last_game.txt`, `input.txt` (input script), `log_filter.txt`,
`autoexit.txt`.

## Battery runs

A battery app runs a list of test runs unattended, one run per launch, and relaunches itself until the list is done. Then it returns to the Wii U Menu.

**battery.cfg** (in the WUHB content, or in `sd:/wiiu/azahar/`) holds `key=value` lines that apply to every run, plus one `run=` line per run with `;`-separated keys:

    battery=p12
    deterministic=1
    run=mk7-vst;game=wiiu/azahar/games/mk7.cci;input=mk7-play.txt;frames=2300;seconds=600;loadstate=wiiu/azahar/states/mk7-1900.state;ffwd=1901;hash=1902,2300;vsthreads=2

`src/citra_wiiu/battery.h` documents the format and the state files.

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
| GPU vertex shaders | `intattr` and `hwaddr` (default 1: deep-stack programs on GX2), `flatjmp` (default 0: 1 miscompiles NSMB2's skinned lighting on the console), `hwmul` (default 0: plain multiplies), `mulsel` (default 1: one-select NaN-safe multiply); A/B and debug: `offreg`, `glsldump` (writes and overrides GLSL in `sd:/wiiu/azahar/glsl/`), `glslvar` |
| `gx2dbg=<mask>` | debug and A/B bits (see `gx2_util.h`, `gx2_rasterizer.h`, `gx2_hw_vertex.cpp`); e.g. `33554432` (0x2000000) turns the bind cache off |
| CPU and cores | `jit` (default 1), `jitdiag` (JIT bisect modes), `jitvldst`, `jitvcdp`, `jitvmov`, `jitvfast` (VFP in the JIT, default 1), `jitvcmp` (native VCMP, default 1), `jitvmla` (native VMLA with a zero operand, default 1), `jitvcvt` (native int<->float VCVT, default 1), `tier2`, `t2opt`, `vsthreads` (default 2), `vstgpucore`, `fastvs` (default 1), `gputhread`, `gx2core2` (default 1), `predictirq` (default 1), `predzero` (dcbz the predictor's list copies, default 1), `strzero` (dcbz the uniform and index streams, default 1), `pipedirty` (pipeline memo dirty flag, default 1), `jitmap` (sampler attributes JIT time: JITSAMP lines, default 0), `jitldm` (one page check per LDM/STM/VLDM/VSTM, default 1), `jitcold` (memory slow paths out of line, default 1), `jitldcount` (JITLDST counts of single loads/stores by base, default 0), `jitdump=<hex pc>,...` (JITDUMP of regions covering them), `fmprobe=<frame>` (fastmem feasibility probe, FMPROBE lines), `flushskip` (default 1) |
| visual fixes | `hwnest` (default 1: vertex shaders with nested indexed uniform reads, the text and sprite shaders, run on the CPU; the console GPU drops glyphs otherwise), `rtflush` (default 1: colour-buffer flush before a rendered surface is sampled; the NSMB2 wipe strip) |
| texture uploads | `etcgpu` (default 1: ETC1/ETC1A4 textures decoded by a GX2 draw instead of on the CPU; NSMB2 +3.4 %, slow frames halved, frames identical) |
| memos | `fbmemo`, `invmemo`, `texmemo`, `vsmemo` (default 1: repeat framebuffer lookups, invalidations, texture-unit lookups, vertex-shader key hashes skipped), `fetchmemo` (default 0) |
| cores 0 and memory | `fastmem` (default 1: guest-memory window for JIT loads and stores, console only; Cemu falls back), `fmlayout` (default 1: 128 KB-aligned code and stack placement, needed for fastmem's coverage; affects new save states), `dspasync` (default 1: HLE audio frames computed on core 0, exact) |
| float maths | `vfprelaxed` (default 3: VFP add/sub/mul/div straight on the FPU, multiply-accumulate exact; bit-exact, NSMB2 +4.5 %; 1: also multiply-accumulate fused, faster but not bit-exact; 0: the exact checked path) |
| experimental | `fmdebug` (fastmem fault diagnostics), `d6` (default 0: PICA decode on core 0), `jitsb`, `relblank` (all default 0), `vtxguard` (default 1), `swapdepth` (default 2) |
| measurement | `jitcount`, `jitmap`, `jitdump`, `fmcount`, `fmprobe=<frame>`, `d0`, `upmeas`, `xferlog=<first>,<last>`, `wipelog`, `scissorlog` |
| timing | `framelimit=<percent>` (Citra's limiter, default 100; 0 = off), `limitlag=<ms>` (how far behind it may fall and catch up) |
| Cemu tests | `cemuexit` (skip the menu/relaunch at exit), `noresize` (grow files by writing zeros: Cemu's Linux host FS cannot resize) |
| profiling | `spinners` and `sampler` (default 1), `instr_from=N` (sampler start frame), `steady=N`, `meas` (per-frame counters), `measrep` (draw repeats, Cemu), `fptest` (JIT FP exactness), `gpuscissor` (1-pixel scissor: Wii U GPU cost) |
| output | `tv_both`, `noaudio` |

`sd:/wiiu/azahar/battery-norelaunch` makes the app return to the menu after each run instead of relaunching (for the Cemu harness).

## Log lines

Everything logged goes to `sd:/wiiu/azahar/log.txt` and, as UDP broadcast on port 4405, to the workspace UDP log, with each line tagged `[citra]`. The lines worth reading:

| line | meaning |
|---|---|
| `RESULT <run> status=… fps_play=… v<frame>=… a<frame>=… build=…` | one per run: status, speed and the hashes |
| `HASH frame=… v=… a=…` | one per hash frame |
| `PERF incl/self …` | every stats window: time per subsystem bucket (cpu, svc, gpu, vsh, gx2_*) |
| `PERF-END …` | the same for the whole run: frame-time percentiles, core use, atomic64 callers |
| `PROF samples=… / PROF host … / PROF guest …` | 1 kHz sampler: share per bucket, then the hottest host and guest PCs. Full tables go to the run's `profile.txt`. Symbolize host PCs against the ELF using the `anchor main=` line. |
| `PROF wait …` | where the emulation thread waited while its core was idle (`idle=` samples); table `W` in `profile.txt` |
| `HWVS draws=… fallbacks=… gathered=…` | hardware vertex shader counters, every 2 s |
