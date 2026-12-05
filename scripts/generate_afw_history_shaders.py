"""Assemble/validate the AFW classification and paired history shaders.

Usage: python scripts/generate_afw_history_shaders.py DXIL_ASSEMBLER [DXCOMPILER_DLL]
       [--runtime-dll PDAFWPlugin.dll]
The assembler must accept input.ll output.dxbc [dxcompiler.dll].
"""

from pathlib import Path
from itertools import product
import argparse
import hashlib
import re
import struct
import subprocess
import tempfile


def split_constants(ir, shader):
    """Port the existing corrections to PureDark's 2026-08-21 layout.

    Its first 24 matrices are unchanged. UIEye was removed, Cam moved down
    six matrices, and the trailing parameters now occupy b0,space1. Keep
    arithmetic, moving classification, head-preserving pose and traffic
    projection identical to the legacy templates.
    """
    matrix_type = "%hostlayout.matrices = type { " + ", ".join(
        ["[4 x <4 x float>]"] * 30) + " }"
    params_type = "%pd.params = type { " + ", ".join(
        ["<4 x float>", "<2 x float>"] + ["<4 x float>"] * 3 +
        ["float"] * 2 + ["i32"] * 12) + " }"
    ir, count = re.subn(r"^%hostlayout\.matrices = type \{[^\n]+\}",
        matrix_type + "\n" + params_type, ir, flags=re.M)
    if count != 1:
        raise ValueError(f"Shader {shader}: expected one matrix declaration")
    cb = {42: 5, 47: 10, 50: 11, 51: 9, 52: 12}[shader]
    load = re.compile(
        rf"(cbufferLoadLegacy\.\w+\(i32 59, %dx.types.Handle )%{cb}, i32 (\d+)\)")

    def remap(match):
        register = int(match[2])
        if 96 <= register < 120:
            raise ValueError(f"Shader {shader}: unexpected UIEye matrix read")
        if register >= 144:
            return f"{match[1]}%pd_params, i32 {register - 144})"
        if register >= 120:
            register -= 24
        return f"{match[1]}%{cb}, i32 {register})"

    ir = load.sub(remap, ir)
    if shader == 47:
        handle = (
            "  %pd_params_binding = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 1, i8 2 }, i32 0, i1 false)\n"
            "  %pd_params = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %pd_params_binding, %dx.types.ResourceProperties { i32 13, i32 136 })\n")
        ir = ir.replace("i32 13, i32 2440", "i32 13, i32 1920")
    else:
        handle = "  %pd_params = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 1, i32 0, i1 false)\n"
    ir = ir.replace("define void @main() {\n", "define void @main() {\n" + handle, 1)
    matrix_meta = re.search(r"^!(\d+) = !\{i32 0, %hostlayout\.matrices\*[^\n]+i32 2440, null\}", ir, re.M)
    if not matrix_meta:
        raise ValueError(f"Shader {shader}: matrix resource metadata changed")
    ir = ir.replace(matrix_meta[0], matrix_meta[0].replace("i32 2440", "i32 1920"))
    params_meta = max(map(int, re.findall(r"^!(\d+) =", ir, re.M))) + 1
    ir, count = re.subn(rf"^!(\d+) = !\{{!{matrix_meta[1]}\}}$",
        lambda m: f"!{m[1]} = !{{!{matrix_meta[1]}, !{params_meta}}}", ir, flags=re.M)
    if count != 1:
        raise ValueError(f"Shader {shader}: cbuffer resource list changed")
    ir += f'\n!{params_meta} = !{{i32 1, %pd.params* undef, !"", i32 1, i32 0, i32 1, i32 136, null}}\n'
    # Comments in the legacy disassembly describe obsolete offsets. Retain
    # only the actual LLVM module in the generated port to avoid ambiguity.
    return "; PureDark 2026-08-21 bindings; original corrections retained.\n" + "\n".join(
        line for line in ir.splitlines() if not line.startswith(";")) + "\n"


def extract_runtime(path, root):
    """Embed exact shader identities from the supported, user-supplied DLL."""
    data = path.read_bytes()
    expected = "ee176d3218cd76fa76db15100886672e28478e4831370dd5902e5df8f3a8c85e"
    if hashlib.sha256(data).hexdigest() != expected:
        raise ValueError("Unsupported AFW DLL: shader layout must be reviewed before porting")
    shaders, offset = [], 0
    while (offset := data.find(b"DXBC", offset)) >= 0:
        size, chunks = struct.unpack_from("<II", data, offset + 24)
        if 32 <= size <= len(data) - offset and 0 < chunks <= 32:
            shaders.append(data[offset:offset + size])
        offset += 4
    if len(shaders) != 55:
        raise ValueError("Expected 55 shader entries in the supported AFW DLL")
    destination = root / "pd20260821"
    destination.mkdir(exist_ok=True)
    for index in (43, 48, 51, 52, 53):
        write_include(destination / f"original{index}.inc",
            f"original_shader{index}_pd20260821", shaders[index])


