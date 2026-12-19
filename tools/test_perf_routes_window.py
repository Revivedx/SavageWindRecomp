"""Frame timings and the Vulkan log must exclude the cost of writing the frame trace."""
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

try:
    from . import perf_routes as routes
except ImportError:
    import perf_routes as routes


class WindowTests(unittest.TestCase):
    def measure(self, no_trace=False, from_boot=False):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        root = Path(folder.name)
        (root / 'build').mkdir()
        log = root / 'log.txt'
        log.touch()
        args = SimpleNamespace(data_root=folder.name, duration=1, look_wait=1, settle=0, sample=0,
                               no_trace=no_trace, trace_from_boot=from_boot, top=3)
        commands = []
        presents = iter((0, 100))
        peak = 10

        def command(*words, **kwargs):
            nonlocal peak
            if words[0] == 'threads':
                return {'presents': next(presents)}
            if words[0] == 'frametrace':
                commands.append(words[1])
            if words[0] == 'frames':
                commands.append('frames')
                return dict(fps_avg=100, frame_ms_avg=10, frame_ms_p99=10, frame_ms_max=peak,
                            over_33_ms=0, over_50_ms=0)
            if words[:2] == ('frametrace', 'dump'):
                # Dump writes synchronously on the presenting thread, delaying the next frame.
                peak = 75
                log.write_text('[vk] t=3.0 frame 300 93.0 fps max 75ms (compile 7)\n')
                (root / words[2]).write_text('end_ms,frame_ms\n')
                return {'cost_us_avg': 2}
            return {}

        game = SimpleNamespace(cmd=command, poll=Mock(return_value='done'))
        with patch.object(routes.threading, 'Thread'), patch.object(routes, 'time') as clock:
            def advance(seconds):
                clock.monotonic.return_value += seconds

            clock.monotonic.return_value = 0
            clock.sleep.side_effect = advance
            row = routes.measure(game, args, log, routes.ROUTES[0], folder.name, 'test')
        return row, commands

    def test_trace_dump_is_outside_both_windows(self):
        for from_boot in (False, True):
            with self.subTest(from_boot=from_boot):
                row, commands = self.measure(from_boot=from_boot)
                self.assertEqual((row['max_ms'], row['compiles']), (10, 0))
                self.assertEqual(row['trace_cost_us'], 2)
                self.assertEqual(commands, ([] if from_boot else ['start']) + ['stop', 'frames', 'dump'])

    def test_no_trace(self):
        row, commands = self.measure(no_trace=True)
        self.assertEqual(commands, ['frames'])
        self.assertEqual(row['max_ms'], 10)
        self.assertEqual(row['trace_cost_us'], -1)


if __name__ == '__main__':
    unittest.main()
