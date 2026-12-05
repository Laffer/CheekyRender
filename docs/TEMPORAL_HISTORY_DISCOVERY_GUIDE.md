# Finding and repairing stereo temporal history in another game

This is a reusable investigation procedure, with FH6 as a worked example. Its
purpose is to find **every relevant producer of previous-frame data**, establish
which rendered frame that data represents, and repair the interval consistently.
It is not an address scanner or a claim that the same six locations exist in
every engine. The FH6 reference below describes the implementation at commit
`77eb754`, confirmed working by the user on 2026-10-09.

Use this guide before adding another camera/object history patch. Read the target
repository's instructions first. This document does not authorize new probes,
memory writes, debugger attachment, tests, or deployment. In this repository,
[AGENTS.md](../AGENTS.md) requires explicit authorization for diagnostic work.

## 1. Define the interval at each consumer

Let `N` mean a native render with an **observed, immutable frame/eye identity**.
With uninterrupted alternating eyes, `N-1` is the opposite eye and `N-2` is the
previous render of the same eye. A dropped render, camera cut, repeated token or
mode transition invalidates that shortcut. Never assign an eye from parity alone.

Write a contract table before modifying history:

| Consumer | Required source and interval | FH6 strategy |
| --- | --- | --- |
| Native mono temporal pipeline | Original engine contract, normally adjacent render | Preserve outside the repair scope |
| Private per-eye DLSS-SR | Previous valid render of this eye | Isolated viewports and matching constants, tags, motion and resets |
| AFR private DLSS motion | Same-eye interval | Preserve native adjacent motion; compose complete adjacent fields into a private same-eye field |
| AFW source-eye motion | Interval declared to the AFW runtime | Repair contributing native previous camera/geometry/object/bone states to same-eye `N-2`; use that field directly |
| AFW previous destination color/depth | Prior successful opposite-eye reconstruction/history | Can be `N-1`; do not blindly convert it to `N-2` |

In the current FH6 AFW integration, `SrcPrev` is the source eye's motion reference
at `N-2`, while `DestPrev` belongs to the preceding opposite-eye AFW evaluation at
`N-1`. See [afw_bridge.cpp](../src/hook/afw_bridge.cpp). These histories need
different transforms. A global "make all history two frames old" rule is wrong.

For adjacent backward motion fields, composition requires sampling the older
field at the first field's reprojected coordinate. Multiplying a vector by two
does not handle acceleration, deformation, occlusion or changing camera pose.

Frame tags and Streamline/Reflex markers identify ownership. They do **not** alter
camera caches, bone buffers or the interval encoded in a motion texture.

## 2. Locate the damaged stage before locating CPU addresses

Capture or inspect one bounded, tagged sequence at these boundaries, using tools
already approved for the project:

```text
native color + depth + motion before DLSS
                 |
            DLSS-SR output
                 |
          AFW reconstructed eye
                 |
          compositor / headset
```

If the native DLSS output already loses cockpit detail when the vehicle moves,
investigate DLSS inputs and their producers before changing AFW reconstruction.
If native output is clean and only the reconstructed eye fails, investigate AFW
history, transforms, rejection, resource ownership and runtime conventions.

Retain raw motion/depth/color, not just screenshots. Record format, resource
dimensions, active viewport, crop, motion sign/scale, jitter convention, reverse-Z
or linear depth, queue and completion fence. A viewport inside a larger texture
must use the consumer's actual coordinate convention. Do not assume input
resolution and output resolution are interchangeable.

Useful user-controlled comparisons are parked/driving; head still/rotating/
translating; animated wheel with head still; AFR/AFW; one eye closed; and the
relevant history options. Change one variable per comparison. A rapidly
alternating desktop eye view is poor evidence of native temporal quality.

## 3. Work backward from the actual GPU motion consumer

Make an inventory of passes that contribute to the affected pixels. Candidates
include main geometry, a separate cockpit view, skinned or instanced geometry,
direct draws, vegetation, particles, reflections, shadows and UI. A candidate is
not automatically a repair target: first establish whether its data reaches the
motion/depth/color used by this consumer.

For each relevant pass:

1. Identify the shader and the bound current/previous camera and object data.
   Determine whether motion contains camera motion, object motion, both, or a
   later combination. Shader names and RTTI are leads, not proof.
