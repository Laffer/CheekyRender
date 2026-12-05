# CheekyRender

CheekyRender is a clean-room, game-agnostic foundation for turning a
non-VR Direct3D game into an OpenXR application.

## Build and run

Run one command from this repository:

```powershell
.\build.ps1
```

This builds the WPF launcher, native support DLL, DXGI proxy, OpenXR host, and
configured runtime dependencies into `build/Release`. Start
`build/Release/CheekyRender.exe`; it is the sole launcher UI. Native settings and
lifecycle code is loaded from `CheekyRender.Native.dll` in the same process.
The old standalone Win32 UI and separate WPF preview executable are retired.

`./build.ps1 -Configuration Debug` selects Debug; `-Clean` rebuilds compiled
outputs while retaining cached SDKs and downloaded dependencies. Tests run only
when explicitly requested with `-Tests`. `scripts/build.ps1` is the implementation
behind the root entry point and can also be invoked directly. Building requires
Visual Studio 2022 C++ tools, the .NET Framework 4.8 targeting pack, and a .NET SDK
(installed or already cached in `build/tools/dotnet`).

For a distributable ZIP, use `scripts/package-release.ps1 -Version <version>`;
it invokes the same complete build and includes the native support DLL and app
configuration. Keep the extracted release folder together.

Release v0.2.3 includes camera and native-history memory profiles for FH6
`3.461.691.0` under `profiles/3.461.691.0`. The launcher copies missing profiles
to `%LOCALAPPDATA%\CheekyRender` on startup, preserving existing profiles.
The proxy still validates the game version and memory locations before use.

## Current status

The first buildable vertical slice contains:

- A frame scheduler with correct full-rate AFR behavior
- An alternating-eye sequencer that submits only fresh stereo pairs
- A versioned cross-process control protocol
- A Windows named-shared-memory implementation
- A stable C ABI for loadable game adapters
- An FH6 discovery/metadata adapter
- A Win32 launcher that automatically verifies and deploys its DXGI proxy
- A DXGI/D3D12 proxy that forwards every current system export, observes the
  render path, and can fail closed to the original game binding
- Isolated D3D11 and D3D12 smoke tests for the proxy
- A one-time 64x64 D3D12 backbuffer probe ordered on the application's
  command queue and synchronized with a GPU fence
- A minimal OpenXR/D3D12 host that consumes the shared frame transport and
  presents the latest game frame through a stereo-array projection swapchain
  while publishing relative 6DoF headset pose
- A versioned FH6 camera-Driver vtable hook with live-validated mono 6DoF,
  persistent drift-free translation, and fail-closed state restoration
- A persistent settings model and unified launcher control plane for live
  camera, resolution, lifecycle, SDR color grading, VRS, and process controls
- A focused projection path containing full rotation-only reprojection, one
  hardware-sRGB source sample, optional color grading, and dual-eye output
- Eye-aware AFR transport with render pose/time, color space, complete-pair
  promotion, pair-age telemetry, and `2H` full-rate scheduling
- Full rotation-only late rewarp with exact camera-pose association, explicit
  AFR-half eye reuse, and optional game-side Tier-2 foveated VRS with
  live-configurable 1x1/2x2 ring boundaries
- Durable host logs plus visible runtime/capture faults and capture/transport/
  compositor latency telemetry
- A versioned camera-adapter ABI that rejects unrecognized/incomplete builds
  and requires reversible view changes
- A command-line host that exercises scheduling, adapters, and shared state
- Native unit tests

The known-good mono 6DoF camera path has been validated on a Meta Quest 3
through VirtualDesktopXR and is protected by the `mono-6dof-baseline` tag.
Projection-layer mono, SDR transfer handling, live controls, AFR, AFR-half,
rotation-only rewarp, and image-processing paths are implemented but remain
gated in that order by batched headset sessions. Full AFR is experimental
until telemetry proves fresh left/right pairs at exactly `2H`. See
[`docs/FH6_MONO_6DOF_TEST.md`](docs/FH6_MONO_6DOF_TEST.md).

**Start VR + FH6** checks the app-local `dxgi.dll` automatically. If it is
missing, the launcher copies the adjacent CheekyRender proxy. If it already
matches, the launcher leaves it alone. If it differs, the launcher identifies
the conflict by SHA-256 and asks before replacing it. `dxgi.dll` is the only
installed file.

## Deployment safety

