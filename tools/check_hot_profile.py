#!/usr/bin/env python3
"""Fails when a function that runs for every draw no longer fits the profile that PGO=use builds with.

  make check-hot-profile                        with this Makefile's flags and tools/pgo/runtime.profdata
  python3 tools/check_hot_profile.py [--profile FILE] [--list] -- clang <flags>

A branch or a loop more in a function, and clang drops what the profile knows of it: it is built as if nobody had ever
run it, and a release build only says how many functions that happened to, not which. In draw_ that costs 8 to 11% of
the frame rate at Kakariko and Hateno. So before a change to such a function is merged: move what it adds into a function
of its own and call that without a condition of its own (a call alone changes nothing), or plan a new training
(tools/pgo/README.md).

Which functions: those the profile says ran about as often as draw_, or more, and that are big enough to matter
(--list). Which lost it: clang says so in its own output, where a function with a profile has an entry count. Needs the
clang that made the profile, or a later one, and llvm-profdata; a few seconds, nothing is linked.
"""
import argparse
import concurrent.futures
import glob
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
KNOWN = os.path.join(ROOT, 'tools', 'pgo', 'hot_profile_known.txt')
YARDSTICK = 'exec.c:draw_'
OFTEN = 0.9    # of the yardstick's calls
COUNTERS = 8   # branches and loops, about: less is small enough to be inlined or not to matter


def profdata_tool(cc):
    named = os.environ.get('LLVM_PROFDATA')
    if named:
        return named
    where = shutil.which(cc)
    beside = shutil.which('llvm-profdata', path=os.path.dirname(os.path.realpath(where))) if where else None
    return beside or shutil.which('llvm-profdata')


def hot_functions(tool, profile):
    """[(calls, counters, name)] of the profile's functions to look at; a static one's name is file.c:function"""
    r = subprocess.run([tool, 'show', '--all-functions', profile], capture_output=True, text=True, encoding='utf-8')
    if r.returncode:
        sys.exit('llvm-profdata cannot read %s:\n%s' % (profile, r.stderr.strip()))
    every = [(int(calls), int(counters), name) for name, counters, calls in
             re.findall(r'^  (\S.*):\n    Hash: \S+\n    Counters: (\d+)\n    Function count: (\d+)', r.stdout, re.M)]
    draws = [calls for calls, _, name in every if name == YARDSTICK]
    if not draws or not draws[0]:
        sys.exit('%s has no calls of %s: it is not a profile of the game being played' % (profile, YARDSTICK))
    return sorted((f for f in every if f[0] >= draws[0] * OFTEN and f[1] >= COUNTERS), key=lambda f: -f[1])


def sources(names):
    """name -> the files of runtime/ that may define it"""
    files = {}
    for p in glob.glob(os.path.join(ROOT, 'runtime', '**', '*.c'), recursive=True):
        with open(p, encoding='utf-8', errors='replace') as f:
            files[os.path.relpath(p, ROOT).replace(os.sep, '/')] = f.read()
    out = {}
    for name in names:
        base, _, function = name.rpartition(':')
        begins = re.compile(r'^[A-Za-z_][^;\n]*\b%s\s*\(' % re.escape(function), re.M)
        # (a static one may come from a header its file includes: looked for in the file whatever its text says)
        out[name] = [p for p, text in files.items() if (os.path.basename(p) == base if base else begins.search(text))]
    return out


def entry_counts(cc, path):
    """{function: its entry count, None without a profile} of a file, or the compiler's error"""
    r = subprocess.run(cc + ['-w', '-g0', '-Xclang', '-disable-llvm-passes', '-emit-llvm', '-S', path, '-o', '-'],
                       cwd=ROOT, capture_output=True, text=True, encoding='utf-8', errors='replace')
    if r.returncode:
        return r.stderr.strip()
    counts = dict(re.findall(r'^(!\d+) = !\{!"function_entry_count", i64 (-?\d+)', r.stdout, re.M))
    out = {}
    for line in re.findall(r'^define .*$', r.stdout, re.M):
        name = re.search(r'@"?([\w.$]+)"?\(', line)
        prof = re.search(r' !prof (!\d+)', line)
        if name:
            out[name.group(1)] = int(counts[prof.group(1)]) if prof and prof.group(1) in counts else None
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--profile', default=os.path.join('tools', 'pgo', 'runtime.profdata'))
    ap.add_argument('--list', action='store_true', help='print the functions looked at, with their calls and counters')
    ap.add_argument('compiler', nargs='*', help='the compiler and its flags, after --')
    a = ap.parse_args()
    cc = a.compiler or ['clang']
    tool = profdata_tool(cc[0])
    if not tool:
        sys.exit('llvm-profdata not found (LLVM_PROFDATA=<path>)')
    profile = os.path.join(ROOT, a.profile)
    hot = [f for f in hot_functions(tool, profile) if not re.search(r'\.(cpp|mm):|^_Z', f[2])]  # (C only, as all of them are)
    if a.list:
        for calls, counters, name in hot:
            print('%6d counters %14d calls  %s' % (counters, calls, name))
        return 0
    where = sources([name for _, _, name in hot])
    paths = sorted({p for ps in where.values() for p in ps})
    with concurrent.futures.ThreadPoolExecutor(min(8, os.cpu_count() or 1)) as pool:
        seen = dict(zip(paths, pool.map(lambda p: entry_counts(cc + ['-fprofile-instr-use=' + profile], p), paths)))
    for p, r in seen.items():
        if isinstance(r, str):
            sys.exit('%s does not compile here:\n%s' % (p, r))
    with open(KNOWN, encoding='utf-8') as f:
        known = {line.split()[0] for line in f if line.strip() and not line.startswith('#')}
    bad = old = 0
    for calls, counters, name in hot:
        function = name.rpartition(':')[2]
        found = [(p, seen[p][function]) for p in where[name] if function in seen[p]]
        if any(count for _, count in found):
            if name in known:
                print('%s has its profile again: take it out of tools/pgo/hot_profile_known.txt' % name)
            continue
        if name in known:
            old += 1
            continue
        bad += 1
        if not found:
            print('%s: %d counters in the profile, and no function of that name is built now' % (name, counters))
        elif found[0][1] is None:
            print('%s: %s changed since the profile, which no longer fits it (%d counters)' % (found[0][0], function, counters))
        else:
            print('%s: the profile says %s never runs. Is a function declared in its body? (tools/check_local_decls.py)' %
                  (found[0][0], function))
    print('%d functions that run for every draw, %d without their profile and known, %d to put right%s' %
          (len(hot), old, bad, ': see the top of tools/check_hot_profile.py' if bad else ''))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
