Looks turning into other items (L)

FixedString = index into the table at 14604c320. Every string has a counter in the header in front of it. At 0 the
place is free and the next new string gets it.

What we did: write the id of the look into RootTemplateId. Nobody counted that.
What the game does: when the item unloads it gives back whatever id is in there. Counter goes down.
Load often enough and it's 0. Next new string moves in, and the mace is a barrel.

Watched the counter of one look over 6 loads: 9 8 7 6 5 4.

1440f7f90 assigns and counts. Use that everywhere, never write the number yourself.
