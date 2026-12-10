net

read how script extender does it first, same idea here

ecl::EoCClient* 145fdb270, +98 GameClient
esv::EoCServer* 145ff13f0, +a8 GameServer
peer: +238 message registry, +330 protocols { data, cap, count }, +418 host id
14402f9f0 peer PreUpdate, once per frame

- messages are vtables, nobody checks where they come from
- first 0x20 bytes of a message are the game's
- take from the pool 1440399c0, give back 144039a80, has to be the game's allocator (1441704e0 / 1441705c0)
- vanilla ids stop at 325, SE is 400
- unknown message id = crash on the other side. so only send if we know they have it

who has it: ClientConnectMessage, vtable 145551d28, build string at +40. put a marker behind it, vanilla doesn't care.
SE hooks Serialize there too, change the vtable entry not the code

todo what happens if the host leaves
