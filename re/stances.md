Stances (L)

Client and server each pick an animation. Damage happens at events in the server's one. If only we change it the hit comes
too early or too late (bow with a crossbow look: arrow leaves before she pulls the string).

141192100   pick stance
141195390   same for throwing
141195530   families of both hands
143433bf0   server, updates the stance
141a189c0, 1432e01b0   ask for a refresh, client / server
143c70540   find the animation

stance is a FixedString at +10 of ls::AnimationSetComponent

Server is another thread. Don't read client components there, I did, it works for ten minutes.

143c70540 finds nothing = no animation, sometimes no damage either