Copy and replacement use a staged file, verify its SHA-256, and then rename it
atomically. **Uninstall Mod** deletes any app-local `dxgi.dll`, including an
older CheekyRender build. With no app-local proxy, Forza uses Windows' system
DXGI, which is the stock game behavior. A differing third-party proxy is not
backed up or restored; both replacement and uninstall warn before removing it.

## Why the scheduler starts at 2x

Full-rate AFR needs two game renders for every headset presentation:

```text
game frame 0 -> left eye
game frame 1 -> right eye -> submit fresh pair
```

At a 72 Hz headset refresh, the required native game rate is therefore
144 FPS. The scheduler encodes this as an invariant and tests it at 72,
90, and 120 Hz so the earlier 1x-sync bug cannot return.

## Transport triple buffering

The **Rendering** section includes a live **Transport triple buffering** checkbox,
saved as `transportTripleBuffering`. It defaults on: six shared color slots
hold three stereo pairs. Off allocates four slots for two stereo pairs. The same
four/six-slot selection applies to mono, AFR variants, 2x DLSS-FG, and AFW, with
full-resolution or compact output. Mono uses individual slots rather than pairs.
This setting is separate from **Frame buffering (AFR)**, which controls pacing
credits and the half-rate AFR update budget.

4x DLSS-FG always allocates eight slots, enough for two complete four-slot
generation batches to overlap. The triple-buffering checkbox does not change
this allocation. The host presents the two newest ready stereo pairs in order,
at most one per display tick, dropping older queued pairs after a stall.

Changing it requests a transport resource handoff: the host retires its old GPU
work and references, then the producer drains its work and reallocates the ring.
The game and VR session can remain running, with a brief presentation interruption
and FG history warmup. **Runtime status** shows the requested state and the applied
**Allocated slots** count. Enabling it adds two color textures (50% more transport
texture memory); it does not enlarge the host eye caches or OpenXR swapchains.

Extra capacity can absorb brief transport stalls. It does not increase rendering
throughput or guarantee fewer reused submissions. The host selects the newest
compatible, producer-GPU-complete stereo pair in FG, full-rate AFR, and AFW. Older
queued sources are discarded; their acknowledgement prefix waits for prior GPU
uses of shared sources (including mono draws). Already-processed images are only
reused from private caches, never read again from an acknowledged source. If no
complete ready pair exists, the active pair remains displayed. Half-rate AFR keeps
its existing single-eye update policy. Extra capacity alone does not require a
three-pair backlog. Compare fresh/reused counter changes, frame age, and VRAM in
the same scene after the applied count settles; ignore the toggle's handoff.

The new hook and host use transport ABI 11 and must be installed together. Load the
updated hook with one game restart after installation; subsequent checkbox changes
are live and do not require a game or VR restart.

## Performance diagnostics

The launcher's **Performance diagnostics (restart game + VR)** checkbox is off
by default. It saves `performanceDiagnostics=0` or `1` in
`%LOCALAPPDATA%\CheekyRender\settings.ini`. Each game and VR host process reads
this setting once during startup. Fully close FH6, stop VR, and start both again
after changing it; changing the checkbox does not reconfigure running renderers.

With diagnostics off, routine game logging, host timing CSV workers, display-age
collection, optional host/AFW/FG GPU timing and pipeline-statistics queries,
sampled queue probes, correlation/writer tracing, VRS diagnostic counters, CPU
profiling and automatic backbuffer samples are skipped. GPU utilization and
VRAM meters remain available through periodic launcher polling. Explicit flash
captures require diagnostics on.
Startup and failure reporting remains available.

The status panel uses a basic view when diagnostics are off. It retains GPU
utilization, VRAM, render/output resolution, runtime/game state, mode, HMD refresh,
target FPS, sync, tracking freshness and IPD. Detailed per-frame GPU, DLSS,
workload, frame-age and CPU diagnostics remain hidden. Unchanged status text is
not redrawn. Basic status and GPU/VRAM meters poll every two seconds. DLL status hashes are cached until file metadata changes;
installation and removal still perform their full verification. The panel shows
the saved choice separately from each running process's reported startup setting.
An older binary that cannot report its setting is shown as unreported, requiring
a restart/update, rather than being assumed to have diagnostics disabled.

