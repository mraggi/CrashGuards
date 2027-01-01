# UtilityShaderGuard

**When it happens.** The game is preparing shadows and closes. It was seen twice, in one interior without precombined meshes, on ordinary clutter.

**In the crash log.** `Fallout4.exe+22427AA`, in `BSUtilityShader`. `rax` is 0. Six other places in the same function have the same mistake.

## Why

Each kind of shadow needs two small programs for the graphics card. The game keeps them in two lists and looks there for the right pair. If one is missing, it doesn't notice, and reads from address 0.

## What the fix does

The object is treated like those the game itself leaves out at this point. Only the crash at those seven places is caught; anything else goes on as before.

[Addictol](https://www.nexusmods.com/fallout4/mods/84214)'s "Utility Shader" does this better, because it gives the game another program to draw with. If you have it, this fix has nothing left to do.

## How it was tested

A test plugin called the function with two empty lists. Without the fix the game crashes at another of the seven places, +2242447; with it the game goes on. The place from the crash logs was not reached by the test. With Addictol installed, Addictol catches it first.