2. Follow its constant/structured-buffer uploads backward to the native packer,
   cache, CPU writer and advancement/reset point. Inspect callers and data flow,
   not only the function prologue.
3. Enumerate **all callers and upload variants** of that packer. Include cached,
   direct, queued, masked and instanced paths, plus equivalent vtable slots.
   A visitor hook need not cover direct draws using the same packet format.
4. Record layout and ABI: matrix packing/transposition, row/column convention,
   units, local/world space, floating origin, bone stride, pointer ownership,
   locks, revision counters and whether the uploader copies or retains its input.
5. Find every cache advancement and overwrite between selection and the GPU
   upload. A value repaired early can be replaced later by an unmodified cache.
6. Leave unproven paths explicitly marked unknown. Do not equate absence from a
   trace with absence from rendering.

Start with a read-only snapshot/disassembly when possible. Follow code references
to a known packet field, native cache writer, RTTI-backed vtable or upload call.
In FH6, the crucial final expansion came from enumerating callers of the common
world packer, rather than adding another object visitor.

## 4. Establish ownership and ordering before selecting history

Map the actual sequence, including deferred workers:

```text
camera publication -> camera application -> geometry setup / object upload
      -> motion generation -> constants / tags / DLSS evaluation
      -> submission -> Present / AFW evaluation
```

This is a list of boundaries to correlate, not a guaranteed engine ordering.
FH6 geometry setup and object uploads can precede a later constants/Render scope.
Rejecting them merely because the later boundary has not occurred prevented the
repair from ever reaching normal continuous history.

Carry an immutable identity containing token pointer/index, camera publication
sequence, native render ordinal, eye and history generation. Associate resource
copies with that identity and the queue/fence that makes them usable. Keep source
object/allocation identity separately. Log both sides of any ownership handoff.

For work before the constants boundary, validate the exact applied camera,
native ordinal, record and active request. Recheck ownership around the upload;
later constants validation must agree or invalidate the frame. Do not use the
latest global eye or latest Present to identify a deferred upload.

A repeated token must reuse its immutable selection. It must not advance a cache
twice. A repeated token with changed payload is evidence to reject, not permission
to replace the selection with newer data.

## 5. Prove the interval, contribution by contribution

For contiguous tagged `N`, `N-1`, `N-2`, compare:

- Native current and native previous camera/geometry states.
- Native current and previous object/bone packets, including origins and instance
  identities, before any repair.
- The selected previous state and **the bytes actually passed to the original
  native uploader**, including rejection reasons and untouched fields.
- The final GPU motion texture and pre-/post-DLSS image displacement at the same
  pixels and identities.

Establish `native_previous[N] == current[N-1]` for the same primitive and lifetime
before selecting a different source. In FH6's validated packet paths, exact
equality is an intentional guard. In another engine, derive its representation
and any tolerance explicitly; do not relax equality until an unrelated object
can accidentally qualify. Pair a matrix with its own floating origin.

Check camera-only static regions separately from rigid moving objects and
skinned/deforming regions. Correct motion on the ground proves neither correct
vehicle motion nor correct bone history. Identify the affected cockpit draws;
tracing some nearby cars or bones is not proof that the dashboard path is covered.

For mathematical comparison, reconstruct a pixel with depth using the verified
projection convention, predict its previous projected position and compare in
**input pixels**. Select samples where `N-1` and `N-2` predictions differ enough
to discriminate. Exclude occlusion boundaries or model their uncertainty.

### FH6's useful rigid-vehicle comparison

For the verified row-vector convention, let `E[N]` be eye view-to-world, `H[N]`
the exact head/IPD view delta, `B[N] = H[N] * E[N]` the game-base transform, and
`P[N]` projection. The following map current clip coordinates toward old clip
coordinates; homogeneous division and depth convention still apply:

```text
Static world, camera N-2:
  inv(P[N]) * E[N] * inv(E[N-2]) * P[N-2]

Rigid vehicle-relative surface, correct N-2:
  inv(P[N]) * inv(H[N]) * H[N-2] * P[N-2]

Mixed object N-1 / camera N-2:
  inv(P[N]) * inv(H[N]) * B[N-1] * inv(E[N-2]) * P[N-2]
```

