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
- 2026-12-13: where Uncharted 3's frame goes (app 0.26.346.2741, core option `rpcs3_xbox_perf_log`, title
  screen, Vulkan through Dozen, the game's settings from `oyun-ayarlari.tsv`). Three 10 s windows:

  | fps | draws/frame | query reads/frame | waiting on them | slow local tasks | RSX own work* | PPU main | busiest SPU |
  |---|---|---|---|---|---|---|---|
  | 6.2 | 405 | 56 | 78.8 ms (1.41 ms each) | 3.5, 14.2 ms (4.0 ms each) | ~13 ms | 65 % | 40 % |
  | 7.8 | 485 | 56 | 55.7 ms (0.99 ms each) | 3.6, 15.3 ms (4.2 ms each) | ~11 ms | 67 % | 40 % |
  | 10.0 | 481 | 56 | 41.3 ms (0.74 ms each) | 3.6, 8.3 ms (2.3 ms each) | ~11 ms | 63 % | 46 % |

  \* setup + vertex + texture + draw + submit. Fence waits 0; no hard syncs.

  - The CPU side is not the limit: no PPU or SPU thread is near a full core.
  - Most of the frame is the RSX thread waiting for the GPU: occlusion query reads (40-80 ms a frame) and
    flushes the PPU asks for (8-15 ms).
  - Each query wait takes 0.7-1.4 ms, 15-30x the bare round trip phase 0 measured (49-57 us). So the waits
    are not sync overhead; they wait for the GPU to finish the work queued before the query.

  So the GPU's execution of the translated work is slow (~1 ms per ~9 draws), which no CPU-side change
  fixes. Whether Direct3D 12 called directly would execute the same work faster is still open: the next
  measurement is GPU timestamps per submission (how long the GPU spends, and on what) under Dozen.
- 2026-12-13, third run (app 0.26.346.3227, `uwp/d3d12/gpu_profile.cpp`): GPU timestamps around every
  Direct3D 12 command list Dozen records, and the commands in them counted. Title screen:

  | fps | GPU busy | GPU time/frame | lists/frame | query reads waited | slow local tasks |
  |---|---|---|---|---|---|
  | 5.2 | 4 % | 7.9 ms | 23 | 56, 51 ms (0.9 ms each) | 3.9, 17.6 ms |
  | 8.2 | 6 % | 7.8 ms | 22 | 56, 80 ms (1.4 ms each) | 3.5, 25.1 ms |

  Dozen emits per frame ~360-470 indexed draws, ~3000-3300 `CopyTextureRegion` (RSX asks for ~40 copies: Dozen
  splits unaligned buffer/image copies into rows), ~300 barriers, ~14 dispatches.

  **Decision: no native renderer.** The GPU is idle 94-96 % of the frame, including while the RSX thread
  "waits for it". Faster GPU execution cannot shorten the frame, and phase 0 showed one round trip costs the
  same with Direct3D 12 called directly. The frame goes into ~56 sequential round trips (game reads an
  occlusion result, waits, issues more work) at ~1 ms each in game (vs 50-80 us idle in phase 0): latency of
  the PPU <-> RSX <-> GPU chain, not GPU work. What could help is in the emulator's synchronisation (ZCULL
  read strategy, thread wake-up latency), not in the renderer.
- The game froze on its title screen about two minutes in on all three runs (no flips after that, 3.5-3.8 GB in
  use of 5 GB). Not looked into yet.
- 2026-12-13, closing: where the time really went (runs on the Series X with `rpcs3_xbox_perf_log`, the GPU
  profile with per-queue start delays, queue wait/signal tracing, and remote input from the app).
  1. Double-buffered presentation in the app (2 buffers, frame latency 2): 1 in 10 GPU submissions waited
     ~16 ms for a vblank. The app now uses 3 buffers and frame latency 1; the waits are gone.
  2. CPU starvation, the main cause: the app gets 8 logical processors and spinning SPU threads starved
     everything else, including the threads that submit GPU work. With `rpcs3_max_spurs_threads=3` and
     `rpcs3_spu_loop_detection=enabled` an occlusion query round trip fell from ~1 ms to 0.01-0.1 ms, the
     title screen from 5-8 to 22-25 fps, and the freeze two minutes in disappeared.
  3. In game ~200 occlusion queries are read per frame; `rpcs3_zcull_accuracy=approximate` stops waiting on
     them (3-4 -> 15.5 fps in the chapter 1 bar fight). `relaxed` loses the D3D12 device on Dozen.
  4. Pipelines take 0.1-2 s each to create through Dozen; `async_interpreter` keeps frames going meanwhile.
  5. Left: the game's main PPU thread at ~95 % of a core (Zen 2). The GPU is busy ~13 %.
  The libretro pause watchdog paused heavy frames at 100 ms; on the Xbox it now waits 1.5 s (cherry-picked
  to `xbox-emulator`). This branch keeps the measuring tools (probe, perf log, GPU profile) for later work.

