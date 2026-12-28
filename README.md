# Slotmog

Transmog for bg3, per character and per slot. Native dll, no script extender needed

- Right click a slot on the character sheet -> Choose Appearance
- Works on empty slots too
- Hide slots, dye looks
- Controller UI
- Co-op: you can dress your own characters. people without the mod just see your normal gear

Looks are stored next to the save file (`.slotmog`)

## Install

Put `version.dll` in the game's `bin` folder.

If a patch/new version breaks it you get a message once and the mod will stay off. Log is in `%LOCALAPPDATA%\Slotmog\slotmog.log`

## Building

Needs VS 2022 build tools (path is hardcoded in the .bat files, feel free to change)

    native\build_release.bat     -> native\out\release\version.dll
    native\build_devproxy.bat    -> dev build + loader

After a game update run `native\tools\check_signatures.py <bg3_dx11.exe>` to see which patterns died (needs pefile)

## Credits

See CONTRIBUTORS.md. We used Claude and Codex for some of the scripts in re/tools, and to explain decompiled functions (re/ai)

## Known issues

- shield looks need an actual off hand item
