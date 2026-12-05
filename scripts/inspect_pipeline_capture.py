"""Visualize an explicitly requested F5 capture offline; never runs in-game."""
import argparse
import csv
from pathlib import Path
import numpy as np
from PIL import Image


def normalize(values):
    values = np.asarray(values, dtype=np.float64)
    finite = np.isfinite(values)
    samples = values[finite]
    if not samples.size:
        return np.zeros(values.shape, dtype=np.uint8)
    lo, hi = np.percentile(samples, [1, 99])
    scaled = np.zeros(values.shape)
    if hi > lo:
        scaled[finite] = (values[finite] - lo) / (hi - lo)
    return (np.clip(scaled, 0, 1) * 255).astype(np.uint8)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder', type=Path)
    args = parser.parse_args()
    out = args.folder / 'previews'
    out.mkdir(exist_ok=True)
    with (args.folder / 'stages.csv').open() as stream:
        rows = list(csv.DictReader(line for line in stream if not line.startswith('#')))
    report = []
    for row in rows:
        w, h, fmt = (int(row[k]) for k in ('width', 'height', 'format'))
        if not w or not h or row['saved'] != '1':
            continue
        label = f"{int(row['order']):03d}-{row['label']}"
        raw = (args.folder / (label + '.bin')).read_bytes()
        image = None
        try:
            if fmt in (28, 29, 87, 91):
                data = np.frombuffer(raw, np.uint8).reshape(h, w, 4)
                image = data[..., [2, 1, 0]] if fmt in (87, 91) else data[..., :3]
            elif fmt == 24:
                data = np.frombuffer(raw, '<u4').reshape(h, w)
                image = np.stack([((data >> shift) & 1023) * 255 // 1023 for shift in (0, 10, 20)], -1).astype(np.uint8)
            elif fmt in (2, 10, 16, 34, 41, 39, 40, 55, 56):
                channels = {2: 4, 10: 4, 16: 2, 34: 2}.get(fmt, 1)
                dtype = '<f2' if fmt in (10, 34) else '<u2' if fmt in (55, 56) else '<f4'
                data = np.frombuffer(raw, dtype).reshape(h, w, channels).astype(np.float64)
                if channels == 2:
                    # Fixed +/-32 in the recorded units. Raw native UV motion
                    # and private DLSS pixel motion deliberately keep their units.
                    xy = np.nan_to_num(data, nan=0, posinf=32, neginf=-32)
                    image = np.concatenate([np.clip(xy / 64 + .5, 0, 1), np.zeros((h, w, 1))], -1)
                    image = (image * 255).astype(np.uint8)
                    for c, axis in enumerate(('x', 'y')):
                        Image.fromarray(normalize(data[..., c])).save(out / (label + '-' + axis + '-normalized.png'))
                elif channels == 4:
                    # Color previews use bounded linear RGB. Guides/positions
                    # also get per-component normalization without pretending
                    # that their numeric data is color.
                    image = (np.clip(np.nan_to_num(data[..., :3], nan=0), 0, 1) * 255).astype(np.uint8)
                    for c in range(4):
                        Image.fromarray(normalize(data[..., c])).save(out / (label + f'-component{c}.png'))
                else:
                    image = normalize(data[..., 0])
                finite = data[np.isfinite(data)]
                report.append(f'{label}: format={fmt}; finite={finite.size}/{data.size}; min={finite.min() if finite.size else None}; max={finite.max() if finite.size else None}')
            elif fmt in (42, 17):
                channels = 2 if fmt == 17 else 1
                data = np.frombuffer(raw, '<u4').reshape(h, w, channels)
                image = normalize(data[..., 0])
                # Depth/float bits and integer counts share UINT UAV storage in
                # AFW. Save both interpretations, explicitly labelled.
                for c in range(channels):
                    Image.fromarray(normalize(data[..., c].view('<f4'))).save(out / (label + f'-component{c}-float-bits.png'))
                report.append(f'{label}: uint channels={channels}; nonzero={np.count_nonzero(data)}; max={data.max()}')
            if image is not None:
                Image.fromarray(image).save(out / (label + '.png'))
            else:
                report.append(f'{label}: format {fmt} retained raw, preview unavailable')
        except ValueError as error:
            report.append(f'{label}: preview skipped ({error}); raw data retained')
    (out / 'formats-and-ranges.txt').write_text('\n'.join(report))
    print(out)


if __name__ == '__main__':
    main()
