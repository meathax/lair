# Lair for PC

A native Windows version of *Lair* (PlayStation 3, Factor 5, 2007), made by static recompilation: the game's own PowerPC
and SPU programs are translated to C and C++, compiled, and run on a runtime that replaces the console's system software.
Graphics are drawn with Direct3D 12.

## Playing

1. Start `Lair.exe`. The first time it asks for your copy of the game (USA disc BCUS98112: a decrypted `.iso` or its folder) and copies what it needs.
2. From then on `Lair.exe` starts the game.

**F1**, or both sticks pressed (L3+R3), opens PC SETTINGS. It is also in the options menu and the pause menu.

In **Graphics**, **Sharpness** brings out fine detail in SDR while protecting smoothed edges. It defaults to 40%. Set it to 0% to turn sharpening off.
Changes take effect immediately. HDR uses its own output path.

Press **A (Cross)** or **Enter** to skip a cinematic, even on the first viewing. An early press during mission movie
startup is remembered until decoding begins. The next scene may still need time to load.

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
| Lock on: hold. Pick up: tap | LB (L1) | Right mouse button |
| Dash. With the stick to one side: dodge | RB (R1) | Q |
| Half turn | Left stick pressed (L3) | X |
| Camera behind the dragon: tap. Show the objective: hold | Right stick pressed (R3) | C |

With Enhanced controls and camera, leave **Lock-On Camera** on for these shortcuts.

| While locked on | Controller | Keyboard and mouse |
|---|---|---|
| Choose a visible target or part in a direction | Flick the right stick | Swipe the mouse |
| Cycle to another enemy, even if the marks overlap | Tap R3 | Tap C |
| Check the flight path without dropping the lock | Hold R3 | Hold C |

Without a lock, hold **R3** or **C** to find the objective. If the objective itself is targetable, the marker favours
it while you're looking at it. Moving the camera manually cancels that preference. On the ground, R3 or C also centres
the camera. For repeated shake actions while latched on, hold **B (Circle)** or **F**.

*Flight Camera* and *Flight Controls* in PC SETTINGS switch independently between Enhanced and Original. The game shows
its original PlayStation button pictures. See the [flight report](docs/FLIGHT.md) for the changes and test results.

## Developing

`scripts/build.ps1` builds, `scripts/run.ps1` runs without a window. See [docs/PORTING.md](docs/PORTING.md) for how the port
is made, [docs/STATUS.md](docs/STATUS.md) for what works, and [docs/SOURCES.md](docs/SOURCES.md) for the projects it builds on.

This repository holds source code only. To build, you also need, in the project folder:

- `port/third_party/sdl3/lib/`: `SDL3.dll` and `SDL3.lib` from the SDL 3.4.22 release for Visual C++ (x64);
- `tools/llvm/`: LLVM 22.1.8, and `tools/venv/`: Python 3.12 with Pillow, numpy and capstone;
- your own copy of the game, extracted and translated as [docs/PORTING.md](docs/PORTING.md) describes.

`rom/`, `work/` and `build/` hold data from the game or made from it. They must never be published. The program itself contains
code translated from the game's executable, though none of its data: anyone who shares it should know that.
