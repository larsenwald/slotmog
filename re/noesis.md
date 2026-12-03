noesis (N)

no symbols but every class can tell you its name (1445d8230), that's how I found most of this: hook something, print the
type names, click around

ParseXaml 1445c3cc0, you own the reference it returns
SetDataContext / Get 1445aa500 / 1445aa4d0
FindName 1445ac330
GetItemsSource 144624a10
1420e86e0 update of all widgets, UI thread. do everything from here
Panel children 1445bfea0
collections: count 1445c2c70, get 1445c2a60, add 1445c2d10, remove 1445c2d80

visual tree: vtable 14 = child count, 15 = child(i), parent is +a8

setting properties: see ai/noesis-setvalue.md

crashes I had so far:
- kept a pointer to a cell, scrolled, cell was recycled. retain it or look it up again
- touched a widget from the game thread
