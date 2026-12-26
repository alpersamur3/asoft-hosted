# Read bytes/strings/pointers out of a dyld shared cache by virtual address (all subcache files).
#   python3 -I dscread.py CACHEDIR_FILE ...  used as a module: Cache(path).read(addr, n), .cstr(addr), .ptr(addr)
import glob, os, struct
class Cache:
    def __init__(self, main):
        self.maps = []   # (addr, size, fileoff, path, slideinfo_off, slideinfo_size)
        base = main
        for p in sorted(glob.glob(base + '*')):
            suf = p[len(base):]
            if suf in ('.symbols', '.atlas') or suf.endswith('.map'):
                continue
            with open(p, 'rb') as f:
                h = f.read(0x200)
                if h[:7] != b'dyld_v1':
                    continue
                off, cnt = struct.unpack_from('<II', h, 0x138)
                f.seek(off)
                for i in range(cnt):
                    a, s, fo, so, ss, fl, mp, ip = struct.unpack('<QQQQQQII', f.read(56))
                    self.maps.append((a, s, fo, p, so, ss))
        self.files = {}
    def _file(self, p):
        if p not in self.files:
            self.files[p] = open(p, 'rb')
        return self.files[p]
    def locate(self, addr):
        for a, s, fo, p, so, ss in self.maps:
            if a <= addr < a + s:
                return p, fo + addr - a
        raise KeyError(hex(addr))
    def read(self, addr, n):
        p, o = self.locate(addr)
        f = self._file(p)
        f.seek(o)
        return f.read(n)
    def u32(self, addr): return struct.unpack('<I', self.read(addr, 4))[0]
    def u64(self, addr): return struct.unpack('<Q', self.read(addr, 8))[0]
    def ptr(self, addr, base=0x180000000):
        v = self.u64(addr)
        return base + (v & 0x3ffffffff)    # slide info v5: runtimeOffset in bits 0-33 (regular and auth alike)
    def cstr(self, addr):
        out = b''
        while True:
            c = self.read(addr + len(out), 64)
            i = c.find(b'\0')
            if i >= 0:
                return (out + c[:i]).decode('latin1')
            out += c
