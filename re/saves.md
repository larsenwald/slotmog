Saving and loading (L)

142a3d1c0   job that writes the package. Not on the game thread, copy everything before it starts
14416ae10   moves a file. When it returns to 142a3ceca the .lsv is where it belongs
142a397a0   prepares a load, third argument is the name
14188432c   the client's "state changed" goes through here. 7 menu, 15 unload, 18 running
1417ef173   the call to that

14188432c is two instructions long. MinHook says no. Patching the call instead.

job +10 -> output, starts with the name of the save, +120 = it worked
