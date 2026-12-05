#!/usr/bin/env python3
"""Summarize all-mode OpenXR timing without mislabeling estimated display age.

Use the *new* all-mode -phase.csv, optionally the matching -projection-fences.csv.
Predicted display time is provided by the OpenXR runtime, not proof of scanout.
Camera-refresh is a hook identity timestamp, NOT verified simulation sample time.
GPU-fence observation happens after GPU completion (conservative upper bound).
"""
import argparse
import csv
from collections import defaultdict
from pathlib import Path
import statistics

MODES = {
    0: 'AFR native', 1: 'Depth reconstruction', 2: 'Mono',
    3: 'AFW', 4: 'AFR v2', 5: 'AFR DLSS-FG',
}

def value(row, name):
    try:
        return int(row.get(name) or 0)
    except (TypeError, ValueError):
        return 0

def ms(a, b, freq):
    return 1000.0 * (b - a) / freq if a and b and freq > 0 and b >= a else None

def med(values):
    return f'{statistics.median(values):.2f}' if values else 'n/a'

def percentile(values, p):
    if not values:
        return 'n/a'
    ordered = sorted(values)
    return f'{ordered[round((len(ordered) - 1) * p / 100)]:.2f}'

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('phase_csv', type=Path)
    ap.add_argument('--gpu', type=Path, help='Matching -projection-fences.csv for GPU upper-bound data')
    args = ap.parse_args()
    with args.phase_csv.open(newline='', encoding='utf-8-sig') as f:
        rows = list(csv.DictReader(f))
    if not rows or 'predicted_display_qpc' not in rows[0]:
        ap.error('Requires a phase.csv produced by the all-mode display-age instrumentation')
    groups = defaultdict(list)
    for r in rows:
        if value(r, 'submitted') and value(r, 'render_mode') in MODES:
            groups[value(r, 'render_mode')].append(r)
    print('Predicted-display *source age* in ms (NOT measured photon/display latency):')
    print('Mode | Frames | Capture median/p95 | Camera-refresh median/p95 | EndFrame median | Convert OK')
    for mode in sorted(groups):
        group = groups[mode]
        captures, cameras, ends = [], [], []
        for r in group:
            freq = value(r, 'qpc_frequency')
            cap = [value(r, f'selected_{eye}_capture_qpc') for eye in ('left','right')]
            cam = [value(r, f'selected_{eye}_camera_refresh_qpc') for eye in ('left','right')]
            prediction = value(r, 'predicted_display_qpc')
            end = value(r, 'end_frame_begin_qpc')
            source_cap = min(cap) if all(cap) else 0
            source_cam = min(cam) if all(cam) else 0
            for source, dest in ((source_cap, captures), (source_cam, cameras)):
                v = ms(source, prediction, freq)
                if v is not None: dest.append(v)
            v = ms(source_cap, end, freq)
            if v is not None: ends.append(v)
        converted = sum(bool(value(r,'xr_time_conversion_valid')) for r in group)
        fmt = lambda values: f'{med(values)}/{percentile(values, 95)}'
        print(f'{MODES[mode]:<22} | {len(group):>6} | {fmt(captures):>19} | '
              f'{fmt(cameras):>25} | {med(ends):>15} | {converted}/{len(group)}')
    if args.gpu:
        with args.gpu.open(newline='', encoding='utf-8-sig') as f:
            gpu_rows = list(csv.DictReader(f))
        print('\nGPU fence event observation (upper bound on GPU completion; NOT optical presentation):')
        print('Mode | Events | Submit->event median/p95 (ms) | Event before predicted display')
        grouped_gpu = defaultdict(list)
        for r in gpu_rows:
            grouped_gpu[value(r, 'render_mode')].append(r)
        for mode in sorted(grouped_gpu):
            if mode not in MODES: continue
            group = grouped_gpu[mode]
            durations = []
            ontime = 0
            predicted = 0
            for r in group:
                hz = value(r,'qpc_frequency')
                v = ms(value(r,'projection_submit_qpc'),value(r,'gpu_fence_observed_qpc'),hz)
                if v is not None: durations.append(v)
                pred = value(r,'predicted_display_qpc')
                finish = value(r,'gpu_fence_observed_qpc')
                if pred and finish:
                    predicted += 1
                    ontime += finish <= pred
            print(f'{MODES[mode]:<22} | {len(group):>6} | '
                  f'{med(durations)}/{percentile(durations, 95)} | {ontime}/{predicted}')
    print('\nCaution: camera-refresh is the hook camera identity, not game simulation world state. '
          'The runtime may reproject/reuse images; predicted display is not measured scanout.')

if __name__ == '__main__':
    main()
