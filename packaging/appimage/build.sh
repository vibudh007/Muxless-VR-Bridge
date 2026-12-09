#!/usr/bin/env bash
set -euo pipefail
mode=${1:-}
if [[ $# -gt 1 || ( -n $mode && $mode != --payload-only ) ]]; then
 printf 'Usage: %s [--payload-only]\n' "$0" >&2
 exit 2
fi
cd "$(dirname -- "$0")/../.."
inputs=$(mktemp -d)
trap 'rm -rf -- "$inputs"' EXIT
python3 packaging/appimage/verify_build_inputs.py --stage "$inputs"
podman build -t localhost/muxless-vr-bridge-build:glibc228 -f packaging/appimage/Containerfile packaging/appimage
podman run --rm --security-opt label=disable -v "$PWD:/work:rw" \
 --network none -v "$inputs:/inputs:ro" \
 -w /work \
 localhost/muxless-vr-bridge-build:glibc228 bash -c '
 set -e
 bash build.sh --portable
 mkdir -p build-portable/licenses
 rm -f -- build-portable/licenses/COPYING.wayland-protocols build-portable/licenses/COPYING.wayland-protocol-notices
 cp /usr/share/licenses/libgcc/COPYING* build-portable/licenses/
 cp /inputs/licenses/COPYING* build-portable/licenses/
 getconf GNU_LIBC_VERSION
 '
if [[ $mode != --payload-only ]]; then
 python3 packaging/appimage/assemble.py
fi
