// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Every SteamVR patch, once. The launcher, the manager, the patch layer, the
// vrserver driver and packaging (via --list-patches) all read this table.
// Order is the --toggle-patches numbering.
namespace steamvrPatches {
struct Patch {
    const char *id, *name, *file, *process, *purpose;
    bool layer; // Carried by the Vulkan patch layer; otherwise by the vrserver driver.
};
inline constexpr Patch descriptorArena{"001", "Descriptor cache ownership", "descriptor-arena.enabled", "vrcompositor",
    "Prevents descriptor-pool exhaustion; owns, frees and reclaims backing allocations.", true};
inline constexpr Patch shaderCompat{"002", "Shader/layout compatibility", "shader-compat.enabled", "vrcompositor",
    "Repairs the recognized incompatible SteamVR shader and layout when present.", true};
inline constexpr Patch transferRing{"006", "Upload staging retirement", "transfer-ring.enabled", "vrcompositor",
    "Retires completed uploads safely, preventing staging-buffer exhaustion and related compositor crashes.", true};
inline constexpr Patch sharedResourceRelease{"009", "Shared resource release", "shared-resource-release.enabled", "vrcompositor",
    "Guards recognized SteamVR shared-resource cleanup against stale virtual dispatch.", true};
inline constexpr Patch cameraStatus{"010", "Camera status reply", "camera-status.enabled", "vrserver",
    "Prevents the vrserver crash when recentering, Room View or Room Setup query an inactive headset camera.", false};
inline constexpr Patch overlayTextureRelease{"011", "VR overlay texture release", "overlay-texture-release.enabled", "steamwebhelper",
    "Prevents the Steam web helper crash (Steam restarting its window) after a game exits in VR.", true};
inline constexpr Patch roomSetupExit{"003A", "Room Setup exit", "room-setup-exit.enabled", "steamvr_room_setup",
    "Lets Room Setup shut down normally after saving calibration instead of killing its own process.", true};
inline constexpr Patch pipewireAudio{"012", "PipeWire audio metadata", "pipewire-audio.enabled", "vrserver",
    "Prevents the vrserver crash when the default audio output is cleared.", false};
inline constexpr Patch inputHighWaterMark{"013", "Input high-water mark", "input-high-water-mark.enabled", "SteamVR clients",
    "Prevents constant game stutter after the headset wakes from standby.", true};
inline constexpr Patch all[]{descriptorArena, shaderCompat, transferRing, sharedResourceRelease, cameraStatus,
                             overlayTextureRelease, roomSetupExit, pipewireAudio, inputHighWaterMark};
}
