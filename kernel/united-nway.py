#!/usr/bin/env python3
"""united-nway.py: one source file for several kernels, selected by the compiler (the N-way form of united-source.py).

Every kernel names itself to the compile with -DASOFT_SYS_<NAME>=1 (NAME: IOS27, MACOS, WATCHOS, IOS16; the generator
kernel/build-hosted.sh -> oneios-tool reads the OS profile's `system` file). A line that not every kernel has sits in a
block that says which kernels have it:

    #if defined(ASOFT_SYS_IOS27) || defined(ASOFT_SYS_MACOS) /* united: ios27 macos */
    ...
    #endif /* united */

  merge   NAME=FILE [NAME=FILE ...] > UNITED        (the order of the arguments is the order of the first-come lines)
  extract UNITED NAME                                (the file of one kernel, byte for byte as it was)
  check   UNITED NAME=FILE [...]                     (every extraction equals its original)
  cpp     UNITED NAME=FILE [...]                     (gcc -E -P of the united file with -DASOFT_SYS_NAME equals that of the original)
"""
import difflib, re, subprocess, sys, tempfile, os

DIRECTIVE = re.compile(r'^\s*#\s*(if|ifdef|ifndef|else|elif|endif)\b')
OPEN = re.compile(r'^#if defined\(ASOFT_SYS_[A-Z0-9]+\)(?: \|\| defined\(ASOFT_SYS_[A-Z0-9]+\))* /\* united: ([a-z0-9 ]+) \*/$')
END = '#endif /* united */'


def read(p):
    with open(p, newline='') as f:
        t = f.read()
    ls = t.splitlines(True)
    if ls and not ls[-1].endswith('\n'):
        raise SystemExit(p + ': no final newline')
    return ls


def balanced(lines, start_in_comment=False):
    depth = 0
    comment = start_in_comment
    for line in lines:
        if not comment and DIRECTIVE.match(line):
            d = DIRECTIVE.match(line).group(1)
            if d in ('if', 'ifdef', 'ifndef'):
                depth += 1
            elif d == 'endif':
                depth -= 1
                if depth < 0:
                    return False
            elif depth == 0:
                return False
        i = 0
        while i < len(line):
            if comment:
                j = line.find('*/', i)
                if j < 0:
                    break
                comment = False
                i = j + 2
            else:
                j, k = line.find('/*', i), line.find('//', i)
                if k >= 0 and (j < 0 or k < j):
                    break
                if j < 0:
                    break
                comment = True
                i = j + 2
    return depth == 0 and not comment


def merge(named):
    names = [n for n, _ in named]
    merged = [(l, {named[0][0]}) for l in named[0][1]]
    for name, lines in named[1:]:
        base = [l for l, _ in merged]
        sm = difflib.SequenceMatcher(None, base, lines, autojunk=False)
        out = []
        for tag, i1, i2, j1, j2 in sm.get_opcodes():
            if tag == 'equal':
                out += [(base[i], merged[i][1] | {name}) for i in range(i1, i2)]
            else:
                out += merged[i1:i2]
                out += [(l, {name}) for l in lines[j1:j2]]
        merged = out
    # runs of equal sets
    runs = []
    for l, s in merged:
        if runs and runs[-1][1] == s:
            runs[-1][0].append(l)
        else:
            runs.append([[l], set(s)])
    # every run must keep conditionals and comments whole, for the kernels that have it: widen by merging with a neighbour
    changed = True
    while changed:
        changed = False
        for k, (ls, s) in enumerate(runs):
            comment_before = False
            if not balanced(ls, False) or False:
                # join with the next run (the union of the lines in file order is kept by listing both runs' lines in
                # sequence, each run keeping its own tag): done by a nested block, so merge only when a neighbour exists
                pass
    return runs, names


def emit(runs, names):
    allset = set(names)
    out = []
    for ls, s in runs:
        if s == allset:
            out += ls
        else:
            order = [n for n in names if n in s]
            cond = ' || '.join('defined(ASOFT_SYS_%s)' % n.upper() for n in order)
            out.append('#if %s /* united: %s */\n' % (cond, ' '.join(order)))
            out += ls
            out.append(END + '\n')
    return out


def extract(lines, name):
    out = []
    keep = True
    for line in lines:
        s = line.rstrip('\n')
        m = OPEN.match(s)
        if m:
            keep = name in m.group(1).split()
        elif s == END:
            keep = True
        elif keep:
            out.append(line)
    return out


def cpp(path, defines):
    with open(path, newline='') as f:
        t = f.read()
    t = re.sub(r'(?m)^[ \t]*#[ \t]*(include|import).*$', '', t)
    r = subprocess.run(['gcc', '-E', '-P', '-undef', '-nostdinc', '-x', 'c++'] + defines + ['-'], input=t, capture_output=True, text=True)
    return '\n'.join(l for l in r.stdout.splitlines() if l.strip()) + '|' + r.stderr


def main():
    cmd = sys.argv[1]
    if cmd == 'merge':
        named = [(a.split('=', 1)[0], read(a.split('=', 1)[1])) for a in sys.argv[2:]]
        runs, names = merge(named)
        bad = [k for k, (ls, s) in enumerate(runs) if not balanced(ls)]
        sys.stderr.write('runs %d, runs with an unbalanced conditional or comment: %d\n' % (len(runs), len(bad)))
        sys.stdout.write(''.join(emit(runs, names)))
    elif cmd == 'extract':
        sys.stdout.write(''.join(extract(read(sys.argv[2]), sys.argv[3])))
    else:
        u = sys.argv[2]
        bad = 0
        for a in sys.argv[3:]:
            n, p = a.split('=', 1)
            if cmd == 'check':
                ok = ''.join(extract(read(u), n)) == open(p, newline='').read()
            else:
                with tempfile.NamedTemporaryFile('w', suffix='.cpp', delete=False) as f:
                    f.write(''.join(extract(read(u), n)) if False else '')
                ok = cpp(u, ['-DASOFT_SYS_%s=1' % n.upper()]) == cpp(p, ['-DASOFT_SYS_%s=1' % n.upper()])
                os.unlink(f.name)
            print('%-8s %s' % (n, 'ok' if ok else 'DIFFERS'))
            bad += not ok
        sys.exit(1 if bad else 0)


main()
