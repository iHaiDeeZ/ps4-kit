# Xbox 360 games recompiled with ReXGlue: what the ports found

Lessons from the ReXGlue ports built on this kit (Vigilante 8 Arcade, Max Payne 3, Gears of War 2, ...) and from a
Switch port of Gears of War that solved the same problems on another machine. Each says whether it was measured and
where. The render thread's general costs on the Jaguar are in [gpu-thread-performance.md](gpu-thread-performance.md).

Sources: [iHaiDeeZ/Gears-of-War-2-PS4](https://github.com/iHaiDeeZ/Gears-of-War-2-PS4) (docs/DEVELOPMENT.md),
[iHaiDeeZ/Vigilante-8-Arcade-PS4](https://github.com/iHaiDeeZ/Vigilante-8-Arcade-PS4), [StevensND/Gears-NX](https://github.com/StevensND/Gears-NX)
(Gears of War on the Switch: docs/gears-notes.md, docs/optimising-functions.md, docs/render-thread-turn-offs.md).

## Presenting

- **Tearing (measured, Gears of War 2 v00.04).** The ReXGlue SDK's presenter takes Vulkan's IMMEDIATE mode when it is
  offered ("tearing to reduce latency"), and this kit's WSI flips IMMEDIATE swapchains at the next scanline
  (`ORBIS_VIDEO_OUT_FLIP_HSYNC`). With the guest's vblank on the SDK's own 60.00 Hz clock, every frame tears at a
  drifting line; a capture of camera movement shows a frame's top and bottom from two moments. Call
  `ps4kit::set_force_vsync(true)` (it is an atomic: an app option can switch it live).
- **The guest's vblank from the display (built, Gears of War 2 v00.05).** With flips at the vblank, a 60.00 Hz guest
  clock beside the TV's 59.94 Hz drifts through its phase every ~33 s, and for a few seconds of each cycle 30 fps
  frames show for 1, then 3 refreshes. A thread on `ps4kit::wait_vblank()` that fires one guest vblank per display
  vblank removes the drift (the SDK change `vblank_from_display` in Gears-of-War-2-PS4's `patches/sdk-gow2.patch`;
  fall back to the clock when `wait_vblank` gives up).
- **VideoOut has one owner.** The WSI opens VideoOut itself (`sceVideoOutOpen(0xFF, 0, 0, nullptr)`, once a process)
  and registers each swapchain in a free bank of slots 0-3, 4-7 or 8-11. A second opener (another library, a splash
  screen) makes `vkCreateSwapchainKHR` fail with -3 (VK_ERROR_INITIALIZATION_FAILED): `sceVideoOutOpen` = 80290009
  (busy), or `sceVideoOutRegisterBuffers` = 80290010 / 8029000F (slots taken). A screen before the swapchain uses
  `ps4kit::video_out_open()`, `ps4kit::video_handle()` and slots 12-15, with its own flipArg range. Every step and its
  result is in the boot trace (`wsi: sceVideoOutOpen = ...`, `wsi: sceVideoOutRegisterBuffers = ...`).

## Pipelines

- **Hitches from pipeline creation (measured, Gears of War 2 v00.01: ~150 freezes of 100-800 ms in minutes of play).**
  The SDK's asynchronous path still compiled a placeholder on the command thread for every new pipeline, compiled the
  creation queue and waited at the end of each submission, and RADV's disk cache was off. Leaving a draw out until its
  pipeline exists, creation threads below the game's priority, and `MESA_SHADER_CACHE_DIR` set before the device is
  made ended them (v00.02: 0-1.3 draws a frame left out).

## Views with many draws

The SDK's Xenos command processor translates the game's command ring to Vulkan on one core, one draw at a time:
about 9 us a draw (Vigilante 8 after its shortcuts) to 11 us (Gears of War 2) on a 2.1 GHz Jaguar, so the frame rate
follows the number of draws. What took draws or per-draw work away:

- **Predicated tiling (measured, Vigilante 8 v00.10: 25-50 fps to ~60).** A 720p game with MSAA draws its scene once
  per EDRAM tile; the SDK reports whole-screen extents, so every draw runs in every tile. Set the game's sample count
  to one (a game patch), FXAA on the picture instead.
- **Unreal's depth pre-pass (measured, Gears of War 2: 533 of 1,936 draws in a fight).** Every solid mesh drawn into
  depth before the base pass. On the PS4 it costs the CPU as much as a real draw; leave it out by hooking
  `FDepthDrawingPolicyFactory::AddStaticMesh` and `DrawDynamicMesh` (same picture).
- **Repeat draws (built with a self-check, Gears of War 2 v00.07).** Three in four draws in busy views find every
  register as the draw before left it except the shader constants (the SDK's `[cp2]` line counts them). Such a draw
  can take the draw before's shader variants, pipeline, viewport, samplers and texture sets (`vulkan_repeat_draw_shortcut`
  in Gears-of-War-2-PS4's SDK patch), checked against the full work at the start of every session.
- **Occlusion queries (measured on the Switch, Gears of War).** Unreal culls what is behind walls only from real query
  answers. Gears-NX found every query answered "visible": 92 % of the draws sat behind a query. Answering them for
  real without ever waiting (BEGIN and END queue GPU counter reports; GetData gives END minus BEGIN once both are in,
  "visible" before that - Unreal spins on GetData, so a wait stalls its rendering thread) took the draws down 25-28 %,
  its render thread 23.2 -> 16.4 ms and the frame rate 23 -> 26-27.
  On this SDK, `occlusion_query_enable` either answers "visible" or ends the submission and waits for the GPU at
  each query; neither is that. **Check every Unreal port first:** Gears of War 2's `[cp2]` shows 0 occlusion query
  events a frame, because xenia-canary's "AO Upscaling Fix" (carried by the PC port) returns from Unreal's
  occlusion-test pass at its first instruction. `scripts/x360/pm4-packets.py ... 5b` finds the function that writes
  the queries' `EVENT_WRITE_ZPD` packets; `xrefs.py calls` walks up to the pass that issues them.
  **Built for Gears of War 2 v00.08 (not measured yet), what it took:**
  - *The pass's return is not the only switch.* The same AO patch forces Unreal's `GIgnoreAllOcclusionQueries`
    (Gears of War 2: 0x83123CD0, found as the word the `TOGGLEOCCLUSION` console command flips) to TRUE at both its
    renderer reads: the scene renderer's gate that calls the test pass, and the view setup that then marks every
    object "not occluded". Undo all of them, then check `[cp2]`'s occlusion query events in the log before
    measuring anything (Gears of War 2 v00.08 had 0: only the return was undone).
  - *The tests need the pre-pass.* Unreal issues them right after the depth pre-pass, before the base pass; with the
    pre-pass left out (above) they test against a cleared depth buffer and hide nothing. Culling turns it back on, so
    it only pays off where it hides more draws than the pre-pass adds.
  - *D3D's protocol (Xbox 360, decompiled from Gears of War 2):* BEGIN points `RB_SAMPLE_COUNT_ADDR` at report + 0x20
    and writes the event; END writes 0xFFFFFEED into the report's ZPass_A/ZPass_B with `MEM_WRITE`, then a
    `WAIT_REG_MEM` until both read so, then the event at the report. GetData is "not done" while both still hold
    the marker, else (END A + B) - (BEGIN A + B), counts little-endian. **An answer for an older use of the same
    report written between those markers and the END makes that `WAIT_REG_MEM` wait forever:** count a generation
    per report, moved on at every BEGIN (report = address - 0x20) and END, and write only an answer of the current
    one.
  - *No render pass broken:* begin the host query inside the open render pass; end it before every render pass end
    and begin another in the guest's next render pass (not the render target cache's transfer passes); sum them.
  - *No waits:* at the submission's end, `vkCmdCopyQueryPoolResults` (32-bit, `WAIT_BIT`, runs of indices, then a
    TRANSFER -> HOST barrier) into host-coherent memory whose slots hold 0xFFFFFFFF until the GPU writes them; any
    thread sums written slots in submission order, writes the report, sets the slots back and frees the queries,
    which the next submission resets before use. The game's result fetch (Unreal's `RHIGetOcclusionQueryResult`
    spins on GetData with D3DGETDATA_FLUSH) becomes a native function: GetData once, poll the answers, GetData again,
    still not done -> "visible". End the submission at the first draw after a run of queries, so the answers come
    back before the next frame asks.