Moving dashboard motion fitted the mixed model much better than the correct
rigid-vehicle model, despite camera constants matching `N-2`. This localized a
remaining object interval problem. These equations are an FH6 diagnostic model,
not universal engine formulas or identification of a particular upload owner.

### Evidence ladder

| Observation | What it establishes | What remains unproved |
| --- | --- | --- |
| Hook installed | A slot was replaced | Relevant calls execute through it |
| CPU source selected | Selection logic ran | Native upload used the selected bytes |
| Submitted packet captured | This upload received the replacement | GPU used it for the affected draw |
| Final motion matches interval | Sampled motion has the expected correspondence | All passes, occlusion and reconstruction are correct |
| Native output improves | Upstream repair helps the affected pixels | Reconstructed eye and lifecycle are correct |
| Headset validation passes | Tested behavior works | Untested draw paths or future game versions |

Do not promote one level's evidence into a claim at a later level.

## 6. Repair the narrowest verified state

Prefer a verified upload/data-slot boundary that covers all relevant producers.
Preserve the original method and unrelated traffic. Qualify by allocator/service
identity, caller, packet layout and frame ownership; byte size alone is unsafe.

Change only the verified previous GPU fields in a private packet, or select an
owned camera/cache state at its verified advancement boundary. Preserve current
transforms, inverse/reference matrices, flags and padding. Do not rewrite shared
simulation arrays or extend a native CPU ring's interval for unrelated consumers.
Refcounted camera objects require their native assignment/ownership contract.

Cache keys need primitive/instance identity, allocation lifetime, count/layout
and history generation. Check finite data, exact adjacency, eye/render interval,
reset/cut and discontinuity. Warm up or fall back on missing/recycled identities,
gaps, unsupported poses and ambiguous paths. Keep readiness explicit so a mixed
field is not advertised as fully repaired same-eye motion.

Revalidate calling convention, stack layout, lock behavior and input lifetime.
"Queued upload" does not tell you whether it copies the CPU bytes immediately.
Private stack storage is valid only when that copy-before-return contract is
proven. Avoid large per-thread scratch storage as a routine hook implementation.

In FH6, instruction redirects caused startup termination on more than one
attempt; data-slot hooks recovered startup. The precise cause was not established.
Do not repeat a known failed entry/call patch merely to expand coverage, and do
not assert an anti-cheat, integrity or CFG cause without evidence.

### Keep motion repair separate from AFW history compensation

Correct same-eye motion does not make a camera-only historical color/depth shader
use object motion. Inspect the history consumer's shader before deciding that a
moving-object mask is unnecessary. Rejection can protect against unsupported
correspondence; disabling it can expose misplaced historical objects.

When compensating a cockpit, distinguish **vehicle/base movement** from **head
translation and rotation**. Cancelling total camera translation removes real
parallax and creates doubling during sideways head movement. Use the exact head
delta for the actual historical color/depth interval. Do not apply a camera
correction twice to a field that already includes it. Depth/occlusion rejection
still matters even with correct motion: newly revealed pixels have no valid old
correspondence.

## 7. Capture deliberately and preserve lifecycle safety

Use a short user-triggered capture with bounded CPU storage and a clear identity
manifest. Preserve raw data and report dropped observations. Readback must wait
on the correct existing copy fence; never pair files by filename order alone.
Stopping a capture must not detach active hooks, release resources still used by
the GPU, or change the production image path. Disabling FH6's older native
observer stopped a previously reported crash; its precise failure mechanism
was not established. Preserve that workaround instead of re-enabling the old
automatic observers as a routine part of another repair.

The existing FH6 quality capture is built with
`scripts/build.ps1` and triggered with **Ctrl+Shift+F10** while
the game is focused.
It records four four-frame bursts over eight seconds (0/2/4/6 seconds). Its files
include `frames.csv`, `inputs.csv`, raw pre-DLSS inputs, native/reconstructed crops
and `world-packets.csv`. The latter's payload key is the destination buffer,
not a CPU transform-owner pointer; count 1 describes that submitted packet.
Packet sampling is bounded and filtered, so missing rows do not prove missing
uploads. See [afw_quality_capture.cpp](../src/hook/afw_quality_capture.cpp).

