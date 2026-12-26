#!/usr/bin/env python3
"""One source file for the iOS 27 and the macOS kernel, selected by the compiler.

A file that the two kernels used to carry in two versions is kept once. Where the versions differ, the lines of each
version sit in a conditional block that tests XNU_TARGET_OS_OSX, which UniXNU's build defines for the macOS-target
kernel and not for the iOS one (kernel/patches/unixnu/0003-xnu-target.patch). Each block is marked with a comment that
starts with "united:", so that this script finds its own blocks and no others:

    #if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS */      lines of the macOS version
    #else /* united: iOS */                                                      lines of the iOS version
    #endif /* united */

    #if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS only */ lines only the macOS version has
    #endif /* united */
    #if !(defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX) /* united: iOS only */ lines only the iOS version has
    #endif /* united */

  united-source.py merge  IOS_FILE MAC_FILE > UNITED     (the blocks are made by a line diff; a block never cuts a
                                                          preprocessor conditional or a comment in two)
  united-source.py extract UNITED --system ios|macos     (the version of one kernel, byte for byte as it was)
  united-source.py check  UNITED --ios IOS_FILE --macos MAC_FILE   (both extractions equal the originals)

Files that are not preprocessed (JSON, Rust, shell, Markdown) are not handled here.
"""
import argparse, difflib, re, sys

MAC_COND = 'defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX'
OPEN_BOTH = f'#if {MAC_COND} /* united: macOS */'
ELSE_IOS = '#else /* united: iOS */'
OPEN_MAC = f'#if {MAC_COND} /* united: macOS only */'
OPEN_IOS = f'#if !({MAC_COND}) /* united: iOS only */'
END = '#endif /* united */'
MARKERS = (OPEN_BOTH, ELSE_IOS, OPEN_MAC, OPEN_IOS, END)
DIRECTIVE = re.compile(r'^\s*#\s*(if|ifdef|ifndef|else|elif|endif)\b')


def is_marker(line):
    return line.rstrip('\n').rstrip() in MARKERS


def scan(lines):
    """For each side group: (delta, min depth, in-comment at the end), over non-marker lines."""
    depth = mn = 0
    comment = False
    for line in lines:
        m = DIRECTIVE.match(line) if not comment else None
        if m:
            d = m.group(1)
            if d in ('if', 'ifdef', 'ifndef'):
                depth += 1
            elif d == 'endif':
                depth -= 1
            elif depth == 0:        # #else / #elif without an #if in the group
                mn = min(mn, -1)
            mn = min(mn, depth)
        # block comments and line comments (strings holding "/*" are not met in these files; check() would show it)
        i = 0
        n = len(line)
        while i < n:
            if comment:
                j = line.find('*/', i)
                if j < 0:
                    break
                comment = False
                i = j + 2
            else:
                j = line.find('/*', i)
                k = line.find('//', i)
                if k >= 0 and (j < 0 or k < j):
                    break
                if j < 0:
                    break
                comment = True
                i = j + 2
    return depth, mn, comment


def starts_in_comment(lines, upto):
    return scan(lines[:upto])[2]


