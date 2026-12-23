"""Tests of tools/fault_detector.py on results built by hand. `make test-fault-detector` or
`python3 -m unittest tools.test_fault_detector`."""
import contextlib
import csv
import gzip
import io
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(__file__))
import fault_detector
import perf_routes

ROUTE = perf_routes.ROUTES[0][0]  # (read at run time: no route name is written in this file)
TAG = 'cfg_2560x1440_r1_' + ROUTE

COLS = ['end_ms', 'frame_ms', 'builds', 'build_ms', 'build_waits', 'build_wait_ms', 'upload_mb', 'tex_mb', 'astc_ms',
        'astc_mb', 'gpu_wait_ms', 'file_reads', 'file_mb', 'file_ms', 'valloc_ms', 'present_ms', 'faults', 'hard_faults',
        'main_ms', 'render_ms', 'recorder_ms']


def frame(**kw):
    row = dict.fromkeys(COLS, 0.0)
    row['frame_ms'] = 16.7
    row.update(kw)
    return row


def write_frames(path, rows):
    """rows: dicts of COLS; end_ms is filled in as the running sum of frame_ms."""
    t = 0.0
    with open(path, 'w', newline='', encoding='utf-8') as f:
        w = csv.DictWriter(f, COLS)
        w.writeheader()
        for r in rows:
            t += r['frame_ms']
            w.writerow(dict(r, end_ms=round(t, 3)))


def healthy(n=60):
    return [frame(frame_ms=16.7 + (0.3 if i % 2 else -0.3)) for i in range(n)]


def run(root, *extra):
    """(exit code, output folder) of fault_detector on root."""
    out = os.path.join(root, 'out')
    with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
        code = fault_detector.main([root, '--out', out] + list(extra))
    return code, out


class FaultDetectorTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = self.tmp.name
        self.addCleanup(self.tmp.cleanup)

    def trace(self, rows, tag=TAG):
        write_frames(os.path.join(self.root, tag + '_frames.csv'), rows)

    def log(self, text, name='log.txt', sub=''):
        d = os.path.join(self.root, sub)
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, name), 'w', encoding='utf-8') as f:
            f.write(text)

    def report(self, out):
        with open(os.path.join(out, 'report.md'), encoding='utf-8') as f:
            return f.read()

    def test_clean_series_writes_nothing(self):
        self.trace(healthy())
        self.log('boot ok\n')
        before = sorted(os.listdir(self.root))
        code, out = run(self.root)
        self.assertEqual(code, 0)
        self.assertFalse(os.path.exists(out))
        self.assertEqual(sorted(os.listdir(self.root)), before)

    def test_injected_hitch(self):
        rows = healthy()
        rows[30] = frame(frame_ms=60.0, build_wait_ms=40.0)
        self.trace(rows)
        code, out = run(self.root)
        self.assertEqual(code, 1)
        text = self.report(out)
        self.assertIn('performance', text)
        # (the first frame is dropped: the row 30 is frame 29)
        line = next(ln for ln in text.splitlines() if ln.startswith('| route 1 |'))
        cells = [c.strip() for c in line.strip('|').split('|')]
        self.assertEqual(cells[2], '29')
        self.assertEqual(cells[6], 'build_wait')

    def test_floor_prevents_false_positive(self):
        rows = [frame() for _ in range(60)]
        rows[30] = frame(frame_ms=30.0)
        self.trace(rows)
        code, out = run(self.root)
        self.assertEqual(code, 0)
        self.assertFalse(os.path.exists(out))

    def test_vulkan_validation_line(self):
        self.log('ok\nValidation Error: [ VUID-x ] bad thing\n')
        code, out = run(self.root)
        self.assertEqual(code, 1)
        text = self.report(out)
        self.assertIn('graphics', text)
        self.assertIn('[graphics] Validation Error: [ VUID-x ]', text)

    def test_error_categories(self):
        self.assertEqual(fault_detector.classify('FATAL: the GPU ran out of memory'), 'memory')
        self.assertEqual(fault_detector.classify('*** signal 11 accessing 0x0'), 'crash')
        self.assertEqual(fault_detector.classify('FATAL: something else'), 'crash')
        self.assertEqual(fault_detector.classify('[shader] x compile failed'), 'graphics')
        self.assertEqual(fault_detector.classify('[precompile] 3 failed'), 'graphics')
        self.assertIsNone(fault_detector.classify('[precompile] 0 failed'))
        self.log('FATAL: the GPU ran out of memory\n*** signal 11 accessing 0x0\n')
        code, out = run(self.root)
        self.assertEqual(code, 1)
        text = self.report(out)
        self.assertIn('[memory] FATAL: the GPU ran out of memory', text)
        self.assertIn('[crash] *** signal 11 accessing 0x0', text)

    def test_gzip_log(self):
        with gzip.open(os.path.join(self.root, 'log.txt.gz'), 'wt', encoding='utf-8') as f:
            f.write('Vulkan device lost\n')
        code, out = run(self.root)
        self.assertEqual(code, 1)
        self.assertIn('[graphics] Vulkan device lost', self.report(out))

    def test_package_contents(self):
        rows = healthy()
        rows[30] = frame(frame_ms=60.0, build_wait_ms=40.0)
        self.trace(rows)
        self.log('plain line to keep out\nFATAL: boom\n[log] this log reached its limit\n', sub=TAG)
        with open(os.path.join(self.root, 'savagewind.ini'), 'w', encoding='utf-8') as f:
            f.write('[video]\n')
        code, out = run(self.root)
        self.assertEqual(code, 1)
        self.assertEqual(sorted(os.listdir(out)), ['log_excerpt.txt', 'report.md', 'settings.ini'])
        for name in os.listdir(out):
            with open(os.path.join(out, name), encoding='utf-8') as f:
                text = f.read()
            self.assertNotIn(ROUTE, text)
            self.assertNotIn('plain line to keep out', text)
        self.assertIn('route 1', self.report(out))
        self.assertIn('log was cut', self.report(out))

    def test_missing_dir(self):
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(fault_detector.main([os.path.join(self.root, 'nothing')]), 2)
            self.assertEqual(fault_detector.main([self.root]), 2)  # (an empty folder: nothing to read)


class HitchCauseTest(unittest.TestCase):
    def test_hitch_cause_unchanged(self):
        # (hitch overrides, expected cause): each hitch is 60 ms over a 16.7 ms median
        cases = [
            ({'build_wait_ms': 30.0}, 'build_wait'),
            ({'astc_ms': 30.0}, 'astc'),
            ({'gpu_wait_ms': 30.0}, 'gpu_wait'),
            ({'file_ms': 30.0}, 'file_read'),
            ({'valloc_ms': 30.0}, 'vram_alloc'),
            ({'present_ms': 30.0}, 'present'),
            ({'build_ms': 30.0}, 'pipeline_build'),
            ({'upload_mb': 8.0}, 'upload'),
            ({}, 'unknown'),
        ]
        rows = [frame()]  # (the first frame is dropped)
        want = {}
        for over, cause in cases:
            rows += [frame() for _ in range(5)]
            want[len(rows) - 1] = cause  # (the index counts frames after the first is dropped)
            rows.append(frame(frame_ms=60.0, **over))
        rows += [frame() for _ in range(5)]
        with tempfile.TemporaryDirectory() as d:
            trace = os.path.join(d, 'trace_frames.csv')
            out = os.path.join(d, 'hitches.csv')
            write_frames(trace, rows)
            perf_routes.hitch_analysis(trace, out)
            with open(out, newline='', encoding='utf-8') as f:
                got = {int(r['index']): r['cause'] for r in csv.DictReader(f)}
        self.assertEqual(got, want)


if __name__ == '__main__':
    unittest.main()
