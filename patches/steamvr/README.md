# SteamVR runtime patchset

This library is packaged with Muxless VR Bridge and runs independently of the display transport. Repairs run where their target lives: the SteamVR compositor, vrserver, Room Setup, Steam's web helper and OpenVR games. No repair is tied to a SteamVR version. Each one identifies its target from what it observes: Vulkan objects, a unique instruction match, or a file's own metadata. It stays inactive, and says so in the log or in `status`, when nothing matches exactly. Repairs that edit a running process's code keep each page's existing protection and add write access only for the write; where the system refuses that, they write through `/proc/self/mem`. A refused write leaves that repair inactive.

## 001 — Descriptor cache ownership

`descriptor_arena.hpp` tracks application descriptor pools, allocates backing pools when required, routes sets to their owners, and handles free/reset/destruction. It applies to every compositor pool created with only `FREE_DESCRIPTOR_SET` and no extension chain; other pools pass through. This repairs exhaustion without a fixed arbitrary increase of every pool. The native pool’s public handle remains unchanged.

## 002 — Shader/layout compatibility

`shader_adapter.hpp` and `shader_compat.hpp` recognize the affected shader/layout combination and repair construction of that pipeline. There are no per-frame shader-repair hooks. The shader is recognized by structure, not by hash: a vertex shader that writes the `Layer` output from a 32-bit integer loaded through one access chain into a set 0, binding 0 uniform block that nothing else uses. Its variant writes layer 0 instead and no longer declares that uniform. The variant is used only for pipelines whose layout lacks a vertex uniform buffer at that binding. Of SteamVR 2.19.6's 350 shaders, only `unlit_vs` matches.

## 006 — Upload staging retirement

`transfer_ring.hpp` tracks the identified upload reservation and the submissions using it, retaining synchronization until GPU completion before retiring a reservation. It prevents cumulative staging exhaustion. A ring is any transfer-source-only buffer whose whole-buffer mapping is written into a `{mapped, buffer, memory, used}` tuple. Its capacity is the buffer's own size. The native overflow hook additionally requires a unique uploader instruction signature and a validated staging ring. It reads the tuple's offset and the ring bound from the matched instructions, and checks the other offsets against the tuple layout. If the signature is absent, the repair still observes and retires confirmed staging work.

## 009 — Shared resource release

The compositor can fault during native cleanup when a released shared resource still has an owning entry. This repair checks for a unique match of the release and caller instructions, verifies that the caller's call lands on the release (its displacement may differ between builds), and guards the virtual dispatch. The guard reads a resource's type only through one of the compositor's own type getters, so a destroyed object is skipped rather than dispatched. SteamVR still performs the rest of the entry cleanup.

## 010 — Camera status reply

When Room View, recentering or Room Setup asks whether the headset camera is streaming, `vrserver` passes two uninitialized stack slots to the driver and copies them into its reply even when the driver reports no stream and leaves them unwritten. A stale `paused` byte that is not 0 or 1 overflows the reply's protobuf Boolean, and `vrserver` aborts with `CHECK failed: !coded_out.HadError()`. `camera_status.hpp` rewrites that one handler in memory: it clears the slots before the driver call and publishes only a canonical Boolean. The driver result, elapsed time and reply layout are unchanged.

`vrserver` never loads Vulkan layers, so this repair is delivered by `vrserver_driver.cpp`, an inert SteamVR driver that the installer registers in `openvrpaths.vrpath`. It adds no devices and acts only when SteamVR was started through the bridge launcher. It requires a unique exact match of the stock handler and bypasses itself when SteamVR changes or fixes it. No SteamVR file is edited.

## 011 — VR overlay texture release

Steam's web helper (`clienthandler_vr.cpp`) frees a view's VR overlay texture record in two teardown loops, before re-creating it, and in `ReleaseVROverlayTexture`. None of these clear the view's pointer to the record. After a game exits in VR, the next release frees the record again (glibc `double free or corruption`), or the next upload reads it (SIGSEGV). Steam then restarts the web helper. All eight saved cores from runs 2–4 match this, including two from processes without the bridge's environment.

SteamVR's client library creates a Vulkan instance inside the web helper, so the implicit patch layer loads there when Steam was started with `wmr-gpu-bridge --steam`. On that instance, `overlay_texture_release.hpp` requires a unique match of the free's prologue and exactly four `mov rsi,[reg+0x580]` loads that branch into it. It replaces each load with a call to a nearby stub that loads the pointer and clears it in one exchange. The native code already skips a null record and creates a new texture for one. If any count or call target differs, the repair stays inactive and logs `STEAMWEBHELPER_OVERLAY_TEXTURE operation not recognized`.

