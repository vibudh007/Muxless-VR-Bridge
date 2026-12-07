# SteamVR runtime patchset

This library is packaged with Muxless VR Bridge and runs independently of the display transport. Selected repairs are available in the SteamVR compositor and in Steam's web helper across versions. Each repair checks the Vulkan objects or executable regions it uses.

## 001 — Descriptor cache ownership

`descriptor_arena.hpp` tracks application descriptor pools, allocates backing pools when required, routes sets to their owners, and handles free/reset/destruction. This repairs exhaustion without a fixed arbitrary increase of every pool. The native pool’s public handle remains unchanged.

## 002 — Shader/layout compatibility

`shader_adapter.hpp` and `shader_compat.hpp` recognize the affected shader/layout combination and repair construction of that pipeline. There are no per-frame shader-repair hooks. The shader and pipeline layout must both match the affected configuration.

## 006 — Upload staging retirement

`transfer_ring.hpp` tracks the identified upload reservation and the submissions using it, retaining synchronization until GPU completion before retiring a reservation. It prevents cumulative staging exhaustion. The native overflow hook additionally requires a unique uploader instruction signature and a validated staging ring. If the signature is absent, the repair still observes and retires confirmed staging work.

## 009 — Shared resource release

The compositor can fault during native cleanup when a released shared resource still has an owning entry. This repair checks for a unique match of the release and caller instructions, verifies their call relationship, and guards the virtual dispatch. SteamVR still performs the rest of the entry cleanup.

## 010 — Camera status reply

When Room View, recentering or Room Setup asks whether the headset camera is streaming, `vrserver` passes two uninitialized stack slots to the driver and copies them into its reply even when the driver reports no stream and leaves them unwritten. A stale `paused` byte that is not 0 or 1 overflows the reply's protobuf Boolean, and `vrserver` aborts with `CHECK failed: !coded_out.HadError()`. `camera_status.hpp` rewrites that one handler in memory: it clears the slots before the driver call and publishes only a canonical Boolean. The driver result, elapsed time and reply layout are unchanged.

`vrserver` never loads Vulkan layers, so this repair is delivered by `vrserver_driver.cpp`, an inert SteamVR driver that the installer registers in `openvrpaths.vrpath`. It adds no devices and acts only when SteamVR was started through the bridge launcher. It requires a unique exact match of the stock handler and bypasses itself when SteamVR changes or fixes it. No SteamVR file is edited.

## 011 — VR overlay texture release

Steam's web helper (`clienthandler_vr.cpp`) frees a view's VR overlay texture record in two teardown loops, before re-creating it, and in `ReleaseVROverlayTexture`. None of these clear the view's pointer to the record. After a game exits in VR, the next release frees the record again (glibc `double free or corruption`), or the next upload reads it (SIGSEGV). Steam then restarts the web helper. All eight saved cores from runs 2–4 match this, including two from processes without the bridge's environment.

SteamVR's client library creates a Vulkan instance inside the web helper, so the implicit patch layer loads there when Steam was started with `wmr-gpu-bridge --steam`. On that instance, `overlay_texture_release.hpp` requires a unique match of the free's prologue and exactly four `mov rsi,[reg+0x580]` loads that branch into it. It replaces each load with a call to a nearby stub that loads the pointer and clears it in one exchange. The native code already skips a null record and creates a new texture for one. If any count or call target differs, the repair stays inactive and logs `STEAMWEBHELPER_OVERLAY_TEXTURE operation not recognized`.

## Controls

`--toggle-patches [help | all | 1 | 2 | 3 | 4 | 5 | 6]` on the AppImage or installed launcher changes installation-owned settings. Both `-toggle-patches` and `SVR-001`-style IDs are accepted. IDs `1` to `6` select SVR-001, SVR-002, SVR-006, SVR-009, SVR-010 and SVR-011 respectively; the older IDs remain accepted. Restart SteamVR to apply them, and Steam as well for SVR-011. Diagnostics are not enabled by these switches.

Settings live under `PREFIX/lib/wmr-gpu-bridge/patches/`, within the frozen removal protocol’s ownership scope. The launcher passes that directory through `MUXLESS_STEAMVR_PATCH_CONFIG`. Settings are checksummed in the install receipt and changed with a write-ahead ownership record; upgrades preserve them, and a newly added repair starts selected. The original development XDG location is a fallback only when that environment variable is absent.

## 003A — Room Setup exit

After Room Setup saves calibration, the verified Unity assembly's `Util.Quit` kills its own process. The opt-in repair makes it call `UnityEngine.Application.Quit` so Unity and OpenVR can perform their normal shutdown. The regular SteamVR entry and the Fedora launcher use the same Unity assembly. The one-time repair applies to that verified assembly outside the Vulkan layer.

With Room Setup and SteamVR closed, run either the AppImage or the installed `wmr-gpu-bridge` with `--room-setup-fix apply`. The manager finds the SteamVR installation and validates the quit method and the IL token and string tables before writing. Use `--room-setup-fix status` to check it and `--room-setup-fix restore` to restore the exact stock bytes. Steam can restore the original assembly during updates or file verification.

`--toggle-patches` controls the six runtime repairs. To remove the Room Setup repair when uninstalling the bridge, run `--room-setup-fix restore` first.

## PipeWire audio metadata

On affected Linux SteamVR executables, clearing the configured default audio output sends a null metadata value to `vrserver`. The callback now returns before parsing a null value and continues normal handling of populated values.

With SteamVR closed, use `--pipewire-audio-fix apply` through the AppImage or the updated installed launcher. The repair validates the callback and unwind bytes. Use `--pipewire-audio-fix status` to inspect the active file and `--pipewire-audio-fix restore` to restore the stock executable. Steam can restore the stock executable during updates or file verification.

No game files are modified.