def write_include(path, name, blob):
    rows = [",".join(str(value) for value in blob[i:i + 24]) + ","
        for i in range(0, len(blob), 24)]
    path.write_text(f"inline constexpr unsigned char {name}[] = {{\n" +
        "\n".join(rows) + "\n};\n")


def traffic_consumer(ir, shader):
    """Use one point-sampled destination NDC guide for both color and depth.

    The t0,space1 UI table is unused with hudless=true. This shader is selected
    only when that recorded dispatch has a valid guide binding. Do not enable
    an optional descriptor through mutable camera upload constants.
    """
    cb, handle, coord, values, block = {
        47: (10, 5, (52, 53), (312, 313, 319), 258),
        50: (11, 6, (28, 29), (283, 284, 302), 233),
        51: (9, None, (25, 26), (296, 297, 303), 242),
        52: (12, 7, (55, 56), (308, 309, 327), 258),
    }[shader]
    x, y, z = values
    end = re.search(rf"^  %{y} = fdiv[^\n]+\n", ir, re.M)
    if not end:
        raise ValueError(f"Shader {shader}: history projection changed")
    before, after = ir[:end.end()], ir[end.end():]
    # The original block now terminates at a guarded guide read. Keep the
    # original numeric SSA slots and update successor phi predecessor names.
    after = after.replace(f", %{block} ]", ", %traffic_join ]")
    after = re.sub(rf"%{x}\b", "%traffic_x", after)
    after = re.sub(rf"%{y}\b", "%traffic_y", after)
    depth_end = re.search(rf"^  %{z} = fdiv[^\n]+\n", after, re.M)
    if not depth_end:
        raise ValueError(f"Shader {shader}: history depth projection changed")
    after = (after[:depth_end.end()] +
        f"  %traffic_depth = select i1 %traffic_valid, float %traffic_gz, float %{z}\n" +
        re.sub(rf"%{z}\b", "%traffic_depth", after[depth_end.end():]))
    resource = ""
    if shader == 51:
        resource = "  %traffic_handle = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 3, i32 0, i1 false)\n"
        ir_srv = '!24 = !{i32 3, %"class.Texture2D<vector<float, 4> >"* undef, !"", i32 1, i32 0, i32 1, i32 2, i32 0, !7}\n'
        after = after.replace("!5 = !{!6, !8, !9}", "!5 = !{!6, !8, !9, !24}") + ir_srv
    elif shader == 47:
        resource = f"  %traffic_handle = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %{handle}, %dx.types.ResourceProperties {{ i32 2, i32 1033 }})\n"
    else:
        resource = f"  %traffic_handle = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 3, i32 0, i1 false)\n"
    read = f"""  %traffic_history_cb = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %{cb}, i32 150)
  %traffic_history = extractvalue %dx.types.CBufRet.i32 %traffic_history_cb, 2
  %traffic_previous = icmp ne i32 %traffic_history, 0
  br i1 %traffic_previous, label %traffic_sample, label %traffic_join

traffic_sample:
{resource}  %traffic_dims = call %dx.types.Dimensions @dx.op.getDimensions(i32 72, %dx.types.Handle %traffic_handle, i32 0)
  %traffic_width = extractvalue %dx.types.Dimensions %traffic_dims, 0
  %traffic_height = extractvalue %dx.types.Dimensions %traffic_dims, 1
  %traffic_fw = uitofp i32 %traffic_width to float
  %traffic_fh = uitofp i32 %traffic_height to float
  %traffic_px = fmul fast float %{coord[0]}, %traffic_fw
  %traffic_py = fmul fast float %{coord[1]}, %traffic_fh
  %traffic_ix = fptoui float %traffic_px to i32
  %traffic_iy = fptoui float %traffic_py to i32
  %traffic_value = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %traffic_handle, i32 0, i32 %traffic_ix, i32 %traffic_iy, i32 undef, i32 undef, i32 undef, i32 undef)
  %traffic_sx = extractvalue %dx.types.ResRet.f32 %traffic_value, 0
  %traffic_sy = extractvalue %dx.types.ResRet.f32 %traffic_value, 1
  %traffic_sz = extractvalue %dx.types.ResRet.f32 %traffic_value, 2
  %traffic_sw = extractvalue %dx.types.ResRet.f32 %traffic_value, 3
  %traffic_ok = fcmp fast oeq float %traffic_sw, 1.000000e+00
  br label %traffic_join

traffic_join:
  %traffic_valid = phi i1 [ false, %{block} ], [ %traffic_ok, %traffic_sample ]
  %traffic_gx = phi float [ 0.000000e+00, %{block} ], [ %traffic_sx, %traffic_sample ]
  %traffic_gy = phi float [ 0.000000e+00, %{block} ], [ %traffic_sy, %traffic_sample ]
  %traffic_gz = phi float [ 0.000000e+00, %{block} ], [ %traffic_sz, %traffic_sample ]
  %traffic_x = select i1 %traffic_valid, float %traffic_gx, float %{x}
  %traffic_y = select i1 %traffic_valid, float %traffic_gy, float %{y}
"""
    result = before + read + after
    result = result.replace("define void @main()", "%dx.types.Dimensions = type { i32, i32, i32, i32 }\n\ndefine void @main()", 1)
    result = result.replace("attributes #0", "declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32) #1\n\nattributes #0", 1)
    return result


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("assembler", type=Path)
parser.add_argument("dxcompiler", nargs="?", type=Path)
parser.add_argument("--runtime-dll", type=Path,
    help="Extract signatures from the supported PureDark 2026-08-21 DLL")
