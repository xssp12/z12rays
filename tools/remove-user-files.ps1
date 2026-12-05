# remove-user-files.ps1 [-Config]: uninstall.bat's part in the game's user folder: the in-game switch (a small mod) and the
# files the module and the mod keep there; with -Config the in-game menu's settings too. The folder is game_user_dir in
# z12rays.conf, which install.bat wrote, else the game's default. (PowerShell, not cmd: z12rays.conf is UTF-8, and cmd read a user
# name with accents in it in the console's own code page, garbled, so the mod was left behind.)
param([switch]$Config)
$conf = Join-Path (Join-Path $env:LOCALAPPDATA 'z12rays') 'z12rays.conf'
$user = Join-Path (Join-Path (Join-Path $env:LOCALAPPDATA 'BeamNG') 'BeamNG.drive') 'current'
if (Test-Path -LiteralPath $conf) {
    foreach ($line in [IO.File]::ReadAllLines($conf)) {
        if ($line.StartsWith('game_user_dir=')) { $user = $line.Substring('game_user_dir='.Length).Trim() }
    }
}
$files = @((Join-Path 'mods' 'z12rays-rt.zip'), 'z12rays_live.json', 'z12rays_live.json.tmp', 'z12rays_config.json', 'z12rays_config.json.tmp',
           'z12rays_rt_mode.txt', 'z12rays_debug_view.txt', 'z12rays_debug_request.txt', 'z12rays_menu_seen.txt')
if ($Config) { $files += 'z12rays_settings.txt' }
foreach ($f in $files) {
    $p = Join-Path $user $f
    if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Force -ErrorAction SilentlyContinue }
}
