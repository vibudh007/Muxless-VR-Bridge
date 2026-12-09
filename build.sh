#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname -- "$0")"

out=build
flags=(-std=c++17 -O2 -Wall -Wextra -Werror -Wno-missing-field-initializers)
shared=(-shared -fPIC -fvisibility=hidden -Wl,-z,defs)
filesystem=()
desktop_sources=()
case "${1:-}" in
    --portable)
        out=build-portable
        flags+=(-static-libstdc++ -static-libgcc -I/inputs/vulkan-headers/include)
        shared+=(-Wl,--exclude-libs,ALL)
        filesystem+=(-lstdc++fs)
        ;;
    --desktop-fixture)
        out=build-desktop-fixture
        flags+=(-DMUXLESS_DESKTOP_FIXTURE)
        desktop_sources+=(core/fixture/desktop.cpp)
        ;;
    "") ;;
    *) printf 'Usage: %s [--portable|--desktop-fixture]\n' "$0" >&2; exit 2 ;;
esac

protocols="$out/protocols"
mkdir -p "$out"
modules=(libdrm)
if [[ ${#desktop_sources[@]} -ne 0 ]]; then
    bash core/fixture/desktop-protocols.sh "$protocols"
    modules+=(wayland-client)
fi
drm_cflags=$(pkg-config --cflags "${modules[@]}")
drm_libraries=$(pkg-config --libs "${modules[@]}")
read -ra include_flags <<< "$drm_cflags"
read -ra libraries <<< "$drm_libraries"
objects=()
if [[ ${#desktop_sources[@]} -ne 0 ]]; then
    for source in "$protocols/"*-protocol.c; do
        object=${source%.c}.o
        "${CC:-cc}" -O2 -fPIC "${include_flags[@]}" -c "$source" -o "$object"
        objects+=("$object")
    done
fi

cxx=${CXX:-c++}
"$cxx" "${flags[@]}" "${shared[@]}" -pthread -I"$protocols" "${include_flags[@]}" \
    core/layer.cpp core/transport.cpp core/virtual-display.cpp core/headset.cpp \
    core/diag/output-audit.cpp "${desktop_sources[@]}" "${objects[@]}" "${libraries[@]}" -ldl "${filesystem[@]}" \
    -o "$out/libmuxless_vr_bridge.so"
"$cxx" "${flags[@]}" "${shared[@]}" patches/steamvr/layer.cpp -pthread -ldl -Wl,-z,nodelete \
    -o "$out/libsteamvr_runtime_patches.so"
"$cxx" "${flags[@]}" "${shared[@]}" -fno-rtti -fno-exceptions -Wl,--as-needed \
    patches/steamvr/vrserver_driver.cpp -pthread -o "$out/driver_muxless_steamvr_patches.so"
"$cxx" "${flags[@]}" userspace/launcher.cpp "${filesystem[@]}" -o "$out/wmr-gpu-bridge"
"$cxx" "${flags[@]}" userspace/installer/manager.cpp -ldl "${filesystem[@]}" -o "$out/muxless-vr-bridge-manager"
"$cxx" "${flags[@]}" userspace/modules/gpu/probe.cpp -lvulkan -lwayland-client -o "$out/muxless-vr-bridge-probe"
# The helper runs setuid root; build it hardened whatever the distribution defaults.
hardened=(-fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2 -fPIE -pie -Wl,-z,relro,-z,now)
"$cxx" "${flags[@]}" "${hardened[@]}" userspace/modules/profile/profile_helper.cpp "${filesystem[@]}" -o "$out/muxless-vr-profile"
