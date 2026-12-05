#!/usr/bin/env python3
"""install-windows.py [--game DIR] [--user DIR] [--dxc PATH]: the Windows installer's work (install.bat runs it with Python).

Installs ray tracing for BeamNG.drive's Vulkan renderer for the current user, with no administrator rights: finds the game in
your Steam libraries and its user folder; compiles the ray-tracing kernels from your own copy of the game with the game's own
DirectX shader compiler (Bin64\\dxcompiler.dll, through z12rays-dxc.exe: nothing is downloaded); installs the layer, the kernels
and the settings into %LOCALAPPDATA%\\z12rays and the in-game switch (a small mod) into the game's mods folder; and registers the
layer with the Vulkan loader for your user (HKCU\\Software\\Khronos\\Vulkan\\ImplicitLayers), last, so a failed install never
leaves a half-installed layer. Safe to run again: after a game update, after adding vehicles or maps, or to update.

  --game DIR   the BeamNG.drive install (default: found in your Steam libraries)
  --user DIR   the game's user folder (default: %LOCALAPPDATA%\\BeamNG\\BeamNG.drive\\current, or startup.ini's UserPath)
  --dxc PATH   another dxc.exe for the kernels (default: the game's own compiler through z12rays-dxc.exe)
"""
import argparse
import glob
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import uuid
import zipfile

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))   # (the extracted release folder)
LOCAL = os.environ.get('LOCALAPPDATA') or os.path.join(os.path.expanduser('~'), 'AppData', 'Local')
LIB = os.path.join(LOCAL, 'z12rays')   # everything of Z12RAYS's: the layer, kernels, settings, log, caches (where the layer looks)
CONF = os.path.join(LIB, 'z12rays.conf')
LAYER = 'VkLayer_Z12RAYS.dll'
MODULE = 'z12rays-rt.dll'
MANIFEST = os.path.join(LIB, 'VkLayer_Z12RAYS.json')
LAYERS_KEY = r'Software\Khronos\Vulkan\ImplicitLayers'
DEFAULT_CONF = '''# Ray tracing for BeamNG.drive: the layer is active only for the executables listed with app=
app=BeamNG.drive.x64
# capture=N (live): write the next N presented frames to %LOCALAPPDATA%\\z12rays\\cache\\z12rays-capture\\ (about 33 MB a frame at 4K; for bug reports)
capture=0
'''


def say(msg):
    print(msg, flush=True)


def die(msg):
    print('install: %s' % msg, file=sys.stderr, flush=True)
    sys.exit(1)


def tool(name, *args, env=None, capture=False):
    return subprocess.run([sys.executable, os.path.join(HERE, 'tools', name)] + list(args), env=env,
                          stdout=subprocess.PIPE if capture else None, text=True)


def replace(src, dst):
    """dst becomes a copy of src, by rename (a running game reads these files). A DLL the game has loaded cannot be
    replaced or deleted on Windows, but it can be renamed: it moves aside as *.old (removed by the next install)."""
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    tmp = dst + '.new'
    shutil.copyfile(src, tmp)
    for attempt in range(5):
        try:
            os.replace(tmp, dst)
            return
        except PermissionError:
            try:
                os.replace(dst, '%s.%s.old' % (dst, uuid.uuid4().hex[:8]))
            except OSError:
                time.sleep(0.2 * (attempt + 1))   # (a reader has it open for a moment: try again)
    os.remove(tmp)
    raise PermissionError('%s is in use (close the game and run the installer again)' % dst)


def game_running():
    try:   # (tasklist answers in the console's code page: on a German or French Windows its "no tasks" line is not UTF-8)
        out = subprocess.run(['tasklist', '/FI', 'IMAGENAME eq BeamNG.drive.x64.exe', '/NH'], capture_output=True, text=True,
                             errors='replace').stdout
    except (OSError, ValueError):
        return False
    return 'beamng.drive.x64.exe' in (out or '').lower()


def set_conf(user):
    """the settings file: the defaults when it is new; then game_user_dir, the folder where the in-game switch and the status
    panel exchange their files with the module (the layer reads the file live, so it is replaced by rename)"""
    text = open(CONF, encoding='utf-8').read() if os.path.isfile(CONF) else DEFAULT_CONF
    lines = [l for l in text.splitlines() if not l.startswith('game_user_dir=')]
    lines.append('game_user_dir=' + os.path.join(user, ''))
    with open(CONF + '.new', 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(lines) + '\n')
    for attempt in range(5):
        try:
            os.replace(CONF + '.new', CONF)
            return
        except PermissionError:
            time.sleep(0.2 * (attempt + 1))
    die('%s is in use: close the game and run the installer again' % CONF)


