#!/usr/bin/env python3
"""fetch-dxc.py DEST [--reuse DIR] [--yes]: Microsoft's DirectX Shader Compiler (its Linux release), for building the ray-tracing kernels.

The kernels are compiled on the player's machine from the player's own copy of the game's shaders, with dxc. When no dxc is
installed, the installer runs this: it downloads one of the pinned releases below from Microsoft's GitHub (once; the
archive is kept in ~/.cache/z12rays-dxc), checks its SHA-256, and unpacks dxc, its compiler library and Microsoft's license
files into DEST (the layer's folder, so the uninstaller removes it too). Prints the dxc path. The release is the newest
pin that runs on this system's glibc: the game itself needs glibc 2.35, so one always does. --reuse DIR: a copy unpacked
by an earlier install, used as it is when it is the chosen release and runs.
"""
import hashlib
import os
import shutil
import subprocess
import sys
import tarfile
import urllib.request

# (version, archive URL, size, SHA-256, the glibc its binaries need), newest first. Both compile every kernel and forward
# shader (checked with spirv-val and on the driver), and the kernels of both render the same in the game.
PINS = [
    ('1.9.2609', 'https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.9.2609/linux_dxc_2026_09_28.x86_x64.tar.gz',
     13297763, '96faadc7f5c282d2ffda49804beb4c3ee38127bc252b723234e3c5cdf7aa39a1', (2, 38)),   # (the digest GitHub publishes)
    ('1.8.2407', 'https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.8.2407/linux_dxc_2024_07_31.x86_64.tar.gz',
     13222255, 'b58725ac191df0686994fb9d54d27ee8dd3f180b023d562733112a499ea1195c', (2, 34)),   # (for Ubuntu 22.04, Debian 12: GitHub
]                                                                                             # publishes no digest; the copy tested 2026-11-29)
MEMBERS = {'bin/dxc': 0o755, 'lib/libdxcompiler.so': 0o755, 'LICENSE-MS.txt': 0o644, 'LICENSE-LLVM.txt': 0o644}


def glibc():
    try:
        name, ver = os.confstr('CS_GNU_LIBC_VERSION').split()
        return tuple(int(x) for x in ver.split('.')[:2]) if name == 'glibc' else None
    except (ValueError, OSError, AttributeError):
        return None


def works(dxc):
    """None when dxc runs, else why not (the loader's message: a missing library, a too old libstdc++)"""
    try:
        r = subprocess.run([dxc, '--version'], capture_output=True, text=True, timeout=30)
        return None if r.returncode == 0 else ((r.stderr or r.stdout).strip().splitlines() or ['exit status %d' % r.returncode])[-1]
    except (OSError, subprocess.SubprocessError) as e:
        return str(e)


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''):
            h.update(b)
    return h.hexdigest()


def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument('dest')
    ap.add_argument('--reuse')
    ap.add_argument('--yes', action='store_true')
    a = ap.parse_args()
    dest, yes = os.path.abspath(a.dest), a.yes
    dxc = os.path.join(dest, 'bin', 'dxc')
    g = glibc()
    pins = [p for p in PINS if g is None or p[4] <= g]
    if not pins:
        print("Microsoft's Linux builds of dxc need glibc %d.%d or newer, and this system has %d.%d. Install your distribution's "
              "dxc package if it has one, or build dxc from its sources (https://github.com/microsoft/DirectXShaderCompiler), then "
              "run the installer again with --dxc /path/to/dxc." % (PINS[-1][4] + g), file=sys.stderr)
        sys.exit(3)
    cache = os.path.join(os.environ.get('XDG_CACHE_HOME') or os.path.expanduser('~/.cache'), 'z12rays-dxc')
    for n, (version, url, size, sha, _) in enumerate(pins):   # (newest first; an older pin when a newer one cannot run here)
        if a.reuse:
            old = os.path.abspath(a.reuse)
            stamp = os.path.join(old, 'VERSION')
            if os.path.isfile(stamp) and open(stamp).read().strip() == version and works(os.path.join(old, 'bin', 'dxc')) is None:
                if old != dest:
                    shutil.rmtree(dest, ignore_errors=True)
                    shutil.copytree(old, dest)
                print(dxc)
                return
        archive = os.path.join(cache, os.path.basename(url))
        if not (os.path.isfile(archive) and os.path.getsize(archive) == size and sha256(archive) == sha):
            fetch(url, size, sha, version, archive, yes)
        unpack(archive, version, dest)
        why = works(dxc)
        if why is None:
            print(dxc)
            return
        print('dxc %s does not run on this system: %s' % (version, why), file=sys.stderr)
        if n + 1 < len(pins):
            print('trying dxc %s instead' % pins[n + 1][0], file=sys.stderr)
    shutil.rmtree(dest, ignore_errors=True)
    sys.exit('no pinned dxc runs on this system: install your distribution\'s dxc, or build it from its sources, then run the '
             'installer again with --dxc /path/to/dxc')


