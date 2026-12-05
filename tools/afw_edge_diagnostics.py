#!/usr/bin/env python3
"""Offline AFW input/edge diagnostics from CheekyRender F5 pipeline ZIP dumps.

No live hooks, shader modification, or new capture are required. The dump records
native motion at DLSS render resolution, color at both render & output resolution,
its native clip-to-previous transform, and per-dispatch AFW resources.

Usage:
 python tools/afw_edge_diagnostics.py "fh6-21444-pipeline-render43109-876493593(1).zip" --output out-43109
 python tools/afw_edge_diagnostics.py dump.zip --roi 180,40,440,300 --output out-pillar

ROI coordinates are relative to the saved 1024x512 *output* crop, NOT full game
screen. If omitted, examine the whole crop. Requirements: numpy and Pillow.
"""
from __future__ import annotations
import argparse
import csv
import io
import json
from pathlib import Path
import re
import sys
import zipfile
import numpy as np
from PIL import Image, ImageDraw, ImageFont

# DXGI numeric enums. Only explicitly supported formats are decoded.
FORMAT = {
    2: ('<f4', 4),    # R32G32B32A32_FLOAT
    16: ('<f2', 4),   # R16G16B16A16_FLOAT
    26: ('<u4', 1),   # R11G11B10_FLOAT (decoded separately below)
    28: ('u1', 4),    # R8G8B8A8_UNORM
    34: ('<f2', 2),   # R16G16_FLOAT
    39: ('<f4', 1),   # R32_FLOAT
    41: ('<f4', 1),   # R32_FLOAT
    42: ('<u4', 1),   # R32_UINT
    62: ('u1', 1),    # R8_UINT
}
# Correct DXGI constants: 26 is DXGI_FORMAT_R11G11B10_FLOAT, four bytes per pixel.
# We decode it explicitly below instead of mislabeling it as half4.

def r11g11b10_to_float(packed):
    """Decode unsigned 11/11/10 float with five-bit exponent (no sign)."""
    def chan(bits, mantissa_bits):
        man = bits & ((1 << mantissa_bits) - 1)
        exp = (bits >> mantissa_bits) & 31
        normal = (1.0 + man / (1 << mantissa_bits)) * np.exp2(exp.astype(np.float32) - 15)
        subnormal = man.astype(np.float32) * np.exp2(np.float32(1 - 15 - mantissa_bits))
        return np.where(exp == 0, subnormal, np.where(exp == 31, np.inf, normal))
    return np.stack((chan(packed & 0x7ff, 6), chan((packed >> 11) & 0x7ff, 6),
                     chan((packed >> 22) & 0x3ff, 5)), axis=-1).astype(np.float32)

class Dump:
    def __init__(self, zip_path):
        self.path = Path(zip_path)
        self.archive = zipfile.ZipFile(self.path)
        names = self.archive.namelist()
        self.prefix = next(p[:-len('stages.csv')] for p in names if p.endswith('stages.csv'))
        text = self.archive.read(self.prefix + 'stages.csv').decode('utf-8-sig')
        self.header = [v for v in text.splitlines() if v.startswith('#')]
        self.stages = {}
        for row in csv.DictReader(io.StringIO('\n'.join(v for v in text.splitlines() if not v.startswith('#')))):
            row = {k: (int(v) if k not in ('label',) else v) for k,v in row.items()}
            self.stages[int(row['order'])] = row
        self.member = {}
        for n in names:
            if not n.startswith(self.prefix): continue
            base = n[len(self.prefix):]
            m = re.match(r'^(\d{3})-.*\.(bin|bmp)$', base)
            if m: self.member[(int(m.group(1)),m.group(2))] = n

    def binary(self, n):
        return self.archive.read(self.member[(n,'bin')])

    def array(self, n):
        row = self.stages[n]
        fmt = row['format'];h=row['height'];w=row['width']
        if fmt not in FORMAT or h < 1 or w < 1: raise ValueError(f'stage {n} cannot decode format {fmt}')
        dtype, nch = FORMAT[fmt]
        if fmt == 26:
            raw = np.frombuffer(self.binary(n),'<u4')
            if raw.size!=w*h: raise ValueError(f'stage {n}: bad packed R11G11B10 size')
            return r11g11b10_to_float(raw.reshape(h,w))
        a = np.frombuffer(self.binary(n),dtype)
        if a.size != h*w*nch: raise ValueError(f'stage {n}: size mismatch; format={fmt} expected={h*w*nch} got={a.size}')
        return a.reshape(h,w,nch)

    def image(self,n):
        return Image.open(io.BytesIO(self.archive.read(self.member[(n,'bmp')]))).convert('RGB')


