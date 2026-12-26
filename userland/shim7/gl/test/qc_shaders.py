#!/usr/bin/env python3
"""qc_shaders.py CACHE OUT: the whole GLSL programs stored in QuartzCore's __cstring (NUL separated), for the
test to compile. The output is Apple's text: a build product, never committed."""
import os
import sys

sys.path.insert(0, os.environ.get('DSC7_DIR', '/mnt/d/ios7/tools'))
from dsc7 import Cache  # noqa: E402

c = Cache(sys.argv[1])
base = c.find('QuartzCore.framework/QuartzCore')[0]
found = []
for seg, sec, addr, size, *_ in c.sects(base):
    if sec == '__cstring' or sec == '__const':
        found += [s for s in c.rd(addr, size).split(b'\0') if b'void main' in s and b';' in s and len(s) > 60]
open(sys.argv[2], 'wb').write(b''.join(s + b'\0' for s in found))
print(len(found), 'QuartzCore programs')