def fetch(url, size, sha, version, archive, yes):
    """the pinned archive into the cache, asked first on a terminal, checked against its size and SHA-256"""
    print("The ray-tracing kernels are compiled on your machine with Microsoft's DirectX Shader Compiler (dxc), which is not "
          "installed.\nDownload dxc %s for Linux (%.0f MB) from github.com/microsoft/DirectXShaderCompiler? It is Microsoft's "
          "software, under the license terms in its archive (LICENSE-MS.txt, LICENSE-LLVM.txt)." % (version, size / 1e6),
          file=sys.stderr)
    if not yes:
        if not sys.stdin.isatty():
            sys.exit('not asked (no terminal): run the installer again with --yes to download it, or with --dxc /path/to/dxc')
        print('Download it? [Y/n] ', end='', file=sys.stderr, flush=True)   # (stdout is the installer's: it reads the dxc path there)
        answer = sys.stdin.readline()
        if not answer or answer.strip().lower() not in ('', 'y', 'yes'):   # (end of input, Ctrl-D: no)
            sys.exit('dxc is needed: install it yourself and run the installer again with --dxc /path/to/dxc')
    os.makedirs(os.path.dirname(archive), exist_ok=True)
    part = archive + '.part'
    try:
        with urllib.request.urlopen(url, timeout=60) as r, open(part, 'wb') as f:
            shutil.copyfileobj(r, f, 1 << 20)
    except OSError as e:
        sys.exit('downloading %s failed: %s' % (url, e))
    if os.path.getsize(part) != size or sha256(part) != sha:
        os.remove(part)
        sys.exit('the downloaded dxc archive does not have the expected SHA-256; nothing was installed')
    os.replace(part, archive)


def unpack(archive, version, dest):
    """only the files the build needs, by name (no paths from the archive are trusted), into DEST"""
    tmp = dest + '.new'
    shutil.rmtree(tmp, ignore_errors=True)
    with tarfile.open(archive, 'r:gz') as t:
        got = set()
        for m in t.getmembers():
            name = m.name[2:] if m.name.startswith('./') else m.name
            if name in MEMBERS and m.isfile():
                out = os.path.join(tmp, name)
                os.makedirs(os.path.dirname(out), exist_ok=True)
                with t.extractfile(m) as src, open(out, 'wb') as f:
                    shutil.copyfileobj(src, f)
                os.chmod(out, MEMBERS[name])
                got.add(name)
    if got != set(MEMBERS):
        shutil.rmtree(tmp, ignore_errors=True)
        sys.exit('the dxc archive lacks %s' % ', '.join(sorted(set(MEMBERS) - got)))
    with open(os.path.join(tmp, 'VERSION'), 'w') as f:
        f.write(version + '\n')
    shutil.rmtree(dest, ignore_errors=True)
    os.replace(tmp, dest)

if __name__ == '__main__':
    main()
