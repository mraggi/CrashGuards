# MenuMovieGuard

**This fix is off** until you turn it on in `CrashGuards.ini`. It treats the symptom, and the cause is not known.

**When it happens.** Menus open and close quickly, such as V.A.T.S. or a container, and the game closes.

**In the crash log.** The address 0, called from `Fallout4.exe+1B198A9`.

## Why

Every menu is drawn by a small movie. The game checks that the menu has the address of one, but not whether the movie is still there. If its memory has been used for something else meanwhile, the game looks up the movie's first function, finds 0, and calls that.

What gives the memory away too early is not known.

## What the fix does

A menu whose movie has no such function is treated like one that has no movie yet, which happens all the time. The fix reads only what the game itself is about to read, so it can't crash where the game wouldn't.

## How it was tested

A test plugin gave the game a menu whose movie is empty. Without the fix the game crashes; with it the game goes on.
