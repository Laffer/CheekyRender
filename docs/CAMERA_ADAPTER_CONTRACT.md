# Camera adapter contract

Game-specific camera work is isolated behind
`xrfb_camera_adapter_query`. The generic capture hook must not contain fixed
FH6 addresses or camera layouts.

## Lifecycle

1. The hook identifies the loaded executable and package and supplies an
   `xrfb_game_image_v1` fingerprint to `probe`.
2. `probe` performs read-only build and signature validation. It must return
   `XRFB_CAMERA_UNSUPPORTED_BUILD` or `XRFB_CAMERA_PROFILE_INCOMPLETE` unless
   every required binding has independent semantic validation.
3. `begin_view` applies one pose/projection update immediately before the
   corresponding game render.
4. `end_view` restores all state changed by `begin_view`.
5. `shutdown` is idempotent and restores any still-active state before the
   adapter is unloaded.

The generic loader rejects adapters that advertise camera writes without
`XRFB_CAMERA_CAP_REVERSIBLE` or omit any lifecycle callback.

## Fingerprints

The ABI supports executable SHA-256, package identity, PE metadata, and image
size. Packaged games may deny external file reads, so SHA-256 is optional at
the transport level. The in-process adapter can add a loaded-image or section
fingerprint before enabling a profile.

No single fingerprint is enough to enable camera writes. A matching build
only selects a candidate profile; signature matches must also pass semantic
checks such as pointer range, alignment, finite matrices, expected projection
shape, and change over real camera motion.

## Current FH6 behavior

The adapter recognizes package
`Microsoft.ForteBaseGame_3.403.798.0_x64__8wekyb3d8bbwe` with image size
183,543,296 bytes. It intentionally returns
`XRFB_CAMERA_PROFILE_INCOMPLETE` because camera signatures have not been
validated. Its advertised camera capabilities therefore remain zero and no
game memory can be changed through this interface yet.
