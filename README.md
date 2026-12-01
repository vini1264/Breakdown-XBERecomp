# Breakdown - XBE Recomp

An unofficial native PC port of the original Xbox version of Breakdown, Namco's first-person action game from 2004, with 60 FPS gameplay, widescreen, keyboard and mouse controls, extended graphics options and other enhancements.

This port was created using the [Xbox XBE Recomp](https://github.com/TGP482/XboxXBE-Recomp) tool.

> [!NOTE]
> This project does not include any game assets. You must provide the files from your own legally acquired copy of the game to install or build.

## Installation
The latest version of [Breakdown-XBERecomp](https://github.com/vini1264/Breakdown-XBERecomp/releases) can be found in the Releases page.

- Put your copy of Breakdown in the `assets` folder. This can be an ISO, or the extracted data files with `default.xbe`.
- Run `Breakdown.exe`. The first start compiles the game's code for your PC, this only happens once.
- Recomp settings can be changed in game, under **RECOMP SETTINGS** in the title's and the pause menu's options, or with the overlay on **F10**. They're kept in `settings.toml` beside the exe.
<img width="1366" height="768" alt="image" src="https://github.com/user-attachments/assets/d6521bf1-8c16-447e-ba47-1f1ced736619" />


## Features

### Display
- **Monitor** - Picks the monitor the game shows on, for Fullscreen and Borderless (and where Windowed opens). Lists every connected monitor by its Windows number and desktop resolution; with none set, the primary.
- **Display Mode** - Fullscreen, Borderless or Windowed.
- **Resolution** - Any of the monitor's modes, or its desktop resolution.
- **Render Scale** - Renders from 25% to 200% of the output's height, independent of the window size.
- **VSync** - Reduces screen tearing.

### Graphics
- **60 FPS** - Gameplay at 60 frames a second instead of the original's 30.
- **Widescreen** - Fills a wider screen with more of the scene; the interface keeps its 4:3 shape.
- **Field of View** - Adjustable from 50 to 120 (the game's own is 65).
- **Crop Letterbox** - Leaves out the black bars above and below the picture that a TV's overscan hid.
- **Anisotropic Filtering** - Up to 16x, for floors and walls that stay sharp at shallow angles.
- **Renderer** - Direct3D 12, Direct3D 11 or Vulkan, switched at once; one that fails to start gives way to the others.
- **Custom Textures** - Images in `textures\replacement` beside the exe replace the game's own; textures can also be dumped to `textures\dumps` to start from.

### Controls
- **Keyboard and Mouse** - Full keyboard and mouse support with raw input.
- **Button Prompts** - The game's on-screen prompts switch to the bound keys and mouse buttons while the keyboard or the mouse is in use, and back when the controller is.
- **Free Look While Punching** - Optionally keeps the stick and the mouse turning the view during punches, which the game otherwise aims itself.

### Controller
Supports Xbox, PlayStation and Switch controllers, with hot plugging and rumble.

### Audio
- **Audio Output** - Automatic, Stereo, Surround or Mono.

### Miscellaneous
- **Boot Splash** - Place a `splash.png` (or `.bmp`) beside the exe to display a splash screen at launch.

## System Requirements

### Minimum
- **OS**
  - Windows 10 64-bit
- **CPU** with 2 cores and support for SSE4.2 and POPCNT
  - Intel Nehalem (Intel Core 1st Generation)
  - AMD Bulldozer (AMD FX series)
- **GPU** with support for Direct3D 12, Direct3D 11 or Vulkan 1.3
  - NVIDIA GeForce GT 630 (Kepler)
  - AMD Radeon HD 7750
  - Intel HD Graphics 510 (Skylake)
- **Memory**
  - 4 GB
- **Storage**
  - 2.2 GB for the game files, the compiled game code, saves and shader cache

## Building

### 1. Clone the Repository
Clone this repository using [Git](https://git-scm.com/).

### 2. Add the Required Game Files
Place your extracted Breakdown data files in the `assets` folder. `default.xbe` must be there, with the game's folders beside it.

### 3. Install Dependencies
Install Visual Studio 2022 with **Desktop development with C++**, **C++ Clang tools for Windows** and **C++ CMake tools for Windows** (`build.bat` offers to add the last two).

### 4. Build the Project
Run `build.bat`. The first build recompiles the game and takes a while. The exe is written to `out\build\release`.

## Credits

- [Xbox XBE Recomp](https://github.com/TGP482/XboxXBE-Recomp), the recompiler and runtime this is built on.
- [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) for the overridable function layout and instruction hooks.
- [Zydis](https://github.com/zyantific/zydis) for decoding x86 instructions, [toml++](https://github.com/marzer/tomlplusplus) for the configs, [Dear ImGui](https://github.com/ocornut/imgui) for the settings overlay and [SDL](https://github.com/libsdl-org/SDL) for the window, input and controllers.
- Breakdown © 2004 Namco. This project is not affiliated with or endorsed by Bandai Namco Entertainment.
