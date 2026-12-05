#!/usr/bin/env python3
"""Join native SR/guide completion, native queue tail, and FG by render ID.

Usage: python tools/fg_input_ready_report.py fh6-12345.log [host-phase.csv]

The SR marker is NOT a complete/native-backbuffer-ready fence. The optional
native-queue-tail marker runs after prior commands on the FG graphics queue and
BEFORE its explicit guide wait; it may include post-SR work, but is not an exact
backbuffer last-write timestamp. It adds a small sampled queue operation.
"""
import csv
import re
import statistics
import sys
from collections import defaultdict
from pathlib import Path

TAGS = ("INPUT-READY-DIAG", "QUEUE-DIAG", "PUBLISH-DIAG", "GUIDE-WAIT-DIAG", "NATIVE-QUEUE-TAIL-DIAG")
RX = re.compile(r"([A-Za-z][A-Za-z0-9_]*)=([^\s]+)")

def median(v):
    if not v: return "n/a"
    return f"{statistics.median(v):.3f} ms (n={len(v)})"

def getfloat(data, key, default=None):
    try: return float(data[key])
    except (ValueError, TypeError, KeyError): return default

def load_log(path):
    frames = defaultdict(dict)
    tag_counts = defaultdict(int)
    for line in Path(path).open(errors="replace"):
        for tag in TAGS:
            if "AFR DLSS-FG " + tag not in line: continue
            values = dict(RX.findall(line.partition(tag)[2]))
            try: render = int(values["render"])
            except (ValueError, KeyError): break
            frames[render][tag] = values
            tag_counts[tag] += 1
            break
    return frames, tag_counts

def run(path, phase=None):
    frames, tag_counts = load_log(path)
    print("Source:", path)
    print("Sampled records:", ", ".join(f"{k}={tag_counts[k]}" for k in TAGS))
    samples = defaultdict(list)
    n_join = 0
    for render, item in sorted(frames.items()):
        sr = item.get("INPUT-READY-DIAG")
        fg = item.get("QUEUE-DIAG")
        pub = item.get("PUBLISH-DIAG")
        queue_tail = item.get("NATIVE-QUEUE-TAIL-DIAG")
        if not sr or not fg: continue
        qpc_freq = getfloat(fg, "qpcFrequency")
        if not qpc_freq or getfloat(sr, "calibrated") != 1: continue
        fields = {"guide":getfloat(sr,"guideEndQpc"),
                  "sr":getfloat(sr,"srPipelineEndQpc"),
                  "fg":getfloat(fg,"gpuStartQpc"),
                  "fg_end":getfloat(fg,"gpuEndQpc"),
                  "capture":getfloat(fg,"captureQpc"),
                  "native_tail":getfloat(queue_tail,"nativeQueueTailQpc")
                      if queue_tail and getfloat(queue_tail,"calibrated") == 1 else None,
                  "publish":getfloat(pub,"publishQpc") if pub else None}
        if any(v is None or v <= 0 for k,v in fields.items() if k not in ("publish", "native_tail")):
            continue
        n_join += 1
        def span(a,b): return (fields[b]-fields[a])*1000/qpc_freq
        samples["Guide conversion end → SR pipeline end"].append(span("guide","sr"))
        samples["SR pipeline end → FG GPU start"].append(span("sr","fg"))
        if fields["native_tail"] and fields["native_tail"] > 0:
            samples["SR end → native queue tail before guide wait"].append(span("sr","native_tail"))
            samples["Native queue tail → FG GPU start"].append(span("native_tail","fg"))
            samples["Capture-hook QPC → native queue tail"].append(span("capture","native_tail"))
        samples["Guide conversion end → FG GPU start"].append(span("guide","fg"))
        samples["FG CPU-capture QPC → FG start"].append(span("capture","fg"))
        samples["FG GPU start → FG GPU end"].append(span("fg","fg_end"))
        if fields["publish"] and fields["publish"] > 0:
            samples["FG GPU end → producer publish"].append(span("fg_end","publish"))
            samples["SR pipeline end → producer publish"].append(span("sr","publish"))
    print(f"Matched same-render GPU samples: {n_join}")
    if not n_join:
        print("No matching renders: ensure both SR and FG samples are enabled, same render IDs, and clock calibration succeeded.")
    for name, measurements in samples.items():
        print(f"  {name:44s} {median(measurements)}")
    print("\nMeaning: guide end is a timestamp after guide conversion/barriers;")
    print("SR end is after the DLSS-SR pipeline, NOT necessarily final backbuffer-ready;")
    print("Native queue tail is the end of ALL work previously submitted to the FG graphics queue, before its guide Wait;")
    print("it is an upper bound on final native-color readiness, not a tracked backbuffer last-write event.")
    print("The native-tail -> FG-start gap may include CPU FG recording/submission time, guide waiting, and GPU scheduling;")
    print("FG start is the first GPU command inside the FG command list, after the enqueued guide wait.")
    if phase:
        rows = []
        with Path(phase).open(newline="",errors="replace") as f:
            for row in csv.DictReader(f):
                try:
                    if int(row["submitted"]) and int(row["selected_producer_pair"]): rows.append(row)
                except (KeyError, ValueError): pass
        if rows:
            freq = int(rows[0]["qpc_frequency"])
            deltas = []
            for row in rows:
                try:
                    pub=int(row["selected_published_qpc"]); select=int(row["selected_qpc"])
                except ValueError: continue
                if pub>0 and select>=pub: deltas.append((select-pub)*1000/freq)
            print("Host selected-pair publish → selection:",median(deltas))

if __name__ == "__main__":
    if not (2 <= len(sys.argv) <= 3):
        sys.exit("Usage: python fg_input_ready_report.py FH6.log [host-phase.csv]")
    run(sys.argv[1],sys.argv[2] if len(sys.argv)>2 else None)
