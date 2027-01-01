# BufferGuard

This fix treats the symptom. The cause is not known.

**When it happens.** The game closes while it draws shadows. It was found near Dunwich Borers, in one heavily modded game.

**In the crash log.** `Fallout4.exe+1815AEF`, or `d3d11.dll` with `BSBatchRenderer` in the log.

## Why

What the game draws lies in buffers. Before it uses one, it checks that the buffer's address is not 0, and nothing else. In 14 of 20 crash logs, the number 0.8156766 stood where the address belongs. It is not 0, so the game goes there.

Who writes that number is not known. Days of turning mods on and off didn't find it.

## What the fix does

An address that can't be one is treated like 0, which the game already handles: it is too small, odd, or outside the memory a program can have. The object isn't drawn.

When the game gives buffers back, the fix catches the crash itself. Some graphics memory may then not be given back.

## How it was tested

A test plugin handed the game the number from the crash logs, at two places. Both crash without the fix and go on with it.
