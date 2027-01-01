# SUPArrayGuard

**When it happens.** The game closes when the plugin [SUP F4SE](https://www.nexusmods.com/fallout4/mods/107607) is asked about something with exactly one linked object. It was seen three times, on arriving at a settlement.

**In the crash log.** `SUP_F4SE.dll+01F6B42`. This is a bug of that plugin, not of the game. Without it, this fix does nothing.

## Why

The game has a thrifty way of keeping short lists. If there is only one entry, it is kept inside the list itself. Longer lists are kept elsewhere, and the list holds their address.

SUP F4SE always looks elsewhere. With one entry it takes the entry itself for an address, and reads far outside the list.

## What the fix does

The question is answered with "nothing found", the plugin's own answer for an empty list. The real repair is a small one in SUP F4SE: ask the list how it is kept.

Only the build with version 0.8.0.0 is recognised. With another one this fix stays off, and the log says so.

## How it was tested

The cause was worked out from three crash logs, and the numbers fit in all three. The crash was not provoked on purpose. It was only checked that the fix goes in.
