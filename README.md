# CrashGuards

An F4SE plugin for Fallout 4 with ten small fixes: for crashes, for freezes, for a loading screen that never ends, and for mods that show `$SOMETHING` instead of their text. By mraggi.

It has no ESP, writes nothing into your save and changes no files of the game. It works only with game version **1.11.240**.

## The fixes

| Fix | What happens without it |
|---|---|
| [SkinPartsGuard](docs/SkinPartsGuard.md) | a crash when a ghoul uses a power armor station |
| [NavmeshGuard](docs/NavmeshGuard.md) | crashes while people look for a way to walk |
| [CellAttachGuard](docs/CellAttachGuard.md) | a crash when somebody appears while an area loads |
| [UtilityShaderGuard](docs/UtilityShaderGuard.md) | a crash while the game prepares shadows |
| [BurrowSearchGuard](docs/BurrowSearchGuard.md) | a freeze in fights with enemies that dig |
| [FaceLoadGuard](docs/FaceLoadGuard.md) | a loading screen that never ends |
| [SUPArrayGuard](docs/SUPArrayGuard.md) | a crash in the plugin SUP F4SE |
| [TranslationGuard](docs/TranslationGuard.md) | `$SOMETHING` instead of a mod's text |
| [BufferGuard](docs/BufferGuard.md) (off) | a crash while the game draws shadows |
| [MenuMovieGuard](docs/MenuMovieGuard.md) (off) | a crash when menus open and close quickly |

Each page says when it happens, what to look for in your crash log, why, what the fix does, and how it was tested.

Every fix has its own switch in `CrashGuards.ini`. Before it changes anything, it compares the game's code with what it expects. If another plugin was there first, that fix stays off and the others go on. The log is `Documents\My Games\Fallout4\F4SE\CrashGuards.log`.

All testing was done on one computer, with Linux and Proton.

## Build

You need Windows, Visual Studio 2022 with C++, and [xmake](https://xmake.io) 3.0 or later.

```bat
git clone https://github.com/libxse/commonlibf4 lib/CommonLibF4
git -C lib/CommonLibF4 checkout 67627a5d8711b94eb101f176a5d5721350cd1095
git -C lib/CommonLibF4 submodule update --init --recursive
xmake f -m release -a x64 -y
xmake
```

The DLL is then in `build\windows\x64\release`. Put it in `Data\F4SE\Plugins` with `Data\F4SE\Plugins\CrashGuards.ini` from here.

`src/main.cpp` starts the fixes, and each has its own file in `src/guards`. The few pieces of machine code in `NavmeshGuard.cpp` are made by `tools/gen_trampoline.py`.

## Licence

[GPL-3.0](LICENSE), with the two [exceptions](EXCEPTIONS) of CommonLib: you may use, change and share this, also as part of something else, if you give credit and publish your code under the same licence. What it is built with is listed in [THIRD_PARTY.md](THIRD_PARTY.md).
