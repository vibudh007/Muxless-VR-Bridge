# Muxless VR Bridge

Run SteamVR on a laptop’s discrete GPU when the headset’s display connector is wired to the integrated GPU.

SteamVR composes the headset image on the discrete GPU. The bridge uses a Vulkan GPU copy to place the full uncompressed frame in a DMA-BUF and queues it to the display-owning GPU through the runtime’s DRM lease. A Linux sync-file fence orders scanout after the copy. The bridge uses the headset’s advertised display mode and real KMS timing.

The headset path requires a render device with Vulkan DMA-BUF and sync-file support and a display plane that can import a compatible linear framebuffer. The desktop must lease the headset connector to the runtime: Wayland compositors through the DRM lease protocol, X servers through RandR leasing. Both sessions use the same lease, copy and presenter, so they behave and perform identically. The independent SteamVR patches are enabled by default and can be switched off individually.

The display copy runs as a high-priority GPU queue when the driver allows it. The virtual display signals its vblank events early by the measured copy time, so the copy fits before the headset's real vblank. The bridge's event thread asks for real-time scheduling, or a raised nice level when that is refused. None of these changes need configuration. Each falls back to default behaviour when the system refuses it. When it raises the queue priority, the bridge also requests one idle default-priority queue in a queue family SteamVR does not use. RADV (Mesa 26.3.1) creates a GPU context only for the priorities an application requests, and its cross-GPU present path then submits through a missing default-priority context, so SteamVR fails with error 303. The idle queue avoids this. If no such family exists, the bridge leaves all priorities unchanged. When the launcher wraps SteamVR's own launch, it sets `WINEDEBUG=-all` unless you set it, so Wine-hosted headset drivers such as Oasis stop flooding the SteamVR log.

Notice: This software was developed with the help of LLMs.

## Install

Download `Muxless-VR-Bridge-0.3-x86_64.AppImage` from Releases, close SteamVR and fully quit Steam, then run the following commands.

```sh
chmod +x Muxless-VR-Bridge-0.3-x86_64.AppImage
./Muxless-VR-Bridge-0.3-x86_64.AppImage --install
```

Installation checks dependencies, installs the bridge for your user, and configures SteamVR’s launch option in existing Steam profiles. If SteamVR has yet to appear in a Steam profile, the installer prints the launch option to put in **SteamVR → Properties → Launch Options**. If the GPU advertises a VR power profile, the installer asks once for administrator approval to install the [profile helper](userspace/modules/profile/README.md) in `/usr/local/libexec/muxless-vr-bridge/`. An installation with a different `WMR_BRIDGE_PREFIX` or `XDG_DATA_HOME` is refused until the earlier one is uninstalled with its own settings.

Start Steam on the discrete GPU:

```sh
~/.local/bin/wmr-gpu-bridge --steam
```

Fully quit an existing Steam session before using this command. Start SteamVR from your library and launch games normally. The adapter matches the compositor’s Vulkan device against the discrete GPU selected by the launcher.

The installed launcher can also wrap a command directly:

```sh
~/.local/bin/wmr-gpu-bridge --command COMMAND [ARGUMENTS...]
```

The `wmr-gpu-bridge` filename and installation receipt paths remain stable for compatibility with earlier installers and uninstallers.

## SteamVR patches

The AppImage bundles nine repairs. A separate patch layer carries four for the SteamVR compositor, one for Steam's web helper, one for Room Setup and one for games. An inert SteamVR driver loaded by `vrserver` carries the other two. All of them run in memory; none edits a SteamVR file. New repairs start enabled. Updates preserve existing selections.

### 1 — Descriptor cache ownership

**Problem:** Dashboard content and other compositor activity can exhaust a Vulkan descriptor pool. Descriptors tell shaders which images and buffers to use. When the compositor's fixed pool runs out, a failed allocation can crash SteamVR.

**Repair:** The patch tracks which backing pool owns each descriptor set, adds backing pools when the affected allocation needs capacity, and routes frees, resets and destruction to the correct owners. It also reclaims empty backing pools. This manages the allocation lifecycle rather than permanently inflating every pool or discarding live allocations.

