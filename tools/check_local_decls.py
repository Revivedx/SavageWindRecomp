#!/usr/bin/env python3
"""Fails when a function of runtime/ declares another function in its body.

  python3 tools/check_local_decls.py            compare runtime/**/*.c with tools/pgo/local_decls_known.txt
  python3 tools/check_local_decls.py --list     print every one there is, in the format of that file (file, function around it, function declared)

    void draw(void) {
        extern uint64_t frame_counter(void);    // this: put it in the header, or at the top of the file
        extern uint32_t view_gen;               // a variable is fine

Clang (21 and 23, at least) gives such a function, when it is defined in another file, a counter of its own in the
profile. Nothing ever adds to that counter, and PGO=use reads it as the count of the function around it, without a
warning: a function that runs 800 times a frame is built as one that never runs (tools/pgo/README.md). Needs only
Python 3.8 or later.
"""
import os
import re
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
KNOWN = os.path.join(ROOT, 'tools', 'pgo', 'local_decls_known.txt')
BLANK = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.S)
PREPROCESSOR = re.compile(r'^[ \t]*#(?:[^\n\\]|\\.|\\\n)*', re.M)
# "type name(parameters)" with nothing before it but the type; a call has no type, or a keyword in its place
DECL = re.compile(r'\s*(extern\s+)?((?:[A-Za-z_]\w*[\s*]+)+)([A-Za-z_]\w*)\s*\(([^()]|\([^()]*\))*\)\s*(?:,.*)?$', re.S)
NOT_TYPES = {'return', 'else', 'do', 'goto', 'case', 'default', 'sizeof', 'typedef', 'if', 'while', 'for', 'switch', 'asm', '__asm__', '__asm'}


def blank(m):
    return re.sub(r'[^\n]', ' ', m.group(0))


def local_decls(text):
    """(line, function around it, function declared) of each one in a C file."""
    text = PREPROCESSOR.sub(blank, BLANK.sub(blank, text))
    out, depth, start, around, is_function = [], 0, 0, None, False
    for i, c in enumerate(text):
        if c == '{':
            if depth == 0:
                head = re.sub(r'__attribute__\s*\(\(.*?\)\)', ' ', text[start:i], flags=re.S)
                m = re.search(r'([A-Za-z_]\w*)\s*\(', head)
                is_function = bool(m) and '=' not in head
                around = m.group(1) if m else None
            depth += 1
            start = i + 1
        elif c == '}':
            depth -= 1
            start = i + 1
        elif c == ';':
            m = DECL.match(text[start:i]) if depth and is_function else None
            if m and not NOT_TYPES & set(re.findall(r'\w+', m.group(2))):
                at = start + len(text[start:i]) - len(text[start:i].lstrip())
                out.append((text.count('\n', 0, at) + 1, around, m.group(3)))
            start = i + 1
    return out


def scan():
    found = {}
    for folder, _, files in os.walk(os.path.join(ROOT, 'runtime')):
        for name in files:
            if name.endswith('.c'):
                path = os.path.join(folder, name)
                with open(path, encoding='utf-8') as f:
                    for line, around, declared in local_decls(f.read()):
                        found.setdefault((os.path.relpath(path, ROOT).replace(os.sep, '/'), around, declared), line)
    return found


def main():
    found = scan()
    if '--list' in sys.argv[1:]:
        for k in sorted(found):
            print(*k)
        return 0
    with open(KNOWN, encoding='utf-8') as f:
        known = {tuple(l.split()): n for n, l in enumerate(f, 1) if l.strip() and not l.startswith('#')}
    bad = 0
    for k in sorted(set(found) - set(known)):
        bad += 1
        print(f'{k[0]}:{found[k]}: {k[1]} declares {k[2]}() in its body: include its header, or declare it at the top of the file '
              '(clang then builds this function as one that never runs, tools/pgo/README.md)')
    for k in sorted(set(known) - set(found)):
        bad += 1
        print(f'tools/pgo/local_decls_known.txt:{known[k]}: the code no longer has this one (thank you): delete the line "{" ".join(k)}"')
    print(f'{len(found)} function declarations in function bodies, {len(known)} of them known' + (f': {bad} to put right' if bad else ''))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