def gradients(a):
    """Central pixel gradient, with one-sided differences at edges."""
    a = np.asarray(a,dtype=np.float32)
    gx = (np.roll(a,-1,axis=1)-np.roll(a,1,axis=1)) * 0.5
    gy = (np.roll(a,-1,axis=0)-np.roll(a,1,axis=0)) * 0.5
    gx[:,0]=a[:,1]-a[:,0];gx[:,-1]=a[:,-1]-a[:,-2]
    gy[0]=a[1]-a[0];gy[-1]=a[-1]-a[-2]
    return np.hypot(gx,gy)


def luminance(a):
    a = a.astype(np.float32)
    return a[...,:3] @ np.array([0.2126,0.7152,0.0722],dtype=np.float32)


def normimage(a, upper=None):
    a=np.nan_to_num(a.astype(np.float32),nan=0,posinf=0,neginf=0)
    upper=float(np.percentile(a,99)) if upper is None else upper
    return np.uint8(np.clip(a/max(upper,1e-10)*255,0,255))


def heatmap(a, upper=None):
    norm=normimage(a,upper).astype(np.float32)/255
    # Readable hot/cold mapping with zero values dark; no plot dependencies.
    r=np.clip(3*norm,0,1);g=np.clip(3*norm-1,0,1);b=np.clip(3*norm-2,0,1)
    return Image.fromarray(np.uint8(np.stack([r,g,b],axis=-1)*255),'RGB')


def centerbox(r,shape):
    h,w=shape
    if r is None:return (0,0,w,h)
    l,t,bw,bh=[int(x) for x in r.split(',')]
    if l<0 or t<0 or bw<1 or bh<1 or l+bw>w or t+bh>h:raise ValueError(f'ROI {r} outside output crop {w}x{h}')
    return (l,t,l+bw,t+bh)


def down_roi(roi,color,depth):
    # Crops are in the central normalized full-image coordinates; don't assume
    # the image uses the same pixel origin/scale when converting regions.
    x0,y0,x1,y1=roi
    cw,ch=color['full_width'],color['full_height']
    dw,dh=depth['full_width'],depth['full_height']
    def cv(x, offset, full, dst_offset, dst_full):
        return (offset+x)*dst_full/full-dst_offset
    l=int(np.floor(cv(x0,color['left'],cw,depth['left'],dw)))
    r=int(np.ceil(cv(x1,color['left'],cw,depth['left'],dw)))
    t=int(np.floor(cv(y0,color['top'],ch,depth['top'],dh)))
    b=int(np.ceil(cv(y1,color['top'],ch,depth['top'],dh)))
    return (max(0,l),max(0,t),min(depth['width'],r),min(depth['height'],b))


def robust_stats(a,valid):
    values=a[valid]
    if not values.size:return {'count':0}
    values=values[np.isfinite(values)]
    if not values.size:return {'count':0}
    return {'count':int(values.size),'median':float(np.median(values)), 'p90':float(np.percentile(values,90)),
            'p99':float(np.percentile(values,99)),'under_1px':float(np.mean(values<1))}


