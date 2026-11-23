Character sheet (L)

Changed the world model and the sheet still showed the old armour, because it's a different entity with its own code.

141fa9490   request for one slot (out, u8 slot, {handle, world}*, params*, char)
141889200   update one slot (paperdoll*, x*, slot)
141888e70   what the game calls when a slot changes. Also redoes the body mask
141fb0cf0   called per slot, says which body parts to cut away

paperdoll: +8 its entity, +10 the character. Gone when you close the panel, so check it every time.

Calling 141889200 looked right until I hid the chest and there was a hole where it used to be. Use 141888e70.
