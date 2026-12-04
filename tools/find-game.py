#!/usr/bin/env python3
"""find-game.py [--game DIR] [--user DIR] [--json]: where BeamNG.drive and its user folder are, for the installer.

The game: --game, else every Steam library (each Steam install's steamapps/libraryfolders.vdf; Linux: native, Flatpak and
Snap; Windows: the Steam folder from the registry) that has steamapps/common/BeamNG.drive. The user folder: --user, else the
UserPath in the game's startup.ini, else the game's default (Linux ~/.local/share/BeamNG/BeamNG.drive/current, Windows
%LOCALAPPDATA%\\BeamNG\\BeamNG.drive\\current). Prints GAME_DIR=... and USER_DIR=... (shell-quoted, for eval), or with --json
{"game": ..., "user": ...}; exits 1 with a message when the game is not found, 2 when the user folder does not exist yet
(the game has not been started).
"""
import argparse
import json
import os
import re
import shlex
import sys

WINDOWS = os.name == 'nt'
HOME = os.path.expanduser('~')
DATA = os.environ.get('XDG_DATA_HOME') or os.path.join(HOME, '.local', 'share')
LOCAL = os.environ.get('LOCALAPPDATA') or os.path.join(HOME, 'AppData', 'Local')


def windows_steam_roots():
    """the Steam folders the registry names (the user's, then the machine's), then the default install folder"""
    roots = []
    try:
        import winreg
        for hive, key, value in ((winreg.HKEY_CURRENT_USER, r'Software\Valve\Steam', 'SteamPath'),
                                 (winreg.HKEY_LOCAL_MACHINE, r'SOFTWARE\WOW6432Node\Valve\Steam', 'InstallPath'),
                                 (winreg.HKEY_LOCAL_MACHINE, r'SOFTWARE\Valve\Steam', 'InstallPath')):
            try:
                with winreg.OpenKey(hive, key) as k:
                    roots.append((os.path.normpath(winreg.QueryValueEx(k, value)[0]), ''))
            except OSError:
                pass
    except ImportError:
        pass
    pf = os.environ.get('ProgramFiles(x86)') or r'C:\Program Files (x86)'
    return roots + [(os.path.join(pf, 'Steam'), '')]


STEAM_ROOTS = windows_steam_roots() if WINDOWS else [  # (Linux: native first; the sandboxed ones are untested: their Steam
    (os.path.join(DATA, 'Steam'), ''),                   # may not see a layer installed in your home)
    (os.path.join(HOME, '.steam', 'steam'), ''),
    (os.path.join(HOME, '.steam', 'root'), ''),
    (os.path.join(HOME, '.var', 'app', 'com.valvesoftware.Steam', '.local', 'share', 'Steam'), 'Flatpak'),
    (os.path.join(HOME, 'snap', 'steam', 'common', '.local', 'share', 'Steam'), 'Snap'),
]
BIN = 'Bin64' if WINDOWS else 'BinLinux'   # (the game's binaries for this system)


def is_game(d):
    return os.path.isdir(os.path.join(d, 'shaders', 'common')) and os.path.isdir(os.path.join(d, BIN))


def steam_games():
    """(game folder, how Steam is installed, its Steam folder) for every Steam library holding the game, native installs first"""
    found, seen = [], set()
    for root, kind in STEAM_ROOTS:
        libs = [root]
        try:
            with open(os.path.join(root, 'steamapps', 'libraryfolders.vdf'), encoding='utf-8', errors='replace') as f:
                libs += [p.replace('\\\\', '\\') for p in re.findall(r'"path"\s+"([^"]+)"', f.read())]
        except OSError:
            pass
        for lib in libs:
            d = os.path.join(lib, 'steamapps', 'common', 'BeamNG.drive')
            if is_game(d) and os.path.realpath(d) not in seen:
                seen.add(os.path.realpath(d))
                found.append((d, kind, root))
    return found


def user_folder(game, steam_root=None):
    """the user folder the game uses: startup.ini's UserPath when set, else the default (a sandboxed Steam's game keeps it
    beside that Steam folder: the sandbox's own .local/share)"""
    try:
        with open(os.path.join(game, 'startup.ini'), encoding='utf-8', errors='replace') as f:
            for line in f:
                m = re.match(r'\s*UserPath\s*=\s*(.*?)\s*$', line)
                if m and m.group(1):
                    p = m.group(1)
                    p = p if os.path.isabs(p) else os.path.join(game, p)
                    return os.path.join(p, 'current') if os.path.isdir(os.path.join(p, 'current')) else p
    except OSError:
        pass
    if steam_root:   # (Flatpak sets the game's XDG_DATA_HOME to the app's data folder; a sandbox may also keep .local/share)
        app = os.path.dirname(os.path.dirname(os.path.dirname(steam_root)))   # (.../com.valvesoftware.Steam or .../snap/steam/common)
        for cand in (os.path.join(app, 'data', 'BeamNG', 'BeamNG.drive', 'current'),
                     os.path.join(os.path.dirname(steam_root), 'BeamNG', 'BeamNG.drive', 'current')):
            if os.path.isdir(cand):
                return cand
    return os.path.join(LOCAL if WINDOWS else DATA, 'BeamNG', 'BeamNG.drive', 'current')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--game')
    ap.add_argument('--user')
    ap.add_argument('--json', action='store_true', help='print {"game": ..., "user": ...} (for the Windows installer)')
    a = ap.parse_args()
    root, kind = None, ''
    if a.game:
        game = os.path.abspath(os.path.expanduser(a.game))
        if not is_game(game):
            sys.exit('%s is not a BeamNG.drive install (it has no shaders/common and %s folders)' % (game, BIN))
    else:
        games = steam_games()
        if not games:
            sys.exit('BeamNG.drive was not found in any Steam library. Install it with Steam, or pass --game DIR (the folder '
                     'with BeamNG.drive.exe, %s and shaders)' % BIN)
        game, kind, root = games[0]
        if kind:
            print('note: the game is in the %s version of Steam, which is untested: its sandbox may not load the layer' % kind, file=sys.stderr)
        if len(games) > 1:
            print('note: BeamNG.drive is in more than one Steam library; using %s (pass --game DIR for another)' % game, file=sys.stderr)
    user = os.path.abspath(os.path.expanduser(a.user)) if a.user else user_folder(game, root if kind else None)
    if a.json:
        print(json.dumps({'game': game, 'user': user}))
    else:
        print('GAME_DIR=%s' % shlex.quote(game))
        print('USER_DIR=%s' % shlex.quote(user))
    if not os.path.isdir(user):
        print('%s does not exist yet: start BeamNG.drive once (it creates its user folder), then run the installer again '
              '(or pass --user DIR if you moved the user folder).%s' % (user, '' if WINDOWS else ' On Linux only the native '
              'version of the game is supported, not the Windows version through Proton.'), file=sys.stderr)
        sys.exit(2)


if __name__ == '__main__':
    main()
