"""Disassemble around addresses using exact .pdata function bounds.
usage: python bgdis.py <va> [before=12] [after=20]   (va hex)   or   python bgdis.py func <va>  (whole function)
"""
import os, sys, bisect, struct
import pefile, capstone

EXE = os.environ["BG3_EXE"]
pe = pefile.PE(EXE, fast_load=True)
base = pe.OPTIONAL_HEADER.ImageBase
data = open(EXE, 'rb').read()
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)

def va2off(va):
    rva = va - base
    for s in pe.sections:
        if s.VirtualAddress <= rva < s.VirtualAddress + max(s.Misc_VirtualSize, s.SizeOfRawData):
            return s.PointerToRawData + rva - s.VirtualAddress

_pd = [s for s in pe.sections if s.Name.startswith(b'.pdata')][0]
_raw = data[_pd.PointerToRawData:_pd.PointerToRawData + _pd.Misc_VirtualSize]
FUNCS = sorted((b, e) for b, e, u in struct.iter_unpack('<III', _raw[:len(_raw)//12*12]) if b)
_BEG = [b for b, e in FUNCS]

def bounds(va):
    i = bisect.bisect_right(_BEG, va - base) - 1
    return base + FUNCS[i][0], base + FUNCS[i][1]

def insns(start, end):
    off = va2off(start)
    return list(md.disasm(data[off:off + (end - start)], start))

def fmt(i, mark=None):
    return f"{'>>' if mark else '  '} {i.address:x}: {i.mnemonic} {i.op_str}"

if __name__ == '__main__':
    if sys.argv[1] == 'func':
        va = int(sys.argv[2], 16); s, e = bounds(va)
        print(f"; func {s:x}-{e:x}")
        for i in insns(s, e): print(fmt(i))
    else:
        va = int(sys.argv[1], 16)
        before = int(sys.argv[2]) if len(sys.argv) > 2 else 12
        after = int(sys.argv[3]) if len(sys.argv) > 3 else 20
        s, e = bounds(va)
        L = insns(s, e)
        k = next(n for n, i in enumerate(L) if i.address <= va < i.address + i.size)
        print(f"; func {s:x}-{e:x}")
        for i in L[max(0, k - before):k + after]: print(fmt(i, i.address <= va < i.address + i.size))
