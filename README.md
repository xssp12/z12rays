<h1>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/logo/z12rays-lockup-dark.png">
    <img alt="Z12 Rays" src="docs/images/logo/z12rays-lockup-light.png" width="400">
  </picture>
</h1>

[![Discord](https://img.shields.io/badge/Discord-Join-5865F2?logo=discord&logoColor=white)](https://discord.gg/cA8UnAsWn4)

Hardware ray tracing for BeamNG.drive on Linux and Windows. Z12 Rays is a Vulkan layer that runs inside the game and replaces
its screen-space lighting passes with ray-traced ones, traced against the game's own world geometry, which it reads from
the game's GPU buffers each frame. No game files are modified or distributed: the ray-tracing kernels are compiled on your
machine from your own copy of the game's shaders.

Help, bug reports, release news and screenshots are on the [Z12 Rays Discord](https://discord.gg/cA8UnAsWn4).

Z12 Rays is an unofficial project, not affiliated with or endorsed by BeamNG GmbH.

## What it changes

| Game pass | With Z12 Rays |
|---|---|
| Screen-space reflections (FidelityFX SSSR) | Ray-traced reflections for every glossy pixel, including what is off screen or behind other objects, road surfaces with their paint and markings too; reflected surfaces are lit by the sun (with a ray-traced shadow), the sky and the local lights |
| Sun shadow mask (cascaded shadow maps) | Ray-traced sun shadows to the horizon with a soft penumbra from the sun's disc; alpha-tested leaves cast their true shape, and glass, water and smoke receive the ray-traced shadow |
| Clustered local lights | Every street lamp, building light and headlight casts a ray-traced shadow (the game shadows only a few) |
| Ambient occlusion (XeGTAO) | Ray-traced ambient occlusion, one bounce of indirect light, and long-range sky visibility (tunnels and covered spaces lose the open-sky light they don't see) |
| Height fog | Fog lit by the sun's ray-traced visibility along the view ray (light shafts, shaded fog under trees and bridges) and by local lights (lamp halos, headlight beams) |
| Forward shading (glass, water, particles, car mirrors) | Ray-traced shadows on them, and ray-traced reflections in car mirrors and glass |
| Exposure and tone mapping | Exposure metered around the view centre (from the driver's seat the street, not the dark cabin, sets it), a night exposure bias so lit night streets stay readable, stronger local adaptation, night-vision desaturation at low light, and highlights that keep their hue |

Each replacement needs the game's own pass to be running: keep **screen-space reflections**, **ambient occlusion** and
**dynamic reflections** enabled in the game's graphics settings. BeamNG's quality presets, all of them (Ultra too), switch
screen-space reflections off: after choosing a preset, turn them on again. While they are off the ray tracing pauses
and a message in the game says so; it comes back by itself once they are on. Ray tracing can be switched on and off in
game with **Ctrl+Alt+R** (off: the game's own effects), and **Ctrl+Alt+J** opens its menu: quality presets, every
setting, and what each part costs on your machine.

## Requirements

- Linux, or Windows 10 or 11; BeamNG.drive 0.40.6 (Steam) with its Vulkan renderer. That is the default on Linux; on
  Windows choose "Launch (Vulkan renderer)" in the game's launcher, or add the Steam launch option `-gfx vk` (Direct3D 12,
  Windows' default, and Direct3D 11 are not supported).
- A GPU with Vulkan ray queries and acceleration structures (`VK_KHR_ray_query`, `VK_KHR_acceleration_structure`) and room
  for about 4-5 GB of video memory on top of the game's (the scene's acceleration structures and buffers): 12 GB or more
  is recommended. Developed and tested on an NVIDIA RTX 3090 Ti (24 GB, driver 6xx) only. AMD RDNA2+ and Intel Arc expose
  the same extensions but are untested, and Z12 Rays shares some resources between queue families in a way only NVIDIA is
  known to tolerate (see Known limitations).
- Linux: the Steam version of the game installed natively (the Flatpak and Snap versions of Steam are untested: their
  sandbox may not see a layer installed in your home folder), and Python 3 (part of nearly every distribution).
- Windows: nothing else. The installer uses your Python 3 if you have one, or offers to download python.org's embeddable
  Python (13 MB, checked against python.org's SHA-256) for its shader tools.

## Install

### Linux

1. Download `z12rays-VERSION-linux-x86_64.tar.gz` from the Releases page and extract it.
2. In the extracted folder, run:
   ```bash
   ./install.sh
   ```
3. Start BeamNG.drive. Ray tracing is on; **Ctrl+Alt+R** switches between it and the game's own effects, **Ctrl+Alt+J**
   opens its menu.

The installer finds the game in your Steam libraries, and its user folder, by itself. It compiles the ray-tracing kernels
and the forward shaders from your own copy of the game (several minutes the first time, with a progress count; later runs
reuse what has not changed) and installs everything into your home folder, with no root needed: the
layer into `~/.local/lib/z12rays`, its Vulkan manifest into `~/.local/share/vulkan/implicit_layer.d`, the settings into
`~/.config/z12rays/z12rays.conf`, and a small mod (the Ctrl+Alt+R switch and the Ctrl+Alt+J menu) into the game's mods folder. It
checks the game's version: each release supports one.

The kernels are compiled with the copy of Microsoft's DirectX Shader Compiler that the game ships
(`BinLinux/libdxcompiler.so`, through a small front end, `z12rays-dxc`): nothing is downloaded for that. Only if it cannot run does
the installer use a `dxc` on your PATH, or offer to download Microsoft's Linux release (13 MB, checked against a pinned
SHA-256): version 1.9.2609, or 1.8.2407 where the system is older than glibc 2.38 (Ubuntu 22.04, Mint 21, Debian 12). To use
another dxc: `./install.sh --dxc /path/to/dxc`.

Notes:
- Start the game once before installing if you never have (it creates its user folder). If it has not yet compiled the
  materials of glass, water and particles (a fresh game install), the installer says so: drive for a minute, quit, and run
  `./install.sh` again so they get ray-traced shadows too.
- The first start after an install (or a graphics driver update) builds the ray-tracing pipelines in the background: for
  about a minute after the level loads the game shows its own effects, then ray tracing comes on. The glass, water and
  particle shaders take longer (10 to 20 minutes on a cold driver cache), with the game's own shadows on those until they
  are ready. Later starts take a moment.
- Run `./install.sh` again after a game update and after adding vehicles or maps (their materials need these shaders too).
- `./uninstall.sh` removes everything it installed (your settings stay unless you pass `--config`).
- `./install.sh --help` lists the options: another game or user folder, your own dxc.
- DLSS: on Linux the game's options offer no DLSS, because of a game bug: NVIDIA's NGX looks for the DLSS library in the
  game's main folder under its versioned name, and the game ships it in `BinLinux` without one. One link fixes it; the
  installer prints it with your game's path. For 0.40.6, run in the game's folder:
  ```bash
  ln -s BinLinux/libnvidia-ngx-dlss.so libnvidia-ngx-dlss.so.310.9.1
  ```
  Ray tracing works with DLSS as with FSR (on an RTX 3090 Ti at render scale 0.67, DLSS took about 0.7 ms more per frame
  than FSR).

### Windows

1. Download `z12rays-VERSION-windows-x86_64.zip` from the Releases page and extract it (right-click, Extract All).
2. In the extracted folder, double-click `install.bat` (if Windows SmartScreen warns about it: More info, Run anyway). No
   administrator rights are needed.
3. Start BeamNG.drive with its Vulkan renderer: "Launch (Vulkan renderer)" in the game's launcher, or the Steam launch
   option `-gfx vk`. Ray tracing is on; **Ctrl+Alt+R** switches between it and the game's own effects, **Ctrl+Alt+J**
   opens its menu.

The installer finds the game in your Steam libraries and its user folder (`%LOCALAPPDATA%\BeamNG\BeamNG.drive\current`) by
itself, and compiles the ray-tracing kernels and forward shaders with the game's own shader compiler
(`Bin64\dxcompiler.dll`: nothing is downloaded for that). Everything goes into `%LOCALAPPDATA%\z12rays`: the layer, the kernels,
the settings (`z12rays.conf`) and the log (`z12rays.log`, where the layer writes its messages); the in-game switch goes into the
game's mods folder, and the layer is registered with the Vulkan loader for your user only
(`HKCU\Software\Khronos\Vulkan\ImplicitLayers`; if you start the game as administrator, run `install.bat` as administrator
too, which also registers it machine-wide: such a program reads only that list). `uninstall.bat` removes it all (your settings stay unless you pass
`--config`). Run `install.bat` from a terminal for its options (`install.bat --help`): another game or user folder, another
dxc. The notes above apply too, with `install.bat` in place of `./install.sh`.

### Building from source

In a clone of this repository, `./install.sh` builds the libraries first. That needs CMake 3.25+, a C++20 compiler and
`glslangValidator` (Arch: `pacman -S cmake gcc glslang`; Debian and Ubuntu: `apt install cmake g++ glslang-tools`; Fedora:
`dnf install cmake gcc-c++ glslang`). `tools/make-dist.sh VERSION` makes the release archive: the committed source plus
the prebuilt libraries, checked to need no newer glibc than the game itself and no system C++ runtime.

The Windows libraries are cross-compiled on Linux with mingw-w64 (Arch: `pacman -S mingw-w64-gcc`; Debian and Ubuntu:
`apt install g++-mingw-w64-x86-64-posix`): `cmake -S . -B build-win -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64.cmake` and
`cmake --build build-win` build `VkLayer_Z12RAYS.dll`, `z12rays-rt.dll` and `z12rays-dxc.exe`; `tools/make-dist-windows.sh VERSION` makes
the Windows archive, checked to need only Windows' own DLLs.

## Configuration

The in-game menu (**Ctrl+Alt+J**; both keys can be changed in Options > Controls) holds the settings worth changing:

- **Overview**: the ray tracing switch, the frame time and what each ray-traced part costs on your machine, quality
  presets (Performance, Balanced, High, Ultra: the default), and a reset.
- **Lighting**, **Shadows**, **Reflections**, **Image**, **World**: each setting with what it does and, where measured,
  what it costs.
- **All settings**: every setting the ray tracing reads, with its default.
- **Debug**: live status, debug views, logging, and the black box dump for bug reports.

Changes apply within a second and are kept in the game's user folder (`z12rays_settings.txt`), over `z12rays.conf`; deleting
that file, or Reset everything in the menu, goes back to `z12rays.conf` and the defaults.

`~/.config/z12rays/z12rays.conf` (Windows: `%LOCALAPPDATA%\z12rays\z12rays.conf`) holds `key=value` lines. The layer is active only for the executables listed with `app=`. The
ray-tracing switches (`rt_*`, read live) default to the tuned values; the ones most worth knowing:

| Key | Default | Meaning |
|---|---|---|
| `rt_reflect` | 1 | the master switch |
| `rt_local_rays` | 2 | shadow rays per pixel for local lights (1: only the strongest light at each pixel casts a shadow; about 1 ms cheaper at night) |
| `rt_reflect_per_pixel` | 2 | a reflection ray for every glossy pixel (1: near-mirrors only, cheaper) |
| `rt_sky_vis` | 4 | long-range sky visibility (0 off: about 1 ms cheaper, an open-sky look under cover) |
| `rt_fog` | 1 | ray-traced fog lighting (0: the game's) |
| `rt_status_log` | 0 | the module's status lines every 5 s in the game's log (for debugging) |
| `capture` | 0 | a change to N writes the next N presented frames to `~/.cache/z12rays-capture/` (Windows: `%LOCALAPPDATA%\z12rays\cache\z12rays-capture\`; about 33 MB a frame at 4K; for bug reports) |

Ctrl+Alt+R switches between ray tracing and the game's effects for the session; `rt_reflect=0` keeps ray tracing off.
From the game's console the menu opens with `extensions.load('z12raysmenu')` and then `z12raysmenu.toggle()`.
`DISABLE_Z12RAYS=1` in the environment stops the Vulkan loader from loading the layer at all; `Z12RAYS_DISABLE=1` loads it but
keeps it inactive.

## How it works

The layer enables acceleration structures, ray queries and buffer device addresses on the game's device and watches its
resources and command buffers. The ray-tracing module (`libz12rays-rt.so`, reloaded live when it changes) decodes the geometry
the game draws (its GPU-driven world, terrain, vehicles, props) from the game's own vertex and index buffers into
acceleration structures: a static scene rebuilt in the background as the camera moves, and the dynamic objects near the
camera refit every frame. It then substitutes the game's compute passes with kernels that keep each pass's bindings and
outputs, so the rest of the game's pipeline is unchanged. Forward-shaded materials are recompiled from the game's own
sources with ray-traced lookups in place of their shadow-map reads.

Source layout: `src/` the layer (entry points, resource tracking and pass substitution in `rtcore.cpp`, frame capture),
`modules/rt/` the ray-tracing module, `shaders/` the module's GLSL shaders and the HLSL kernels, `tools/` the kernel
build and install scripts, `mod/` the in-game switch, `tests/`.

## Comparisons

Paused views in SDR, BeamNG.drive 0.40.6 on West Coast USA.

### Reflections

Left: ray-traced reflections. Right: the game's own, screen-space reflections that fall back to a reflection cubemap
where the screen has nothing to show. Every other ray-traced effect stays on in both. The numbered boxes are enlarged
below each frame, at close to the capture's native 3840x2160 pixels.

![Shop windows and a car roof, day](docs/images/reflect-roof-day.jpg)
The shop windows reflect the street behind the camera, which the screen never shows: the game fills them from a cubemap
captured elsewhere (the brick pattern in the left window). On the car roof the buildings and the tree keep their detail
instead of the screen-space blur.

![Shop front, day](docs/images/reflect-shops-day.jpg)
The shops across the street, with their awnings and trees, in the shop's glass; the game shows its cubemap's blurred
streaks.

![Shop front, night](docs/images/reflect-shops-night.jpg)
At night the windows carry the lamp-lit street and the corner shops; the game's cubemap gives a grey sheen.

![Car and shop door, night](docs/images/reflect-side-night.jpg)
The lit shop across the street, in the door and in the window behind the car; the game's glass stays grey.

![Door mirror, day](docs/images/reflect-mirrors.jpg)
Car mirrors. Left: ray traced. Right: the game's dynamic mirrors at Ultra, a second camera the game renders for each
mirror. The traced mirror is sharper (the pickup behind), and the car's own paint in it reflects the street; the game's
draws some surfaces with more detail, and the car's windows in it carry their own reflections, where in the traced
mirror they are see-through.

### Lighting, shadows and reflections together

Each row: ray tracing, the game's own screen-space effects (SSR + GTAO), and the game with those off.

![Gas station at night](docs/images/station-night.jpg)
![Chinatown at night](docs/images/chinatown-night.jpg)
![Dockyards at dusk](docs/images/dockyards-dusk.jpg)
![Forest in the morning](docs/images/forest-morning.jpg)

## Performance

Median frame time in six paused views after about 75 seconds of settling (the first minute after loading a level or
jumping to a new place costs more, while newly seen surfaces get extra bounce-light rays):

| View | Ray tracing | The game's screen-space effects | Both off |
|---|---|---|---|
| Road, day | 38.9 ms (26 fps) | 19.5 ms (51 fps) | 15.9 ms (63 fps) |
| Gas station, night | 49.0 ms (20 fps) | 23.3 ms (43 fps) | 18.2 ms (55 fps) |
| Forest, morning | 56.2 ms (18 fps) | 25.6 ms (39 fps) | 21.8 ms (46 fps) |
| Tunnel, day | 26.0 ms (38 fps) | 17.7 ms (56 fps) | 15.2 ms (66 fps) |
| Chinatown, night | 55.0 ms (18 fps) | 24.3 ms (41 fps) | 19.2 ms (52 fps) |
| Dockyards, dusk | 29.5 ms (34 fps) | 18.7 ms (53 fps) | 14.3 ms (70 fps) |

Ray tracing costs about 8 to 31 ms more than the game's screen-space effects in these views: the most in the forest and in
the city at night, the least in the tunnel and at dusk. The quality presets and the switches in Configuration trade some of
it for quality.

Measured on an RTX 3090 Ti (24 GB, power limit 307 W of its stock 450 W) with NVIDIA's 620.73.04 driver on Linux, Z12 Rays at
its defaults (the Ultra preset). The game's settings: fullscreen 3840x2160 at 143 Hz with vsync, HDR10 (1800 nits); FSR
upscaling at render scale 0.67, sharpness 1; anisotropic filtering 16x; mesh, lighting and clustered lighting Ultra;
shadows, shaders, terrain and clouds High; textures Normal; dynamic reflections Ultra (2 faces per update, 240 m, detail
0.75); dynamic mirrors off; SSR High, SSAO, specular occlusion, bloom and depth of field on; light rays and motion blur off;
grass density 1; 8000 decals; vehicle shadows on.

## Known limitations

- Each release supports one game version (currently 0.40.6): the kernels are built from the game's own shaders, and the
  installer refuses another version.
- The first start after an install compiles about 2,900 forward pipelines in the background (10 to 20 minutes on a cold
  driver cache); glass, water and particles keep the game's shadows until they are ready.
- Changing graphics settings in game while Z12 Rays runs is supported, but a few passes keep the game's version until the next
  start.
- Tested on NVIDIA only. The module's queue shares buffers and images with the game's queue without queue-family ownership
  transfers and relies on the game keeping at most three frames in flight; NVIDIA's driver is fine with both, other
  drivers may not be.
- The Vulkan renderer only: on Windows, Direct3D 12 (its default) and Direct3D 11 are not supported.
- The Windows version is new. It has run in BeamNG.drive's Windows build under Proton (every pass ray traced, no errors) and
  its installer and uninstaller under Wine, but it has not yet run on a real Windows PC.

## License

Z12 Rays is free software under the GNU General Public License, version 3 (`LICENSE`). The Vulkan headers in
`third_party/vulkan` are the Khronos Group's, under the Apache License 2.0 (`third_party/vulkan/LICENSE.txt`).

The kernels and forward shaders the install builds on your machine contain the game's own shader code: they are for your
own use with your copy of the game, not for sharing.
