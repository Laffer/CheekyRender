# Architecture

## Goals

CheekyRender separates reusable VR rendering infrastructure from
game-specific discovery and camera integration.

```text
OpenXR host
  |  poses, projection, cadence, configuration
  v
versioned shared control block
  |
  v
generic D3D11/D3D12 capture hook
  |
  +---- game adapter: camera + state discovery
  |
  +---- shared eye textures + GPU fences
  v
OpenXR compositor
```

The host and injected hook are separate processes. Configuration and
low-volume state travel through named shared memory. Rendered images stay
on the GPU and cross the process boundary through shared Direct3D
resources and fences.

## Components

### `xrfb_core`

Owns render cadence, the control protocol, shared-memory access, and
adapter loading. It has no OpenXR or hooking dependency.

### `xrfb-host` and `xrfb-openxr-host`

`xrfb-host` is the scheduling and protocol harness. `xrfb-openxr-host` creates
a D3D12 device on the runtime-selected adapter, consumes the eye-aware shared
transport, and submits driving through two OpenXR projection views. Menus and
loading screens use a head-relative quad. It refuses to open shared textures
when the producer and runtime adapter LUIDs differ.

The host also owns live swapchain sizing, SDR conversion, complete stereo-pair
promotion, Full/Mid/None rotation-only late rewarp, clean-room AA/sharpening,
and presentation/latency telemetry. Mid binds
the image to the exact pose applied to its game camera; Full binds it to the
preceding distinct tracking generation to compensate the camera/capture delay.

### Generic capture hook

Implemented as a DXGI proxy bootstrap plus an initial D3D12 backend:

- Discover the real `IDXGISwapChain`
- Observe `Present` and the graphics command queue
- Copy the final backbuffer into two shareable GPU texture slots
- Export generation-scoped named resource handles and a shared fence
- Require consumer acknowledgement before reusing a slot
- Recreate transport resources when the swap chain resizes
- Apply configurable Tier-2 VRS masks to eligible full-frame game render
  targets while driving, with a 1x1 center, 2x2 middle, and 4x4 periphery
- Apply adapter-provided view/projection transforms
- Restore all modified game state after each eye

The shared transport has an isolated producer/consumer process test and
carries eye, pair generation, render pose/time, and source color space.
Hooking and capture belong here; FH6 offsets and camera layouts do not.

### Game adapters

Adapters are ordinary DLLs loaded through `xrfb_adapter_query`. They
provide executable/package discovery metadata and, in later ABI versions,
pattern-based game state and camera bindings.

Camera integration uses the separate `xrfb_camera_adapter_query` contract.
Its probe is read-only and fail-closed. A build fingerprint selects only a
candidate profile; semantic signature validation must succeed before the
adapter advertises write capabilities. Every pose/projection capability must
also advertise reversible state and implement begin/end/shutdown restoration.
See [`CAMERA_ADAPTER_CONTRACT.md`](CAMERA_ADAPTER_CONTRACT.md).

Adapters must use signatures with semantic validation instead of fixed
module RVAs. A game update should normally require an adapter profile
update, not a rewrite of the host or capture backend.

### DXGI proxy deployment

The launcher uses an app-local `dxgi.dll` with a passive fallback when the
CheekyRender host is absent. **Start VR + FH6** manages it directly:

- Copy the adjacent proxy when the target is missing.
- Do nothing when the target and supplied proxy hashes match.
- Warn and require confirmation when the target differs.
- Stage and hash the supplied file before an atomic rename.
- Uninstall by deleting the app-local `dxgi.dll`, returning the game to the
  system DXGI loading path.

Game-directory deployment remains build-time gated. There are no separate
install, update, or restore actions in the launcher.

## Rendering pipelines

### Full-rate AFR

For headset rate `H`, the native game target is `2H`.

```text
render L(n)
render R(n)
signal pair n ready
submit pair n at the next OpenXR display time
```

Both images in a submitted pair must be fresh. A stale eye is allowed only
in an explicitly selected interpolation/fallback mode.

### AFR-half

The game renders at `H`, producing `H/2` unique images per eye. The host holds
the last complete pair while the next pair is incomplete and increments
visible reuse telemetry on every repeated submission. Rotation-only late
rewarp is independent; no depth or positional reconstruction is attempted.

### Mono

The game renders once at `H`, and the same central image is submitted to both
projection views with no artificial IPD. Optional rotation-only late rewarp
uses either the exact camera pose (Mid) or preceding tracking pose (Full) and
the latest predicted pose.

## Synchronization rules

1. Full AFR game cadence is exactly twice the headset presentation rate.
2. A stereo pair carries one left and one right image from the same pair
   generation.
3. GPU fences, not CPU sleeps or polling, order capture and consumption.
4. The host never consumes a resource generation it has not acknowledged.
5. Shared-memory ABI changes increment the major version when layout or
   meaning becomes incompatible.
6. OpenXR frame timing is the presentation clock; the game limiter is
   derived from it.

## Clean-room boundary

The behavioral contract may use observations such as process roles,
resource dimensions, named synchronization concepts, or a setting's
visible effect. The implementation must remain original. Proprietary
machine code, embedded shaders, UI assets, and source-equivalent
decompilation are not project inputs.
