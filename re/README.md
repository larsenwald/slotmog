Notes on bg3_dx11.exe 4.1.1.7854485, image base 0x140000000. Mostly for ourselves so we don't have to find everything twice.
Initials say who to ask. If something says "?" nobody checked it.

addresses.txt is the flat list of everything that has a name so far.

    set BG3_EXE=C:\path\to\bg3_dx11.exe
    python tools/bgdis.py func 14199b710
    python tools/callers.py 141fa9490

needs pefile, capstone, numpy

callers.py and gref.py are written by Claude, I needed something that finds callers without waiting for Ghidra.
bgdis.py and sig.py are mine (L). ai/ is answers we got from Claude when we were stuck. Check them before you use them, two out of two were partly wrong.
I asked Codex about the pose stuff a few times too but nothing from that was worth keeping.

sig.py prints the SIG( line for an address, paste it into game_signatures.inc.
