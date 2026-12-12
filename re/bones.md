Weapons, which bone (L)

141b53870 picks it from: equipment type, drawn, off hand, one handed. The arguments come from the callers and the two
callers don't agree:
    14199b710 world, a put away shield doesn't count as "something in the other hand"
    141fa9490 sheet, it does

equipment type (find it with 140ecfb20)
    +1c one handed family
    +24 main away   +28 main drawn
    +2c off away    +30 off drawn
    +34 two more for versatile

The animations are picked somewhere else, 141195530, from the real items. So bone and animation can disagree and then
she holds a dagger like a halberd.

template +578 = equipment type
weapon properties 400 two handed, 800 versatile, 1000 melee
