# Changelog of the libretro core

What changed in the libretro core of this fork, newest first. Changes that come with a merge of upstream RPCS3 are in upstream's own history; a merge is noted here with the upstream build it brought in.

## December 2026

- Less memory for a game with a large SPU cache: the copy of each SPU program RPCS3 keeps beside its compiled code kept room for 10000 instructions (40 KB), while most programs are a few dozen. Uncharted 3's 17020 cached programs held 680 MB that way. On the Xbox, which closes a game that passes 5 GB, Uncharted 3 was closed while loading a chapter; its first chapter now runs at 3.9 GB instead of 4.6 GB.
- Xbox: the log says where the memory is as it grows: every 128 MB more, the guest's memory, the biggest allocations, the rest by size, and how much the heaps have allocated and committed. The Xbox closes an app at its limit without a word, and the frontend could only say how much memory there was.
- Xbox: the pause watchdog (which pauses the game when the frontend stops calling retro_run, as for a menu) waits 1.5 s instead of 100 ms. Heavy scenes whose frames take longer than 100 ms by themselves were paused and resumed many times a second: Uncharted 3's title screen at 5-8 fps, 7-10 times in 10 s. The Xbox app's pause panel keeps retro_run from running far longer than that.

## November 2026

- Use Re-BAR Memory for GPU Uploads is off by default, as RPCS3's own setting is; it was on, and its description said RPCS3 had it on too. A frontend that answered the core's options got Re-BAR uploads without asking for them.
- A game that stops drawing now says where it stopped: the first "no new frame" report of a stall is followed by every PPU thread's state and the function or syscall it waits in, and on the Xbox the report names what the RSX thread is doing at that moment and where its FIFO stands (get, put, ref). The Last of Us stopped drawing in its intro on the Xbox while its threads still ran, and the log could not tell whether the game waited for the RSX or the RSX for the game.
- Xbox: the settings database no longer turns Multithreaded RSX on; the Multithreaded RSX option decides, as for a game the database has no entry for. On the Xbox the extra thread took CPU time the game's own threads need: Minecraft (BLES01976) ran at 35-48 fps with it and at 58-60 without. The entry's other settings still apply, such as the buffer and tiling settings The Last of Us needs.
- Xbox Series X|S in Developer Mode: the core builds as a UWP library for a UWP frontend, with the platform changes of emelin2004/rpcs3-xbox and upstream RPCS3 b2e52d6 merged in. Vulkan runs on Direct3D 12 through Mesa's Dozen driver, which the frontend's package carries; the frame goes to the frontend as a software frame, read back once the GPU has finished it rather than after waiting for the GPU to go idle at every flip. The build (Zig's clang, LLVM, FFmpeg, Mesa) is in `uwp/toolchain/`.
- L2 and R2 are analog where the pad and the frontend report how far a trigger is pressed: the game gets that as the buttons' pressure, as from a DualShock 3, where before they were all or nothing. A new option, Trigger Threshold (12% by default, standalone RPCS3's default for XInput pads), sets how far they must be pressed before the game sees them; past it the press is scaled up from nothing to full (SteveDoido, #3).
- New options Stick Deadzone (25% by default) and Stick Anti-Deadzone (13%), with standalone RPCS3's defaults for SDL and XInput pads and applied as its pad handlers apply theirs: past the deadzone the stick's output starts at the anti-deadzone, so the slightest tilt gets past the deadzone a DualShock 3 game has itself, for finer steering in racing games; inside the deadzone the output is scaled down to below the anti-deadzone. The sticks went to the game as they came before; both at 0% keeps that. They apply to both sticks of every pad and take effect at once (SteveDoido, #3).
- Namco System 357/369 arcade games: new option Core > Arcade USIO Mode, Fighting Games (default, as standalone) or Shooter Games, which the arcade board reads its buttons by. RetroArch's light guns, or the mouse RetroArch makes one of, are the PS3's mice now, one per port, which the shooters (Deadstorm Pirates, Dark Escape) aim with; the core used to have no mouse at all. In Shooter Games ports 1-2 and 3-4 trade places, as those games take the board's players 3 and 4 as their players 1 and 2, and the gun's trigger, second trigger and start reach the board as it expects. The controls list names what Select, L1, L2 and R2 are on the arcade board: Test, Card, Coin and Service. Not tried with an arcade game yet.

## October 2026

- Linux: content loaded again in the same RetroArch, after closing it, starts from scratch: the core was never really unloaded, so the second start ran on the first one's state and, with OpenGL, drew a flipped and broken picture. RPCS3's logging kept two buffers per thread whose destructors tied the core to the thread that used them until it ended, and RetroArch's main thread logs too and never ends; they are plain buffers now.
- Linux, Android and macOS: a crash is no longer the core's to end. RPCS3's fault handlers (segfault, illegal instruction, broken pipe) are taken out when the core is unloaded and the ones there were before put back, as on Windows already; left in, a later crash anywhere in RetroArch jumped into code that was gone. A fault the core does not handle goes to the previous handler instead of ending RetroArch from inside the core, so the system's crash report (Android's tombstone) is written and names the fault (sco8487).
- The firmware is found whatever the case of its name: a `PS3UPDAT.pup` was not installed on Linux and Android, where only `PS3UPDAT.PUP` was looked for (demifiend9).
- A GPU that lacks a Vulkan feature RPCS3 requires (shaderUniformBufferUnsizedArray, on Mali phones) no longer hangs RetroArch: the core tries RPCS3's Vulkan device before the boot, and refuses the content with a message when it cannot be made. A game whose boot still fails part way has the threads the boot started stopped and its disc image let go. RetroArch used to stay on "Unloading core..." until it was killed (sco8487).
- Linux and macOS: the core raises the limit of open files as standalone RPCS3 does (4096 on Linux). With the frontend's, often 1024, the NVIDIA Vulkan driver ran out of file descriptors as the first game started, and the game froze at once with "Out of host memory (VK_ERROR_OUT_OF_HOST_MEMORY)" (demifiend9, RTX 4050). The log says the limit the core got.
- Reset works for a game loaded from a disc image (`.iso`): it used to close the content with "The game could not be restarted", because stopping the emulator unmounts the image and the reset booted the game from it without mounting it again.
- Android x86_64 (buildbot): ffmpeg is built with its x86 assembly, as the buildbot's Android image now has nasm; it decodes the games' videos faster there.
- The `libretro-latest` release is gone: libretro's buildbot builds the core for every platform it had, and installs it through RetroArch's Online Updater, while the release had fallen behind. Test builds stay as artifacts of the CI workflow.
- Android: a game behind a `saf://` path, as the Play Store RetroArch gives for folders it was granted, is read through RetroArch's VFS for directories too: listing, stat, creating, removing, renaming and copying, not only opening files. That is what an unpacked game in such a folder needs. Ordinary paths are untouched. Not tried on a real SAF path by anyone yet.
- New option Disk Cache Size (1 GB by default, 5 GB, Wipe on Exit or Unlimited as before) for the games' cache on `dev_hdd1`: with a size RPCS3's own disk cache limit is used, deleting the caches used longest ago when a game is loaded and when it is closed; Wipe on Exit deletes all of it at both points (NNshi).
- The settings database in `GuiConfigs/config_database.dat` is replaced by the core's only when it is missing or carries an older `timestamp` than the core's; it was replaced whenever its bytes differed, so entries edited by hand did not stay (NNshi).
- New option GPU > Aspect Ratio, 16:9 (default) or 4:3, as RPCS3's own setting: with 4:3 a game with a native 4:3 mode renders for it, and the core tells RetroArch the picture is 4:3 (unless Stretch to Display Area names another ratio); the picture fills the frame, so Stretch to Display Area does not have to be set for it. Takes effect when the game is started (NNshi).
- Frame Pacing is an option again (Emulator clock by default, or RetroArch: one PS3 refresh per frame RetroArch shows). It had been removed on one tester's result, which he could not repeat (NNshi).
- Pause and Frame Advance with the Vulkan renderer: once RetroArch stops asking for frames, the game waits after the frame it is drawing, and each Frame Advance step lets it draw exactly one frame and shows that one, drawn with the input of that step. The game used to run on for a tenth of a second and a step let 4-6 frames through (NNshi).
- Sound after unpausing: the first frames after a pause handed RetroArch up to four frames' worth of sound at once, which with RetroArch's audio sync on made the frame rate drop and swing for seconds. A pause is no longer made up for (NNshi).
- Linux: the core no longer links libGL, libGLX and libX11, so it loads on a system without X11. It links libOpenGL for OpenGL itself, and the GLX and Xlib functions it shares RetroArch's context with on an X11 session are found at run time, in RetroArch's own libraries.
- VBlank Frequency has a new choice, From List: a game named in `vblank_unlock.txt` runs with a 120 Hz VBlank - shown at 60 frames a second when it is a 30 fps game, at 120 when it is a 60 fps one - and any other game stays at 60 Hz. The list ships with the core and is written to `system/rpcs3/` when it is not there; the core never overwrites it, so titles can be added. It comes from the RPCS3 wiki's list of VBlank-compatible games and NNshi's testing.
- Frame Pacing is removed, option and code: the game's frames are timed by RPCS3's own clock, as in standalone. The other choice, one VBlank per frame RetroArch shows, added input lag and was better in no case tested.
- Save Data Slot is removed: the game's save list is always shown in the picture. The core picks the first entry itself only when the list cannot be shown.
- Default Resolution's tooltip warns against using it to upscale; Resolution Scale is for that.
### Upstream

- Merged up to upstream RPCS3 build 20243 (v0.0.43), after builds 20147 and 20149. The core reports upstream's version and build number, with this repository's commit after it, and logs both at start.

### Picture

- Vulkan through RetroArch's own hardware context: the renderer draws on RetroArch's device and hands each frame over as an image, with no copy through system memory. Finished frames are handed over in order, each once, so the picture no longer judders against RetroArch's refresh. The context is kept across RetroArch's video driver rebuilds, and replaced images stay alive until RetroArch has moved on.
- Before the first picture the Vulkan frame is 720p at the Resolution Scale, so the compilation progress is drawn sharp.
- A game no longer holds RetroArch through its PPU compilation at boot.
- Output Scaling and Vulkan Frame Readback are no longer options. Frame Pacing defaults to the emulator's clock.
- macOS: Vulkan through MoltenVK, no OpenGL in the core.

### Sound and pads

- Surround sound: the Audio Format option (Stereo by default, Surround 5.1, Surround 7.1) is what the PS3 reports to games, and with 5.1 or 7.1 the channels go to RetroArch's multi-channel output.
- Rumble through RetroArch's rumble interface.
- Pads report a PlayStation 3 controller, as standalone's handlers do, and the sticks reach full diagonals.

### Games and files

- PKG files are installed without being started, into the configured dev_hdd0, and the `.rap` licenses next to a PKG are installed with it.
- RPCS3's game patches (`patch.yml`) and its settings database ship with the core; Database Settings Override says whether the database's per-game settings apply. They, and the in-game overlays' icons, are rewritten when their contents differ.
- Save data is picked from the game's own list, shown in the picture.
- Emulate BD-ROM Read Speed as a core option.

### Core options

- The options carry RPCS3's own names and sections, in the layout NNshi proposed: CPU, GPU, Scheduling, Network, Debug, Core. Each option does what it says; several that were never read are now connected.
- Options for Disable Blit Engine Upscaling, RPCS3's performance overlay and the Resolution Scale Threshold.
- VBlank NTSC Fixup on by default, as in RPCS3.
- PSN Status says where an RPCN account comes from.
- On big.LITTLE ARM CPUs the compiler threads default to the big cores, and only the efficiency cores are left out.

### Builds

- macOS cores for Apple Silicon and Intel, and Android x86_64 next to arm64-v8a.
- The Windows core is `rpcs3_libretro.dll`; Linux links curl in instead of depending on Debian's libcurl-gnutls.
- Recipes for libretro's buildbot: Linux, Windows (cross-built with llvm-mingw), Android and macOS.

## Late September 2026

### Picture

- Vulkan is the default renderer, and the renderer option picks the renderer.
- Resolution Scale works: the scaled picture is carried through to RetroArch on both render paths and its size is reported.
- RPCS3's in-game dialogs are on and see the controller, including those that open before the game's first frame.
- Frame Limit Auto limits to the VBlank Rate, as in RPCS3; ZCULL Accuracy works; the resolution options are RPCS3's.
- A flip that waits forever for an image is reported and got out of, and the log says where the frames stopped when the picture does.

### Sound

- RetroArch gets one frame of audio per retro_run, at the rate the game played it, and is no longer starved of audio.

### Games and files

- Disc images boot: the ISO reader is ported from upstream, the game is found through its PARAM.SFO or PS3_DISC.SFB, and redump keys are found by the ISO's name.
- Games save and load without a save data dialog the core does not have; the save slot picked is the one chosen.
- Reset stops and boots the game the way unload and load do, and a game that restarts itself (exitspawn) keeps running.
- RPCS3's config and caches are under `system/rpcs3/`, and paths resolve the way standalone's do.
- Network options, with Winsock set up on Windows.

### Stability

- Closing content: the emulator finishes stopping before the disc goes away, the log writer thread is stopped in retro_deinit, and RPCS3's exception handlers are taken out on every unload on Windows.
- Windows fixes from NNshi's crash reports.

### The repository

- The Qt application, the standalone's input handlers and audio backends and the 7-Zip SDK are removed: the repository builds the core only.
- The core option texts are translated through libretro's Crowdin project.
- The core info file is published with the builds.

## Mid September 2026

- CI builds the core for Linux (x86_64, arm64), Windows and Android, with the libraries it needs bundled instead of taken from the host.
- A Vulkan renderer to choose besides OpenGL, and rendering without a hardware context through a headless swapchain.
- OpenGL: a context new enough for the extensions RPCS3 checks, GLEW linked in statically, and the RSX thread given a context of its own on X11.
- The core builds against both LLVM and both ffmpeg APIs.

## July 2026

- The first port: the RSX thread gets a real OpenGL context on Unix, core options are no longer discarded at boot, shared EGL contexts are not destroyed on the RSX thread, and the frontend is told when the guest exits on its own.
