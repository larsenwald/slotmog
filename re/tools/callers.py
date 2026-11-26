"""usage: python callers.py <func-va-hex>...  -> direct call/jmp sites + pointer refs (vtables)"""
import sys, numpy as np, struct
from bgdis import pe, base, data, bounds
text = [s for s in pe.sections if s.Characteristics & 0x20000000]
for a in sys.argv[1:]:
    t = int(a, 16)
    for s in text:
        raw = np.frombuffer(data, dtype=np.uint8, count=s.SizeOfRawData, offset=s.PointerToRawData)
        n = len(raw) - 5
        d = (raw[1:n+1].astype(np.int64) | (raw[2:n+2].astype(np.int64) << 8) | (raw[3:n+3].astype(np.int64) << 16) | (raw[4:n+4].astype(np.int64) << 24))
        d = np.where(d >= 2**31, d - 2**32, d)
        va = base + s.VirtualAddress + np.arange(n, dtype=np.int64)
        m = np.nonzero(((raw[:n] == 0xE8) | (raw[:n] == 0xE9)) & (va + 5 + d == t))[0]
        for i in m:
            c = int(va[i]); fs, fe = bounds(c)
            print(f"{a}: {'call' if raw[i]==0xE8 else 'jmp '} from {c:x} in func {fs:x} (size {fe-fs:#x})")
    # absolute pointers (vtables / function tables)
    pat = struct.pack('<Q', t)
    i = data.find(pat)
    while i != -1:
        print(f"{a}: pointer at file off {i:#x}")
        i = data.find(pat, i + 1)
