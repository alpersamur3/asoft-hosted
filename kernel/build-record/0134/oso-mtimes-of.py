import struct,sys
d=open('/root/asoft-ios16m/k11-fix/xnu.macho','rb').read()
n=struct.unpack_from('<I',d,16)[0]; off=32
sym=None
for i in range(n):
    cmd,sz=struct.unpack_from('<II',d,off)
    if cmd==2: sym=struct.unpack_from('<IIII',d,off+8)
    off+=sz
symoff,nsyms,stroff,strsize=sym
out={}
for i in range(nsyms):
    strx,typ,sect,desc,val=struct.unpack_from('<IBBHQ',d,symoff+i*16)
    if typ==0x66:
        s=d[stroff+strx:d.index(b'\0',stroff+strx)].decode()
        out[s]=val
O='/root/work/oneios/out/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/'
rows=[(v,s[len(O):]) for s,v in out.items() if s.startswith(O)]
print(len(out),len(rows),file=sys.stderr)
open('/mnt/c/Users/me/t1216/scan10/ios16-mtimes.txt','w').write(''.join(f'{v} {r}\n' for v,r in rows))
