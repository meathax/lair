# Lair Remaster

> [Visit my Patreon](https://www.patreon.com/cw/Meathax) for updates on my projects! Your support keeps these ports coming!
>
> [Join the Sloppy Goblins](https://discord.gg/aeMXqasU5) discord for updates and news!

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

An enhanced native PC port of *Lair*, the 2007 PlayStation 3 dragon-riding war game by Factor 5: modern flight controls, a camera that follows the flight, resolutions up to 8K, wide screens and unlocked frame rates, drawn with Direct3D 12.

| | |
|---|---|
| ![The maelstrom](screenshots/maelstrom.jpg)<br>The maelstrom | ![A film scene before the ice level](screenshots/rider.jpg)<br>A film scene before the ice level |
| ![Fire breath in the ground battle](screenshots/bridge-fire.jpg)<br>Fire breath in the ground battle | ![Soldiers fight around the dragon](screenshots/bridge-battle.jpg)<br>Soldiers fight around the dragon |
| ![Searchlights over the dam at night](screenshots/searchlights.jpg)<br>Searchlights over the dam at night | ![Over the ice](screenshots/ice.jpg)<br>Over the ice |
| ![Mantas over the rocky coast](screenshots/manta-battle.jpg)<br>Mantas over the rocky coast | ![Red cliffs under a storm](screenshots/red-rocks.jpg)<br>Red cliffs under a storm |
| ![On foot in the courtyard](screenshots/courtyard.jpg)<br>On foot in the courtyard | ![The city from the air](screenshots/city.jpg)<br>The city from the air |
| ![Golden light under the volcano](screenshots/golden-fields.jpg)<br>Golden light under the volcano | ![Through the canyon](screenshots/canyon.jpg)<br>Through the canyon |
| ![The beacon tower](screenshots/lighthouse.jpg)<br>The beacon tower | ![The built-in PC settings](screenshots/settings.jpg)<br>The built-in PC settings |

> [!IMPORTANT]
> Bring your own copy of **Lair, USA disc BCUS98112**. Setup takes what it needs from your disc image or folder, on your PC. No game data is included with this release - no disc files, art, music or films - so you must provide your own legally obtained copy.

## Key features

- **Native code** - the game's PowerPC and SPU programs are statically recompiled to C and C++. No emulator, no interpreter.
- **Enhanced flight controls** - fly with the left stick or the mouse, look around with the right, and flap, brake, dash, dodge and turn on buttons of their own. The original scheme is one setting away.
- **Enhanced camera** - follows turns and dives, keeps a locked target in view, with adjustable distance, speed and shake, or the original PS3 camera.
- **Frame rates from 30 to 240, or unlimited** - turns and game speed stay the same at every rate.
- **Up to 8K** - with MSAA up to 8x or FXAA, 16x anisotropic filtering, sharper shadows, SDR sharpening, HDR and wide screens.
- **Your picture** - field of view, bloom, motion blur and depth of field each have their own setting.
- **Rumble** - the game's own effects, which the PS3 version asks for but never played, and the hits your dragon takes.
- **PC SETTINGS in the game** - press **F1** or both sticks (L3+R3) at any time; most changes take effect at once.
- **Controllers, keyboard and mouse** - Xbox, PlayStation and other pads through SDL3.
- **Skip any film** - even on the first viewing, with A (Cross) or Enter.

## Play

You need:

- Windows 10 (1903) or 11, 64-bit
- a processor with AVX2 and a graphics card with Direct3D 12
- 26 GB of free space
- your copy of the game: a `.iso` or the folder with `PS3_GAME`
- [RPCS3](https://rpcs3.net) with the PS3 firmware installed, once, because the disc's program file is encrypted (or an `EBOOT.elf` you have already decrypted with it)

**With RecompLauncher:** choose your copy of the game in Easy Setup. The PC settings, saves and logs are then on the game's page.

**Without it:** extract the ZIP to a folder of your own and run `Lair.exe`. The first start asks for your copy; from then on it starts the game.

Saves, `Lair.ini`, shaders and logs are kept beside `Lair.exe`, or in the launcher's data folder for the game. The port never updates itself. It is a Windows program; Linux and the Steam Deck through Proton are untested.

The first visit to a level builds its shaders and can stutter.

| In flight | Controller | Keyboard and mouse |
|---|---|---|
| Steer | Left stick | W A S D, or the mouse |
| Look around | Right stick | Mouse |
| Flap once | A (Cross) | Space |
| Fly faster (keeps flapping) | Right trigger (R2) | Left Shift |
| Brake | Left trigger (L2) | Left Ctrl |
| Hover, land, take off | Both triggers | Ctrl + Shift |
| Fire | X (Square) | Left mouse button, R |
| Strike | B (Circle) | F |
| Mount, drop, feed | Y (Triangle) | E |
| Lock on or pick up | LB (L1) | Right mouse button |
| Dash. With the stick to one side: dodge | RB (R1) | Q |
| Tail slam (on the ground) | RB (R1) | Q |
| Pull a tethered Warbeast down | RB (R1) or B (Circle) | Q or F |
| Steer a skydive | Left stick | W A S D |
| Finishing moves: answer the prompt | Left stick or D-pad, the way it shows | W A S D |
| Rage, when the bar on the left is full | D-pad up | 1 or arrow up |
| Dragon vision (marks objectives in red) | D-pad down | 2 or arrow down |
| Half turn | Left stick pressed (L3) | X |
| Camera behind the dragon: tap. Show the objective: hold | Right stick pressed (R3) | C |

During a lock with **Lock-On Camera** on, hold **R3** or **C** to check the flight path. For repeated shake actions while latched on, hold **B (Circle)** or **F**.

| Option | What it does |
|---|---|
| `--data=FOLDER` | Keeps the game's files, saves, caches, logs and `Lair.ini` there, not beside the program |
| `--prepare --game=COPY [--program=RPCS3_OR_ELF]` | Runs the setup without a window, with its progress as text |

## Build from source

Windows, with the Visual Studio 2022 C++ build tools, CMake and Ninja. Put these in the project folder:

- `tools/llvm/`: [LLVM 22.1.8](https://github.com/llvm/llvm-project/releases), and `tools/venv/`: a Python 3.12 virtual environment
- `port/third_party/sdl3/lib/`: `SDL3.dll` and `SDL3.lib` from the [SDL 3.4.22](https://github.com/libsdl-org/SDL/releases) package for Visual C++ (x64)
- `work/elf/EBOOT.elf`: the disc's `PS3_GAME/USRDIR/EBOOT.BIN`, decrypted with RPCS3 (Utilities, Decrypt PS3 Binaries)

Translate the game's code, then build:

```powershell
tools\venv\Scripts\python.exe port\tools\lift_ppu.py work\elf\EBOOT.elf work\lift\ppu
tools\venv\Scripts\python.exe port\tools\lift_spu.py work\elf\EBOOT.elf work\lift\spu_mix
.\scripts\build.ps1 -Release
```

`Lair.exe` is then in `build\release`. Without `-Release` you get the developer form, with a console and symbols, in `build\port`. `scripts\package.py VERSION` puts the release form in a ZIP for RecompLauncher.

After adding or removing a function in `port/src` that replaces one of the game's, translate the main program again; the build says so.

`work/` and `build/` hold data from the game or made from it and must never be published. A built `Lair.exe` contains code translated from the game's program, though none of its data: anyone who shares it should know that.

## Credits and license

*Lair* is by Factor 5 and Sony Computer Entertainment. This is an unofficial port, built with AI-assisted coding and automated tests, and not affiliated with either.

| Part | From | License |
|---|---|---|
| Recompiler and runtime (`port/sdk`, changed) | [dysasm/ps3recomp-ce](https://github.com/dysasm/ps3recomp-ce), from [sp00nznet/ps3recomp](https://github.com/sp00nznet/ps3recomp) | [MIT](port/sdk/LICENSE) |
| ATRAC3plus decoder | FFmpeg, as extracted by PPSSPP | [LGPL 2.1](port/sdk/third_party/at3_standalone/COPYING.LGPLv2.1) |
| Controllers | SDL 3.4.22 | [zlib](port/third_party/sdl3/LICENSE.txt) |
| Settings page | Dear ImGui 1.92.9b | [MIT](port/third_party/imgui/LICENSE.txt) |
| Archives | zlib 1.3.1 | [zlib](port/third_party/zlib/LICENSE) |

The game, its art and its audio belong to their rights holders; this source grants no right to redistribute them.

## My other PC Recompilation projects

- **Smash T.V. Remaster** — https://github.com/meathax/smashport
- **Sin & Punishment Star Successor Remaster** — https://github.com/meathax/sinandpun
- **In the Hunt Remaster** — https://github.com/meathax/inthehunt
- **Gauntlet: Dark Legacy Remaster** — https://github.com/meathax/gauntletdarkleg
