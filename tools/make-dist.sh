#!/bin/bash
# make-dist.sh VERSION: the release archive players download: build/dist/z12rays-VERSION-linux-x86_64.tar.gz (+ .sha256), holding
# this repository's committed files (the source: GPL) and prebuilt/ with the two libraries, so ./install.sh needs no
# compiler. The libraries are built for any x86-64 Linux the game runs on: generic x86-64 code, the C++ runtime linked in,
# and checked to need no newer glibc than the game itself (2.35) and no other system library. With them prebuilt/z12rays-dxc, the
# installer's front end to the game's own shader compiler (BinLinux/libdxcompiler.so). No dxc is included (Microsoft's license;
# install.sh fetches Microsoft's release only when the game's compiler cannot run).
set -euo pipefail
version=${1:?usage: make-dist.sh VERSION (e.g. 1.0.0)}
here="$(cd "$(dirname "$0")/.." && pwd)"
name=z12rays
glibc_max=2.35   # (BeamNG.drive 0.40's own requirement: objdump -T BinLinux/BeamNG.drive.x64)
[ -z "$(git -C "$here" status --porcelain --untracked-files=no)" ] || { echo "commit your changes first: the archive holds the committed files" >&2; exit 1; }
out="$here/build/dist"
bld="$here/build/dist-build"
rm -rf -- "${bld:?}"
mkdir -p "$out"

cmake -S "$here" -B "$bld" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS="-march=x86-64 -mtune=generic" >/dev/null   # (the baseline instruction set, whatever the compiler's default)
cmake --build "$bld" >/dev/null
for so in libVkLayer_Z12RAYS.so libz12rays-rt.so z12rays-dxc; do   # (z12rays-dxc: the installer's front end to the game's own compiler)
    strip --strip-unneeded "$bld/$so"
    objdump -T "$bld/$so" > "$bld/$so.syms"; objdump -p "$bld/$so" > "$bld/$so.dyn"   # (saved: grep -q on a pipe could hide a failure)
    v=$(grep -o 'GLIBC_[0-9][0-9.]*' "$bld/$so.syms" | sed 's/GLIBC_//' | sort -V | tail -1)
    [ "$(printf '%s\n%s\n' "$v" "$glibc_max" | sort -V | tail -1)" = "$glibc_max" ] || { echo "$so needs glibc $v (> $glibc_max)" >&2; exit 1; }
    ! grep -q 'GLIBCXX_\|CXXABI_\|GCC_[0-9]' "$bld/$so.syms" || { echo "$so needs the system's C++ runtime" >&2; exit 1; }
    extra=$(awk '/NEEDED/ {print $2}' "$bld/$so.dyn" | grep -v -x 'libc.so.6\|libm.so.6\|ld-linux-x86-64.so.2\|libdl.so.2\|libpthread.so.0' || true)
    [ -z "$extra" ] || { echo "$so needs $extra" >&2; exit 1; }
    echo "$so: glibc $v, $(stat -c %s "$bld/$so") bytes"
done

dir="$name-$version"
tmp="$(mktemp -d)"
trap 'rm -rf -- "$tmp"' EXIT
git -C "$here" archive --format=tar --prefix="$dir/" HEAD | tar -x -C "$tmp"
mkdir -p "$tmp/$dir/prebuilt"
cp "$bld/libVkLayer_Z12RAYS.so" "$bld/libz12rays-rt.so" "$bld/z12rays-dxc" "$tmp/$dir/prebuilt/"
when=$(git -C "$here" log -1 --format=%ct)   # (every date in the archive is the commit's: no build time of day)
cat > "$tmp/$dir/prebuilt/BUILD-INFO.txt" <<EOF
$name $version, built from commit $(git -C "$here" rev-parse --short HEAD) of $(date -u -d "@$when" +%Y-%m-%d)
$(c++ --version | head -1); C++ runtime linked in; needs glibc $glibc_max or newer (as the game does)
EOF
archive="$out/$dir-linux-x86_64.tar.gz"
tar -C "$tmp" --owner=0 --group=0 --numeric-owner --sort=name --mtime="@$when" -cf - "$dir" | gzip -n -9 > "$archive"
(cd "$out" && sha256sum "$(basename "$archive")" > "$(basename "$archive").sha256")
rm -rf -- "${bld:?}"
echo "$archive ($(stat -c %s "$archive") bytes)"
