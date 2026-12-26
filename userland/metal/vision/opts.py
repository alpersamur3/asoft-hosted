# The option and float name tables of QuartzCore's init_debug (24N120 visionOS 27.2): names pointer arrays at BT (299 bool
# options, stored at _ca_debug_options + N) and BF (96 floats, stored at debug_values + 4 * N).
#   python3 -I opts.py CACHE_MAIN_FILE
import sys
import os; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dscread import Cache
c = Cache(sys.argv[1] if len(sys.argv) > 1 else '/root/asoft-vision/vm/dsc/dyld_shared_cache_arm64e')
print('maps', len(c.maps), file=sys.stderr)
bt, bf = 0x1e0caa600, 0x1e0caaf58
for i in range(299):
    print('bool', i, hex(0x1ed027b88 + i), c.cstr(c.ptr(bt + 8 * i)))
for i in range(96):
    print('float', i, hex(0x1ed027cc8 + 4 * i), c.cstr(c.ptr(bf + 8 * i)))