One decisive FH6 capture was `fh6-13560-afw-quality-2-7815395794227`. Tagged moving
dashboard vectors were roughly 19-55 input pixels while same-eye pre-DLSS image
displacement was roughly 0.5-3 pixels. The native DLSS output was already damaged.
The mixed-interval comparison above directed investigation to world upload
coverage. The chronological evidence and its qualifications are in
[AFW_GHOSTING_FIX_ANALYSIS.md](AFW_GHOSTING_FIX_ANALYSIS.md); old scoped instructions
there are historical context, not current authorization for a new task.

## Steam and packaged FH6 discovery

Native camera/temporal history discovery supports both Microsoft Store packages
and the unpackaged Steam `ForzaHorizon6.exe`. The package identity is a profile
cache key, not a requirement for the renderer hooks. Steam profiles use
`unpackaged:ForzaHorizon6.exe:<file-version>` in the existing `package=` field;
PE size/timestamp, code fingerprints and pointer-slot validation still apply.
A bundled Store profile cannot be reused for a different Steam executable.

On a cache miss, load into a scene with DLSS enabled and wait for the native
history profile to be saved. Discovery retries every 15 seconds initially,
then every 60 seconds during longer loads. Restart FH6 after the log reports
`Native history profile saved`; installation occurs only at the next startup
from a validated profile. Missing/ambiguous signatures still disable the hooks
and report the failed discovery stage.

Object-history and packed-motion repair no longer require a Store package, but
their fixed reference image/ABI checks remain mandatory. They are separate from
the dynamically discovered view history required by DLSS-FG; the packed-motion
import is used by AFW. A different executable layout needs separately verified
object/motion bindings before those optional repairs can be enabled.

## 8. FH6 worked binding map

**Reference build only:** package prefix
`Microsoft.ForteBaseGame_3.461.691.0_x64__`, native image size `0xB3AD000`.
All image addresses below are **RVAs** (`live address - actual module base`),
not absolute pointers. Structure offsets are a separate layout contract.
Do not copy these values into another game or accept them after an update
without validating their functions, layouts and ownership.

There are **six logical repair points**, implemented using **17 pointer-hook
slots**. They are not 17 independent history types or all hooks in this project.

| Logical point | Producer/cache and repaired state | Implementation |
| --- | --- | --- |
| Previous camera pose | Applied driver camera record; previous pose from the same eye | `fh6_view_history.cpp` |
| Native temporal matrices | View/projection/combined sampler state selected before native advancement | `fh6_view_history.cpp` |
| Main geometry camera | Previous view/projection/origin in geometry parameters | `fh6_view_history.cpp` |
| Secondary geometry camera | Type-3 setup inheriting the main presentation's adjacent previous camera | `fh6_view_history.cpp` |
| Bone/animation history | Previous matrix in private packed bone uploads | `fh6_object_history.cpp` |
| Object world history | Previous matrix/origin in qualified cached/direct native world uploads | `fh6_object_history.cpp` |

Source: [fh6_view_history.cpp](../src/hook/fh6_view_history.cpp),
[fh6_object_history.cpp](../src/hook/fh6_object_history.cpp).

### Camera/geometry: seven slots

| Slot RVA | Original function RVA | Role |
| --- | --- | --- |
| `0x6B7CCE0` | `0x29D6350` | Camera publication |
| `0x64B65F8` | `0x29D6190` | Camera application |
| `0x6B6FE10` | `0x29D6190` | Application alias |
| `0x6B7C498` | `0x29D6190` | Application alias |
| `0x6EA9438` | `0x4573B10` | Render boundary |
| `0x6EA9548` | `0x455EF00` | Main and inherited secondary geometry setup |
| `0x6EA9428` | `0x4568D90` | PostRender cache capture |

- Camera record: current `+0x700`, previous `+0x770`, cut `+0x8F0`.
  Native assignment `0x981F60` preserves references at camera `+0x60/+0x68`;
  numeric verification uses `0x60` bytes, the owned camera uses `0x70` bytes.
- Temporal sampler at `0xA833890`: current view/projection/combined
  `+0x260/+0x2E0/+0x360`; previous `+0x2A0/+0x320/+0x3A0`; ordinal `+0x160`.
  Select the saved eye's **current and previous** sampler state before native
  advancement, so the advanced previous state becomes the intended `N-2`.
