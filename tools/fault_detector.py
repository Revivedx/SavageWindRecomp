#!/usr/bin/env python3
"""Fault detector: read a results folder and write a package only if something went wrong.

Standard library only (Python 3.8+). Looks at the per-frame traces (*_frames.csv, runtime/control_prof.c) and the logs
(log.txt, log.txt.gz, game.log, run.log) under a results folder. Docs: docs/FAULT-DETECTOR.md.

  fault_detector.py <results_dir> [--out DIR] [--floor-ms 16]

A hitch is a frame over median + max(6 * MAD, floor) of the series' frame times; its cause comes from
perf_routes.hitch_cause. Error lines (Vulkan, shaders, GPU memory, process failure) are classified by category. With no
anomaly nothing is written and the exit code is 0; with anomalies the package (report.md, log_excerpt.txt, settings.ini)
goes to --out (default <results_dir>/fault_report) and the exit code is 1; 2 means no such folder or nothing to read.
Routes are named by their number in perf_routes.ROUTES, never by name.
"""
import argparse
import csv
import gzip
import os
import re
import shutil
import statistics
import sys

try:
    from . import perf_routes
except ImportError:
    import perf_routes

MAD_K = 6.0
FLOOR_MS = 16.0
MIN_ROWS = 10  # a series with fewer frames (after dropping the first) is skipped

LOGS = ('log.txt', 'log.txt.gz', 'game.log', 'run.log')
INIS = ('settings.ini', 'savagewind.ini')
CUT = '[log] this log reached'
PRECOMPILE = re.compile(r'\[precompile\].*?(\d+) failed')


def classify(line):
    """The category of an error line, or None."""
    if 'FATAL: the GPU ran out of memory' in line:
        return 'memory'
    if ('Vulkan device lost' in line or '[vk] device fault:' in line or 'Validation Error' in line or 'VUID-' in line
            or ('[shader]' in line and ('compile failed' in line or 'translate failed' in line))
            or '[shader] inputs read outside' in line):
        return 'graphics'
    m = PRECOMPILE.search(line)
    if m and int(m.group(1)) > 0:
        return 'graphics'
    if '*** signal ' in line or 'FATAL: ' in line:
        return 'crash'
    return None


def route_of(tag):
    """(route number or None, the tag without its route name)."""
    head, sep, last = tag.rpartition('_')
    if not sep:
        return None, tag
    for n, route in enumerate(perf_routes.ROUTES, 1):
        if route[0] == last:
            return n, head
    return None, head


def route_label(n):
    return f'route {n}' if n else 'route ?'


def mask_path(rel):
    """A relative path with the route names in it replaced by `route <N>`."""
    for n, route in enumerate(perf_routes.ROUTES, 1):
        rel = re.sub(r'(?<=_)' + re.escape(route[0]) + r'(?![A-Za-z0-9])', 'route ' + str(n), rel)
    return rel


def find_files(root):
    traces, logs, inis = [], [], []
    for d, dirs, files in os.walk(root):
        dirs.sort()
        for name in sorted(files):
            path = os.path.join(d, name)
            if name.endswith('_frames.csv'):
                traces.append(path)
            elif name in LOGS:
                logs.append(path)
            elif name in INIS:
                inis.append(path)
    return traces, logs, inis


def read_trace(path):
    with open(path, encoding='utf-8') as f:
        rows = [{k: float(v) for k, v in r.items()} for r in csv.DictReader(f)]
    return rows[1:]  # (the first frame began before the trace)


def find_hitches(rows, floor_ms):
    """(hitches, median, threshold): each hitch is the row, widened as hitch_analysis does, with index and cause."""
    med = statistics.median(r['frame_ms'] for r in rows)
    mad = statistics.median(abs(r['frame_ms'] - med) for r in rows)
    threshold = med + max(MAD_K * mad, floor_ms)
    med_wait = statistics.median(r.get('gpu_wait_ms', 0.0) for r in rows)
    med_faults = statistics.median(r.get('faults', 0.0) for r in rows)
    medk = {k: statistics.median(r.get(k, 0.0) for r in rows) for k in ('present_ms', 'main_ms', 'render_ms', 'recorder_ms')}
    hits = []
    for i, r in enumerate(rows):
        if r['frame_ms'] <= threshold:
            continue
        full = dict.fromkeys(('build_wait_ms', 'astc_ms', 'file_ms', 'valloc_ms', 'build_ms', 'builds', 'upload_mb', 'faults'), 0.0)
        full.update(r, gpu_wait_excess=max(0.0, r.get('gpu_wait_ms', 0.0) - med_wait), index=i)
        for k in ('present', 'main', 'render', 'recorder'):
            full[k + '_excess'] = max(0.0, r.get(k + '_ms', 0.0) - medk[k + '_ms'])
        full['cause'] = perf_routes.hitch_cause(full, med, med_faults)
        hits.append(full)
    return hits, med, threshold


