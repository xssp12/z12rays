#!/bin/bash
# make-dist-windows.sh VERSION: the Windows release archive: build/dist/z12rays-VERSION-windows-x86_64.zip (+ .sha256), holding
# this repository's committed files (the source: GPL) and prebuilt/ with the layer, the module and z12rays-dxc.exe, cross-compiled
# here with mingw-w64 (cmake/mingw-w64.cmake), so install.bat needs no compiler. They are checked to need only Windows' own
# DLLs (the C++ runtime linked in) and to hold no paths of the machine that built them. Every date in the archive is the
# commit's. No dxc is included: install.bat uses the game's own Bin64\dxcompiler.dll.
set -euo pipefail
version=${1:?usage: make-dist-windows.sh VERSION (e.g. 1.0.0)}
here="$(cd "$(dirname "$0")/.." && pwd)"
name=z12rays
[ -z "$(git -C "$here" status --porcelain --untracked-files=no)" ] || { echo "commit your changes first: the archive holds the committed files" >&2; exit 1; }
command -v x86_64-w64-mingw32-g++ >/dev/null || { echo "needs mingw-w64 (Arch: pacman -S mingw-w64-gcc; Debian/Ubuntu: apt install g++-mingw-w64-x86-64-posix)" >&2; exit 1; }
out="$here/build/dist"
bld="$here/build/dist-build-win"
rm -rf -- "${bld:?}"
mkdir -p "$out"

cmake -S "$here" -B "$bld" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$here/cmake/mingw-w64.cmake" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_FLAGS="-march=x86-64 -mtune=generic -ffile-prefix-map=$here=." >/dev/null
cmake --build "$bld" >/dev/null
for f in VkLayer_Z12RAYS.dll z12rays-rt.dll z12rays-dxc.exe; do
    x86_64-w64-mingw32-strip --strip-unneeded "$bld/$f"
    x86_64-w64-mingw32-objdump -p "$bld/$f" > "$bld/$f.dyn"   # (saved: grep -q on a pipe could hide a failure)
    extra=$(awk '/DLL Name:/ {print $3}' "$bld/$f.dyn" | grep -v -i -x 'KERNEL32.dll\|SHELL32.dll\|api-ms-win-crt-[a-z0-9-]*\.dll' || true)
    [ -z "$extra" ] || { echo "$f needs $extra" >&2; exit 1; }
    strings -n 6 "$bld/$f" > "$bld/$f.str"
    ! grep -q -F -e "$here" -e "$HOME" "$bld/$f.str" || { echo "$f holds a path of this machine" >&2; exit 1; }
    echo "$f: $(stat -c %s "$bld/$f") bytes, imports $(awk '/DLL Name:/ {print $3}' "$bld/$f.dyn" | grep -c .) Windows DLLs"
done
grep -q 'Z12RAYS_NegotiateLoaderLayerInterfaceVersion' "$bld/VkLayer_Z12RAYS.dll.dyn" || { echo "the layer exports no loader entry point" >&2; exit 1; }

dir="$name-$version"
tmp="$(mktemp -d)"
trap 'rm -rf -- "$tmp"' EXIT
git -C "$here" archive --format=tar --prefix="$dir/" HEAD | tar -x -C "$tmp"
mkdir -p "$tmp/$dir/prebuilt"
cp "$bld/VkLayer_Z12RAYS.dll" "$bld/z12rays-rt.dll" "$bld/z12rays-dxc.exe" "$tmp/$dir/prebuilt/"
when=$(git -C "$here" log -1 --format=%ct)   # (every date in the archive is the commit's: no build time of day)
cat > "$tmp/$dir/prebuilt/BUILD-INFO.txt" <<EOF
$name $version for Windows, built from commit $(git -C "$here" rev-parse --short HEAD) of $(date -u -d "@$when" +%Y-%m-%d)
$(x86_64-w64-mingw32-g++ --version | head -1); C++ runtime linked in; needs Windows 10 or newer (its Universal C runtime)
EOF
archive="$out/$dir-windows-x86_64.zip"
# (a zip, as Windows opens one itself; sorted, every entry dated the commit's time; batch and PowerShell files with CRLF)
python3 - "$tmp" "$dir" "$archive" "$when" <<'PY'
import os, sys, time, zipfile
root, top, out, when = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
stamp = time.gmtime(when)[:6]
files = sorted(os.path.relpath(os.path.join(dp, f), root) for dp, _, fs in os.walk(os.path.join(root, top)) for f in fs)
with zipfile.ZipFile(out + '.new', 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for rel in files:
        data = open(os.path.join(root, rel), 'rb').read()
        if rel.endswith(('.bat', '.ps1')):
            data = data.replace(b'\r\n', b'\n').replace(b'\n', b'\r\n')
        info = zipfile.ZipInfo(rel.replace(os.sep, '/'), stamp)
        info.compress_type = zipfile.ZIP_DEFLATED
        info.external_attr = 0o644 << 16
        z.writestr(info, data)
os.replace(out + '.new', out)
PY
(cd "$out" && sha256sum "$(basename "$archive")" > "$(basename "$archive").sha256")
rm -rf -- "${bld:?}"
echo "$archive ($(stat -c %s "$archive") bytes)"