- Presentation PostRender cache: `+0x11380`, `0xA0` bytes, containing double4
  origin and two float4x4 matrices. Geometry previous view/projection/origin:
  `+0x100/+0x140/+0x1E0`. Current view/origin: `+0x40/+0x1C0`; current projection
  `+0x80` or `+0xC0`, selected by the flag at `+0x49B`.
- Geometry reader `0x4598648`, writer `0x4568E27`, secondary producer `0x45976F0`.
  Secondary setup qualifies the exact inherited `N-1` source and replaces only
  previous data. A different current-camera pointer alone must not exclude it
  or justify changing its current projection.
- Jitter sampler `0xFE84D0` is separately validated. Jitter phase and interval
  selection are distinct contracts; neither proves the other is correct.

### Bone/object visitors: two slots

| Slot RVA | Original function RVA | Role |
| --- | --- | --- |
| `0x6F92D78` | `0x4A0CEC0` | Object visitor `(task, context, object)` |
| `0x6F92D80` | `0x4A0CB90` | Masked visitor with an additional uint16 mask |

The original visitor performs normal uploads, then qualifying bone data is
privately corrected and republished. Bone packer `0x708E00` feeds uploader
`0xFCC600`; preserve the native ABI, including its internally supplied argument.
Object bone payload `+0x48`, parent `+0x28`, revision `+0x90`, unsupported alternate
pose `+0x98`, descriptor `+0x170`, packed vector `+0x1D8`. Bone stride is `0xC0`:
current matrix `+0`, reference/inverse `+0x40`, previous `+0x80`. Only previous
changes. Bounded leased scratch buffers avoid large per-thread allocations.

The visitor world fallback remains when allocator-hook validation fails;
successful allocator-hook installation avoids redundant visitor world uploads.

### World upload: eight slots across four allocator variants

| Vtable RVA | Queued slot / original RVA | Synchronous slot / original RVA |
| --- | --- | --- |
| `0x686F740` | `0x686F750` / `0xEC5390` | `0x686F758` / `0xEC53C0` |
| `0x686F7A8` | `0x686F7B8` / `0x1486E70` | `0x686F7C0` / `0x14870F0` |
| `0x686F7E0` | `0x686F7F0` / `0xEC5390` | `0x686F7F8` / `0xEC53C0` |
| `0x686F848` | `0x686F858` / `0xEC5390` | `0x686F860` / `0xEC53C0` |

World packer `0x6F98B0` has callers beyond the visitors. Cached upload routine
`0x709370` and a direct draw path reach the native wrappers:

| Path | Producer call / return RVA | Wrapper / immediate return RVA |
| --- | --- | --- |
| Cached queued | `0x709452` / `0x709457` | `0x108D550` / `0x108D582` |
| Cached synchronous | `0x709459` / `0x70945E` | `0x108C600` / `0x108C632` |
| Direct synchronous | `0x4A23276` / `0x4A2327B` | `0x108C600` / `0x108C632` |

Qualification additionally requires the current world allocator:
`service = *[base + 0xA8256C0]`, allocator `*[service + 0x18]`, one `0x190`-byte
range with zero offset, exact frame ownership and a stable native destination.
The verified wrappers save one register and allocate `0x30` stack bytes; the
producer return is read at `_AddressOfReturnAddress() + 0x40` **only after**
matching the immediate return. This stack offset is not portable.

World packet current matrix/origin: `+0xC0/+0x100`; flags `+0x10C` unchanged;
previous matrix/origin: `+0x120/+0x160`. Only the latter fields change. The world
payload's ring (`+0x78`, vectors `+0xA0/+0xD0`, origins `+0x80`) and GPU cache
(`+0x100`, entry stride `0x50`) explain packing/caching; they are not shared
simulation arrays to rewrite. The upload cache key is destination buffer plus
its opaque allocation identity at `buffer + 0x10`, not a guessed transform owner
or an assumed GPU virtual address. Both qualified native upload methods copy
the private span before returning.