def merge(ios, mac):
    sm = difflib.SequenceMatcher(None, ios, mac, autojunk=False)
    segs = []   # ['eq', lines] | ['grp', ios_lines, mac_lines]
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag == 'equal':
            segs.append(['eq', ios[i1:i2]])
        else:
            segs.append(['grp', ios[i1:i2], mac[j1:j2]])
    # a group must keep every preprocessor conditional and block comment whole, on both sides
    changed = True
    while changed:
        changed = False
        for k, seg in enumerate(segs):
            if seg[0] != 'grp':
                continue
            # absolute position test: the text before the group on one side (the sides agree before a group)
            before = [l for s in segs[:k] for l in (s[1] if s[0] == 'eq' else s[1])]
            ci, mi, ei = scan(seg[1])
            cm, mm, em = scan(seg[2])
            bad_start = scan(before)[2]
            if ci == 0 and cm == 0 and mi == 0 and mm == 0 and not ei and not em and not bad_start:
                continue
            # absorb a neighbouring equal line: after the group if it opens something, before it otherwise
            want_after = ci > 0 or cm > 0 or ei or em
            if want_after and k + 1 < len(segs) and segs[k + 1][0] == 'eq':
                nxt = segs[k + 1][1]
                seg[1] = seg[1] + [nxt[0]]
                seg[2] = seg[2] + [nxt[0]]
                if len(nxt) == 1:
                    del segs[k + 1]
                else:
                    segs[k + 1][1] = nxt[1:]
                changed = True
                break
            if k > 0 and segs[k - 1][0] == 'eq':
                prv = segs[k - 1][1]
                seg[1] = [prv[-1]] + seg[1]
                seg[2] = [prv[-1]] + seg[2]
                if len(prv) == 1:
                    del segs[k - 1]
                else:
                    segs[k - 1][1] = prv[:-1]
                changed = True
                break
            if k + 1 < len(segs) and segs[k + 1][0] == 'grp':     # two groups side by side: join
                seg[1] += segs[k + 1][1]
                seg[2] += segs[k + 1][2]
                del segs[k + 1]
                changed = True
                break
            sys.exit('merge: cannot keep a conditional or comment whole around ' + repr((seg[1] or seg[2])[:1]))
    # join groups that became neighbours
    out = []
    for seg in segs:
        if seg[0] == 'grp' and out and out[-1][0] == 'grp':
            out[-1][1] += seg[1]
            out[-1][2] += seg[2]
        else:
            out.append(seg)
    text = []
    for seg in out:
        if seg[0] == 'eq':
            text += seg[1]
        else:
            _, a, b = seg
            if a and b:
                text += [OPEN_BOTH + '\n'] + b + [ELSE_IOS + '\n'] + a + [END + '\n']
            elif b:
                text += [OPEN_MAC + '\n'] + b + [END + '\n']
            else:
                text += [OPEN_IOS + '\n'] + a + [END + '\n']
    return text


def extract(lines, system):
    out = []
    state = None        # None | 'mac' | 'ios' | 'both-mac' | 'both-ios'
    for line in lines:
        s = line.rstrip('\n').rstrip()
        if s == OPEN_BOTH:
            state = 'both-mac'
        elif s == OPEN_MAC:
            state = 'mac'
        elif s == OPEN_IOS:
            state = 'ios'
        elif s == ELSE_IOS:
            state = 'both-ios'
        elif s == END:
            state = None
        elif state is None:
            out.append(line)
        elif state in ('mac', 'both-mac') and system == 'macos':
            out.append(line)
        elif state in ('ios', 'both-ios') and system == 'ios':
            out.append(line)
    return out


def read(path):
    with open(path, newline='') as f:
        return f.read().splitlines(True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('cmd', choices=['merge', 'extract', 'check'])
    ap.add_argument('files', nargs='+')
    ap.add_argument('--system', choices=['ios', 'macos'])
    ap.add_argument('--ios')
    ap.add_argument('--macos')
    a = ap.parse_args()
    if a.cmd == 'merge':
        ios, mac = read(a.files[0]), read(a.files[1])
        for side in (ios, mac):
            if side and not side[-1].endswith('\n'):
                side[-1] += '\n'      # handled below: the final newline of each side is checked by check()
        sys.stdout.write(''.join(merge(ios, mac)))
    elif a.cmd == 'extract':
        sys.stdout.write(''.join(extract(read(a.files[0]), a.system)))
    else:
        u = read(a.files[0])
        bad = 0
        for system, path in (('ios', a.ios), ('macos', a.macos)):
            if ''.join(extract(u, system)) != open(path, newline='').read():
                print(f'{a.files[0]}: {system} extraction differs from {path}')
                bad += 1
        sys.exit(1 if bad else 0)


main()