Rendering ownership, frame timestamps used by rendering, pacing, fence waits,
publication and acknowledgements remain active. The foveated DLSS-SR slowdown
watchdog also remains active: with diagnostics off its GPU sampling is reduced
to the two timestamps needed to detect and recover from slowdowns. Those are
functional measurements, so this mode does not claim zero instrumentation cost.
Per-eye lighting/history repair is always built and enabled independently of
diagnostics; its former checkbox and capture-build option have been removed.
The other heavier traces excluded by the normal build still require their
special build options; the checkbox does not enable code omitted at build time.
AFW history options are shown only in AFW mode. Both history cutoffs default to
5 m; existing saved cutoff choices are retained. The temporal bypass checkbox and
saved override have been removed, so native temporal blending stays enabled.
FG adaptive host wait has a fixed 10 ms maximum with no slider or INI override;
it can end earlier when a complete pair arrives or the frame deadline requires.

## Host catch-up and transport timing

Newest-pair catch-up applies with either four or six transport slots. `host.log`
reports bounded `AFR transport catch-up` records with the selected pair/frame,
obsolete frame count, and required prior-source-use fence. Frame order alone is
not eligibility: pair IDs, eye identities, camera/render compatibility, transport
mode, producer completion, and staged-cache ownership are checked. Obsolete
partial sources older than the selected pair can also be retired safely.

With performance diagnostics enabled at startup, the host writes per-stereo-frame CSV timing rows under
`%LOCALAPPDATA%\CheekyRender\Logs\host-transport-<gamePID>-<hostPID>-{0,1}.csv`.
The CSV writer runs on a separate thread; its queue is bounded to 8192 rows.
Each file holds at most 100000 rows; files alternate on rotation. `segment`
orders the rotated files and `dropped_rows` reports queue/registry overflow.
Diagnostics failure leaves rendering active. No extra texture or GPU query
allocations are added by this instrumentation; it uses the existing copy queries.

Rows include generation, frame ID, pair ID, slot, eye, disposition, the first host
snapshot QPC, copy-submission QPC, calibrated GPU-copy begin/end QPC, required host
fence, CPU fence-observation QPC, and QPC immediately before/after the actual ACK
write. ACK prefix is included: one write can release multiple earlier frames.
`copied`, `obsolete`, `ignored`, and `retired` distinguish copied images, discarded
queued sources, rejected metadata, and resource-generation/shutdown retirement.
Retired rows can have no ACK because generation retirement replaces that release.

The useful durations are:

- `snapshot_to_action_ms`: first observation to copy submission or discard.
- `producer_ready_to_action_ms`: first observed producer readiness to that action.
  These are observation times, not the exact instant the game GPU finished.
- `copy_submit_to_gpu_begin_ms`: GPU queue/dependency delay after host submission.
- `gpu_copy_ms`: GPU execution of the copy list, including any cache promotion.
- `copy_submit_to_fence_observed_ms`: submission to CPU-observed fence retirement.
- `gpu_end_to_fence_observed_ms`: resolve/signalling and completion-observer delay.
- `fence_observed_to_ack_ms`: completion observation to ACK write.
- `total_snapshot_to_ack_ms`: first snapshot to completed ACK write.

GPU QPC values are calibrated from the existing GPU timestamps, not worker wake-up
times. Fence observation includes CPU scheduling delay and is deliberately logged
separately. Missing/unavailable durations are `-1`; missing raw QPC values are zero.
The snapshot's producer heartbeat belongs to the latest published image; only
`latest_in_snapshot=1` rows identify that publication directly. It is not a
per-frame publication timestamp for every older queued source.

The hook ABI stays 7. Restart VR to load the updated OpenXR host; a game already
running the six-slot-capable hook can stay running. Runtime performance and visual
validation are performed in game after the production build.

## AFR v2 (experimental)

The **VR mode** dropdown includes **Full Rate AFR v2 (experimental)** and
**Half Rate AFR v2 (experimental)**, saved as `mode=afr-v2` and
`mode=afr-half-v2`. Full rate renders two native eyes per headset refresh;
half rate renders one, alternating which eye updates. At 72 Hz, their game
targets are 144 FPS and 72 FPS respectively, with 72 and 36 native updates
per eye. Both enable AFW's earlier same-eye camera, temporal, geometry, and
qualified object-output history repair inside FH6. Each eye's guides reference
its previous native render, N-2. The separate DLSS eye histories consume those
guides directly instead of composing a second motion step. AFR v2 transports
native eye images and does not require `PDAFWPlugin.dll`.

