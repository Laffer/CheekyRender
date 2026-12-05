#!/usr/bin/env python3
"""Analyze CheekyRender host-transport-<gamepid>-<hostpid>-phase.csv.

Pair IDs are producer IDs; active cache revisions must not be used for joins.
QPC is shared by FH6 and host on the same Windows machine. XrTime is NOT
assumed to be on the QPC timebase or equal to actual headset scan-out.
"""
import argparse
import csv
import re
import statistics
from collections import Counter
from pathlib import Path


def median(vals):
    return f"{statistics.median(vals):.3f}" if vals else "n/a"


def pct(vals, percentage):
    if not vals:
        return "n/a"
    s = sorted(vals)
    return f"{s[round((len(s) - 1) * percentage / 100)]:.3f}"


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('phase_csv', type=Path)
    ap.add_argument('--fh6-log', type=Path, help='Optional same-run producer log (sampled queue diagnostics)')
    args = ap.parse_args()
    with args.phase_csv.open(newline='', encoding='utf-8-sig') as f:
        rows = list(csv.DictReader(f))
    # Display-age fields added to the all-mode CSV are floating-point. Preserve
    # backwards compatibility with FG-only CSVs from older versions.
    def number(value):
        try: return int(value)
        except (TypeError, ValueError):
            try: return float(value)
            except (TypeError, ValueError): return 0
    rows = [{key: number(value) for key, value in row.items()} for row in rows]
    active = [r for r in rows if r.get('render_mode', 5) == 5 and r['stereo'] and r['submitted'] and r['selected_producer_pair']
              and r['selected_qpc'] and r['selected_left_capture_qpc'] and r['selected_right_capture_qpc']
              and r['qpc_frequency']]
    print(f"Rows: {len(rows)}; submitted stereo FG frames: {len(active)}")
    if not active:
        return
    timings = {
        'selected left source age (ms)': [],
        'selected right source age (ms)': [],
        'selected older-eye source age (ms)': [],
        'latest transport slot age (ms)': [],
        'selected pair publication to selection (ms)': [],
        'ready newest at initial snapshot to selection (ms)': [],
        'host xrWaitFrame return to selection (ms)': [],
        'selection to xrEndFrame entry (ms)': [],
        'selected source to xrEndFrame entry (ms)': [],
    }
    for r in active:
        hz = r['qpc_frequency']
        diff = lambda newest, older: (newest - older) * 1000 / hz if newest and older and newest >= older else None
        pairs = [
            ('selected left source age (ms)', diff(r['selected_qpc'], r['selected_left_capture_qpc'])),
            ('selected right source age (ms)', diff(r['selected_qpc'], r['selected_right_capture_qpc'])),
            ('selected older-eye source age (ms)', diff(r['selected_qpc'], min(r['selected_left_capture_qpc'], r['selected_right_capture_qpc']))),
            ('latest transport slot age (ms)', diff(r['selected_qpc'], r['initial_latest_capture_qpc'])),
            ('selected pair publication to selection (ms)', diff(r['selected_qpc'], r['selected_published_qpc'])),
            ('ready newest at initial snapshot to selection (ms)', diff(r['selected_qpc'], r['initial_published_qpc'])),
            ('host xrWaitFrame return to selection (ms)', diff(r['selected_qpc'], r['wait_return_qpc'])),
            ('selection to xrEndFrame entry (ms)', diff(r['end_frame_begin_qpc'], r['selected_qpc'])),
            ('selected source to xrEndFrame entry (ms)', diff(r['end_frame_begin_qpc'], min(r['selected_left_capture_qpc'], r['selected_right_capture_qpc']))),
        ]
        for key, val in pairs:
            if val is not None:
                timings[key].append(val)
    print('\nStage (median / p95 milliseconds)')
    for name, vals in timings.items():
        print(f'  {name:51} {median(vals):>8} / {pct(vals, 95):>8} ({len(vals)})')
    missed = sum(r['newest_pair_missed'] for r in active)
    reused = sum(r['producer_pair_reused'] for r in active)
    initial_missed = sum(r['initial_available_pair'] > r['selected_producer_pair'] for r in active)
    newest_initial = sum(r['initial_available_pair'] == r['selected_producer_pair'] for r in active)
    no_pair_commit = sum(r['commit_available_pair'] == 0 for r in active)
    print(f'\nPair selection: {missed}/{len(active)} ({missed / len(active):.2%})'
          f' had a newer published pair at final commit than selected')
    print(f'              {initial_missed}/{len(active)} had newer pair already at initial snapshot')
    print(f'              {newest_initial}/{len(active)} selected initially newest producer pair')
    print(f'              {reused}/{len(active)} reused prior producer pair')
    print(f'              {no_pair_commit}/{len(active)} lacked complete pair in final snapshot')
    print(f'              dropped CSV rows (last sample): {rows[-1]["dropped_rows"]}')
    if rows and 'adaptive_wait_result' in rows[0]:
        wait_rows = [r for r in active if r.get('configured_host_delay_ms', 0)]
        counts = Counter(r['adaptive_wait_result'] for r in wait_rows)
        actual_wait = [
            (r['adaptive_wait_end_qpc'] - r['adaptive_wait_begin_qpc']) * 1000 / r['qpc_frequency']
            for r in wait_rows if r['adaptive_wait_end_qpc'] >= r['adaptive_wait_begin_qpc']
            and r['adaptive_wait_begin_qpc']
        ]
        print(f'\nAdaptive FG wait: {len(wait_rows)} selected stereo frames')
        print('  already published / arrived during wait / timeout / generation reset: '
              f'{counts[1]} / {counts[2]} / {counts[3]} / {counts[5]}')
        print(f'  actual host wait, median / p95: {median(actual_wait)} / '
              f'{pct(actual_wait, 95)} ms')
        for result, label in ((1, 'already available'), (2, 'arrived while waiting'),
                              (3, 'wait expired')):
            subset = [r for r in wait_rows if r['adaptive_wait_result'] == result]
            ages = [
                (r['selected_qpc'] - min(r['selected_left_capture_qpc'],
                    r['selected_right_capture_qpc'])) * 1000 / r['qpc_frequency']
                for r in subset if r['selected_qpc'] and r['selected_left_capture_qpc']
                and r['selected_right_capture_qpc']
            ]
            reused = sum(r['producer_pair_reused'] for r in subset)
            print(f'  {label}: n={len(subset)}, source age median={median(ages)} ms, '
                  f'reuse={reused}')
    if args.fh6_log:
        log = args.fh6_log.read_text(encoding='utf-8', errors='replace')
        captures = {}
        publication = {}
        for line in log.splitlines():
            if 'AFR DLSS-FG QUEUE-DIAG' in line or 'AFR DLSS-FG PUBLISH-DIAG' in line:
                data = {k: v for k,v in re.findall(r'([A-Za-z][A-Za-z0-9]*)=([^\s]+)', line)}
                pair = data.get('pair')
                if not pair: continue
                try: pair = int(pair)
                except ValueError: continue
                if 'QUEUE-DIAG' in line: captures[pair] = data
                if 'PUBLISH-DIAG' in line: publication[pair] = data
        matched = [r for r in active if r['selected_producer_pair'] in captures]
        print(f'\nProducer sampled QUEUE-DIAG pairs: {len(captures)}; '
              f'matched selection rows: {len(matched)}; publication samples: {len(publication)}')
        gpu_end_to_sel = []
        for r in matched:
            d = captures[r['selected_producer_pair']]
            try:
                gpu_end = int(d['gpuEndQpc'])
            except (KeyError, ValueError): continue
            if gpu_end and r['selected_qpc'] >= gpu_end:
                gpu_end_to_sel.append((r['selected_qpc'] - gpu_end) * 1000 / r['qpc_frequency'])
        print(f'  Same-pair FG GPU end to host selection (ms): '
              f'{median(gpu_end_to_sel)} / {pct(gpu_end_to_sel, 95)} '
              f'(median/p95, n={len(gpu_end_to_sel)})')
        # Pair ID can repeat across generation resets, so distinguish by
        # process/run; do not use mixed logs or concatenate runs.
        different = []
        for r in matched:
            pair = r['selected_producer_pair']
            d = publication.get(pair)
            if not d: continue
            try: pub = int(d['publishQpc'])
            except (KeyError, ValueError): continue
            if pub and r['selected_published_qpc'] != pub:
                different.append(pair)
        if different:
            print(f'  WARNING: {len(different)} sampled producer publication timestamps disagree '
                  '(check generation/clock/log provenance).')

if __name__ == '__main__':
    main()
