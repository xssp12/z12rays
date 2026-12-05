<h1 align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/logo/z12rays-lockup-dark.png">
    <img alt="Z12 Rays" src="docs/images/logo/z12rays-lockup-light.png" width="400">
  </picture>
</h1>

<p align="center"><b>Hardware ray tracing for BeamNG.drive on Linux and Windows.</b></p>

<p align="center">
  <a href="https://github.com/xssp12/z12rays/releases/latest"><img alt="Latest release" src="https://img.shields.io/github/v/release/xssp12/z12rays"></a>
  <img alt="BeamNG.drive 0.40.6" src="https://img.shields.io/badge/BeamNG.drive-0.40.6-orange">
  <a href="LICENSE"><img alt="License: GPL-3.0" src="https://img.shields.io/badge/license-GPL--3.0-blue"></a>
  <a href="https://discord.gg/cA8UnAsWn4"><img alt="Discord" src="https://img.shields.io/badge/Discord-Join-5865F2?logo=discord&logoColor=white"></a>
</p>

![Ray-traced reflections next to the game's own, at night](docs/images/reflect-shops-night.jpg)
<p align="center"><sub>Left: ray-traced reflections. Right: the game's own. West Coast USA at night.</sub></p>

Z12 Rays is a Vulkan layer that replaces the game's screen-space lighting with ray tracing: reflections, sun and local-light
shadows, ambient occlusion, bounce light and fog. It traces against the game's own world geometry, read from its GPU
buffers every frame. No game files are modified or shipped: the ray-tracing kernels are compiled on your machine from
your own copy of the game's shaders.

Z12 Rays is an unofficial project, not affiliated with or endorsed by BeamNG GmbH.

## Contents

- [Features](#features)
- [Requirements](#requirements)
- [Install](#install)
- [Usage](#usage)
- [Configuration](#configuration)
- [Comparisons](#comparisons)
- [Performance](#performance)
- [Known limitations](#known-limitations)
- [Building from source](#building-from-source)
- [How it works](#how-it-works)
- [Help and bug reports](#help-and-bug-reports)
- [License](#license)

## Features

| The game's effect | Replaced with |
|---|---|
| Screen-space reflections | Ray-traced reflections on every glossy surface, including what is off screen or hidden, lit by the sun, sky and local lights |
| Sun shadow maps | Ray-traced sun shadows out to the horizon, with soft edges and the true shape of leaves |
| Local lights | A ray-traced shadow from every street lamp, building light and headlight, not just a few |
| Ambient occlusion | Ray-traced ambient occlusion, one bounce of indirect light, and long-range sky visibility |
| Height fog | Fog lit by the ray-traced sun (light shafts, shade under trees) and by local lights (lamp halos, headlight beams) |
| Glass, water, particles | Ray-traced shadows on them, and ray-traced reflections in glass and car mirrors |
| Exposure and tone mapping | Metering from the view centre, readable lit streets at night, and highlights that keep their hue |

## Requirements

- **BeamNG.drive 0.40.6** (Steam) with its **Vulkan renderer**. That is the default on Linux. On Windows choose "Launch
  (Vulkan renderer)" in the game's launcher, or add the Steam launch option `-gfx vk`.
- **Linux**, or **Windows 10 or 11**.
- **A GPU with Vulkan ray queries** (`VK_KHR_ray_query`, `VK_KHR_acceleration_structure`). Z12 Rays needs about 4-5 GB of
  video memory on top of the game's, so 12 GB or more is recommended.
- **Linux only:** Steam installed natively (the Flatpak and Snap versions are untested) and Python 3.

Developed and tested on an NVIDIA RTX 3090 Ti only. AMD RDNA2+ and Intel Arc have the same extensions but are untested;
see [Known limitations](#known-limitations).

## Install

Start the game once before installing if you never have: it creates its user folder.

### Linux

1. Download `z12rays-VERSION-linux-x86_64.tar.gz` from [Releases](https://github.com/xssp12/z12rays/releases/latest) and
   extract it.
2. In the extracted folder, run:
   ```bash
   ./install.sh
   ```
3. Start BeamNG.drive.

To uninstall, run `./uninstall.sh` (add `--config` to remove your settings too).

<details>
<summary>What the installer does</summary>

<br>

It finds the game and its user folder in your Steam libraries, checks the game's version, and compiles the ray-tracing
kernels and forward shaders from your copy of the game. That takes several minutes the first time; later runs reuse
what has not changed. Everything goes into your home folder, no root needed:

| What | Where |
|---|---|
| The layer | `~/.local/lib/z12rays` |
| Its Vulkan manifest | `~/.local/share/vulkan/implicit_layer.d` |
| Settings | `~/.config/z12rays/z12rays.conf` |
| The in-game switch and menu | a small mod in the game's mods folder |

The kernels are compiled with the DirectX Shader Compiler the game ships (`BinLinux/libdxcompiler.so`), so nothing is
downloaded for that. Only if it cannot run does the installer use a `dxc` on your PATH, or offer to download
Microsoft's Linux release (13 MB, checked against a pinned SHA-256). To use your own: `./install.sh --dxc /path/to/dxc`.
`./install.sh --help` lists every option.

</details>

<details>
<summary>DLSS on Linux</summary>

<br>

The game offers no DLSS on Linux because of a game bug: NVIDIA's NGX looks for the DLSS library in the game's main
folder under its versioned name, and the game ships it in `BinLinux` without one. One link fixes it (the installer
prints it with your game's path). For 0.40.6, in the game's folder:

```bash
ln -s BinLinux/libnvidia-ngx-dlss.so libnvidia-ngx-dlss.so.310.9.1
```

Ray tracing works with DLSS as it does with FSR.

</details>

### Windows

1. Download `z12rays-VERSION-windows-x86_64.zip` from [Releases](https://github.com/xssp12/z12rays/releases/latest) and
   extract it (right-click, Extract All).
2. Double-click `install.bat`. No administrator rights are needed. If SmartScreen warns about it, choose More info, then
   Run anyway.
3. Start BeamNG.drive with its Vulkan renderer.

To uninstall, run `uninstall.bat` (add `--config` to remove your settings too).

<details>
<summary>What the installer does</summary>

<br>

It finds the game and its user folder (`%LOCALAPPDATA%\BeamNG\BeamNG.drive\current`) and compiles the kernels with the
game's own shader compiler (`Bin64\dxcompiler.dll`). If you have no Python 3, it offers to download python.org's
embeddable Python (13 MB, checked against python.org's SHA-256) for its shader tools.

Everything goes into `%LOCALAPPDATA%\z12rays`: the layer, the kernels, the settings (`z12rays.conf`) and the log (`z12rays.log`).
The in-game switch goes into the game's mods folder, and the layer is registered with the Vulkan loader for your user
only (`HKCU\Software\Khronos\Vulkan\ImplicitLayers`). If you start the game as administrator, run `install.bat` as
administrator too, so it also registers the layer machine-wide.

Run `install.bat --help` from a terminal for its options.

</details>

### The first start

The first start after an install, or after a graphics driver update, builds the ray-tracing pipelines in the
background. The game shows its own effects for about a minute after the level loads, then ray tracing comes on. Glass,
water and particles take 10 to 20 minutes more, with the game's shadows on them until then. Later starts take a moment.

Run the installer again after a game update, and after adding vehicles or maps: their materials need these shaders too.
On a fresh game install that has not yet compiled its glass, water and particle materials, the installer says so:
drive for a minute, quit, and run it again.

## Usage

> [!IMPORTANT]
> Keep **screen-space reflections**, **ambient occlusion** and **dynamic reflections** on in the game's graphics
> settings: Z12 Rays replaces those passes and needs them running. Every BeamNG quality preset, Ultra too, turns
> screen-space reflections off, so turn them back on after picking one. Until you do, ray tracing pauses and the game
> shows a message.

| Key | Action |
|---|---|
| **Ctrl+Alt+R** | Switch between ray tracing and the game's own effects |
| **Ctrl+Alt+J** | Open the Z12 Rays menu |

Both keys can be changed in the game's Options > Controls. The menu has:

- **Overview**: the ray tracing switch, the frame time and what each part costs on your machine, and the quality presets
  (Performance, Balanced, High, Ultra). Ultra is the default.
- **Lighting**, **Shadows**, **Reflections**, **Image**, **World**: each setting, what it does and, where measured, what
  it costs.
- **All settings**: every setting with its default.
- **Debug**: live status, debug views, logging, and the black box dump for bug reports.

Changes apply within a second and are saved in the game's user folder (`z12rays_settings.txt`). Deleting that file, or
Reset everything in the menu, goes back to the defaults.

## Configuration

The settings file is `~/.config/z12rays/z12rays.conf` on Linux and `%LOCALAPPDATA%\z12rays\z12rays.conf` on Windows: `key=value`
lines, read live. The layer is active only for the executables listed with `app=`. The keys most worth knowing:

| Key | Default | Meaning |
|---|---|---|
| `rt_reflect` | 1 | Master switch. 0 keeps ray tracing off |
| `rt_local_rays` | 2 | Shadow rays per pixel for local lights. 1 shadows only the strongest light (about 1 ms cheaper at night) |
| `rt_reflect_per_pixel` | 2 | A reflection ray for every glossy pixel. 1 traces near-mirrors only (cheaper) |
| `rt_sky_vis` | 4 | Long-range sky visibility. 0 turns it off (about 1 ms cheaper, more sky light under cover) |
| `rt_fog` | 1 | Ray-traced fog lighting. 0 uses the game's |
| `rt_status_log` | 0 | Status lines every 5 s in the game's log |
| `capture` | 0 | Set to N to save the next N frames to `~/.cache/z12rays-capture/` (about 33 MB a frame at 4K) |

Environment variables: `DISABLE_Z12RAYS=1` stops the Vulkan loader from loading the layer at all; `Z12RAYS_DISABLE=1` loads it
but keeps it inactive.

## Comparisons

Paused views in SDR, BeamNG.drive 0.40.6 on West Coast USA, captured at 3840x2160. Each row: ray tracing, the game's own
screen-space effects (SSR and GTAO), and the game with those off.

![Gas station at night](docs/images/station-night.jpg)
![Chinatown at night](docs/images/chinatown-night.jpg)
![Dockyards at dusk](docs/images/dockyards-dusk.jpg)
![Forest in the morning](docs/images/forest-morning.jpg)

<details>
<summary>Reflections up close: four more comparisons</summary>

<br>

Left: ray-traced reflections. Right: the game's screen-space reflections, which fall back to a cubemap where the screen
has nothing to show. Every other ray-traced effect is on in both. The numbered boxes are enlarged below each frame.

![Shop windows and a car roof, day](docs/images/reflect-roof-day.jpg)
The windows reflect the street behind the camera, which the screen never shows; the game fills them from a cubemap
captured elsewhere. On the car roof, the buildings and the tree keep their detail.

![Shop front, day](docs/images/reflect-shops-day.jpg)
The shops across the street, with their awnings and trees, in the glass; the game shows blurred cubemap streaks.

![Car and shop door, night](docs/images/reflect-side-night.jpg)
The lit shop across the street, in the door and in the window behind the car; the game's glass stays grey.

![Door mirror, day](docs/images/reflect-mirrors.jpg)
Car mirrors. Right: the game's dynamic mirrors at Ultra. The traced mirror is sharper and shows the car's paint
reflecting the street; the game's draws some surfaces in more detail.

</details>

## Performance

Median frame time in six paused views, at 3840x2160 with FSR at render scale 0.67, on an RTX 3090 Ti:

| View | Ray tracing | The game's screen-space effects | Both off |
|---|---|---|---|
| Road, day | 38.9 ms (26 fps) | 19.5 ms (51 fps) | 15.9 ms (63 fps) |
| Gas station, night | 49.0 ms (20 fps) | 23.3 ms (43 fps) | 18.2 ms (55 fps) |
| Forest, morning | 56.2 ms (18 fps) | 25.6 ms (39 fps) | 21.8 ms (46 fps) |
| Tunnel, day | 26.0 ms (38 fps) | 17.7 ms (56 fps) | 15.2 ms (66 fps) |
| Chinatown, night | 55.0 ms (18 fps) | 24.3 ms (41 fps) | 19.2 ms (52 fps) |
| Dockyards, dusk | 29.5 ms (34 fps) | 18.7 ms (53 fps) | 14.3 ms (70 fps) |

Ray tracing costs 8 to 31 ms more than the game's screen-space effects: the most in the forest and in the city at
night, the least in the tunnel and at dusk. The quality presets trade some of that for quality.

<details>
<summary>Test setup</summary>

<br>

Each view was measured after about 75 seconds of settling; the first minute after loading a level or jumping to a new
place costs more, while newly seen surfaces get extra bounce-light rays.

RTX 3090 Ti (24 GB, power limit 307 W of its stock 450 W), NVIDIA 620.73.04 driver on Linux, Z12 Rays at its defaults (the
Ultra preset). The game: fullscreen 3840x2160 at 143 Hz with vsync, HDR10 (1800 nits); FSR at render scale 0.67,
sharpness 1; anisotropic filtering 16x; mesh, lighting and clustered lighting Ultra; shadows, shaders, terrain and
clouds High; textures Normal; dynamic reflections Ultra (2 faces per update, 240 m, detail 0.75); dynamic mirrors off;
SSR High, SSAO, specular occlusion, bloom and depth of field on; light rays and motion blur off; grass density 1; 8000
decals; vehicle shadows on.

</details>

## Known limitations

- **One game version per release** (currently 0.40.6). The kernels are built from the game's own shaders, so the
  installer refuses any other version.
- **Tested on NVIDIA only.** Z12 Rays shares buffers and images between its queue and the game's without queue-family
  ownership transfers, and relies on the game keeping at most three frames in flight. NVIDIA's driver is fine with
  both; other drivers may not be.
- **Windows is experimental.** It has run in the game's Windows build under Proton (every pass ray traced, no errors),
  and its installer under Wine, but not yet on a real Windows PC.
- **Vulkan only.** Direct3D 12 (the default on Windows) and Direct3D 11 are not supported.
- **Changing graphics settings in game** works, but a few passes keep the game's version until the next start.

## Building from source

In a clone of this repository, `./install.sh` builds the libraries first. You need CMake 3.25+, a C++20 compiler and
`glslangValidator`:

```bash
sudo pacman -S cmake gcc glslang              # Arch
sudo apt install cmake g++ glslang-tools      # Debian, Ubuntu
sudo dnf install cmake gcc-c++ glslang        # Fedora
```

`tools/make-dist.sh VERSION` makes the release archive: the source plus prebuilt libraries, checked to need no newer
glibc than the game and no system C++ runtime.

The Windows build is cross-compiled on Linux with mingw-w64 (`pacman -S mingw-w64-gcc`, or
`apt install g++-mingw-w64-x86-64-posix`):

```bash
cmake -S . -B build-win -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64.cmake
cmake --build build-win
tools/make-dist-windows.sh VERSION
```

## How it works

The layer turns on acceleration structures, ray queries and buffer device addresses on the game's Vulkan device and
watches its resources and command buffers. The ray-tracing module (`libz12rays-rt.so`, reloaded live when it changes)
decodes what the game draws (world, terrain, vehicles, props) from the game's own vertex and index buffers into
acceleration structures: a static scene rebuilt in the background as the camera moves, and nearby dynamic objects
refit every frame. It then swaps the game's compute passes for kernels with the same bindings and outputs, so the rest
of the pipeline is unchanged. Glass, water and particle materials are recompiled from the game's own sources with
ray-traced lookups in place of their shadow-map reads.

| Folder | Contents |
|---|---|
| `src/` | The layer: entry points, resource tracking and pass substitution (`rtcore.cpp`), frame capture |
| `modules/rt/` | The ray-tracing module |
| `shaders/` | GLSL shaders and the HLSL kernels |
| `tools/` | Kernel build, install and release scripts |
| `mod/` | The in-game switch and menu |
| `tests/` | Tests |

## Help and bug reports

Ask questions and share screenshots on the [Discord](https://discord.gg/cA8UnAsWn4). Report bugs there or in
[Issues](https://github.com/xssp12/z12rays/issues). It helps to include your GPU, driver and OS, and a black box dump:
describe what you see on the menu's Debug page and press Dump the black box. It is saved to `~/.cache/z12rays-debug/`
(Windows: `%LOCALAPPDATA%\z12rays\cache\z12rays-debug\`).

## License

Z12 Rays is free software under the [GNU General Public License v3.0](LICENSE). The Vulkan headers in `third_party/vulkan`
are the Khronos Group's, under the Apache License 2.0.

The kernels and shaders the installer builds on your machine contain the game's own shader code. They are for your own
use with your copy of the game, not for sharing.