def read_log(path):
    opener = gzip.open if path.endswith('.gz') else open
    with opener(path, 'rt', encoding='utf-8', errors='replace') as f:
        return f.read().splitlines()


def analyse(root, floor_ms):
    """(hitches, errors, skipped, cut, inis): hitches (tag, hit, threshold), errors (rel, line number, category, line)."""
    traces, logs, inis = find_files(root)
    hitches, errors, skipped, cut = [], [], [], []
    for path in traces:
        tag = os.path.basename(path)[:-len('_frames.csv')]
        rows = read_trace(path)
        if len(rows) < MIN_ROWS:
            skipped.append(tag)
            continue
        hits, _, threshold = find_hitches(rows, floor_ms)
        hitches += [(tag, h, threshold) for h in hits]
    for path in logs:
        rel = mask_path(os.path.relpath(path, root))
        for n, line in enumerate(read_log(path), 1):
            if CUT in line:
                cut.append(rel)
            cat = classify(line)
            if cat:
                errors.append((rel, n, cat, line))
    return hitches, errors, skipped, cut, inis


def write_package(out, root, hitches, errors, skipped, cut, inis):
    cats = sorted({'performance'} if hitches else set()) + sorted({e[2] for e in errors})
    md = ['# Fault report', '', 'Categories: ' + ', '.join(cats), '']
    if hitches:
        md += ['## Hitches', '', '| route | configuration | frame | end_ms | frame_ms | threshold_ms | cause |',
               '| --- | --- | --- | --- | --- | --- | --- |']
        for tag, h, threshold in hitches:
            n, rest = route_of(tag)
            md.append('| {} | {} | {} | {:.3f} | {:.3f} | {:.3f} | {} |'.format(
                route_label(n), rest, h['index'], h['end_ms'], h['frame_ms'], threshold, h['cause']))
        md.append('')
    if errors:
        md += ['## Error lines', '']
        md += [f'- {rel}:{n} [{cat}] {line.strip()}' for rel, n, cat, line in errors]
        md.append('')
    if cut:
        md += ['The log was cut (it reached its size limit): ' + ', '.join(sorted(set(cut))), '']
    if skipped:
        md += [f'Series skipped (fewer than {MIN_ROWS} frames): '
               + ', '.join(f'{route_of(t)[1]} ({route_label(route_of(t)[0])})' for t in skipped), '']
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, 'report.md'), 'w', encoding='utf-8') as f:
        f.write('\n'.join(md))
    with open(os.path.join(out, 'log_excerpt.txt'), 'w', encoding='utf-8') as f:
        for rel, n, cat, line in errors:
            f.write(f'{rel}:{n}: {line}\n')
    if inis:
        shutil.copyfile(inis[0], os.path.join(out, 'settings.ini'))


def main(argv=None):
    ap = argparse.ArgumentParser(description='Write a fault package from a results folder, only if it holds an anomaly.')
    ap.add_argument('results_dir')
    ap.add_argument('--out', help='package folder (default <results_dir>/fault_report)')
    ap.add_argument('--floor-ms', type=float, default=FLOOR_MS, help='smallest margin over the median, ms (default %(default)s)')
    args = ap.parse_args(argv)
    if not os.path.isdir(args.results_dir):
        print('fault_detector: no such folder: ' + args.results_dir, file=sys.stderr)
        return 2
    traces, logs, _ = find_files(args.results_dir)
    if not traces and not logs:
        print('fault_detector: no *_frames.csv and no log in ' + args.results_dir, file=sys.stderr)
        return 2
    hitches, errors, skipped, cut, inis = analyse(args.results_dir, args.floor_ms)
    if not hitches and not errors:
        return 0
    out = args.out or os.path.join(args.results_dir, 'fault_report')
    write_package(out, args.results_dir, hitches, errors, skipped, cut, inis)
    print(f'fault_detector: {len(hitches)} hitches, {len(errors)} error lines; package in {out}')
    return 1


if __name__ == '__main__':
    sys.exit(main())