The bounded world/bone cache requires exact native previous/current adjacency.
An adjacent opposite-eye entry selects its saved native previous (`N-2`); a
consistent same-eye entry two renders old can select its current. Repeated
unchanged tokens reuse selection. Repeated changes, resets, identity reuse,
frame gaps, non-finite/discontinuous transforms or full live buckets reject.

**Coverage limit:** these hooks cover the qualified upload paths above. Static
call analysis and visual success do not prove every instanced batch or every
cockpit draw is covered. Direct/instanced callers of the packer remain entries
to audit by their actual upload route. No new complete packet-coverage capture
had been analyzed at the reference commit.

## 9. Avoid the mistakes that prolonged the FH6 investigation

| Mistake | Required correction |
| --- | --- |
| Treating correct camera constants as proof of correct full motion | Verify object, bone and final GPU contributions independently |
| Treating sampled nearby objects as the cockpit | Trace the actual affected draw/upload and record coverage gaps |
| Gating early setup/uploads on a later constants or Render scope | Derive ownership from the verified applied camera and validate later agreement |
| Patching visitors without auditing common packer callers | Enumerate cached, direct, queued and instanced upload routes |
| Cancelling all camera translation for near history | Preserve head/IPD movement while compensating vehicle/base movement |
| Applying generic vector doubling or a second camera correction | Derive interval, scale, sign and contribution contracts first |
| Repeating an instruction patch after a prior startup failure | Preserve the documented data-slot approach unless new evidence warrants another design |
| Treating diagnostic lifetime as harmless | Preserve the prior observer-crash workaround; stop recording independently of production hook/GPU lifetime |

The efficient order is a producer/consumer inventory, a tagged end-to-end capture,
then a narrowly verified repair. Local visual improvement alone is insufficient
reason to declare the inventory complete.

## 10. Updates and eventual automatic discovery

Keep a build fingerprint, a binding manifest and a separate layout/ABI template.
For each binding, save distinctive instruction context, caller/callee relations,
vtable/RTTI ownership, decoded displacements, original slot target and validation
conditions. Short prologues or nearby similar vtables are not sufficient.

After an update, relocate candidates by these structural relations, require an
unambiguous result, and revalidate layout, stack/argument contracts, executable
bounds, lifecycle and observed ownership before enabling writes. Mask relocation
bytes intentionally; do not wildcard semantic instruction changes. Ambiguous or
changed contracts disable the repair pending investigation.

FH6's [existing profile discovery](FH6_UPDATE_ADDRESS_REFRESH.md) covers core
camera/stereo bindings. It does **not** automatically discover the entire N-2
map above. Relocation of unchanged code is a different problem from discovering
a rewritten cache, packet format or rendering path. A future scanner must retain
that distinction rather than silently accepting a similar function.

## 11. Handoff worksheet and completion criteria

Create a checked-in record for each new game/build with this inventory. Use
separate rows for aliases, bypass paths and consumers with different intervals:

| Item | Record |
| --- | --- |
| Build | Package/version, executable fingerprint, module size/base, graphics API |
| Consumer | Shader/pass, resource/viewport, expected interval, motion/depth conventions |
| Producer | Function/vtable/callsite, current/previous field layout and packing |
| Cache | Key/lifetime, advancement/reset point, native interval, invalidation rules |
| Ownership | Exact frame/eye/generation association, worker ordering, queue/fence |
| Binding validation | Signature context, RTTI/call relationships, ABI/layout checks |
| Repair | Selected source, precise writable fields, immutable/private data, fallback |
| Evidence | Capture IDs, contiguous tags, submitted bytes, GPU comparison and uncertainty |
| Coverage | Main/secondary/skinned/instanced/direct paths: verified, irrelevant or unknown |
| Regression | Startup, capture end, cuts, transitions, repeated tokens, AFR/native behavior |

Before calling the repair complete, establish that relevant producers agree on
the interval; actual uploads and final sampled motion confirm it; resource and
camera ownership remain aligned; invalid history resets or falls back; current
data and unrelated modes are preserved; and the user has validated the affected
motions and lifecycle. Clearly retain any unverified paths in the handoff.

Use production builds and the repository's validation policy. Do not add a test
suite or new diagnostic probe merely because this worksheet mentions evidence.
The guide itself is documentation only and performs no discovery or repair.
