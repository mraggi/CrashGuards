# BurrowSearchGuard

**When it happens.** In a fight with mole rats, radscorpions or others that dig, the game stops for good. The picture stands still and one processor core stays at 100%. It was found in a sewer, on killing a legendary mole rat.

**In the crash log.** There is none: the game doesn't crash, it never stops counting.

## Why

An enemy that digs looks through the walkable ground nearby for a place to come up. That ground (the navmesh) is made of triangles, and the game goes through them one by one.

The counter it uses can hold numbers up to 65535, and after that starts again at 0. The number it is compared with can be larger. No real piece of ground has that many triangles: the largest one found in about 27,000 had 14,988. But when a piece's memory is damaged and it claims, say, 70,000, the counter never gets there and the game counts for ever.

What damages the memory is not known.

## What the fix does

A piece that claims more than 65535 triangles is skipped, just as the game skips an empty one. There are five such places in the game's code, and all five are covered. The limit can be changed in the ini.

## How it was tested

A test plugin made a piece of ground claim 70,000 triangles. Without the fix the game counts for ever at all five places. With it, all five skip the piece.

In the same test, three of the five then crashed in later code. The test's stand-in for an enemy is an empty one and that code expects a real one, so this looks like a fault of the test, but it is not proven.

It was first called CoverSearchGuard, because the search was taken for one for cover.
