import struct,sys,subprocess
def segs(d):
    ncmds=struct.unpack('<I',d[16:20])[0]; off=32; s=[]
    for i in range(ncmds):
        cmd,sz=struct.unpack('<II',d[off:off+8])
        if cmd==0x19:
            n=d[off+8:off+24].rstrip(b'\0').decode(); vm,vs,fo,fs=struct.unpack('<QQQQ',d[off+24:off+56]); s.append((n,vm,vs,fo,fs))
        off+=sz
    return s
x=open('/root/asoft-watch/k3/xnu.macho','rb').read(); kc=open('/root/asoft-watch/k3/kernel.kc','rb').read()
sx=segs(x); sk=segs(kc)
def fo(s,va):
    for n,vm,vs,f,fs in s:
        if vm<=va<vm+fs: return f+va-vm
fn=0xfffffff007bee5b0; ask=0xfffffff007bfa218
body=x[fo(sx,fn):fo(sx,fn)+0x2c]   # up to and including the bl? bl at +0x2c; compare first 0x2c bytes
hits=[]; i=kc.find(body)
while i>=0: hits.append(i); i=kc.find(body,i+1)
print('function body hits in kc (file offsets):',[hex(h) for h in hits])
for h in hits:
    for n,vm,vs,f,fs in sk:
        if f<=h<f+fs: va=vm+h-f; print('  va',hex(va),n)
        # bl at +0x2c : target
    ins=struct.unpack('<I',kc[h+0x2c:h+0x30])[0]
    imm=ins&0x3ffffff; imm-= (1<<26) if imm>>25 else 0
    print('  bl at +0x2c: opcode %08x -> target va %#x'%(ins, va+0x2c+imm*4))
base=sk[0][1]
for h in hits:
    for n,vm,vs,f,fs in sk:
        if f<=h<f+fs: va=vm+h-f
    want=(va-base)&0xffffffff
    cnt=0
    for off in range(0,len(kc)-8,8):
        raw=struct.unpack_from('<Q',kc,off)[0]
        if raw>>63 and (raw&0xffffffff)==want and ((raw>>32)&0xffff)==0x9cdc and (raw>>48)&1:
            print('  vtable slot word at file %#x: %016x'%(off,raw))
            nb=[struct.unpack_from('<Q',kc,off+k*8)[0] for k in (-1,1)]
            print('  neighbours (slot189, slot191) diversities: %#x %#x'%((nb[0]>>32)&0xffff,(nb[1]>>32)&0xffff))
            cnt+=1
    print('  slot words found:',cnt)
