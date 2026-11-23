World model (L)

Started from Script Extender's component list: GameObjectVisual has a RootTemplateId. Put a write breakpoint on it, reloaded
the character, that ends up in 14199b710. That one builds the whole character.

14199b710   (out, World**, slot map*, ...)
141104750   u8(World**, handle*), what kind of visual an item has. 3 = nothing to draw
140793890   handle -> ecl::Item*, template at +0x40
14196d980   runs once a frame on the game thread, (VisualSystem*, World**). Good place for our own stuff
141c65da0, 141c66b00, 141c66240   in this order = full reload of the character

The look comes from the template and not from the stats!! So we only have to lie about the template while it builds.

slot map is { buckets, count, next, keys +20, values +30 }, value = item handle + flags

type ids of the components are globals that get filled at startup, mask with 7fff
    GameObjectVisual 14607e094, Wielding 14607e39c (owner), InventoryMember 14607e3bc (inventory, slot)

Two ways:
- swap the template pointer inside the build
- write RootTemplateId. Survives a rebuild, but the server might send the real one again?  -> it does when you swap items
