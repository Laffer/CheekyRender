# Supplied AFW shader assets

These exact-bytecode matching assets and history shader templates originated
from the user-supplied ClarkCheekyKent/UEVR-ACR-AFW checkout, under
`src/mods/vr/cockpit_shaders`. The replacement-selection implementation is
adapted from that checkout's `AFWCockpitFix.cpp`.

The local `history*-template.ll` variants read a frame-tagged, vehicle-compensated
historical eye pose from the runtime's otherwise unused `CamViewToWorld` matrix
block. This retains historical head movement instead of replacing all camera
translation. Paired color and depth use the same corrected pose. Rebuild the
embedded `AFWHistoryShaders.bin` with `scripts/generate_afw_history_shaders.py`
and an SDK DXC assembler/validator.

The generated `patched42.inc` now preserves the native camera-subtracted motion
classification: stationary pixels remain 1, while moving pixels become 11
(moving with history allowed) instead of being flattened to 1. Native value 10
retains its restricted-history behavior when the moving-history option is off.
The four paired compensation shaders recognize 10/11 as moving. They require
an enabled eye mask before applying the additional vehicle pose; stationary or
unclassified history retains the runtime's ordinary camera reprojection.

`AFWMaskShaders.bin` contains six classification variants per supported runtime.
Their independent moving-history acceptance cutoff selects value 11 only for
moving pixels within 0.5, 1, 2, 5 or 10 game units; outside it they retain native
value 10. The unlimited variant preserves the previous patched mask bytes.
Stationary classification remains unchanged in every variant. Generate this
asset alone with `generate_afw_history_shaders.py --masks-only` and the assembler
arguments described above. Its header is `AFWMASK1`, followed by a 32-bit count
and offset/length pairs, ordered by runtime then cutoff (unlimited last).

Each template has six distance variants: 0.5, 1, 2, 5 and 10 metres, plus no
cutoff. No cutoff bypasses the distance predicate while retaining the moving
classification and eye-mask requirements. It does not enable compensation for
every surface. This remains a rigid vehicle correction, not an independently
moving object's exact transform. The native special value-10 fallback branches
remain bypassed for the new history-allowed value 11, as they were for the old
value-1 override; preserving classification does not itself fix those branches.

Source: https://github.com/ClarkCheekyKent/UEVR-ACR-AFW

The supplied repository LICENSE reads:

Copyright (c) 2022-2025 praydog

All rights reserved.
