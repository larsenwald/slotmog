asked Claude, 28 nov. pasted the decompiled 1445a9e00 and the vtable of dp+0x18

> The object at dp+0x18 is the property's value manager. Slot 17 of its vtable is SetValue(manager, object, dp, value*,
> priority, expression, metadata, destination) and slot 18 is ClearAnimation. The last argument selects the destination:
> 0 writes the base value, 1 writes the animation layer, which takes precedence over bindings and styles without
> overwriting them. That makes it suitable for temporary changes, since clearing the animation restores the original.
>
> Visibility is stored as an int. NoesisGUI follows the WPF enumeration: 0 Visible, 1 Hidden, 2 Collapsed.

the Visibility part is WRONG. 0 is collapsed, 2 is visible. (N)
