#!/usr/bin/env python3
"""Summarize CheekyRender's sampled DLSS-FG CPU/GPU queue timeline logs."""
import re
import statistics
import sys
from pathlib import Path

FIELDS = [
    'lastNonFgToRecordMs', 'captureToRecordMs', 'cpuRecordMs',
    'recordEndToExecuteMs', 'executeCallMs', 'executeReturnToSignalMs',
    'submitToGpuStartFreshMs', 'submitToGpuStartOldMs', 'calibrationDifferenceMs',
    'gpuSetupMs', 'gpuEvalMs', 'gpuTotalMs', 'gpuDoneToObservedMs',
    'cpuCalibrationCallMs',
]
PAIR_FIELDS = ['gpuCompletionObservedToPublishedMs', 'signalReturnToPublishedMs']

def quantile(values, fraction):
    values = sorted(values)
    return values[round((len(values) - 1) * fraction)]

def print_stats(lines, fields):
    for key in fields:
        values = [float(m.group(1)) for line in lines
                  if (m := re.search(r'\b' + key + r'=(-?[\d.]+)', line))
                  and (key == 'calibrationDifferenceMs' or float(m.group(1)) >= 0)]
        if values:
            print(f'  {key:36s} n={len(values):5d} median={statistics.median(values):8.3f} '
                  f'p90={quantile(values, 0.90):8.3f} max={max(values):8.3f} ms')

if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit('Usage: python tools/fg_queue_diag_report.py fh6-PID.log')
    contents = Path(sys.argv[1]).read_text(encoding='utf-8', errors='replace')
    queue_lines = [line for line in contents.splitlines() if 'AFR DLSS-FG QUEUE-DIAG ' in line]
    publish_lines = [line for line in contents.splitlines() if 'AFR DLSS-FG PUBLISH-DIAG ' in line]
    print(f'Sampled FG command lists: {len(queue_lines)}, publications: {len(publish_lines)}')
    print_stats(queue_lines, FIELDS)
    print_stats(publish_lines, PAIR_FIELDS)
    if not queue_lines:
        raise SystemExit('No samples found. Verify the diagnostic patch is installed and AFR v3 DLSS-FG is active.')
