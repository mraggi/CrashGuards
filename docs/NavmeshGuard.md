# NavmeshGuard

**When it happens.** People look for a way to walk, most often in a fight or at a settlement, and the game closes.

**In the crash log.** One of nine addresses, for four different mistakes:

| Address in `Fallout4.exe` | What goes wrong | Is the cause repaired? |
|---|---|---|
| +0799DDA, +0799DEB, +079A6A8, +079A6B9 | a list moves while it is being read | yes |
| +079AF29, +079AF39 | a list is read past its end | yes |
| +1E37B8D | a missing check | yes |
| +1E111B5, +1E1CC5E | data that is no longer valid | no, only caught |

The navmesh is the map of where people can walk. It is made of pieces, and the game changes them while you play: when you build, when a door closes, when you leave an area.

## The list that moves

To find a way, the game first makes a list of the pieces around a point. Then it goes through that list and adds every neighbour it finds, *to the same list*.

A list has room for so many entries. When it is full, the game takes a bigger block of memory, copies the list there and gives the old block back. But the part that is reading the list has written down where it was and where the end is, both in the old block, and goes on reading there. The old block may still hold the right entries, and then nothing happens. Or something else has been written over them, and the game takes that for a piece of navmesh.

The fix moves the two written-down places along with the list.

The game has this code three times. The third one keeps its list in pages of 32 entries that don't move, but makes another mistake: at the end of a page it turns the page before it asks whether that was the end of the list. If the list ended with a full page and has grown since, the game reads on past everything. Here the question now comes first.

That third mistake was found and first repaired by [NPC Pathfinding Crash Fix](https://www.nexusmods.com/fallout4/mods/113614). If its change is there first, this fix leaves that place alone.

The list only moves if it happens to be full at the wrong moment, and the crash only comes if the old block has been used for something else by then. In about seven minutes of fights at eight places (Finch Farm, Sanctuary, the Castle, Diamond City and others) it didn't happen once, so it's probably rare. The fix counts it: look for "pathing lists" in `CrashGuards.log`. If you see a number there that isn't 0, I'd like to know.

Behind this there is still the older rescue: if the game does read something wrong in these functions, the search ends with "nothing found here" instead of a crash, and the person looks again.

## The missing check

When the game joins new navmesh to what is around it, it asks the neighbouring piece whether it has been deleted. It doesn't check that there is a neighbour. Now a missing one is skipped.

## The data that is no longer valid

Two other places get the address of navmesh data that isn't there any more: in the crash logs, coordinates stood where the address should be. One asks for the edge of a triangle; the fix answers with an edge so far away that no path will use it. The other clears a tree that has a broken branch; the fix cuts the branch off. Why the data is gone is not known, so this only catches the result.

## How it was tested

The lists were tested with the game's own code and its real navmesh, outdoors at Sanctuary. A test plugin filled each list so that it was exactly full when the game began to read it.

| | without the fix | with the fix |
|---|---|---|
| first list | crash at +0799DEB on the first try, and the game closed soon after | 8 of 8 right |
| second list | crash at +079A6A8, 8 of 8 | 8 of 8 right |
| third list, ending with a full page | crash at +079AF29, 4 of 4 | 4 of 4 right |
| third list, not ending with a full page | no crash, 2 of 2 | 2 of 2 right |

"Right" means that the game found the same nine neighbours as with a list that had room to spare.

The second list didn't crash at first, because nothing had used the old block again. So the test plugin took that block, as any other part of the game could, and wrote something else into it. With the older rescue alone, the crash in the first list was caught, but the game still closed soon after.

With the code of the second and third list changed by another plugin first, this fix left both alone, said so in the log, and repaired the first. That other plugin was an imitation: NPC Pathfinding Crash Fix itself was not tried.

The wrong data was also handed to the two places that only catch it. Both crash without the fix and go on with it. For the missing check, it was only checked that the fix goes in.

Two real crashes at a settlement led to this fix. One fits the moving list well, the other only in part. That it was the cause of both is likely, not proven.
