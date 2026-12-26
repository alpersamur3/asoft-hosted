import sys
import os; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dscread import Cache
c = Cache('/mnt/watchos-ro/root/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e')
print('maps', len(c.maps), file=sys.stderr)
bt, bf = 0x1e08cec10, 0x1e08cf568
for i in range(299):
    print('bool', i, hex(0x1ee89d440 + i), c.cstr(c.ptr(bt + 8 * i)))
for i in range(96):
    print('float', i, hex(0x1ee89d218 + 4 * i), c.cstr(c.ptr(bf + 8 * i)))
