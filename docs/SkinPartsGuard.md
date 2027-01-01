# SkinPartsGuard

**When it happens.** A ghoul uses a power armor station near you, and the game closes. It can be a settler, a companion or somebody from a mod.

**In the crash log.** `Fallout4.exe+035E720`, in `BipedAnim::HideShowSkinParts` if your logger gives names. `rcx` is `FFFFFFFFFFFFFFA8`.

## Why

While somebody works at a power armor station, the game hides and shows parts of their body, such as hair and beard. It keeps those parts in a table and finds them by number. For "no part" the number is -1.

Ghouls have no beard, so the number of their beard is -1 too. The game is asked about "no part", compares it with the ghoul's beard, finds them equal, and reads place -1 of the table. That is a bit of memory just before the table begins.

Most of the time something harmless is there and nobody notices. If the table happens to stand at the very beginning of a block of memory, there is nothing before it, and the game closes.

## What the fix does

The function already has a way out for "nothing to hide". Number -1 now takes it, at both places that read the table. Every other number runs the game's own code.

## How it was tested

A ghoul was sent to a power armor station again and again, in the game. Without the fix, the wrong read came 3 times in 3 uses. With it, in 7 uses, none got through. A wrong read closes the game only sometimes, so how often this crash happens in normal play is not known.

The function in version 1.10.163 has no check for -1 either. That was read in the code, not tried.
