import struct, sys
def oso(path):
    f = open(path, 'rb').read()
    magic, cputype, cpusub, ftype, ncmds, sizecmds, flags, _ = struct.unpack_from('<IiiIIIII', f, 0)
    p = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', f, p)
        if cmd == 2:
            symoff, nsyms, stroff, strsize = struct.unpack_from('<IIII', f, p+8)
        p += size
    out = []
    for i in range(nsyms):
        strx, ntype, nsect, ndesc, nvalue = struct.unpack_from('<IBBHQ', f, symoff + 16*i)
        if ntype == 0x66:
            s = f[stroff+strx: f.index(b'\0', stroff+strx)].decode()
            out.append((s, nvalue))
    return out
if __name__ == '__main__':
    a = oso(sys.argv[1])
    if len(sys.argv) == 2:
        for s, v in a: print(v, s)
    else:
        b = dict(oso(sys.argv[2]))
        for s, v in a:
            if b.get(s) != v: print('DIFF', s, v, b.get(s))
        print(len(a), 'OSO entries')