## More than one controller

The SDK's PS4 input driver opens a DUALSHOCK 4 for each signed-in PS4 user (up to four), and its input system
numbers pads in the order they connect, so the second pad reaches guest user 1. **But the SDK's XAM has a single
profile:** users 1-3 read "no such user" everywhere (sign-in state, XUID, name, profile settings, privileges), so
the game never reads that pad, and a press of START on it can make the game ask for a sign-in that never comes.
What Gears of War 2 v00.09 added to its SDK patch: a `local_users` option (the upstream SDK's name) that signs in
profiles of their own for users 1 to N-1 (their own XUID, name and title-settings folder, so player 2 never writes
over player 1's settings); every XAM user call answering for each of them; the sign-in notification carrying the
mask of local users; and saves made under the asking user's XUID (content_root/<xuid>/... - the SDK always used the
first profile's, so a second player's save would have landed on the first one's). With one local player, every pad
plays as user 0 (the input system's SharedAssignment: any controller in hand works); with more, pad N is user N-1.

## The game's own threads (flat profiles)

A recompiled game's threads have flat profiles (the hottest function 2-8 %). What helped:

- **Native versions of small hot functions (measured).** The C runtime's memcpy/memset, Unreal's TMap find by FName,
  the bone quaternion-to-matrix, `XMemDecompress` (LZX through libmspack, which the SDK carries) - from the Switch
  ports, about 8-10 % of a fight's game thread in Gears of War 2. Also the D3D runtime's shader constant setters
  (memcpy into the device's shadow plus a big-endian OR of the dirty bits). Each gives way to the recompiled code on
  an unusual argument (a range across 0xE0000000).
- **Hot code together (built, Gears of War 2 v00.05).** `scripts/make-order.py` makes an ld.lld
  `--symbol-ordering-file` from a burst profile.
- **PGO and LTO (measured on the Switch, Gears of War).** An instrumented build trained on the console for ~12 minutes
  took its renderer thread from 16 to 9.4-10.9 ms a frame and the fight's start from 28.8-29.2 to 29.4-29.7 fps. The
  profile must be trained again after changes to the hot code. Not done on the PS4 yet: it needs the profile runtime
  for the console (writing .profraw to /data).
- **Level streaming (measured on the Switch).** Unreal's cross-level navigation fix-up (the pawn list, every actor's
  references, every navigation point's GUID) runs as a streamed level comes in or goes, and led the game thread's
  work in Gears of War's slow frames; a native version with the same calls and stores in the same order saved 10-15 %
  of it.
- **Audio off the game's cores (measured on the Switch).** XAudio's mixing thread took ~40 % of a core; putting it on
  a core the game threads don't use cut the cutscenes' p99 frame time from 48 to 36 ms.
- **Logging (measured on the Switch).** A 10 s report built on a game thread cost it 45 ms each time: build reports
  on a thread that has room (the command processor's lines are made on its own thread).

## Decompiling the game's data

- **A global object's fields can start after a vtable pointer (measured, Gears of War 2 v00.03-v00.05).** Unreal's
  `GSystemSettings` keeps a vtable pointer at +0, and its loader's key table gives offsets from the data, 4 bytes in.
  Three versions wrote every option 4 bytes low ("motion blur off" switched off the lightmaps: black surfaces).
  Before writing a decompiled field, check who reads the absolute address: `scripts/x360/field-readers.py` (here only
  the motion blur effect read data + 0x28; +0 was only ever stored, by the two constructors).

## Tools

The Xbox 360 tools read the code generator's image dump (`REX_DUMP_IMAGE`) and the generated register file:

| Tool | What it does |
|---|---|
| `scripts/x360/xrefs.py` | who builds an address, who calls a function, what a function builds |
| `scripts/x360/field-readers.py` | who loads or stores a global's field |
| `scripts/x360/pm4-packets.py` | which functions write a PM4 packet (queries, draws, constants) |
| `scripts/x360/disasm.py` | PowerPC disassembly (capstone), or just the calls with their argument set-up |
| `scripts/self-time.py` | every sample of a thread in a burst profile, by function (the named file lists only the biggest stacks) |
| `scripts/make-order.py` | a hot-function link order from burst profiles |

## Packages

GoldHEN's FTP gives the right size in its listing for packages over 4 GiB (the SIZE command wraps at 2^32), so
`scripts/upload.sh` checks a 6.9 GB package correctly. It sends a package again when it went missing; for a package
holding the game, sending once and checking (Gears-of-War-2-PS4's `scripts/upload-full.sh`) is quicker to recover.
