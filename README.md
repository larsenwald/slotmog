# slotmog

transmog for bg3, per character and per slot. Native dll, no script extender needed (works next to it though)

- right click a slot on the character sheet -> Choose Appearance
- works on empty slots too
- hide slots, dye looks
- controller UI
- co-op: you can dress your own characters. people without the mod just see your normal gear

Looks are stored next to the save file (`.slotmog`)

## install

put `version.dll` in the game's `bin` folder. dx11 and vulkan both work.

if a patch/new version breaks it you get a message once and the mod will stay off. log is in `%LOCALAPPDATA%\Slotmog\slotmog.log`

## building

needs VS 2022 build tools (path is hardcoded in the .bat files, change it if yours is somewhere else)

    native\build_release.bat     -> native\out\release\version.dll
    native\build_devproxy.bat    -> dev build + loader

after a game update run `native\tools\check_signatures.py <bg3_dx11.exe>` to see which patterns died (needs pefile)

## credits

see CONTRIBUTORS.md. We used Claude and Codex for some of the scripts in re/tools, and to explain decompiled functions (re/ai)

## known issues

- shield looks need an actual off hand item
