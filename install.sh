#!/bin/bash
# install.sh [--game DIR] [--user DIR] [--dxc PATH] [--build] [--yes]: install ray tracing for BeamNG.drive for the current
# user (no root needed). Finds the game in your Steam libraries and its user folder by itself; uses the prebuilt libraries
# when this is a release archive (else builds them); compiles the ray-tracing kernels from your own copy of the game (with
# the game's own shader compiler: nothing downloaded); installs the in-game switch (a small mod). Safe while the game runs
# (files are replaced by rename; the layer takes effect at the next game start). Everything is staged first and the manifest,
# which makes the Vulkan loader use the layer, is written last, so a failed install never leaves a half-installed layer.
#
#   --game DIR   the BeamNG.drive install (default: found in your Steam libraries)
#   --user DIR   the game's user folder (default: from the game's startup.ini, else ~/.local/share/BeamNG/BeamNG.drive/current)
#   --dxc PATH   the dxc to use (default: $DXC, else the game's own compiler; if that cannot run: dxc on PATH, a copy
#                installed earlier, else Microsoft's release, downloaded)
#   --build      build the libraries from source even when prebuilt ones are present (needs cmake, a C++20 compiler and
#                glslangValidator)
#   --yes        do not ask before downloading dxc
#
# Re-run it after a game update and after adding vehicles or maps (their materials need forward shaders too).
[ -n "${BASH_VERSION:-}" ] || exec bash "$0" "$@"   # (when started as `sh install.sh`: dash cannot run it)
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
game_arg=() user_arg=() dxc="" build=0 yes=""
while [ $# -gt 0 ]; do
    case "$1" in
        --game) game_arg=(--game "${2:?--game needs a folder}"); shift 2 ;;
        --user) user_arg=(--user "${2:?--user needs a folder}"); shift 2 ;;
        --dxc) dxc=${2:?--dxc needs a path}; shift 2 ;;
        --build) build=1; shift ;;
        --yes|-y) yes=--yes; shift ;;
        -h|--help) sed -n '2,/^[^#]/{/^#/p}' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "unknown argument: $1 (see --help)" >&2; exit 1 ;;
    esac
done
say() { if [ -t 1 ]; then printf '\033[1m%s\033[0m\n' "$*"; else printf '%s\n' "$*"; fi; }
die() { printf 'install: %s\n' "$*" >&2; exit 1; }
command -v python3 >/dev/null || die "python3 is needed (install your distribution's python3 package)"
[ "$(id -u)" != 0 ] || die "run it as yourself, not as root: it installs into your home folder (no root needed)"

# --- the game and its user folder
set +e; found=$(python3 "$here/tools/find-game.py" "${game_arg[@]}" "${user_arg[@]}"); rc=$?; set -e
[ $rc -eq 0 ] || exit 1   # (find-game.py said why)
eval "$found"   # GAME_DIR=..., USER_DIR=...
game=$GAME_DIR user=$USER_DIR
say "BeamNG.drive: $game"
say "User folder:  $user"
python3 "$here/tools/build-kernels.py" --game "$game" --check-version || exit 1   # (before any download: each release fits one game version)

lib="$HOME/.local/lib/z12rays"
manifests="${XDG_DATA_HOME:-$HOME/.local/share}/vulkan/implicit_layer.d"
config="${XDG_CONFIG_HOME:-$HOME/.config}/z12rays"
stage="$(mktemp -d "${TMPDIR:-/tmp}/z12rays-install.XXXXXX")"
trap 'rm -rf -- "$stage"' EXIT

# --- the layer and the ray-tracing module: prebuilt (release archive) or built here
if [ $build = 0 ] && [ -f "$here/prebuilt/libVkLayer_Z12RAYS.so" ] && [ -f "$here/prebuilt/libz12rays-rt.so" ]; then
    say "Using the prebuilt libraries"
    cp "$here/prebuilt/libVkLayer_Z12RAYS.so" "$here/prebuilt/libz12rays-rt.so" "$stage/"
