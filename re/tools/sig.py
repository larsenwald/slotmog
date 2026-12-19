# Generate unique patterns for functions (dx11 VA), check them on bg3.exe (Vulkan) too. usage: sig.py name=0xVA ...
import sys,re,pefile,capstone
from bgdis import pe,base,data
import os
B=os.environ['BG3_VK']   # bg3.exe
def text(p):
    s=[s for s in p.sections if s.Name.startswith(b'.text')][0]; return s.VirtualAddress,s.get_data()
t0,c0=text(pe); pv=pefile.PE(B,fast_load=True); t1,c1=text(pv)
md=capstone.Cs(capstone.CS_ARCH_X86,capstone.CS_MODE_64); md.detail=True
def mk(va,n):
    o=va-base-t0; out=[]
    for i in md.disasm(c0[o:o+n+16],va):
        b=list(i.bytes); m=[1]*len(b)
        if i.modrm and (i.modrm&0xc7)==5: 
            for k in range(i.disp_offset,i.disp_offset+4): m[k]=0
        if i.mnemonic[0]=='j' or i.mnemonic=='call':
            if i.imm_offset:
                for k in range(i.imm_offset,i.imm_offset+i.imm_size): m[k]=0
        out+=[(x if y else None) for x,y in zip(b,m)]
        if len(out)>=n: break
    while out and out[-1] is None: out.pop()
    return out[:127]
def rx(p): return re.compile(b''.join(b'.' if x is None else re.escape(bytes([x])) for x in p),re.S)
for a in sys.argv[1:]:
    n,v=a.split('='); v=int(v,16)
    for ln in (16,24,32,40,48,60,72,90,110,127):
        p=mk(v,ln); h=[m.start() for m in rx(p).finditer(c0)]
        if len(h)==1: break
    hv=[m.start()+t1 for m in rx(p).finditer(c1)]
    print('SIG(%s, Direct, 0, 0x%08x, 2, "%s")'%(n,v-base,' '.join('??' if x is None else '%02X'%x for x in p)),'dx',len(h),'vk',len(hv),[hex(x) for x in hv[:3]])
