// SPDX-License-Identifier: GPL-3.0-or-later
// In-process vehicle for SteamVR server repairs.
//
// vrserver never creates a Vulkan instance, so the repair layer cannot reach
// it. SteamVR loads every registered driver into vrserver at startup, before
// clients connect, so this driver applies vrserver repairs there and then
// stays inert: it adds no devices and ignores every callback.
//
// It acts only when SteamVR was started through the bridge launcher
// (MUXLESS_STEAMVR_PATCH_CONFIG set, DISABLE_MUXLESS_STEAMVR_PATCHES unset).
// Each repair also needs its own selected <name>.enabled file and its own
// exact code match, so a SteamVR update that fixes or moves the code makes
// that repair bypass itself.
//
// Built without RTTI or exceptions and with only C library calls, so it has no
// C++ runtime dependency inside the Steam Linux Runtime container.
#include "camera_status.hpp"
#include "registry.hpp"
#include "pipewire_metadata.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <unistd.h>

namespace {

constexpr const char *providerVersion = "IServerTrackedDeviceProvider_004";
constexpr int interfaceNotFound = 105; // VRInitError_Init_InterfaceNotFound

// ABI mirror of vr::IServerTrackedDeviceProvider (vtable order matters).
class ServerProvider {
public:
    virtual int Init(void *) { return 0; } // VRInitError_None
    virtual void Cleanup() {}
    virtual const char *const *GetInterfaceVersions() { return versions; }
    virtual void RunFrame() {}
    virtual bool ShouldBlockStandbyMode() { return false; }
    virtual void EnterStandby() {}
    virtual void LeaveStandby() {}

private:
    static constexpr const char *versions[] = {providerVersion, nullptr};
};
ServerProvider provider;

bool inVrserver() {
    char path[4096];
    const auto count = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (count < 0) return false;
    path[count] = 0;
    const char *name = std::strrchr(path, '/');
    return name && std::strcmp(name + 1, "vrserver") == 0;
}

// Selected when <MUXLESS_STEAMVR_PATCH_CONFIG>/<file> starts with "1" on its own line.
bool selected(const char *directory, const char *file) {
    char path[4096], value[4] = {};
    if (std::snprintf(path, sizeof(path), "%s/%s", directory, file) >= int(sizeof(path))) return false;
    FILE *input = std::fopen(path, "re");
    if (!input) return false;
    const bool on = std::fgets(value, sizeof(value), input) && (!std::strcmp(value, "1") || !std::strcmp(value, "1\n"));
    std::fclose(input);
    return on;
}

void applyRepairs() {
    const char *config = getenv("MUXLESS_STEAMVR_PATCH_CONFIG");
    const char *disabled = getenv("DISABLE_MUXLESS_STEAMVR_PATCHES");
    if (!config || !*config || (disabled && !std::strcmp(disabled, "1")) || !inVrserver()) return;
    const char *camera = selected(config, steamvrPatches::cameraStatus.file)
                             ? steamvrCameraStatus::describe(steamvrCameraStatus::install())
                             : "not-selected";
    const char *audio = selected(config, steamvrPatches::pipewireAudio.file)
                            ? steamvrPipewire::describe(steamvrPipewire::install())
                            : "not-selected";
    std::fprintf(stderr, "STEAMVR_PATCHES vrserver camera_status=%s pipewire_audio=%s\n", camera, audio);
}

} // namespace

extern "C" __attribute__((visibility("default"))) void *HmdDriverFactory(const char *interfaceName, int *returnCode) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, applyRepairs);
    if (interfaceName && !std::strcmp(interfaceName, providerVersion)) return &provider;
    if (returnCode) *returnCode = interfaceNotFound;
    return nullptr;
}
