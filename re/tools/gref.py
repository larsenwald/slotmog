"""usage: python gref.py <va-hex>...  -> functions reading/writing that global (rip-relative)"""
import sys, numpy as np
from bgdis import pe, base, data, bounds, insns, fmt
text = [s for s in pe.sections if s.Characteristics & 0x20000000]
def refs(t):
    hits = []
    for s in text:
        raw = np.frombuffer(data, dtype=np.uint8, count=s.SizeOfRawData, offset=s.PointerToRawData)
        n = len(raw) - 8
        d = (raw[:n].astype(np.int64) | (raw[1:n+1].astype(np.int64) << 8) | (raw[2:n+2].astype(np.int64) << 16) | (raw[3:n+3].astype(np.int64) << 24))
        d = np.where(d >= 2**31, d - 2**32, d)
        va = base + s.VirtualAddress + np.arange(n, dtype=np.int64)
        for extra in (0, 1, 4):   # trailing imm8/imm32 after disp
            hits += [int(x) for x in va[np.nonzero(va + 4 + extra + d == t)[0]]]
    return sorted(set(hits))
for a in sys.argv[1:]:
    t = int(a, 16)
    for r in refs(t):
        s, e = bounds(r)
        L = insns(s, e)
        hit = [i for i in L if i.address <= r < i.address + i.size]
        print(f"{a}: ref {r:x} func {s:x} size {e-s:#x}  {fmt(hit[0]) if hit else '?'}")
