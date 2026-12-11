# A native Direct3D 12 renderer for the Xbox build

Branch: `xbox-d3d12` (off `xbox-emulator`). Merged back, squashed, only when the last phase passes.

## Why

On the Xbox (UWP, Developer Mode) there is no Vulkan driver. The Xbox build draws through Mesa's Dozen
(Vulkan on Direct3D 12). Measured on The Last of Us (nine runs, 2026-11-28, notes in the app's
`araclar/veri/oyun-ayarlari.tsv`): the time goes into RSX <-> CPU synchronisation, which Dozen makes
expensive (ZCULL query waits, colour/depth write-back, CPU blits), and it only moves around when one of
them is patched away. Frames also reach the app through a CPU readback (`libretro_video_sw.cpp`).

A renderer that speaks Direct3D 12 itself removes the translation layer and lets the frame be handed
over on the GPU. It does not lift the other limits (Zen 2 without AVX-512, the cores and the 5 GB a
Developer Mode game gets), so the plan measures before it builds, and stops where the gain ends.

## Ground rules

- The Vulkan renderer (through Dozen) stays as it is and stays the default until the last phase: no game
  that works today may break. The new renderer is chosen with the core option `rpcs3_renderer=d3d12`.
- Shared RSX logic (`Emu/RSX/Common`, `Program`, the texture/surface caches' templates) is used, not
  copied. Where a Vulkan type leaks into shared code, it is split out the way upstream separates GL and VK.
- Every phase ends with a checkpoint checked on the Xbox, with a screenshot and the log.
- Xbox Series X limits for a UWP D3D12 device (from the KytyPS5 Xbox port's notes, to be confirmed on
  our console in phase 0): shader model 6.4 at most, no SM 6.6 heap indexing, no mesh shaders, no native
  16-bit shader ops, no barycentrics. Code only what the device reports.

## Phase 0: decide with numbers (gate)

1. A probe inside the core (`uwp/d3d12/probe`), run once at start when a debug option is set:
   - the D3D12 device's feature data (shader model, resource binding tier, typed UAV loads, ...) to the log;
   - the cost of the synchronisation patterns RSX needs, each N times, once with native D3D12 and once
     through Dozen: GPU->CPU fence round trip; occlusion query resolved and read on the CPU; a small
     render-target region copied to a readback buffer and read.
2. Run it on the Xbox.

Gate: native D3D12 is clearly cheaper (at least 2x) on the patterns The Last of Us waited on. If it is not,
stop here: the renderer would not pay for itself, and the report says so.

## Phase 1: the renderer's skeleton

- `video_renderer::d3d12`, the factory, the core option (`rpcs3_renderer` gains `d3d12`, connected), the
  log line naming the renderer.
- `Emu/RSX/D3D12/`: device and queues (on the same adapter the app uses), command lists and allocators per
  frame, fences, descriptor heaps, upload and readback heaps, the RSX thread hooks (`on_init_thread`,
  `on_exit`, `flip`, `end` with no draws yet).
- The frame leaves through the existing software path first (readback into `GSFrameBase::present_frame`),
  so the app needs no change in this phase.

Checkpoint: Minecraft boots with `d3d12`, PPU/SPU run, the RSX command stream is consumed, flips reach the
app (a cleared frame of the game's clear colour), unloading and loading again works.

## Phase 2: shaders

- The RSX vertex and fragment programs are already decompiled to GLSL and compiled to SPIR-V by the Vulkan
  path (`VKCommonDecompiler`, glslang). That SPIR-V goes to DXIL through Mesa's `spirv_to_dxil` (the same
  translator Dozen uses on the Xbox today; built from our Mesa with `-Dspirv-to-dxil=true`), signed with
  `dxil.dll`, which the app already ships.
- Root signature and descriptor layout derived from `VKCommonPipelineLayout`; pipeline state objects keyed
  like the Vulkan pipeline cache, compiled on the existing worker threads, cached to disk.
- Overlays (the core's own messages) through the same path.

Checkpoint: Minecraft's title screen and menus drawn by `d3d12`, matching the Dozen screenshot.

## Phase 3: surfaces, textures, buffers

- Render targets and depth (surface store), the texture cache and its upload/format conversions
  (`VKFormats` -> DXGI), vertex/index buffers and the data heaps, blits and resolves, the DMA paths.
- The frame handed to the app on the GPU instead of through system memory (a shared texture the app's
  Direct3D 11 device opens), so the CPU readback per frame disappears.

Checkpoint: Minecraft in game and a Tekken 6 fight, correct picture, frame rate at least Dozen's.

## Phase 4: synchronisation and the heavy games

- ZCULL/occlusion queries on D3D12 query heaps, conditional rendering, colour/depth write-back and
  flushes, the fences RSX waits on, with the cheapest patterns phase 0 found.
- Measure Uncharted 3 (and later The Last of Us) with Vulkan/Dozen and with `d3d12`, same settings.

Checkpoint and stop rule: a clear gain on Uncharted 3. Without one, stop and report where the time goes
(the CPU or the memory cap, then, not the renderer).

## Phase 5: finish

- Per-game choice of renderer in the app's `oyun-ayarlari.tsv`; default switched only if it is better on
  every PS3 game we have.
- `CHANGELOG.md`, `README.md`, licences (Mesa's `spirv_to_dxil` is MIT), squash merge into `xbox-emulator`.

## Status

- 2026-12-12: plan written, branch created.
- 2026-12-13: phase 0 run on the Series X (app 0.26.346.1642, Minecraft). **The gate is not met.**

  Device (UWP, Game partition): feature level 11_0, shader model 6.4, cache-coherent UMA, resource binding
  tier 3, typed UAV loads, depth bounds test, wave64 ops, int64; no 16-bit ops, no barycentrics, no ROVs, no
  render passes, no mesh shaders, no enhanced barriers.

  Round trips, idle GPU, median of 100 (p90 within 10 %):

  | pattern | Direct3D 12 | Dozen |
  |---|---|---|
  | fence signal + wait | 1.2 us | 5.6 us |
  | 256 B buffer copy, wait, map | 44.7 us | 45.6 us |
  | occlusion query, wait, read | 48.6 us | 57.2 us |
  | 64x64 target region, wait, map | 79.1 us | 85.4 us |
  | 1280x720 frame, wait, copy out | 601 us | 624 us |

  Dozen adds almost nothing to one CPU<->GPU round trip. So the cost The Last of Us showed at its syncs is
  not Dozen's per-sync overhead; it is the GPU work queued ahead of each sync (or the CPU work recording it),
  which this probe does not measure. A native renderer is not justified by sync cost. Before anything else,
  where a heavy game's frame goes (RSX thread CPU time vs GPU time vs waiting) has to be measured in game.