### 2 — Shader/layout compatibility

**Problem:** Some SteamVR shaders use a pipeline layout with an incompatible uniform-buffer access. On the tested graphics stack, it can crash the compositor soon after the first frame or when displaying overlays.

**Repair:** The patch recognizes the affected shader by its structure and the incompatible layout, then adapts the shader during pipeline construction. It does not rewrite unrelated shaders or run a shader-repair pass on every frame.

### 3 — Upload staging retirement

**Problem:** The affected compositor upload allocator can retain already-used staging reservations until its fixed upload space is exhausted. Uploading new dashboard or application textures can then lead to an assertion or compositor crash.

**Repair:** The patch tracks the identified staging allocation, the commands using it and their GPU-completion fences. It permits reuse only after the tracked work has completed and the allocator identity and reservation boundaries still match. It polls completion rather than idling the entire GPU, and disables its intervention if its safety checks fail.

### 4 — Shared resource release

Guards the recognized compositor cleanup routine against dispatch through a stale shared-resource pointer. The repair addresses the compositor crash observed when entering Swordsman VR.

### 5 — Camera status reply

**Problem:** Recentering, Room View and Room Setup ask `vrserver` whether the headset camera is streaming. On a headset with no active camera, the stock handler can abort `vrserver`.

**Repair:** An inert driver patches that handler when its instructions match exactly, so the query returns "not streaming". It adds no devices and edits no SteamVR file. See [patch applicability](patches/steamvr/README.md#010--camera-status-reply).

### 6 — VR overlay texture release

**Problem:** After a game exits in VR, Steam's web helper frees each VR overlay texture but keeps a pointer to it. It then frees or uploads through that pointer again and crashes with `double free or corruption`. Steam restarts its window, and the old SteamVR dashboard shows meanwhile.

**Repair:** Steam's web helper loads the patch layer through SteamVR's client library. When the four affected instructions match exactly, the patch clears the pointer as each texture is freed. Steam then creates a new texture when it needs one. It needs Steam started with `wmr-gpu-bridge --steam`. See [patch applicability](patches/steamvr/README.md#011--vr-overlay-texture-release).

### 7 — Room Setup exit

**Problem:** After Room Setup saves calibration, it kills its own process instead of quitting, so Unity and SteamVR's client never shut down normally.

**Repair:** The patch layer loads in Room Setup, which uses Vulkan. Once Room Setup's scripts are loaded, the patch finds the exit method by name and signature. Before the method first runs, the patch makes it call Unity's normal quit, so Unity and SteamVR shut down cleanly. It applies only to Room Setup and only when the method is exactly the stock code. See [patch applicability](patches/steamvr/README.md#003a--room-setup-exit).

### 8 — PipeWire audio metadata

**Problem:** Clearing the default audio output in PipeWire sends `vrserver` an empty value, and `vrserver` aborts.

**Repair:** The inert driver from patch 5 adds a check for the empty value when the handler's instructions and unwind data match exactly. See [patch applicability](patches/steamvr/README.md#012--pipewire-audio-metadata).

### 9 — Input high-water mark

**Problem:** After the headset wakes from standby, a game that kept running while it slept can stutter constantly until it is restarted. Input that piled up during standby overflows SteamVR's per-frame input buffer once, and SteamVR then keeps that size for good, allocating and clearing it on the game's main thread every frame (32 MB per frame was measured in Blade & Sorcery).

**Repair:** SteamVR's client library runs inside each game and loads the patch layer through the game's Vulkan use. When the overflow handling matches exactly, the patch stops it from raising the buffer size, so a burst costs one frame. It needs Steam started with `wmr-gpu-bridge --steam`. See [patch applicability](patches/steamvr/README.md#013--input-high-water-mark).

### Supported builds and safeguards

The Vulkan repairs activate in the SteamVR compositor according to your selections; the input repair activates in any process where SteamVR's client library is loaded. Descriptor repair follows Vulkan pool operations. Shader and staging repairs check the shader structure, allocator or uploader they are about to use. The standalone executable repairs locate their target from the file's own instructions and metadata before writing. No repair is pinned to a SteamVR version; each one stays inactive when its target no longer matches exactly. Oasis discovery checks for the installed driver and requires no version.

See [patch applicability](patches/steamvr/README.md) for details.

### How to use the patches

Fresh installations start with every repair selected. Your selections are preserved across upgrades; a selected repair intervenes when it recognizes the affected operation. Disabling a required repair can reintroduce crashes.

Show each patch's purpose, ID and current selection:

```sh
./Muxless-VR-Bridge-0.3-x86_64.AppImage --toggle-patches help
```

Toggle one patch using its number. For example, toggle descriptor cache ownership:

```sh
./Muxless-VR-Bridge-0.3-x86_64.AppImage --toggle-patches 1
```

Use `2` for shader/layout compatibility, `3` for upload staging retirement, `4` for shared resource release, `5` for camera status reply, `6` for VR overlay texture release, `7` for Room Setup exit, `8` for PipeWire audio metadata, or `9` for input high-water mark. To toggle the entire set:

```sh
./Muxless-VR-Bridge-0.3-x86_64.AppImage --toggle-patches all
```

`all` disables every patch if all are selected; otherwise it enables every patch. **Restart SteamVR after changing a selection** (restart Steam as well for `6`). These switches do not restart it automatically. No argument displays the same help as `help`; the installed `~/.local/bin/wmr-gpu-bridge` launcher accepts these options too. Older `SVR-001`-style IDs and the single-dash `-toggle-patches` spelling remain supported.

Earlier releases applied Room Setup exit and PipeWire audio metadata as file edits. To undo such an edit, close SteamVR and run `--room-setup-fix restore` or `--pipewire-audio-fix restore`; `status` reports the file's state. See [files edited by earlier releases](patches/steamvr/README.md#files-edited-by-earlier-releases).

## Runtimes

The display bridge itself does not depend on a VR runtime. It activates in any Vulkan compositor that asks for direct display access. The launcher hands each launch to the runtime module that recognises it:

- **SteamVR (supported).** Its launch option (`wmr-gpu-bridge %command%`) and `wmr-gpu-bridge --steam` are recognised. Only these launches enable the SteamVR patches.
- **Monado.** Start Monado through the bridge: `wmr-gpu-bridge monado-service`, or `wmr-gpu-bridge envision` to manage it with Envision. The service carries the bridge; games carry nothing. While the service (or Envision) runs, the bridge registers Monado the standard way: `~/.config/openxr/1/active_runtime.<arch>.json` for each architecture with a Monado client (OpenXR prefers these over `active_runtime.json`, so SteamVR's and Envision's own entry stays as it is), and the OpenVR-on-OpenXR layer first in `openvrpaths.vrpath`. Every change is recorded in `~/.local/state/wmr-gpu-bridge/published.json` before it is made and undone when the service exits; a file changed again since (by SteamVR, Envision or you) is left as it is, and a later launch undoes what a launcher that died left in place. Games then need no launch option. Games in Steam's runtime container need Steam to import the host's OpenXR runtime: `wmr-gpu-bridge --steam` sets `PRESSURE_VESSEL_IMPORT_OPENXR_1_RUNTIMES=1` for that Steam (inert when no runtime is active), and Envision sets it while its service runs. OpenXR games work directly. OpenVR games use an OpenVR-on-OpenXR layer: xrizer (preferred) or OpenComposite, found in `~/.local/share/xrizer`, then where Envision looks for it (`/opt/xrizer`, `/usr/lib{64,}/xrizer`), then the same places for OpenComposite. Envision picks the OpenVR layer for its own session, so with Envision, install xrizer in one of its locations. Distributions without an xrizer package (Fedora's OpenComposite is too old for current games, which then fail with OpenVR error 105) need xrizer installed by hand: unpack a release so that `bin/linux64/vrclient.so` and, for 32-bit games, `bin/vrclient.so` exist under `~/.local/share/xrizer` (no administrator rights), or under `/opt/xrizer` when Envision runs without profiles. Monado itself is used as installed. On a Samsung Odyssey or Odyssey+, the bridge points Monado's tracker at the Odyssey+ profile Basalt ships (`share/basalt/msdmo_*.json`, through `SLAM_CONFIG` for the service only) unless you set `SLAM_CONFIG` yourself: the configuration Monado builds from the headset's factory data lets the IMU bias drift a hundred times too freely, and position runs away within seconds.

  A game can still be wrapped as `"/path/to/wmr-gpu-bridge" %command%`: with no SteamVR session running, the launcher then uses a running bridged Monado or starts `monado-service` through the bridge for that game alone, and stops it when the game exits.

  Each game process loads Monado's client library for its own architecture, so 32-bit games (for example Source-engine VR mods) need 32-bit builds of the client and the layer (`bin/vrclient.so` beside `bin/linux64/vrclient.so`). The launcher takes the service's own client, then any Monado runtime installed in `openxr/1/*.json` under the XDG data directories (such as `~/.local/share/openxr/1/`), then the active registrations in `openxr/1/active_runtime*.json` under the XDG config directories. Your active OpenXR runtime is left unchanged. A launch then sees every architecture found through one manifest in `$XDG_RUNTIME_DIR/muxless-vr-bridge/openxr`. `--doctor` and each run's log list the architectures covered, for example `OpenXR clients: x86_64 i686; OpenVR layer: ~/.local/share/xrizer`; the layer is marked `(64-bit only)` when its 32-bit build is missing.

Any other wrapped command runs on the discrete GPU with the bridge available and no runtime-specific changes. Installation needs at least one supported runtime.

## Check an installation

- `--doctor`: discover installed VR runtimes and report each GPU (including its effective PCIe link, the slowest hop to its root port), host-library, Vulkan and Wayland capabilities. Oasis is reported if installed, but its absence does not block installation. Use it when installation or GPU/display discovery fails. Advertised support is not a headset presentation test.
- `--verify` checks the receipt, layer activation settings, loader order and library loading. Use it after installation or an upgrade.
- `--verify --runtime` also looks for the installed bridge and its activation environment in the running compositor. Linux permissions can make this check unverifiable. The compositor log records the DRM lease, tested mode and buffer layout, and `first headset page flip` when scanout begins.
- `--logs --follow`: follow the newest managed command’s error log. Launches made through the installed wrapper create session directories under `${XDG_STATE_HOME:-$HOME/.local/state}/wmr-gpu-bridge/runs/`; the last three finished runs are kept, and a run still in use (such as the Steam session) always stays. The bridge logs startup, errors and a 10-second headset summary, without per-frame tracing; each process's bridge lines are also kept with timestamps in `core-<pid>.log` in the same directory.

Pass these options to the AppImage or the installed `~/.local/bin/wmr-gpu-bridge` launcher. SteamVR’s own detailed logs remain in Steam’s `logs` directory.

If FUSE is unavailable, prefix AppImage commands with `APPIMAGE_EXTRACT_AND_RUN=1`.

## SteamVR troubleshooting

With Steam and SteamVR closed, run `./Muxless-VR-Bridge-0.3.2-alpha-x86_64.AppImage --steamvr-tuning` to apply both overrides below. This is optional and can also be run through the installed launcher.

Both settings below go inside the existing `"steamvr"` object in `~/.local/share/Steam/config/steamvr.vrsettings` for the default native Steam install. Close SteamVR before editing the file, then launch SteamVR through the bridge as usual. Remove an override to restore its default behavior.

### Regular missed refreshes with Linux async rendering

Set `"forceDisableLinuxVulkanAsync": true`. The compositor can enable async rendering automatically, so use the force-disable override. Confirm it took effect in the current run:

```sh
grep 'Async:' ~/.local/share/Steam/logs/vrcompositor.txt | tail -1
```

Look for `User has force-disabled async render path`. This disables Linux async reprojection, which can affect how missed application frames look under load.

On Fedora 44 with SteamVR 2.19.6, bridge 0.3.1-alpha, an RX 6800M, and a Samsung WMR headset at 90 Hz, the dashboard trace showed alternating 11.1 ms and 22.2 ms headset flip intervals with async enabled. The late frames reached the bridge about 3.1 ms before vblank, while copy submission to fence completion took about 4.0 ms. After the override, the live compositor sample recorded zero drops across 530 frames with intervals around 11.1 ms. This result is for the dashboard on that setup.

### Adjust floor height from the headset

Set `"inHMDRoomSetupDebug": true` to expose SteamVR's hidden in-headset controls. In the VR dashboard, open **Playspace → Adjust Floor Height** and align the virtual floor with the physical floor. Use the floor as the reference because standing height measured without the headset differs from the headset's tracking height.

This control was confirmed working with SteamVR 2.19.6 and Oasis on the Samsung WMR headset above. It adjusts floor height in the existing play area. Persistence across an Oasis tracking loss or restart has yet to be verified.

## Uninstall

Close SteamVR and fully quit Steam, then run:

```sh
./Muxless-VR-Bridge-0.3-x86_64.AppImage --uninstall
```

The schema-1 removal protocol supports uninstalling across package versions. It removes owned files and the bridge’s SteamVR launch wrapper, restores a launch option that still holds exactly what the installer wrote to its earlier value, preserves modified files, logs and calibration, and does not require Oasis or a working GPU. If the installer placed the VR profile helper, uninstall asks for administrator approval once more to remove it; if declined, it prints the command that removes it. A Steam profile or `openvrpaths.vrpath` that cannot be parsed is left untouched and named, unless it still starts the bridge, in which case nothing is changed. New versions retain the same receipt location and allowed file layout so older uninstallers can remove them. See [the removal protocol](packaging/appimage/REMOVAL-PROTOCOL.md).

## Build from source

For a native build, install a C++17 compiler, pkg-config, libdrm development files, Vulkan 1.4 headers and loader development files, and Wayland client development files for the diagnostic probe.

```sh
./build.sh
```

Executables and both libraries are written to `build/`. Native builds use the host’s C++ runtime and libc.

The laptop-window benchmark is a developer build selected with `./build.sh --desktop-fixture`. It also requires `wayland-scanner`, Wayland protocols, and X11/XRandR headers.

To build the distributable AppImage, install Python 3 and rootless Podman. Uncached builds fetch the pinned container, build tools and Vulkan headers.

```sh
./packaging/appimage/build.sh
```

The build verifies its pinned inputs, installs exact package versions in the container, and compiles against glibc 2.28 with static C++ runtimes. The image filesystem uses `SOURCE_DATE_EPOCH` (default: the last commit time) for its timestamps. appimagetool is cached, hash-checked, in `${XDG_CACHE_HOME:-~/.cache}/muxless-vr-bridge/`. The AppImage and its SHA-256 sidecar are written to `dist/` using `VERSION` in the existing filename format. The bridge uses the host Vulkan stack and libdrm. The diagnostic probe also uses the Wayland client library. The packaged target is native Steam on x86-64 glibc Linux.

Run `./packaging/appimage/build.sh --payload-only` to build the same portable libraries and executables in `build-portable/` without assembling the AppImage.

## Source layout

- `core/`: the runtime-agnostic transport layer: dispatch, display lease, buffer lifecycle and swapchain. `core/diag/` holds the optional diagnostics; `core/fixture/` the desktop test build.
- `userspace/`: launcher (`launcher.cpp`), installer (`installer/`), the runtime table (`runtime.hpp`) and runtime modules (`runtimes/`), shared modules (`modules/`: GPU selection, power profile, logging, system information, processes) and vendored dependencies (`third_party/`).
- `patches/steamvr/`: the SteamVR patch layer, the vrserver repair driver and the patch registry (`registry.hpp`).
- `packaging/appimage/`: removal protocol and portable build/assembly.

GPL-3.0-or-later. Vendored dependencies retain their notices.