The existing package/ABI, frame ownership, and history reset checks also apply
to both AFR v2 modes. They repair history; they do not add frame generation or
remove AFR's scene-time offset between the eyes. Restart FH6 and the OpenXR
host after installing this build so all processes recognize the new modes.
Visual behavior requires in-game/headset validation.

## AFR v3 DLSS-FG (experimental)

Select **AFR v3 DLSS-FG (experimental)** in the launcher, saved as
`mode=afr-dlss-fg`. It renders one alternating native eye per headset tick,
keeps v2's early N-2 history repair, and sends the native eye's depth, normalized
motion, projection, frame token, and camera identity with its color to the
OpenXR host. The guides are captured before the private foveated DLSS crop.
The FH6 proxy runs native NVIDIA NGX frame generation with separate left/right
histories. It does not require `PDAFWPlugin.dll` or the game's FG setting.

For native renders `L0, R1, L2, R3`, the first generated pair is
`generated L1 + native R1`, followed by `native L2 + generated R2`.
Each generated midpoint is paired with the saved intervening native eye.
At 72 Hz, the target is 72 native game FPS, 36 native updates per eye,
and 72 native/generated presentations per eye. Interpolation adds one native
tick of look-ahead (about 13.9 ms at 72 Hz), plus GPU/transport time.

The implementation requires exact frame/eye guide ownership and a continuous
three-render sequence. The captured camera timestamps must place the middle
native frame within 10% of the same-eye interval's midpoint. Missing guides,
cuts, resets, timing discontinuities, and NGX's disable-interpolation result
use live native AFR presentation while histories warm up or FG is unavailable.
The game log distinguishes this fallback from synchronized generated pairs;
the host log reports whether the received pair contains a generated eye.
This fixed 2x version does not
support arbitrary interpolation fractions or 3x generation.

