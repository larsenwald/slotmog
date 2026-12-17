# checks game_signatures.inc against a bg3 exe
# python check_signatures.py <bg3_dx11.exe>
import os, re, struct, sys
import pefile

inc = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'src', 'game_signatures.inc')
pe = pefile.PE(sys.argv[1], fast_load=True)
text = next(s for s in pe.sections if s.Name.startswith(b'.text'))
code = text.get_data()[:text.Misc_VirtualSize]
bad = 0
for line in open(inc, encoding='utf-8'):
    m = re.match(r'SIG\((\w+), (Direct|Rip), (\d+), (0x\w+), [012], "([0-9A-F? ]+)"\)', line)
    if not m:
        if line.strip() and not line.startswith('//'):
            print('???', line.strip())
            bad += 1
        continue
    name, mode, off, steam, pat = m.groups()
    rx = re.compile(b''.join(b'.' if x == '??' else re.escape(bytes.fromhex(x)) for x in pat.split()), re.S)
    # regex over the whole exe takes ages, look for the longest piece without ?? first
    run = max(re.finditer(r'[0-9A-F]{2}( [0-9A-F]{2})*', pat), key=lambda r: len(r[0]))
    key, back = bytes.fromhex(run[0]), run.start() // 3
    hits, i = [], code.find(key)
    while i >= 0:
        if i >= back and rx.match(code, i - back):
            hits.append(i - back)
        i = code.find(key, i + 1)
    if len(hits) != 1:
        print(name, 'NOT FOUND' if not hits else '%d hits' % len(hits))
        bad += 1
        continue
    at = hits[0] + int(off)
    rva = text.VirtualAddress + at
    if mode == 'Rip':
        rva += 4 + struct.unpack_from('<i', code, at)[0]
    print(name, hex(rva), '' if rva == int(steam, 16) else 'moved, was ' + steam)
print(bad, 'bad')
sys.exit(bad > 0)
