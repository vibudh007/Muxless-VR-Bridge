# Removal protocol 1 (frozen compatibility surface)

The receipt location, allowed paths and ownership rules remain stable so existing AppImages can remove new installations. Vulkan layer names may evolve; legacy removal relies on the receipt, not those names.

## Discovery and receipt

- State: `$XDG_STATE_HOME/wmr-gpu-bridge/install-receipt.json`, default `~/.local/state/wmr-gpu-bridge/install-receipt.json`.
- Receipt **schema remains 1**. Required legacy fields: `prefix`, `manifest`, `files` (array of absolute `path` and lowercase SHA256 `sha256`). `version` identifies the installed payload, never the remover's own version. New `removal_protocol: 1` and other metadata are additive.
- Keep versioned files beneath `PREFIX/lib/wmr-gpu-bridge/`; wrapper remains `PREFIX/bin/wmr-gpu-bridge`; registration remains the existing XDG Vulkan manifest. New resource types must fit this ownership contract or explicitly solve/test legacy removal before shipping.
- A legacy desktop entry may be a symlink at the stable XDG applications path, targeting an owned `steam.desktop` inside the versioned payload. Record alias **first**, before its target. This permits historical canonical-root checks and prevents a dangling alias when its target is removed. Additional `kind` and `target` fields let new removers detect a modified/dangling alias; old removers ignore them.
- Keep every retained owned file in the receipt across upgrades/downgrades. A successful upgrade may remove unchanged old payload files and their entries; modified old files remain recorded. Do not derive removal from the AppImage's embedded version. Keep the same XDG state location for discovery; custom XDG state cannot be rediscovered if the caller changes it.
- Installation refuses a receipt whose `prefix` or `manifest` differs from the current ones; the earlier installation must be removed with its own `WMR_BRIDGE_PREFIX` and `XDG_DATA_HOME` first. A missing receipt reads as none; an unreadable or corrupt one is an error naming the file.
- Additive metadata read by new removers: `launch_options` (per Steam profile: `file`, `before`, `after`, `applied`) and `vr_profile_helper` (`sha256`, transitional `previous_sha256`) for the root-owned helper outside the prefix.

## Installation and interruption

Read and validate every input first: the payload against its manifest, the receipt, the existing Vulkan manifest, patch settings, Steam profiles and `openvrpaths.vrpath`. A Steam profile or `openvrpaths.vrpath` that cannot be parsed is left untouched and named in the result. Each write goes to a temporary file in the same directory, which is synced, renamed over the target, and followed by a directory sync. An existing file keeps its mode; a symlink is written through so the link survives.

Write ownership intent before each payload replacement. Transitional `previous_sha256` (and desktop `previous_target`) allow the new remover to recognize either side of a recorded interrupted replacement. Remove these transitional fields only on a successful final receipt commit. Normal copy exceptions clean the temporary copy. The journal tracks ownership across interrupted file replacements.

## Removal

1. Lock state and refuse active VR; require Steam closed only if an owned launch option must be edited.
2. Validate receipt schema, hashes, metadata and allowed path scope. Reject malformed/untracked authority. Do not run executables selected by receipt contents.
3. Plan every edit before the first write. A Steam profile or `openvrpaths.vrpath` that cannot be parsed is left untouched and named, unless it still references the launcher or the package's SteamVR driver; then removal is refused before any change.
4. SteamVR launch options: when a profile still holds exactly the recorded `after`, restore its recorded `before`. Otherwise remove only this wrapper token, matched as the shell reads it, and preserve surrounding arguments. Profile discovery does not depend on OpenVR runtime/Oasis registration.
5. Unregister the package's SteamVR driver entries; other drivers stay.
6. Unlink matching desktop alias before payload; remove matching owned files, retaining modified files and the receipt if leftovers remain. New removal also handles missing payloads/dangling owned aliases.
7. Remove the root-owned VR profile helper with one administrator approval, only while its hash matches `vr_profile_helper`. If approval is declined, report the command that removes it and finish the rest.
8. Remove a legacy `settings.conf` that holds only the `enabled` line earlier releases wrote; nothing reads it.
9. Preserve logs, other external drivers, calibration, udev and Bluetooth. No GPU probe, packaged payload, Oasis or existing SteamVR installation is needed for removal.
10. Repeated removal succeeds when the receipt and managed registration/wrapper are already absent; refuse untracked residual registration rather than guessing ownership.

## Bundled patchset

The combined Vulkan registration uses `layers` instead of the earlier single `layer`. It remains at the same receipt-owned path. Both libraries are inside the versioned payload. Persistent patch selections are ordinary receipt-owned files under `PREFIX/lib/wmr-gpu-bridge/patches/`, within the legacy allowed subtree. Toggle operations lock installation state, validate ownership, journal the new and previous checksums, write atomically and commit the new checksum. The immutable 0.1 remover has been tested against this layout.

## VR profile helper

The payload's `muxless-vr-profile` is an ordinary receipt-owned file. When a GPU advertises a VR power profile, installation asks an administrator, through `pkexec /bin/sh`, to copy its bytes into `/usr/local/libexec/muxless-vr-bridge/`, check them against the payload manifest's SHA-256 and make that copy setuid root. The root step operates only inside that root-owned directory. Its hash is recorded in `vr_profile_helper` before the step, so an interrupted installation stays removable. Schema-1 removers ignore the field and leave the system copy; the current remover or `sudo rm /usr/local/libexec/muxless-vr-bridge/muxless-vr-profile && sudo rmdir /usr/local/libexec/muxless-vr-bridge` removes it.

Earlier builds made the payload copy itself root-owned and setuid. Its parent is user-owned, so upgrade replaces it with an ordinary file and receipt-based uninstall unlinks it without elevation. No global service, udev rule or other system configuration is installed.