def run(args):
    d=Dump(args.zip)
    out=Path(args.output);out.mkdir(parents=True,exist_ok=True)
    required=[18,19,20,21,22,27,42,53,59,71,77,90,96,108,114,134,139,140]
    missing=[i for i in required if (i,'bin') not in d.member]
    if missing:raise ValueError('Missing mandatory stages: '+str(missing))
    color=d.stages[42];native=d.stages[18];full_depth=d.stages[19]
    box=centerbox(args.roi,(color['height'],color['width']))
    nb=down_roi(box,color,native)
    x0,y0,x1,y1=nb
    if x1<=x0 or y1<=y0:raise ValueError('ROI maps to empty native region')
    roi=np.zeros((native['height'],native['width']),dtype=bool);roi[y0:y1,x0:x1]=True
    # Query 1: correct motion vector scale / frame registration.
    motion=d.array(18)[...,:2].astype(np.float32)
    z=d.array(27)[...,0].astype(np.float32)
    M=np.frombuffer(d.binary(22),'<f4').reshape(4,4)
    scale=np.frombuffer(d.binary(21),'<f4')
    if scale.size!=2: raise ValueError('Native MV scale must contain two floats')
    hh,ww=z.shape; gy,gx=np.indices((hh,ww))
    # Full-image native UV, not local cropped UV. This is essential.
    u=(native['left']+gx+.5)/native['full_width']
    v=(native['top']+gy+.5)/native['full_height']
    pos=np.stack((2*u-1,1-2*v,z,np.ones_like(z)),axis=-1).astype('float32')
    prev=(pos.reshape(-1,4)@M).reshape(pos.shape)
    with np.errstate(divide='ignore',invalid='ignore'):
        prev_uv=np.stack((prev[...,0]/prev[...,3]*.5+.5,
                          -prev[...,1]/prev[...,3]*.5+.5),axis=-1)
    uv=np.stack((u,v),axis=-1)
    expected_px=(prev_uv-uv)*np.array([native['full_width'],native['full_height']])
    actual_px=motion*scale*np.array([native['full_width'],native['full_height']])
    error=np.linalg.norm(expected_px-actual_px,axis=-1)
    finite=np.isfinite(expected_px).all(axis=-1) & np.isfinite(motion).all(axis=-1) & (np.abs(prev[...,3])>1e-6) & (z>1e-7) & (z<1)
    sel=finite&roi
    report={'capture':str(d.path.name),'capture_header':d.header,'roi_output_xyxy':box,'roi_native_xyxy':nb,
      'motion_vector':{'native_size':[ww,hh], 'full_native_size':[native['full_width'],native['full_height']],
                       'stored_motion_scale':scale.tolist(),'units':'native-render pixels',
                       'camera_only_discrepancy':robust_stats(error,sel),
                       'note':'Large differences can be valid independent object motion, not necessarily a bad vector.'},
      'stages':{},'depth_and_color':{}}
    # Separate encoding/scale errors from moving vehicles: report region-wise metrics.
    motion_levels=[0.25,1,2,5,10]
    report['motion_vector']['error_threshold_counts']={str(k):int(np.count_nonzero(sel&(error>k))) for k in motion_levels}
    report['motion_vector']['median_predicted_camera_motion_px']=[float(np.median(expected_px[...,k][sel])) for k in (0,1)]
    report['motion_vector']['median_captured_motion_px']=[float(np.median(actual_px[...,k][sel])) for k in (0,1)]
    heatmap(error).resize((ww*2,hh*2),Image.Resampling.NEAREST).save(out/'01_motion_vs_camera_error.png')
    # Query 2: depth edges against the *render input* and post-DLSS output.
    # Stage 20 (R11G11B10) and stage 27 (R32) share native coordinates.
    c_in=d.array(20)
    # The dump includes three independently acquired depth copies. For this
    # capture version they should contain exactly the same depth texels.
    depth0=d.array(19)[...,0]   # full source texture, not central crop
    depth1=d.array(31)[...,0]   # actual DLSS depth, full source texture
    source_depth_row=d.stages[19]
    lo= native['left']-source_depth_row['left'];top=native['top']-source_depth_row['top']
    original_depth=depth0[top:top+hh,lo:lo+ww]
    dlss_depth=depth1[top:top+hh,lo:lo+ww]
    if original_depth.shape != z.shape or dlss_depth.shape != z.shape: raise ValueError('Depth crop alignment mismatch')
    depth_different=float(np.mean(np.abs(original_depth-z)>1e-6))
    dlss_different=float(np.mean(np.abs(original_depth-dlss_depth)>1e-6))
    if c_in.shape[:2] != z.shape:raise ValueError(f'Input RGB {c_in.shape} and native depth {z.shape} do not have matching crops')
    input_luma=np.log1p(np.clip(luminance(c_in),0,1e8))
    native_out=np.asarray(d.image(42)).astype(np.float32)/255
    # Output pixels are 2x the native size in this dump. Align using full UV; crop offsets must agree.
    assert abs(color['full_width']/native['full_width']-2)<0.01, 'Expected 2x output for this diagnostic; inspect scaling explicitly'
    assert abs(color['full_height']/native['full_height']-2)<0.01, 'Expected 2x output for this diagnostic; inspect scaling explicitly'
    out_small=np.log1p(np.clip(luminance(native_out.reshape(hh,2,ww,2,3).mean(axis=(1,3))),0,1e8))
    dc=gradients(input_luma); dl=gradients(out_small)
    # Reversed Z: log depth emphasizes proportional depth discontinuities.
    dz=gradients(np.log(np.maximum(z,1e-9)))
    def edge_binary(a, domain, fraction=.10):
        v=a[domain & np.isfinite(a)]
        threshold=float(np.quantile(v,1-fraction)) if len(v) else float('inf')
        return (a>=threshold)&np.isfinite(a),threshold
    ce,ct=edge_binary(dc,roi); de,dt=edge_binary(dz,roi); oe,ot=edge_binary(dl,roi)
    # Euclidean 1-pixel dilation using fixed offsets, no scipy required.
    def dilate(mask,rad=1):
        padded=np.pad(mask,rad,mode='constant')
        h,w=mask.shape; o=np.zeros_like(mask)
        for y in range(-rad,rad+1):
            for x in range(-rad,rad+1):
                if x*x+y*y<=rad*rad:o |= padded[rad+y:rad+y+h,rad+x:rad+x+w]
        return o
    de_near=dilate(de,1)
    # Detect a systematic input/color-vs-depth pixel offset separately from
    # ordinary edge aliasing. A zero-offset maximum is expected for correctly
    # aligned geometry, but a nonzero maximum is only a lead, not a proof.
    def edge_alignment_shift(target):
        scores=[]
        safe=roi.copy();safe[:3,:]=False;safe[-3:,:]=False
        safe[:,:3]=False;safe[:,-3:]=False
        for dy in range(-3,4):
            for dx in range(-3,4):
                shifted=np.roll(np.roll(target,dy,axis=0),dx,axis=1)
                s=float(np.mean(shifted[de&safe])) if (de&safe).any() else 0.
                scores.append((s,dx,dy))
        best=max(scores,key=lambda t:t[0])
        at_zero=next(a for a,dx,dy in scores if dx==0 and dy==0)
        return {'best_offset_xy_native_pixels':[best[1],best[2]],'zero_offset_edge_agreement':at_zero,
                'best_offset_edge_agreement':best[0], 'gain_over_zero':best[0]-at_zero}
    shift_native=edge_alignment_shift(dilate(ce,1))
    shift_dlss=edge_alignment_shift(dilate(oe,1))
    report['depth_and_color']={
        'color_depth_shift_native':shift_native,'color_depth_shift_post_dlss':shift_dlss,
        'fraction_depth_texels_different_native_vs_afw_processed':depth_different,
        'fraction_depth_texels_different_native_vs_dlss_actual':dlss_different,
        'input_color_and_depth_native_resolution':[ww,hh], 'dlss_output_crop_resolution':[color['width'],color['height']],
        'resolution_ratio':[color['full_width']/native['full_width'],color['full_height']/native['full_height']],
        'edge_thresholds':{'native_color':ct,'dlss_downsampled_color':ot,'log_depth':dt},
        'depth_edges_within_1px_of_native_color_edge_fraction':float(np.mean(dilate(ce,1)[de&roi])) if (de&roi).any() else None,
        'native_color_edges_within_1px_of_depth_edge_fraction':float(np.mean(de_near[ce&roi])) if (ce&roi).any() else None,
        'dlss_color_edges_within_1px_of_depth_edge_fraction':float(np.mean(de_near[oe&roi])) if (oe&roi).any() else None,
        'explanation':'These are aggregate correlations, NOT proof that a specific depth edge is wrong. Inspect overlay images for A-pillar geometry.'}
    rgb=np.zeros((hh,ww,3),np.uint8)
    rgb[ce,0]=255; rgb[de,1]=255; rgb[oe,2]=255
    Image.fromarray(rgb).resize((ww*2,hh*2),Image.Resampling.NEAREST).save(out/'02_edge_alignment_rgb.png')
    # Exact depth+motion around strongest near-field discontinuities, to aid a follow-up pixel trace.
    # The columns are raw values, deliberately not estimated world distances.
    color_out_box=np.asarray(d.image(42));
    edge_ix=np.flatnonzero((de&roi&np.isfinite(error)).ravel())
    if len(edge_ix)>0:
        keep=np.argsort(dz.ravel()[edge_ix])[-min(250,len(edge_ix)):]
        edge_ix=edge_ix[keep]
    with (out/'03_depth_edge_probes.csv').open('w',newline='') as f:
        writer=csv.writer(f);writer.writerow(['native_x','native_y','output_x','output_y','raw_reversed_z','depth_log_grad',
               'native_color_log_grad','dlss_color_log_grad','motion_x_native_px','motion_y_native_px',
               'camera_pred_x_native_px','camera_pred_y_native_px','motion_camera_residual_px'])
        for idx in edge_ix:
            yy0,xx0=np.unravel_index(idx,z.shape)
            # Center-point map to output crop coordinates.
            ox=(native['left']+xx0+.5)*color['full_width']/native['full_width']-color['left']-.5
            oy=(native['top']+yy0+.5)*color['full_height']/native['full_height']-color['top']-.5
            writer.writerow([xx0,yy0,round(ox,2),round(oy,2),float(z[yy0,xx0]),float(dz[yy0,xx0]),
                 float(dc[yy0,xx0]),float(dl[yy0,xx0]),float(actual_px[yy0,xx0,0]),float(actual_px[yy0,xx0,1]),
                 float(expected_px[yy0,xx0,0]),float(expected_px[yy0,xx0,1]),float(error[yy0,xx0])])
    # Query 3: identify which pass alters the existing source and whether later passes fill exact-zero pixels.
    final_reconstructed=next((i for i,r in d.stages.items() if r['label']=='afw-final-reconstructed-eye'),None)
    final_native=next((i for i,r in d.stages.items() if r['label']=='afw-final-native-eye'),None)
    if final_reconstructed is None or final_native is None: raise ValueError('Cannot locate exact final eye labels')
    trace=[53,59,71,77,90,96,108,114,134,final_reconstructed]
    images={n:np.asarray(d.image(n)).astype('int16') for n in set(trace)}
    l,t,r,b=box
    steps=[(53,59),(59,71),(71,77),(90,96),(96,108),(108,114),(77,134),(114,134),(134,final_reconstructed)]
    for n in trace:
        im=images[n][t:b,l:r,:]
        zeros=(im==0).all(axis=-1)
        report['stages'][str(n)]={'label':d.stages[n]['label'], 'black_rgb_fraction':float(np.mean(zeros)),
            'warning':'Black RGB may be legitimate; this is not by itself proof of an unfilled warp hole.'}
    report['stage_differences']=[]
    for a,b in steps:
        delta=np.abs(images[a][t:b,l:r]-images[b][t:b,l:r])
        report['stage_differences'].append({'from':a,'to':b,'mean_abs_rgb':float(np.mean(delta)),
                 'pixels_changed_over_15_fraction':float(np.mean(np.max(delta,axis=-1)>15)),
                 'pixels_changed_over_25_fraction':float(np.mean(np.max(delta,axis=-1)>25))})
    # Reproducible visual stage strip with identical ROI and labels.
    cuts=[(53,'History source N-1'),(59,'History pass04 output'),(77,'History pass06 cleaned'),
          (96,'Current-eye pass08'),(114,'Current-eye pass10'),(final_reconstructed,'Final reconstructed')]
    thumb_w=min(600,(r-l)*2);thumb_h=int((b-t)*thumb_w/max(1,r-l));bar=27
    mosaic=Image.new('RGB',(2*thumb_w,3*(thumb_h+bar)),(20,20,22));draw=ImageDraw.Draw(mosaic)
    for i,(stage,label) in enumerate(cuts):
        xx=(i%2)*thumb_w;yy=(i//2)*(thumb_h+bar)
        im=d.image(stage).crop(box).resize((thumb_w,thumb_h))
        mosaic.paste(im,(xx,yy+bar));draw.text((xx+5,yy+6),f'{stage}: {label}',fill='white')
    mosaic.save(out/'04_afw_pass_sequence.jpg',quality=93)
    # Dump metadata and limitations, to prevent falsely equating opposite native eye and reconstructed eye.
    report['final_eye_stage_mapping']={'native':final_native,'reconstructed':final_reconstructed}
    report['history_class_mask']={}
    if (55,'bin') in d.member:
        v=d.array(55)[...,0].astype(np.uint8)
        ids,ct=np.unique(v,return_counts=True)
        report['history_class_mask']={str(k):int(n) for k,n in zip(ids,ct)}
    report['interpretation_limits']=[
       'Camera-only residual is not a ground-truth motion-error measure on independently moving objects.',
       'AFW final reconstructed and current native output are opposite eyes; do not compare them pixel-wise for correctness.',
       'Depth edge correlation is a screen-space diagnostic, not a per-surface depth correspondence proof.',
       'Stage 53 and 59 have different full texture extents in some captures; comparison is approximate within saved central crop.',
       'Raw readback cannot reveal exact executed shader branches/texture filter footprints without a replay or additional shader instrumentation.',
       'Color input and depth/velocity are naturally lower resolution in DLSS Performance; that alone does not indicate a bug.'
    ]
    (out/'report.json').write_text(json.dumps(report,indent=2,allow_nan=False)+'\n')
    print(f'AFW edge diagnostic: {d.path.name}  ROI={box}  NativeROI={nb}')
    mv=report['motion_vector']['camera_only_discrepancy']
    print(f'Motion residual vs camera-only: median={mv.get("median",float("nan")):.3f}px p90={mv.get("p90",float("nan")):.3f}px; scale={scale.tolist()}')
    dc=report['depth_and_color']
    print(f'Depth copies differing: AFW={dc["fraction_depth_texels_different_native_vs_afw_processed"]:.1%}, DLSS={dc["fraction_depth_texels_different_native_vs_dlss_actual"]:.1%}')
    print(f'Depth-edge agreement (1 native pixel): native color={dc["depth_edges_within_1px_of_native_color_edge_fraction"]:.3f} DLSS output={dc["dlss_color_edges_within_1px_of_depth_edge_fraction"]:.3f}')
    print(f'Best color/depth edge shifts (native pixels): input={dc["color_depth_shift_native"]["best_offset_xy_native_pixels"]}, postDLSS={dc["color_depth_shift_post_dlss"]["best_offset_xy_native_pixels"]}; these are diagnostic, not proofs')
    for x in report['stage_differences']: print(f'  pass {x["from"]}->{x["to"]}: changed>15={x["pixels_changed_over_15_fraction"]:.1%}')
    print('Files:',out.resolve())
    return report


def main():
    p=argparse.ArgumentParser(description=__doc__,formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('zip',help='CheekyRender full F5 pipeline dump ZIP')
    p.add_argument('--output',default='afw-edge-diagnostic',help='Output folder')
    p.add_argument('--roi',help='Optional output-crop ROI x,y,width,height, e.g. 140,30,500,320')
    a=p.parse_args()
    try:run(a)
    except (ValueError,KeyError,FileNotFoundError,AssertionError) as e:
        p.error(str(e))
if __name__=='__main__':main()
