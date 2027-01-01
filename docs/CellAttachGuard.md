# CellAttachGuard

**When it happens.** An area is loading, somebody is just being put into the world, and the game closes. In both crash logs it was the pilot of a Brotherhood vertibird.

**In the crash log.** `Fallout4.exe+04C4E86`, in `TESObjectCELL::GetLocation`. `rcx` is 0.

## Why

When a person appears, the game tells its quests where that is. To find out, it asks the cell the person stands in for its location. Nobody checks whether the person is in a cell yet. If not, the game asks nothing at all, at address 0, and closes.

## What the fix does

Somebody without a cell gets the answer "no location". The game knows that answer well, because many cells have none.

## How it was tested

A test plugin called the function without a cell, as in the crash logs. Without the fix the game crashes at the same address; with it the game goes on. The crash was not reproduced with a real vertibird.

The same check is missing in 1.10.163. That was read in the code, not tried.
