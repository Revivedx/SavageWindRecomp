# Fault detector

`tools/fault_detector.py` reads a results folder (from `tools/perf_routes.py`, `tools/linux/test_run.sh`) and writes a
package **only if it finds an anomaly**. With nothing wrong it writes nothing and exits 0. Standard library only.

## What it looks at

Searched recursively under `<results_dir>`:

- `*_frames.csv`: per-frame traces (header from `runtime/control_prof.c`). The first row is dropped; a series with fewer
  than 10 rows after that is skipped (noted in `report.md` only when there are other anomalies).
- Logs: `log.txt`, `log.txt.gz`, `game.log`, `run.log` (UTF-8, undecodable bytes replaced).

## Usage

    tools/fault_detector.py <results_dir> [--out DIR] [--floor-ms 16]
    make test-fault-detector

`--out` defaults to `<results_dir>/fault_report`. `--floor-ms` is the smallest margin over the median (default 16).

## Threshold

A frame is a hitch when `frame_ms > median + max(6 * MAD, floor)`, with `median` the median of `frame_ms` and `MAD` the
median of `|frame_ms - median|`. The floor stops a nearly constant series from flagging small bumps. The cause is the
one `perf_routes.hitch_cause` gives (the same rules as the hitch table of `perf_routes.py`). The frame index counts
frames after the first is dropped.

## Categories

The first rule that matches a log line wins:

| Category | A line containing |
| --- | --- |
| `memory` | `FATAL: the GPU ran out of memory` |
| `graphics` | `Vulkan device lost`, `[vk] device fault:`, `Validation Error`, `VUID-`, `[shader]` with `compile failed` or `translate failed`, `[shader] inputs read outside`, `[precompile]` with `N failed` and N > 0 |
| `crash` | `*** signal `, any other `FATAL: ` |
| `performance` | (not from a log) the hitches |

`[log] this log reached` is not an anomaly; when there are anomalies, `report.md` says the log was cut.

## Exit codes

- 0: no anomaly (nothing is created, not even `--out`).
- 1: anomalies; the package was written.
- 2: `<results_dir>` does not exist or holds neither `*_frames.csv` nor a log.

## The package

Only these files:

- `report.md`: the categories found; per hitch the route (`route <N>`, its position in `perf_routes.ROUTES`, or
  `route ?`), configuration and pass, frame index, `end_ms`, `frame_ms`, threshold and cause; per error line the
  relative file (route as `route <N>`), line number, category and the line.
- `log_excerpt.txt`: only the matching error lines, with file and line number.
- `settings.ini`: a copy of the first `settings.ini` or `savagewind.ini` found, if any.

It never copies saves, screenshots, whole traces or game files.
