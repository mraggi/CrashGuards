# FaceLoadGuard

**When it happens.** A loading screen never ends. The animation goes on, but the game doesn't come back.

**In the crash log.** There is none.

## Why

Most people in the game come with a ready-made face file. For those without one, mostly from mods, the game builds the face while it loads, out of several textures. It counts the textures that have arrived and waits until the number is *exactly* the one it asked for.

If a mod's textures for one face don't fit together, a leftover can be counted in the next one. Then the game has 16 of 15. 16 is not 15, so it goes on waiting.

## What the fix does

It now waits for *at least* as many. This is five bytes in three functions. The textures that don't fit together are still the mod's mistake, and its author should repair them.

## How it was tested

A game that had been stuck for more than ten minutes came back within seconds when the first of these bytes was changed by hand. A test plugin then set the count to 16 of 15: without the fix the wait never ends, with it the game goes on.
