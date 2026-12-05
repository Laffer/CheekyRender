# FH6 post-update address refresh

Use this procedure first after an FH6 update. It extracts the camera and stereo
version-specific image RVAs without changing hook behavior or guessing from
structurally similar vtables.

## Integrated workflow

For a normal update, install the current CheekyRender build and start FH6 as
usual. If the package has no compiled profile, the proxy now enters passive
discovery mode. It does not install camera hooks or write to game memory during
that run. The launcher status guides the required actions:

1. Load into free roam and select Driver camera when requested.
2. Select Far Chase when requested.
3. Pause and unpause five complete times when requested.
4. Wait for `validated and saved; restart FH6`.
5. Restart FH6 once. The generated profile is revalidated and then used by the
   normal hook path.

The generated profile is stored atomically at:

```text
%LOCALAPPDATA%\CheekyRender\fh6-discovered-profile.ini
```

It is accepted only for the exact package version, module image size, and
compiled layout-template version that produced it. Before saving, discovery
validates the named camera registry, vtable RTTI and callback contracts,
FollowCam2 transform, inherited Driver/FollowCam object fields, race-state code
signature, and five pause transitions. On the activation restart, image bounds,
the race-state signature, and all expected vtables are checked again. A failure
saves nothing or disables the generated profile without installing hooks.

### Stereo hook discovery and cache format 2

Generated profiles now also require `DriverPositionGetterRva`,
`DriverPositionConsumerReturnRva`, and `DriverWorldPositionOffset`. The current
compiled profile stores these values too; hook activation uses profile fields
instead of an exact-version condition or hardcoded code addresses.

The generator reads original Driver vtable slot 56 (`+0x1C0`), validates its
four contiguous double-position copies, extracts the world-position offset,
and checks that slot 12 loads the same four components. It searches executable
sections for the complete known camera-assembly sequence: slot 12, matrix copy,
FOV, inverse view, then slot 56. The relative direct-call displacement is masked;
all other instruction bytes must match. Exactly one caller must match. Changes
to register allocation, calling order, or layout fail closed for investigation.
This supports relocated builds retaining the verified instruction structure;
it does not claim automatic support for arbitrary camera-code rewrites.

The new fields are rederived and compared before a generated profile is
activated. Format-1 cache files are rejected and regenerated through the normal
workflow; missing stereo fields never silently fall back to the old eye path.
The Python scanner validates and exports the same values in JSON and its
ready-to-paste initializer. Its clone recovery ignores the patched slot 56 but
requires the recovered original slot to point to executable game code.

## Independent scanner and manual fallback

The Python scanner remains the independent verifier and fallback when an
update changes one of the discovery contracts:

```powershell
py -3 scripts\fh6_refresh_addresses.py
```

Launch FH6 and load into free roam first. The scanner finds and validates the
three named camera controllers. If Far Chase is not active, it waits for you
to select it before validating the FollowCam2 transform at `+0x310`. It then
finds the race-state write signature and monitors while you pause and unpause
five times. It prints the camera/stereo addresses and a ready-to-paste `Fh6DriverProfile`
entry but does not modify the source or the game. Run it before a profile for
the new package has been installed, because
an unrecognized package leaves the original controller vtables directly
visible. For an already-supported package, the scanner can also recover an
original FH6 vtable from the bridge clone's copied MSVC RTTI slot and verify its
untouched entries. This recovery exists to test the scanner against a known
profile; direct registry discovery remains the normal post-update path.

Use `py -3 scripts\fh6_refresh_addresses.py --help` for PID, timeout, package
version override, verbose, and JSON-report options. By default, the registry
search stops at the first candidate that passes the exact name/stride, pointer,
RTTI, vtable, and callback checks. The much slower
`--exhaustive-registry-scan` option continues through all writable private
memory to diagnose duplicate registries. If the scanner reports a changed
registry layout, missing code signature, ambiguous result, or failed object
validation, stop and investigate that specific contract; do not accept an
unvalidated address.

A clean baseline, rollback, debugger attach, and exploratory game-memory write
are not required. Review the discovered profile diff before building or
installing it.

The profile values that normally move are:

1. DriverCam vtable RVA.
2. FollowCam vtable RVA.
3. FollowCam2 vtable RVA.
4. Gameplay/race-state byte RVA.

The controller field offsets are a separate object-layout contract. Keep the
last verified offsets initially. Re-investigate them only if the correct
registry controller is hooked but callback validation or pose application
fails.

## 1. Record the exact package and process image

Launch FH6 and load into free roam. Record the package version, process ID,
module base, and module size. Values stored in `Fh6DriverProfile` are RVAs:

```text
RVA = live virtual address - forzahorizon6.exe module base
```

Use read-only process access. Do not attach WinDbg or Cheat Engine, write to
game memory, or control the game UI. The user performs camera changes and
pause/unpause testing.

## 2. Get all three camera vtables from the named registry

Search writable private memory for this inline registry sequence. Each entry
is `0x48` bytes in the verified builds:

```text
registry + 0x00  "FollowCam"
registry + 0x48  "FollowCam2"
registry + 0x90  "DriverCam"
```

For each entry, the live controller pointer is at `entry + 0x38`. Read the
first pointer in that controller object to obtain its vtable, then subtract the
game module base.

Validate every result before recording it:

- The name sequence and `0x48` stride match exactly.
- Each controller pointer is readable and suitably aligned.
- Each original vtable resides in the FH6 image.
- Vtable slot 12 points to executable FH6 code.
- FollowCam and FollowCam2 share the expected slot-12 implementation.
- FollowCam2 contains the valid padded affine transform at the profile's
  `follow_camera_transform_offset` (`+0x310` in both verified layouts).
- The FollowCam producer position and basis fields are finite and
  non-degenerate. The callback may store a scaled forward vector, so discovery
  normalizes both basis vectors before checking their orthogonality, matching
  the runtime pose path.

Registry identity is authoritative. Never choose a pair merely because two
vtables are close, share several function slots, or have camera-looking
slot-12 code. FH6 contains other structurally similar camera families; that
mistake produced valid-looking RVAs that never matched a live FollowCam2
controller.

If the bridge has already cloned a controller vtable, its first pointer no
longer belongs to the game image. The scanner recognizes the bridge's clone
shape and recovers the original only when its copied Complete Object Locator,
all untouched comparison slots, and required executable callbacks resolve
unambiguously to one FH6 vtable. Do not derive an original from proximity or
from a few shared function slots.

## 3. Find the gameplay/race-state byte narrowly

Start with the code signature that writes the verified state byte:

```text
88 3D ?? ?? ?? ?? 80 3D ?? ?? ?? ?? 00 0F 85
```

The first instruction is a six-byte RIP-relative byte write. Resolve its first
signed `disp32` as:

```text
candidate RVA = instruction RVA + 6 + signed disp32
```

Do not accept the signature alone. Monitor only the resulting candidate byte
while the user pauses and unpauses five times. The verified state is `1` in
gameplay and `0` while paused, with one transition for every state change. Also
require at least one direct FH6 code reference to the byte.

If the signature no longer matches, take two stable gameplay snapshots and two
stable paused snapshots of writable image sections, reduce them to stable
Boolean changes, and monitor only that small candidate set through five
pause/unpause cycles. Do not disassemble the entire game image. Once the
consistent candidates are known, use narrow RIP-relative reference checks to
select the directly written global byte.

## 4. Make and verify the minimal source change

Add a new package-version entry to `profiles` in
`src/core/fh6_driver_profile.cpp`. Preserve older verified profiles. Change
the package version, four original image RVAs, discovered position-getter RVA,
assembly return RVA, and verified world-position offset. Preserve the other
layout fields unless separate evidence proves they changed.

Before installing, require:

- The Release proxy builds successfully.
- `xrfb-tests` passes.
- The diff contains only the intended profile, test, and documentation changes.

After installation, the FH6 log must contain all of these:

```text
fh6 driver profile version=<new version>
fh6 follow camera vtables=<FollowCam>,<FollowCam2> valid=1
fh6 race-active binding=<address>
fh6 driver vtable hook installed object=<address> slot=12
fh6 follow camera hook installed index=1 object=<address> slot=12
```

Then test Driver 6DoF, menu presentation, Far Chase 6DoF, camera cycling, car
changes, and a full FH6 restart. If the `index=1` installation line is absent,
chase VR cannot work. Check the registry-derived FollowCam2 RVA and the
`+0x310` validation contract before touching XR math.

## Verified package profiles

| Package | DriverCam | FollowCam | FollowCam2 | State byte |
| --- | ---: | ---: | ---: | ---: |
| `3.430.771.0` | `0x064077C8` | `0x063FCAA8` | `0x063FCE18` | `0x0AA04ADC` |
| `3.403.798.0` | `0x063E4330` | `0x063D95E8` | `0x063D9958` | `0x0A88EAD0` |
| `3.420.696.0` | `0x06857300` | `0x0684D3E0` | `0x0684D750` | `0x0A7EE5BC` |

For `3.420.696.0`, the registry-derived FollowCam pair remains exactly `0x370`
bytes apart and FollowCam2 still validates at object `+0x310`. These facts are
corroboration only; do not assume either relationship will survive another
update.