else
    missing=()
    command -v cmake >/dev/null || missing+=(cmake)
    command -v c++ >/dev/null || command -v g++ >/dev/null || command -v clang++ >/dev/null || missing+=("a C++20 compiler")
    command -v glslangValidator >/dev/null || missing+=(glslangValidator)
    if [ ${#missing[@]} -gt 0 ]; then
        die "building from source needs: ${missing[*]}. (Arch: pacman -S cmake gcc glslang; Debian/Ubuntu: apt install cmake g++ glslang-tools; Fedora: dnf install cmake gcc-c++ glslang). Or install from a release archive, which has the libraries prebuilt."
    fi
    say "Building the libraries"
    cmake -S "$here" -B "$here/build" -DCMAKE_BUILD_TYPE=Release >/dev/null
    cmake --build "$here/build" --parallel
    cp "$here/build/libVkLayer_Z12RAYS.so" "$here/build/libz12rays-rt.so" "$stage/"
fi

# --- the shader compiler for the kernels: given (--dxc, $DXC), else the game's own (BinLinux/libdxcompiler.so, Microsoft's
# DirectX shader compiler as the game ships it, through z12rays-dxc: nothing downloaded), else dxc on PATH, one installed earlier,
# or Microsoft's release (downloaded once, verified)
[ -z "$dxc" ] && [ -n "${DXC:-}" ] && dxc=$DXC
if [ -z "$dxc" ]; then
    front=""
    if [ $build = 0 ] && [ -x "$here/prebuilt/z12rays-dxc" ]; then front="$here/prebuilt/z12rays-dxc"
    elif [ -x "$here/build/z12rays-dxc" ]; then front="$here/build/z12rays-dxc"; fi
    gamedxc="$game/BinLinux/libdxcompiler.so"
    if [ -n "$front" ] && [ -f "$gamedxc" ] && v=$(Z12RAYS_DXCOMPILER="$gamedxc" "$front" --version 2>/dev/null); then
        dxc=$front
        export Z12RAYS_DXCOMPILER="$gamedxc"   # (build-kernels.py and build-forward.py run it)
        say "Shader compiler: the game's own (${v%% (*})"
    elif [ -f "$gamedxc" ]; then
        echo "note: the game's own shader compiler does not run here; using dxc instead" >&2
    fi
fi
if [ -z "$dxc" ]; then
    if command -v dxc >/dev/null; then dxc=$(command -v dxc)
    else
        set +e; dxc=$(python3 "$here/tools/fetch-dxc.py" "$stage/dxc" ${yes:+--yes} --reuse "$lib/dxc"); rc=$?; set -e
        [ $rc -eq 0 ] || exit 1
    fi
fi
[ -x "$dxc" ] || die "$dxc: not an executable dxc"

# --- the kernels and the forward shaders, built from this player's game files
say "Building the ray-tracing kernels from your copy of the game"
set +e; python3 "$here/tools/build-kernels.py" --game "$game" --user "$user" --dxc "$dxc" --out "$stage"; rc=$?; set -e
[ $rc -eq 0 ] || [ $rc -eq 3 ] || die "the kernel build failed (see above) with $dxc; nothing was installed. (With another compiler: pass --dxc /path/to/dxc, a dxc older than the tested ones can fail)"
forward_pending=$([ $rc -eq 3 ] && echo 1 || echo 0)
# 2: no forward shaders built this time (the game has not compiled its materials, or the build failed): an empty index,
# so an earlier install's replacements (compiled for its own version) are not used
if [ ! -f "$stage/fwd/index.txt" ]; then
    mkdir -p "$stage/fwd"
    printf '# no forward shaders (install.sh: the game had not compiled its materials, or their build failed)\n' > "$stage/fwd/index.txt"
fi

# --- install: every file by rename (a loaded library must never be overwritten in place), then the manifest
mkdir -p "$lib" "$manifests" "$config"
(cd "$stage" && find . -type f ! -path './lib*.so' && find . -maxdepth 1 -name 'lib*-rt.so' && find . -maxdepth 1 -name 'libVkLayer_*.so') | while read -r f; do
    mkdir -p "$lib/$(dirname "$f")"   # (data first, the module next, the layer last: a running game reloads the module as soon as it changes)
    { cp -p "$stage/$f" "$lib/$f.new" && mv -f "$lib/$f.new" "$lib/$f"; } || exit 1   # (pipefail: the manifest is not written)
done
if [ ! -f "$config/z12rays.conf" ]; then
    cat > "$config/z12rays.conf" <<'CONF'
# Ray tracing for BeamNG.drive: the layer is active only for the executables listed with app=
app=BeamNG.drive.x64
# capture=N (live): write the next N presented frames to ~/.cache/z12rays-capture/ (about 33 MB a frame at 4K; for bug reports)
capture=0
CONF
fi
# the game's user folder, where the in-game switch and menu exchange their files with the module
python3 - "$config/z12rays.conf" "${user%/}/" <<'PY'
import os, sys
p, v = sys.argv[1], sys.argv[2]
lines = [l for l in open(p).read().splitlines() if not l.startswith('game_user_dir=')]
open(p + '.new', 'w').write('\n'.join(lines + ['game_user_dir=' + v]) + '\n')
os.replace(p + '.new', p)   # (by rename: the layer reads it live)
PY
# the in-game part (a BeamNG mod): Ctrl+Alt+R switches the ray tracing on and off, Ctrl+Alt+J opens its menu
mkdir -p "$user/mods"
python3 - "$here/mod" "$user/mods/z12rays-rt.zip" <<'PY'
import os, sys, zipfile
src, out = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(out + '.new', 'w', zipfile.ZIP_DEFLATED) as z:
    for dp, _, fs in os.walk(src):
        for f in fs:
            z.write(os.path.join(dp, f), os.path.relpath(os.path.join(dp, f), src))
os.replace(out + '.new', out)
PY
python3 - "$here/dist/VkLayer_Z12RAYS.json.in" "$manifests/VkLayer_Z12RAYS.json" "$lib/libVkLayer_Z12RAYS.so" <<'PY'
import json, os, sys
src, out, lib = sys.argv[1], sys.argv[2], sys.argv[3]
open(out + '.new', 'w').write(open(src).read().replace('"@LIBRARY_PATH@"', json.dumps(lib)))   # (quotes, backslashes in the path escaped)
os.replace(out + '.new', out)
PY

# --- a quick look at the GPU (when vulkaninfo is installed): ray queries are required
if command -v vulkaninfo >/dev/null; then
    vk=$(vulkaninfo 2>/dev/null || true)   # (read whole: grep -q would cut vulkaninfo off, and pipefail would call that a miss)
    if [ -n "$vk" ] && ! grep -q VK_KHR_ray_query <<< "$vk"; then
        echo "warning: vulkaninfo lists no GPU with VK_KHR_ray_query: ray tracing needs one (the game then runs as usual, without it)" >&2
    fi
fi
say "Installed. Start BeamNG.drive: ray tracing is on (Ctrl+Alt+R switches it off and on, Ctrl+Alt+J opens its menu)."
echo "  layer and kernels: $lib"
echo "  settings:          $config/z12rays.conf"
echo "  in-game switch:    $user/mods/z12rays-rt.zip"
echo "Keep the game's screen-space reflections, ambient occlusion and dynamic reflections enabled (ray tracing replaces them)."
if pgrep -f '/BinLinux/BeamNG\.drive\.x64' >/dev/null; then   # (the game remounts a replaced mod zip badly: its scripts and keys fail to load)
    say "BeamNG.drive is running: restart it. The ray tracing updated live, but the in-game switch and menu load only at game start."
fi
if [ "$forward_pending" = 0 ]; then
    echo "The first start builds the ray-tracing pipelines in the background: the game shows its own effects for about a minute after the level loads."
else
    echo
    say "One more step: the game has not compiled its materials yet, so glass, water and particles keep the game's own shadows."
    echo "Drive for a minute, quit the game, then run ./install.sh again."
fi
echo "Run ./install.sh again after a game update or after adding vehicles or maps; ./uninstall.sh removes it."
# The game's DLSS on Linux: NVIDIA's NGX looks for the library in the game's working directory (its main folder) under its
# versioned name; the game ships it in BinLinux without one, so its options offer no DLSS. The game's to fix: only a hint here.
ngx="$game/BinLinux/libnvidia-ngx-dlss.so"
if [ -f "$ngx" ] && ! compgen -G "$game/libnvidia-ngx-dlss.so.*" > /dev/null; then
    soname=$(grep -m1 -ao 'libnvidia-ngx-dlss\.so\.[0-9][0-9.]*[0-9]' "$ngx" | sed -n 1p || true)
    if [ -n "$soname" ]; then
        echo
        echo "Optional: the game's DLSS is missing from its options on Linux (a game bug). This adds it:"
        printf '  ln -s BinLinux/libnvidia-ngx-dlss.so %q\n' "$game/$soname"
    fi
fi