Builds enable FG when `XRFB_DLSS_SDK_ROOT` contains the official NVIDIA DLSS
SDK headers, `lib/Windows_x86_64/x64/nvsdk_ngx_d.lib`, and
`lib/Windows_x86_64/rel/nvngx_dlssg.dll`. The default SDK directory is
`build/_deps/dlss-sdk`, which is ignored by Git. This implementation was built
with SDK commit `374959484e79a640feaba44c93ac8cfb0a03f5b5` from
[NVIDIA/DLSS](https://github.com/NVIDIA/DLSS/tree/374959484e79a640feaba44c93ac8cfb0a03f5b5).
CMake stages the redistributable runtime beside `host/xrfb-openxr-host.exe`
and its license under `host/licenses/`; release packaging preserves both.
The SDK itself is not bundled or committed. Builds without the SDK retain
the other modes and log that FG is unavailable.

Runtime support is checked through NGX capabilities. The first implementation
accepts RGBA8/RGB10 SDR transport, shader-readable R32/R16 depth and the depth
plane of R32G8X24/R24G8 depth-stencil textures, and two-channel
R16/R32 float motion. It uses final backbuffer color without a separate HUD-less
input, so screen-space UI and postprocessing may interpolate poorly.

FG runs on FH6's graphics queue after the final SR/composited backbuffer is
ready, before stereo color transport. It reads a four-slot ring of private
normalized guides directly; no depth/motion textures are shared with the host.
Native history advances even when the host has not released the output slots.
In that case publication is skipped while the ordered NGX evaluations continue.
Completed stereo output is copied to two shared color slots. A GPU shader
selects native color if NGX disables interpolation, and its small decision
readback tags the matching native/generated camera poses after GPU retirement.
Publication is polled on subsequent Presents without a per-evaluation CPU wait.
The host only caches and presents complete pairs, acknowledging the color copies.

At 3024x2836 output and 1512x1418 guides, removing the four shared guide pairs
and reducing the capture ring from eight to four saves about 196 MiB of raw
texture storage. The two NGX histories and four full-resolution native/generated
images are still required. Their memory now belongs to FH6, so a lower host
VRAM reading alone does not establish a reduction in total GPU memory.
Leaving FG or changing output size retires submitted game work before releasing
its features. This integration never calls global NGX shutdown or replaces the
game's NVIDIA DLLs. The launcher supplies the absolute path to the bundled FG
runtime under its `host/` directory. Head-motion alignment remains a future
optimization. Performance and image quality require in-game validation.

Restart FH6, the launcher, and the OpenXR host with the matching build: the
control and stereo transport ABIs changed. The game log reports
`AFR DLSS-FG: in-game NGX available` and
`AFR DLSS-FG in-game published ... generated=left/right/none`.
The host reports `AFR DLSS-FG received in-game pair=... generated=yes/no`.
These messages confirm the selected code path, not visual quality.
`AFR DLSS-FG rejected` retains cumulative synchronization rejection reasons,
render/token/history identities, camera timestamps, and midpoint error.
Detailed samples are bounded to early rejections, newly seen reasons, and one
sample per second. `AFR DLSS-FG transport busy ... action=advance-native-history`
means output publication was skipped without losing an FG input.
`AFR DLSS-FG input unavailable` identifies missing guides or exhausted game
command contexts, which still require a history reset. NGX GPU disable decisions
are logged separately. The host no longer performs NGX evaluations.

The launcher shows rolling **DLSS FG GPU** times for the NGX evaluation and the
whole in-game FG batch (native color copy, selection, and shared output copies).
It counts completed GPU evaluations, including evaluations whose result was
rejected. These are GPU timestamp measurements read after the existing fence;
the timing instrumentation introduces no CPU wait or additional eye textures.
The game log reports `AFR DLSS-FG timings` once per second with average/maximum
FG GPU time, CPU recording, estimated queue and publication delay, and observed
host acknowledgement and slot lifetime. Acknowledgement times include the delay
until the next game Present observes the host's release. Clock calibration
provides the queue/publication estimates. Busy-slot logs classify GPU writes,
unpublished pairs, and pairs awaiting host acknowledgement; the write and
unpublished counts can overlap.

FG publication uses a fence-event worker: once the decision readback and
shared pair copies finish, metadata becomes visible immediately instead of
waiting for the next FH6 Present. The host uses a second fence-event worker to
acknowledge each copied source as soon as its GPU copy completes, including
while the XR thread waits for its next frame. Existing polling remains as a
fallback. Shared-slot ownership and GPU fences are retained; acknowledgements
advance monotonically when polling and worker completion race. Mode/size changes
serialize with publication, and workers stop before their mappings are released.
These changes add no eye textures or extra frame buffering.

**DLSS SR GPU** now includes completed-sample count and sample age. Timings are
published directly when GPU samples complete, independently of NR status.
Stable rounded timings with an advancing sample count are live; a growing age
identifies stale telemetry. The game log reports SR query occupancy and dropped
samples so a stalled measurement can be diagnosed.

## Alternate Frame Warping (experimental)

The **VR mode** dropdown includes **AFW (experimental)**. It alternates the
native eye at the headset refresh rate and uses `PDAFWPlugin.dll` to generate
the other eye with CombinedWarping. Both images are transported as one complete
pair from the same game tick. Existing Mono, full AFR, and AFR-half modes keep
their own presentation policies.

Place the real `PDAFWPlugin.dll` beside `CheekyRender.exe`. Alternatively set
`afwRuntimePath` in `settings.ini` to an absolute DLL path. A local build can
stage a user-provided runtime with the `XRFB_AFW_RUNTIME_DLL` CMake cache option.
The public AFW repository's dummy DLL does not implement warping. The runtime
binary is optional, is not committed, and is not included by the release
packaging script.

This integration requires the game's DLSS/Streamline path, valid per-frame
camera constants, reversed-Z depth, and 2D motion vectors. Input copies may run
on a different game queue from presentation; per-slot input fences and a separate
AFW retirement fence synchronize the handoff and protect buffer reuse.
FH6's documented Streamline depth convention is reversed-Z. The proxy
copies the original guide buffers before foveated DLSS changes their regions,
matches them to Present by frame token, and fences their reuse. Missing or
unsupported inputs pause AFW output and report the reason in launcher status.
The final backbuffer supplies AFW color. The floating HUD takes the fixed HUD
out first; with it off, HUD elements are included in the warp.

Restart FH6 and the OpenXR host after updating this build because the shared
control ABI grew. The integration is production-build verified; visual quality,
motion-vector conventions, and GPU cost require in-game/headset validation.

Main DLSS-SR uses dedicated left/right Streamline viewports in AFW and AFR while
driving. Streamline/Reflex PCL markers identify simulation and Present frame
tokens; the driver camera record assigns each token its eye. Options, constants,
resource tags, and evaluation use that same token and eye viewport. The proxy
composes consecutive game motion fields and camera transforms back to the
previous frame of the same eye, while AFW still receives the original one-frame
guides. First use, frame gaps, camera cuts, projection/resolution changes, and
mode transitions reset the affected histories. Missing camera ownership uses
the game viewport with history disabled rather than assigning an eye by parity.
Production logs report `stereo DLSS eye=...`, token, camera sequence, viewport,
reset, and composed-motion status. AFW retains its eye allocations across frame
gaps instead of repeatedly rebuilding them.

## Build

From PowerShell:

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass `
  -File .\scripts\build.ps1
```

The process-scoped execution-policy flag is useful on systems that block
unsigned local scripts; it does not alter the machine or user policy. The
script uses Visual Studio 2022 Build Tools and runs the test suite. Build
products are written only to `build/`.

## Try the scheduling host

```powershell
.\build\Release\xrfb-host.exe --mode afr --cadence full --refresh 72
```

Expected scheduling result:

```text
headset presentation: 72 Hz
native game target:   144 Hz
unique rate per eye:  72 Hz
```

Load and inspect the FH6 adapter:

```powershell
.\build\Release\xrfb-host.exe `
  --adapter .\build\Release\xrfb-adapter-fh6.dll `
  --mode afr --cadence full --refresh 72
```

## Probe the active OpenXR runtime

```powershell
.\build\Release\host\xrfb-openxr-host.exe --runtime-probe
```

The probe creates no OpenXR session and changes no game files. With a headset
connected it also reports the runtime-selected D3D12 adapter and minimum
feature level. The host is kept in its own directory so the deployable
`dxgi.dll` beside the launcher cannot be loaded into the compositor process.

## Render and OpenXR output resolution

**Render scale** controls FH6's final render/backbuffer dimensions relative to
the OpenXR runtime's recommended per-eye size. The launcher shows the computed
pixel dimensions beside the slider. In scaled mode it fetches the recommendation
in the background when the launcher opens; **Fetch/Retry** refreshes it without
starting FH6. OpenXR requires the headset to be connected and ready before the
runtime will expose this value, so the launcher retains the last successful
result when a refresh fails. On Start it revalidates the value, prepares FH6's
`ResolutionWidth` and `ResolutionHeight`, and keeps a `.xrfb.bak` copy of the
previous game config. A non-zero exact render width and height overrides the
render scale. Render-size changes take effect on the next game launch.

**OpenXR output scale** is a live multiplier on the OpenXR runtime's recommended
per-eye dimensions. At `1.00x`, FH6 can render above that recommendation while
the existing projection pass downsamples directly into the runtime-recommended
swapchain. The compositor uses ordinary bilinear texture sampling when the
OpenXR swapchain and source sizes differ. FH6's own dynamic
resolution, DLSS, FSR, or XeSS settings can still make its internal 3D render
resolution differ from the final backbuffer reported by the launcher.

## Live color grading

Open **Tune color…** in the launcher. The projection and HUD shaders always
sample the SDR source through a hardware-sRGB view. The optional grading
controls update the running compositor and cover exposure, contrast,
saturation, temperature/tint, shadows, highlights, and filmic response.

## Project boundaries

This repository is for original implementation work based on public APIs,
documented file formats, and behavior observed while using a legitimately
obtained copy of the mod. Do not commit or redistribute paid binaries,
patched paid binaries, extracted shaders, textures, or copied proprietary
code.

## Proxy safety

`build/Release/dxgi.dll` is an opt-in component. Normal builds
copy it only into `build/proxy-smoke/Release/`; nothing installs it into a
game directory.

Do not manually combine it with another `dxgi.dll`. The launcher detects a
different proxy and requires confirmation before replacing it. FH6 logs are
written to `%LOCALAPPDATA%\CheekyRender\Logs`. On first launch after upgrading,
existing settings and the discovered FH6 profile are copied from the legacy
`%LOCALAPPDATA%\XRFrameBridge` directory when needed.

### Reduced-resolution DLSS-FG

The **Foveated DLSS-FG** section controls AFR v3 DLSS-FG generation at 25%,
50%, 75%, or 100% of the native width and height. Defaults are FG scale 100%,
foveation enabled, Periphery scale 50%, bidirectional interpolation, Center width
0.50, Center height 0.40, and Transition width 0.00. Saved choices take precedence.
For example, 50% means one quarter of the native color pixel count.
**FG scale** applies to the whole generated image with foveation off, or to its
center with **Enable foveation** on. **Periphery scale** independently selects
25%, 50%, 75%, or 100% for the whole-image context. Center width/height define
the logical crop; transition width feathers inward from its edges. Cropped
camera matrices and motion UV coordinates follow that crop, while center color
and guide dimensions follow FG scale. Center guides retain 32-bit precision.
Old profiles migrate their sharp center to 100% FG scale and retain their
previous whole-image FG scale as Periphery scale.

With foveation enabled, **Periphery method** selects:

- **None (previous frame)**: holds the previous native same-eye context, with
  no motion interpolation. It still uses Periphery scale.
- **Simple motion-vector warping**: samples the previous same-eye image warped
  toward the midpoint using the current frame's normalized backward motion.
- **Bidirectional motion-vector interpolation**: maps both available native
  same-eye endpoints toward their midpoint and blends them. A bounded inversion
  of the available backward field determines the endpoint coordinates; this is
  not a separate optical-flow estimate. A depth-consistency check prefers the
  current endpoint in occluded regions.
- **DLSS**: retains the existing peripheral NGX feature.

The three non-DLSS methods skip the peripheral NGX feature and evaluation. The
center remains DLSS at FG scale. When foveation is off, the method dropdown is
disabled and whole-image generation continues to use DLSS. Invalid motion,
off-image mappings and nonconvergent mappings use bounded image fallbacks.
Camera motion is reconstructed from depth and the same-eye camera transform
when the supplied motion field excludes it. No frame from the opposite eye is
used as an interpolation endpoint.

Custom methods retain one scaled native context per eye; bidirectional also
retains scaled depth. The status panel reports these **Periphery history**
allocations separately from private generated outputs. History advances even
when transport is busy. Changing method drains FG GPU work and resets both eye
histories; resets, frame gaps and guide-size changes use native fallback until
same-eye continuity returns. Runtime quality and performance require in-game
validation, especially fast motion and disocclusion edges.

DLSS FG automatically controls transport; manual compact-output controls are
disabled in this mode and retained for other modes. The transport remains one
atlas per eye slot. Each slot describes its actual stored center/context size,
so reduced generated regions do not need a full-size selection intermediate.
Native eyes and rejected-generation fallbacks retain native center density;
with foveation off they retain the full native image. With foveation on, their
whole-image context uses Periphery scale. The shared allocation accommodates
both native and generated representations, so padding can remain unused.

NGX first attempts to write generated regions directly into typed UAV transport
resources using output subrectangles. A GPU selection pass restores native
pixels when interpolation is rejected. If NGX rejects a shared output, compact
private outputs are allocated lazily and copied into the same transport. Busy
transport slots also use scratch outputs so same-eye histories keep advancing.
Those allocations remain until the FG resources reset. The launcher reports
the output path and actual allocated private output bytes; direct output does
not guarantee that previously allocated scratch textures have disappeared.
The full-size FG upscaled/selection outputs have been removed. Host eye caches
and projection swapchains remain. Runtime resource compatibility and quality
require in-game validation; a production build alone does not establish them.

FG depth and motion guides use fixed 32-bit precision. The former peripheral
precision dropdowns and INI options have been removed; old precision keys are
ignored so existing profiles cannot retain a hidden 16-bit mode.

The center costs additional NGX memory and GPU time. Separate periphery and center
NVIDIA-call timings are shown, as well as their sum and total GPU pipeline time.
Publication logs report centerGenerated=yes/no. If only the center rejects a
frame, the full generated peripheral image is retained with no native-time patch;
center decision rejection is logged. If the peripheral pass rejects, the whole
generated eye falls back to its native representation using the same transport layout.

Changing resolution, center geometry, enablement, or periphery method drains the FG GPU work and resets both eye histories
before recreating the features. The status panel reports the FG input size;
existing NVIDIA-call and total GPU timings include the new path (resizing and
compact selection contribute to total GPU time). Restart the matching launcher,
FH6 proxy and OpenXR host after updating this build's control ABI (minor 61) and
transport ABI (11). The eight-slot metadata changes array offsets, so older
transport producers are rejected; the hook and host must both be updated.

## License

CheekyRender is licensed under the GNU General Public License v3.0 with
additional terms under section 7: see [`LICENSE`](LICENSE) and
[`NOTICE.md`](NOTICE.md). Derivative works must keep the author attribution,
including the donation links, and credit CheekyRender by ClarkCheekyKent.
