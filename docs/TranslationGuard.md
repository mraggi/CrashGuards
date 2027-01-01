# TranslationGuard

**When it happens.** Mods show `$SOMETHING` instead of their text, for example in MCM.

`LOOKUP FAILED!` is something else, and this fix doesn't change it: there the game itself looks for a text of a plugin in its `STRINGS` files and doesn't find it.

**In the crash log.** There is none, this is not a crash.

## Why

F4SE loads the texts of mods from `Interface\Translations`, in the player's language. It has two limits:

- It does this before the game has opened the mods' BA2 archives, so it doesn't find texts that are inside one.
- It only looks for files named after an active plugin, so it misses mods that have no plugin, or whose file has another name.

It gives no warning in either case.

## What the fix does

It loads the texts again when the archives are open and before the main menu is drawn, and looks for all of them. It uses the game's own reader. If a text is missing in your language, the English one is shown.

## How it was tested

In the game. On the test install, 22 texts were missing without it and there with it.
