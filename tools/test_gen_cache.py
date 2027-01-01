"""Tests for parallel chunk emission (`gen.py --jobs`) and incremental `lift_cache.json` reuse."""
import json
import os
import re
import subprocess
import sys
import tempfile

from test_layout import MODULES, make_exefs

TOOLS = os.path.dirname(os.path.abspath(__file__))


def run_gen(args, env=None):
    e = os.environ.copy()
    if env:
        e.update(env)
    r = subprocess.run(
        [sys.executable, os.path.join(TOOLS, 'gen.py'), *args],
        cwd=TOOLS, capture_output=True, text=True, env=e,
    )
    return r


def snap_dir(d):
    files = {}
    for fn in sorted(os.listdir(d)):
        if fn.endswith('.c'):
            p = os.path.join(d, fn)
            files[fn] = (open(p, 'rb').read(), os.stat(p).st_mtime_ns)
    return files


def check_progress(stderr, name, nchunks, check):
    lines = re.findall(rf'^{re.escape(name)}: progress (\d+)/(\d+) files (\d+)$', stderr, re.MULTILINE)
    check(bool(lines), f'{name}: expected progress lines in stderr')
    files_vals = [int(f) for _, _, f in lines]
    check(files_vals == sorted(files_vals), f'{name}: progress files must be monotonic ({files_vals})')
    check(files_vals[-1] == nchunks, f'{name}: final progress files {files_vals[-1]} != {nchunks}')


def main():
    checks = 0

    def check(cond, what):
        nonlocal checks
        if not cond:
            sys.exit(f'FAIL: {what}')
        checks += 1

    with tempfile.TemporaryDirectory(prefix='sw_cache_') as root:
        exefs = os.path.join(root, 'exefs')
        mods = {k: MODULES[k] for k in ('rtld', 'main', 'sdk')}
        make_exefs(exefs, mods)

        out1 = os.path.join(root, 'out1')
        out2 = os.path.join(root, 'out2')
        common = ['--no-sites', '--chunk', '2', '--simd', 'c', '--locals']

        # 1. Parallel --jobs 2 vs serial --jobs 1 produce byte-identical outputs
        r1 = run_gen(['all', exefs, out1, *common, '--jobs', '1'])
        check(r1.returncode == 0, f'gen --jobs 1 failed:\n{r1.stderr}')
        r2 = run_gen(['all', exefs, out2, *common, '--jobs', '2'])
        check(r2.returncode == 0, f'gen --jobs 2 failed:\n{r2.stderr}')

        for mod in ('main', 'sdk'):
            s1 = snap_dir(os.path.join(out1, mod))
            s2 = snap_dir(os.path.join(out2, mod))
            check(set(s1) == set(s2), f'{mod}: file list differs between --jobs 1 and --jobs 2')
            for fn in s1:
                check(s1[fn][0] == s2[fn][0], f'{mod}/{fn}: content differs between --jobs 1 and --jobs 2')
            nchunks = sum(1 for fn in s1 if not fn.endswith('_table.c'))
            check_progress(r1.stderr, mod, nchunks, check)
            check_progress(r2.stderr, mod, nchunks, check)
            check(os.path.exists(os.path.join(out2, mod, 'lift_cache.json')), f'{mod}: missing lift_cache.json')

        # 2. Second run reuses 100% of cached chunks and preserves mtimes
        before = snap_dir(os.path.join(out2, 'main'))
        r_reuse = run_gen(['all', exefs, out2, *common, '--jobs', '2'])
        check(r_reuse.returncode == 0, f'reuse run failed:\n{r_reuse.stderr}')
        after = snap_dir(os.path.join(out2, 'main'))
        nmain = sum(1 for fn in before if not fn.endswith('_table.c'))
        check(f'main: wrote {nmain} chunks ({nmain} reused)' in r_reuse.stderr,
              f'expected full cache reuse ({r_reuse.stderr})')
        for fn in before:
            check(before[fn][1] == after[fn][1], f'main/{fn}: mtime changed despite cache hit')

        # 3. Editing one chunk invalidates only that chunk
        victim = os.path.join(out2, 'main', 'main_000.c')
        other = os.path.join(out2, 'main', 'main_001.c')
        other_mtime = os.stat(other).st_mtime_ns
        with open(victim, 'ab') as f:
            f.write(b'\n// dirtied\n')
        r_partial = run_gen(['all', exefs, out2, *common, '--jobs', '2'])
        check(r_partial.returncode == 0, f'partial rebuild failed:\n{r_partial.stderr}')
        check(f'main: wrote {nmain} chunks ({nmain - 1} reused)' in r_partial.stderr,
              f'expected 1 invalidated chunk ({r_partial.stderr})')
        check(os.stat(other).st_mtime_ns == other_mtime, 'main_001.c mtime changed when only main_000.c dirtied')
        check(open(victim, 'rb').read() == before['main_000.c'][0], 'main_000.c not cleanly restored')

        # 4. --no-cache and SAVAGEWIND_LIFT_CACHE=0 force full regeneration (0 reused)
        r_nocache = run_gen(['all', exefs, out2, *common, '--jobs', '2', '--no-cache'])
        check(r_nocache.returncode == 0, '--no-cache failed')
        check(f'main: wrote {nmain} chunks (0 reused)' in r_nocache.stderr, '--no-cache should report 0 reused')

        r_env = run_gen(['all', exefs, out2, *common, '--jobs', '2'], env={'SAVAGEWIND_LIFT_CACHE': '0'})
        check(r_env.returncode == 0, 'SAVAGEWIND_LIFT_CACHE=0 failed')
        check(f'main: wrote {nmain} chunks (0 reused)' in r_env.stderr,
              'SAVAGEWIND_LIFT_CACHE=0 should report 0 reused')

        # Sanity: cache JSON schema contains expected keys
        cj = json.load(open(os.path.join(out2, 'main', 'lift_cache.json'), encoding='utf-8'))
        check(cj.get('version') == 1 and len(cj.get('chunks', {})) == nmain, 'unexpected lift_cache.json schema')

        # 5. --regabi: the workers write the same calls as the parent, and a chunk lifted without it is not reused
        out3 = os.path.join(root, 'out3')
        r_ra1 = run_gen(['all', exefs, out1, *common, '--regabi', '--jobs', '1'])
        check(r_ra1.returncode == 0, f'gen --regabi --jobs 1 failed:\n{r_ra1.stderr}')
        check(f'main: wrote {nmain} chunks (0 reused)' in r_ra1.stderr, '--regabi must not reuse chunks lifted without it')
        r_ra2 = run_gen(['all', exefs, out3, *common, '--regabi', '--jobs', '2'])
        check(r_ra2.returncode == 0, f'gen --regabi --jobs 2 failed:\n{r_ra2.stderr}')
        for mod in ('main', 'sdk'):
            s1, s3 = snap_dir(os.path.join(out1, mod)), snap_dir(os.path.join(out3, mod))
            check(set(s1) == set(s3), f'{mod}: --regabi file list differs between --jobs 1 and --jobs 2')
            for fn in s1:
                check(s1[fn][0] == s3[fn][0], f'{mod}/{fn}: --regabi content differs between --jobs 1 and --jobs 2')
        check(b'GFN_PARAMS' in snap_dir(os.path.join(out3, 'main'))['main_000.c'][0], '--regabi chunks use GFN_PARAMS')

    print(f'ok: {checks} checks')


if __name__ == '__main__':
    main()
