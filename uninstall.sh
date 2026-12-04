#!/bin/bash
# uninstall.sh [--config]: remove what install.sh installed (the manifest first, so no new game start loads the layer),
# the build caches and the downloaded dxc, the in-game mod and the files the module and the mod keep in the game's user
# folder. Frame captures (~/.cache/z12rays-capture) and debug dumps (~/.cache/z12rays-debug) are yours and are kept; so is the
# configuration (~/.config/z12rays, and the in-game menu's z12rays_settings.txt) unless you pass --config.
[ -n "${BASH_VERSION:-}" ] || exec bash "$0" "$@"   # (when started as `sh uninstall.sh`)
set -euo pipefail
case "$#:${1:-}" in
    0:|1:--config) ;;
    *) echo "usage: uninstall.sh [--config]" >&2; exit 1 ;;
esac
config="${XDG_CONFIG_HOME:-$HOME/.config}/z12rays"
user="${BNG_USER:-$HOME/.local/share/BeamNG/BeamNG.drive/current}"
if [ -f "$config/z12rays.conf" ]; then   # (the folder the installer recorded)
    u=$(sed -n 's/^game_user_dir=//p' "$config/z12rays.conf" | tail -1)
    [ -n "$u" ] && user=$u
fi
rm -f -- "${XDG_DATA_HOME:-$HOME/.local/share}/vulkan/implicit_layer.d/VkLayer_Z12RAYS.json"
rm -rf -- "$HOME/.local/lib/z12rays"
# the build caches follow XDG_CACHE_HOME; the layer's own (z12rays-rt: the forward pipeline cache, z12rays-cal.bin) are always in ~/.cache
for cache in "${XDG_CACHE_HOME:-$HOME/.cache}" "$HOME/.cache"; do
    rm -rf -- "$cache/z12rays-kernels" "$cache/z12rays-fwd" "$cache/z12rays-rt" "$cache/z12rays-dxc"
    rm -f -- "$cache/z12rays-cal.bin"
done
for f in mods/z12rays-rt.zip z12rays_live.json z12rays_live.json.tmp z12rays_config.json z12rays_config.json.tmp z12rays_rt_mode.txt z12rays_debug_view.txt z12rays_debug_request.txt z12rays_menu_seen.txt; do
    rm -f -- "${user%/}/$f"
done
[ "${1:-}" = --config ] && rm -rf -- "$config" && rm -f -- "${user%/}/z12rays_settings.txt"   # (and the in-game menu's settings)
echo "uninstalled"