def register_layer():
    """the layer for the Vulkan loader: in the user's list; also in the machine's list when the installer runs as administrator
    (a program started as administrator reads only that one). True when both lists have it."""
    import winreg
    with winreg.CreateKeyEx(winreg.HKEY_CURRENT_USER, LAYERS_KEY, 0, winreg.KEY_SET_VALUE) as k:
        winreg.SetValueEx(k, MANIFEST, 0, winreg.REG_DWORD, 0)   # (the value's name is the manifest's path; 0 = enabled)
    try:
        with winreg.CreateKeyEx(winreg.HKEY_LOCAL_MACHINE, LAYERS_KEY, 0, winreg.KEY_SET_VALUE | winreg.KEY_WOW64_64KEY) as k:
            winreg.SetValueEx(k, MANIFEST, 0, winreg.REG_DWORD, 0)
        return True
    except OSError:   # (not elevated: the user's list only)
        return False


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0], formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--game')
    ap.add_argument('--user')
    ap.add_argument('--dxc')
    ap.add_argument('--yes', action='store_true', help=argparse.SUPPRESS)   # (install.bat's: for its Python download)
    a = ap.parse_args()
    if os.name != 'nt':
        die('this is the Windows installer: on Linux run ./install.sh')

    # --- the game and its user folder
    args = ['--json'] + (['--game', a.game] if a.game else []) + (['--user', a.user] if a.user else [])
    r = tool('find-game.py', *args, capture=True)
    if r.returncode != 0:
        sys.exit(1)   # (find-game.py said why)
    found = json.loads(r.stdout)
    game, user = found['game'], found['user']
    say('BeamNG.drive: %s' % game)
    say('User folder:  %s' % user)
    if tool('build-kernels.py', '--game', game, '--check-version').returncode != 0:
        sys.exit(1)   # (each release fits one game version; build-kernels.py said why)

    prebuilt = os.path.join(HERE, 'prebuilt')
    for f in (LAYER, MODULE, 'z12rays-dxc.exe'):
        if not os.path.isfile(os.path.join(prebuilt, f)):
            die('%s is missing. Extract the whole Windows release zip and run install.bat from there; if you did, your '
                'antivirus may have removed it: restore it (or allow this folder) and run install.bat again' % os.path.join(prebuilt, f))
    os.makedirs(LIB, exist_ok=True)
    for old in glob.glob(os.path.join(LIB, '**', '*.old'), recursive=True):   # (DLLs a game had loaded at the last install)
        try:
            os.remove(old)
        except OSError:
            pass
    stage = tempfile.mkdtemp(prefix='stage-', dir=LIB)   # (on the same drive as LIB: files are moved into place by rename)
    try:
        install(a, game, user, prebuilt, stage)
    finally:
        shutil.rmtree(stage, ignore_errors=True)