parser.add_argument("--masks-only", action="store_true",
    help="Rebuild distance-limited classification assets without rebuilding history assets")
args = parser.parse_args()
root = Path(__file__).resolve().parents[1] / "src/hook/afw_shaders"
assembler = args.assembler.resolve()
compiler_args = [str(args.dxcompiler.resolve())] if args.dxcompiler else []
if args.runtime_dll:
    extract_runtime(args.runtime_dll, root)
blobs = []
mask_blobs = []
with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "shader.ll"
    output = Path(work) / "shader.dxbc"
    for runtime in (0, 1):
        for cutoff in (0.5, 1.0, 2.0, 5.0, 10.0, None):
            mask_ir = (root / "mask42-template.ll").read_text()
            if cutoff is not None:
                store = "  call void @dx.op.textureStore.i32(i32 67, %dx.types.Handle %1, i32 %6, i32 %7, i32 undef, i32 11, i32 11, i32 11, i32 11, i8 15)"
                if mask_ir.count(store) != 1:
                    raise ValueError("Expected one moving-object classification store")
                # The same source depth and projection used by the native classifier.
                replacement = (
                    f"  %moving_within_cutoff = fcmp fast olt float %155, {cutoff:.6e}\n"
                    "  %moving_history_mask = select i1 %moving_within_cutoff, i32 11, i32 10\n" +
                    store.replace("i32 11", "i32 %moving_history_mask"))
                mask_ir = mask_ir.replace(store, replacement)
            if runtime:
                mask_ir = split_constants(mask_ir, 42)
            source.write_text(mask_ir)
            subprocess.run([str(assembler), str(source), str(output), *compiler_args], check=True)
            mask_blobs.append(output.read_bytes())
            if cutoff is None:
                write_include(root / ("pd20260821/patched43.inc" if runtime else "patched42.inc"),
                    "patched_shader43_pd20260821" if runtime else "patched_shader42", output.read_bytes())
    for runtime, traffic, shader in ([] if args.masks_only else product((0, 1), (False, True), (47, 50, 51, 52))):
        template = (root / f"history{shader}-template.ll").read_text()
        if traffic:
            template = traffic_consumer(template, shader)
        if runtime:
            template = split_constants(template, shader)
        for cutoff in (0.5, 1.0, 2.0, 5.0, 10.0, None):
            ir, count = re.subn(
                r"(%near_distance = )fcmp fast olt float (%\d+), 1\.000000e\+00",
                lambda match: match[1] + (
                    "icmp eq i32 0, 0" if cutoff is None else
                    f"fcmp fast olt float {match[2]}, {cutoff:.6e}"
                ),
                template,
            )
            if count != 1:
                raise ValueError(f"Shader {shader}: expected one nearby cutoff")
            source.write_text(ir)
            subprocess.run(
                [str(assembler), str(source), str(output), *compiler_args],
                check=True,
            )
            blobs.append(output.read_bytes())

def pack(path, magic, shaders):
    offset = 12 + len(shaders) * 8
    entries = []
    for blob in shaders:
        entries.append(struct.pack("<II", offset, len(blob)))
        offset += len(blob)
    path.write_bytes(magic + struct.pack("<I", len(shaders)) +
        b"".join(entries) + b"".join(shaders))

pack(root / "AFWMaskShaders.bin", b"AFWMASK1", mask_blobs)
if not args.masks_only:
    pack(root / "AFWHistoryShaders.bin", b"AFWHRNG3", blobs)
print(f"Packed {len(mask_blobs)} classified masks and {len(blobs)} paired history shaders")
