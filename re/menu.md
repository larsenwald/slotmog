Right click menu (L)

Searched for who uses the "Examine" text handle, one of them is in 1412e5240. It makes every row like this:

    1412e41a0  (row** out, int action, record* 80 bytes, bool enabled)
    1412e6420  add the row to the list

click goes to 1415acf60, action id is at event+10. That one gets other events too, compare the type with what
141399140(0) returns or you'll react to everything.

text of a row: STDString at +48

If the id is unknown the game does nothing and closes the menu. We use 1000 and up.

empty slots (N): none of this runs, the menu never even opens. 1415be090 bails out when the slot has no entity. so we
have to open it ourselves