def install(a, game, user, prebuilt, stage):
    # --- the shader compiler: the game's own (no download), unless another dxc is given
    env = dict(os.environ, PYTHONUTF8='1')
    if a.dxc or os.environ.get('DXC'):
        dxc = a.dxc or os.environ['DXC']
    else:
        dxc = os.path.join(prebuilt, 'z12rays-dxc.exe')
        env['Z12RAYS_DXCOMPILER'] = os.path.join(game, 'Bin64', 'dxcompiler.dll')
        if not os.path.isfile(env['Z12RAYS_DXCOMPILER']):
            die('%s is missing: verify the game\'s files in Steam, or pass --dxc with a dxc.exe' % env['Z12RAYS_DXCOMPILER'])
    v = subprocess.run([dxc, '--version'], env=env, capture_output=True, text=True, errors='replace')
    if v.returncode != 0:
        die('the shader compiler does not run: %s' % (v.stderr or v.stdout).strip())
    say('Shader compiler: %s' % v.stdout.strip())

    # --- the kernels and the forward shaders, built from this player's game files
    say('Building the ray-tracing kernels from your copy of the game')
    r = tool('build-kernels.py', '--game', game, '--user', user, '--dxc', dxc, '--out', stage, env=env)
    if r.returncode not in (0, 3):
        die('the kernel build failed (see above); nothing was installed')
    forward_pending = r.returncode == 3
    index = os.path.join(stage, 'fwd', 'index.txt')
    if not os.path.isfile(index):   # (no forward shaders this time: an empty index, so an earlier install's are not used)
        os.makedirs(os.path.dirname(index), exist_ok=True)
        with open(index, 'w', encoding='utf-8', newline='\n') as f:
            f.write('# no forward shaders (the game had not compiled its materials, or their build failed)\n')

    # --- the libraries and the manifest (the Vulkan loader finds the layer beside it)
    shutil.copyfile(os.path.join(prebuilt, LAYER), os.path.join(stage, LAYER))
    shutil.copyfile(os.path.join(prebuilt, MODULE), os.path.join(stage, MODULE))
    manifest = open(os.path.join(HERE, 'dist', 'VkLayer_Z12RAYS.json.in'), encoding='utf-8').read()
    with open(os.path.join(stage, 'VkLayer_Z12RAYS.json'), 'w', encoding='utf-8', newline='\n') as f:
        f.write(manifest.replace('"@LIBRARY_PATH@"', json.dumps('.\\' + LAYER)))   # (relative: beside the manifest)

    # --- install: data first, the module next, the layer last (a running game reloads the module when it changes), then
    # the manifest
    files = []
    for dp, _, fs in os.walk(stage):
        files += [os.path.relpath(os.path.join(dp, f), stage) for f in fs]
    last = [MODULE, LAYER, 'VkLayer_Z12RAYS.json']
    try:
        for rel in [f for f in files if f not in last] + last:
            replace(os.path.join(stage, rel), os.path.join(LIB, rel))
    except PermissionError as e:
        die(str(e))
    set_conf(user)
    # the in-game part (a BeamNG mod): Ctrl+Alt+R switches the ray tracing on and off, Ctrl+Alt+J opens its menu
    mods = os.path.join(user, 'mods')
    os.makedirs(mods, exist_ok=True)
    zpath = os.path.join(mods, 'z12rays-rt.zip')
    with zipfile.ZipFile(zpath + '.new', 'w', zipfile.ZIP_DEFLATED) as z:
        src = os.path.join(HERE, 'mod')
        for dp, _, fs in os.walk(src):
            for f in fs:
                z.write(os.path.join(dp, f), os.path.relpath(os.path.join(dp, f), src).replace(os.sep, '/'))
    try:
        os.replace(zpath + '.new', zpath)
        if game_running():   # (the game remounts a replaced mod zip badly: its scripts and keys fail to load)
            print('note: BeamNG.drive is running: restart it. The ray tracing updated live, but the in-game switch and menu load '
                  'only at game start.', flush=True)
    except PermissionError:
        os.remove(zpath + '.new')
        print('note: the game has %s open, so the in-game switch and menu were not updated: run the installer again with the game '
              'closed' % zpath, flush=True)
    machine = register_layer()

    say('Installed. Start BeamNG.drive with its Vulkan renderer: in the BeamNG.drive launcher choose "Launch (Vulkan '
        'renderer)", or in Steam add the launch option  -gfx vk  (BeamNG.drive > Properties > Launch options). On Direct3D '
        '12 or 11 the ray tracing does not run. Ray tracing is then on (Ctrl+Alt+R switches it off and on, Ctrl+Alt+J opens '
        'its menu).')
    print('  layer, kernels and log: %s' % LIB)
    print('  settings:               %s' % CONF)
    print('  in-game switch:         %s' % zpath)
    print('Keep the game\'s screen-space reflections, ambient occlusion and dynamic reflections enabled (ray tracing replaces them).')
    if not machine:
        print('If you start BeamNG.drive as administrator, run install.bat as administrator too (such a program reads only the '
              'machine-wide layer list).')
    if forward_pending:
        print()
        say('One more step: the game has not compiled its materials yet, so glass, water and particles keep the game\'s own shadows.')
        print('Drive for a minute with the Vulkan renderer, quit the game, then run install.bat again.')
    else:
        print('The first start builds the ray-tracing pipelines in the background: the game shows its own effects for about a '
              'minute after the level loads.')
    print('Run install.bat again after a game update or after adding vehicles or maps; uninstall.bat removes it.')


if __name__ == '__main__':
    main()
