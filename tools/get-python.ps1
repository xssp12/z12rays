# get-python.ps1 -Out FILE [-Yes]: finds a Python 3.8 or newer for install.bat and writes its full path to FILE. Looks for
# the one this installer downloaded earlier (%LOCALAPPDATA%\z12rays\python), then the Python launcher (py -3), then python on
# PATH (not Windows' "python" shortcut to the Microsoft Store, which opens the Store). When there is none, offers to download
# python.org's embeddable Python (13 MB, checked against the SHA-256 python.org publishes for it) into
# %LOCALAPPDATA%\z12rays\python; -Yes downloads without asking. Exit 1 (and FILE not written) when there is no Python.
param([Parameter(Mandatory = $true)][string]$Out, [switch]$Yes)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # (Windows PowerShell's progress bar slows downloads to a crawl)
try { [Console]::OutputEncoding = New-Object Text.UTF8Encoding $false } catch { }   # (Python's output below is UTF-8: -X utf8)

$version = '3.15.2'
$url = "https://www.python.org/ftp/python/$version/python-$version-embed-amd64.zip"
$sha256 = 'd012f3aa29cf07436dae8aea1fec0fd195c2612a0b059b1f915ae0afb9ad1f62'
$dir = Join-Path $env:LOCALAPPDATA 'z12rays\python'
$own = Join-Path $dir 'python.exe'

function Get-PythonPath([string]$exe, [string[]]$pre) {
    try {
        $p = & $exe @pre -X utf8 -c "import sys; print(sys.executable if sys.version_info >= (3, 8) else '')" 2>$null
        if ($LASTEXITCODE -eq 0 -and $p) { return ($p | Select-Object -First 1).Trim() }
    } catch { }
    return $null
}

function Found([string]$p) {
    # (a user name with accents in the path: written as ASCII it became '?' and install.bat could not start Python. Its short
    # 8.3 form is ASCII where the drive keeps those names; else UTF-8 without a BOM, which install.bat reads in code page 65001)
    if ($p -match '[^\x20-\x7e]') {
        try { $s = (New-Object -ComObject Scripting.FileSystemObject).GetFile($p).ShortPath; if ($s -and $s -notmatch '[^\x20-\x7e]') { $p = $s } } catch { }
    }
    [IO.File]::WriteAllText($Out, $p, (New-Object Text.UTF8Encoding $false))
    exit 0
}

function Get-CommandPython([string]$name, [string[]]$pre) {
    $cmd = Get-Command $name -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $cmd -or $cmd.Source -match '\\WindowsApps\\') { return $null }   # (the Store shortcut: running it opens the Store)
    return Get-PythonPath $cmd.Source $pre
}

if (Test-Path -LiteralPath $own) { $p = Get-PythonPath $own @(); if ($p) { Found $p } }
$p = Get-CommandPython 'py' @('-3'); if ($p) { Found $p }
$p = Get-CommandPython 'python' @(); if ($p) { Found $p }

Write-Host 'Python 3.8 or newer is needed for the shader tools, and none was found.'
if (-not $Yes) {
    $a = Read-Host "Download Python $version from python.org (13 MB, checked against its published SHA-256) into $dir ? [Y/n]"
    if ($a -and $a -notmatch '^\s*[Yy]') { Write-Host 'Not downloaded. Install Python 3 (python.org) and run install.bat again.'; exit 1 }
}
[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
$zip = Join-Path ([IO.Path]::GetTempPath()) "z12rays-python-$version.zip"
try {
    Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile $zip
    $h = (Get-FileHash -Algorithm SHA256 -LiteralPath $zip).Hash.ToLowerInvariant()
    if ($h -ne $sha256) { Write-Host "The download's SHA-256 is $h, not python.org's $sha256 : not used."; exit 1 }
    if (Test-Path -LiteralPath $dir) { Remove-Item -LiteralPath $dir -Recurse -Force }
    Expand-Archive -LiteralPath $zip -DestinationPath $dir
} catch {
    Write-Host "The download failed: $($_.Exception.Message)"
    exit 1
} finally {
    if (Test-Path -LiteralPath $zip) { Remove-Item -LiteralPath $zip -Force }
}
$p = Get-PythonPath $own @()
if ($p) { Found $p }
Write-Host "The downloaded Python does not run ($own)."
exit 1