## Controls

`--toggle-patches [help | all | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9]` on the AppImage or installed launcher changes installation-owned settings. Both `-toggle-patches` and `SVR-001`-style IDs are accepted. IDs `1` to `9` select SVR-001, SVR-002, SVR-006, SVR-009, SVR-010, SVR-011, SVR-003A, SVR-012 and SVR-013 respectively; the older IDs remain accepted. Restart SteamVR to apply them, and Steam as well for SVR-011. Diagnostics are not enabled by these switches.

Settings live under `PREFIX/lib/wmr-gpu-bridge/patches/`, within the frozen removal protocol’s ownership scope. The launcher passes that directory through `MUXLESS_STEAMVR_PATCH_CONFIG`. Settings are checksummed in the install receipt and changed with a write-ahead ownership record; upgrades preserve them, and a newly added repair starts selected. The original development XDG location is a fallback only when that environment variable is absent.

## 003A — Room Setup exit

After Room Setup saves calibration, the Unity assembly's `Valve.VR.InteractionSystem.Util.Quit` calls `Process.GetCurrentProcess().Kill()`. The repair makes it call `UnityEngine.Application.Quit` so Unity and OpenVR can shut down normally. The regular SteamVR entry and the Fedora launcher use the same assembly.

Room Setup is a Unity application that uses Vulkan, so the patch layer loads in it. Unity creates its instance before Mono loads the scripts. SteamVR's client library creates another instance after them, at `VR_Init`. At each instance in `steamvr_room_setup`, `room_setup_exit.hpp` asks Mono, through the loaded Mono library's exported API, whether `Assembly-CSharp` is loaded. Once it is, the patch reads the assembly's .NET metadata. It finds the `Util.Quit` method and the `GetCurrentProcess`, `Kill` and `Application.Quit` member references by name and signature, each of which must be unique. It replaces the method body in Mono's loaded image, before Mono first compiles it, and only when that body is exactly the stock call sequence. The file is not edited. Any other process, including games that ship the same SteamVR Interaction System code, is left alone.

## 012 — PipeWire audio metadata

On affected Linux SteamVR executables, clearing the configured default audio output sends a null metadata value to `vrserver`, which aborts in `strstr`. The repair routes the callback's entry through a guard in the padding after it. A null value returns early; populated values continue through the original path.

The inert `vrserver` driver applies it in memory when SteamVR starts, next to SVR-010. The callback must be a unique instruction match; only its call displacement may differ between builds. Its unwind entry is found through `.eh_frame_hdr` and must have exactly the stock range. That range is widened first so that the guard is covered before it can run. The file is not edited.

## 013 — Input high-water mark

SteamVR's client library (`vrclient.so`), loaded in every OpenVR game, sizes each frame's per-device input vector by a high-water mark that starts at twice the game's action count. When a frame's vector had to grow, its slack is added to the mark (`[Input] Previous frame overflowed per-device vector … Bumping up the high water mark.`), and nothing lowers it again. Every later frame allocates and value-initialises a vector of that many 32-byte entries. Input that accumulates while the headset is in standby overflows the first frame after it wakes. In Blade & Sorcery one wake raised the mark from 68 to 1,014,304, so each frame then cleared 32 MB on the game's main thread, which cost about 20 dropped frames per second until the game was restarted.

`vrclient.so` creates command pools for its renderer through the Vulkan loader right after it loads, before a game's input runs, on a device that passes through the patch layer. At the first such call in any process where the library is loaded, `input_high_water_mark.hpp` requires a unique match of the bump: the instructions that add the slack to `[r12+0x2b0]` and store it, preceded by the load of that log message's text. It changes the store's opcode byte (`89` → `8b`), so the instruction reloads the unchanged mark instead. A burst frame still grows its own vector once. A site that already reads `8b` counts as repaired. Any other count, instruction or message, including a fixed SteamVR, leaves the library unchanged and logs `STEAMVR_PATCHES input_high_water_mark=not-found`. OpenGL-only games do not load the layer.

## Files edited by earlier releases

Earlier releases offered both repairs as one-time file edits (`--room-setup-fix apply`, `--pipewire-audio-fix apply`). The patches recognize an edited file as already repaired. `--room-setup-fix status` and `--pipewire-audio-fix status` report `stock`, `edited by an earlier release` or `unrecognized`. With SteamVR closed, `restore` puts the stock bytes back. Steam's file verification also restores them.

No game files are modified.
