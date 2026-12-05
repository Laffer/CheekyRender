# PureDark AFW 2026-08-21 shader layout

These exact original shader bytes come from the user-supplied PDAFWPlugin.dll
with SHA-256 `ee176d3218cd76fa76db15100886672e28478e4831370dd5902e5df8f3a8c85e`.
The date identifies its PE build timestamp; its reported version is still
1.0.0.0. Original shader assets retain PureDark's MIT license attribution.

The runtime shader identities map to our existing correction roles:

| Role | Legacy shader | This runtime |
| --- | --- | --- |
| Moving-object classification | 42 | 43 |
| Packed history depth | 47 | 48 |
| UE velocity history color | 50 | 51 |
| Ordinary history color | 51 | 52 |
| Paired history color/depth | 52 | 53 |

The selected original shaders have the same reconstruction arithmetic after
constant-buffer remapping. The new runtime's occlusion and final-resolve
changes remain in its original, unmodified shaders.

`scripts/generate_afw_history_shaders.py` derives the new corrections from the
same legacy LLVM templates. The first 24 matrices retain their layout. The
unused UIEye block is removed, moving CamViewToWorld from matrix registers
124-127 to 100-103. Parameters move from matrix registers 144-152 to a separate
b0,space1 buffer at registers 0-8. Both metadata and DXIL 6.6 handle annotations
use the new buffer sizes (1920 and 136 bytes).

The port retains classification 11 for allowed moving-object history,
head-preserving vehicle compensation, paired depth/color projection, all six
distance choices, and the optional N-1 traffic guide. Public camera/motion
inputs, frame/eye tagging and native history repairs are unchanged. The shared
root signature retains the guide's t0,space1 descriptor table at root index 1.

The `AFWHRNG3` resource stores 96 history variants in
runtime/traffic/shader/cutoff order: legacy first, then this runtime. Exact
original byte matching selects the appropriate replacement set. Both DLL
versions remain supported; unknown shader bytecode is left untouched.

Runtime status reports the last completed AFW GPU duration, with the DLL
warp duration in parentheses. Total includes guide generation, native color
staging, the DLL evaluation, and any eye-output copies. Quality-capture readback
and timestamp resolve overhead are outside the measurement. Four timestamp
queries per fenced input slot are read only after GPU retirement, with no added
CPU/GPU wait or per-frame timing log.

To regenerate with the local production assembler:

```powershell
python scripts/generate_afw_history_shaders.py build/afw-history-assembler.exe `
    build/dxc-1.9/bin/x64/dxcompiler.dll --runtime-dll path/to/PDAFWPlugin.dll
```

Configure `XRFB_AFW_RUNTIME_DLL` to this supplied DLL to bundle it alongside
CheekyRender. The backend file itself is copied without modification. Restart
the game through the rebuilt launcher to load both the new proxy and backend.
