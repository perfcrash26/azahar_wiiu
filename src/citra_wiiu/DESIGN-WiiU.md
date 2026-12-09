# Azahar Wii U: design

What makes the Wii U build fast enough to play, where the time goes, and what comes next. The Wii U has three
PowerPC 750-class cores at 1.24 GHz and an AMD Radeon-class GPU (Latte); the 3DS's ARM11 runs at 268 MHz, but every
emulated ARM instruction costs many PowerPC instructions.

## Core layout

| Core | Work |
|---|---|
| 0 | worker threads: DSP (audio) frames, GPU-command prediction, CPU vertex shading helper, shader compiles, AX audio |
| 1 | the emulated ARM11: recompiled code, HLE services |
| 2 | the GPU thread: PICA command processing, the rasterizer cache, GX2 calls, present |

## The CPU: an ARM-to-PowerPC recompiler

- Regions of ARM code are compiled to PowerPC on top of Citra's dyncom interpreter, which handles what isn't
  compiled.
- Guest registers live in host registers within a region; the most used ones stay in fixed host registers.
- VFP (floating point) runs on the PowerPC FPU (`vfprelaxed=3`: exact for what the games use).
- **fastmem:** guest memory is mapped into a window of the Wii U's address space, so most loads and stores are one
  host instruction; accesses to pages that need checks fault once and are patched to a checked path.

## The GPU: GX2

- Citra's generated fragment shaders are compiled to GX2 on the console by CafeGLSL and cached on the SD card.
- PICA vertex shaders are decompiled to GLSL and run on the GPU; programs that can't (nested indexing, very large
  ones) run on the CPU, in parallel on the spare cores.
- The screens are drawn straight from GPU surfaces (GPU present), the top screen on the TV, the bottom one on the
  GamePad.
- Console-only fixes: vertex data is copied aligned when its layout isn't (Latte fetches 32-bit elements only at
  4-byte aligned offsets), light uniforms follow their own dirty bits on big-endian hosts.

## Keeping the emulated CPU from waiting

- **GPU interrupts are predicted** on the emulation thread, so it never waits for the GPU thread to find out when
  a command list finishes; the copy and guard work for queued lists runs on core 0.
- **Audio results are double-buffered:** the DSP worker on core 0 computes a frame while the game reads the last
  one, instead of the emulation thread waiting for it.
- **CPU writes to never-GPU-written pages** queue their cache invalidation instead of waiting for the GPU thread.

## Where the time goes (Exp3, console)

- New Super Mario Bros. 2 and Mario Kart 7: the emulated CPU (core 1). About half its time is recompiled code at
  roughly 30 PowerPC cycles per ARM instruction; much of the rest is HLE services for GPU commands.
- Pokemon Omega Ruby: the GPU thread (core 2): the rasterizer cache revalidating surfaces (texture lookups and
  framebuffer setup), not the draws themselves.
- Super Mario 3D Land: the GPU thread and core 0.

## Next

- A second-tier recompiler for the hottest code (longer regions, lazy flags, fewer exits) for core 1.
- A cheaper rasterizer cache on the GPU thread for Pokemon.
- A texture re-upload check that doesn't hash on the GPU thread (see [KNOWN-ISSUES-WiiU.md](KNOWN-ISSUES-WiiU.md)).
- Super Mario 3D Land: rendering fixes, then speed.
