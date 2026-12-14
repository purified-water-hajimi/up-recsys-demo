$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$bin = Join-Path $root 'bin'
New-Item -ItemType Directory -Path $bin -Force | Out-Null

$sqlRoot = $env:SQLITE_ROOT
if (-not $sqlRoot) {
    $cands = @()
    if ($env:CONDA_PREFIX) { $cands += (Join-Path $env:CONDA_PREFIX 'Library') }
    $conda = Get-Command conda -ErrorAction SilentlyContinue
    if ($conda) {
        $base = (& conda info --base 2>$null)
        if ($base) { $cands += (Join-Path $base.Trim() 'Library') }
    }
    $cands += (Join-Path $env:USERPROFILE 'anaconda3\Library')
    $cands += (Join-Path $env:USERPROFILE 'miniconda3\Library')
    foreach ($p in $cands) {
        if ($p -and (Test-Path (Join-Path $p 'include\sqlite3.h'))) {
            $sqlRoot = $p
            break
        }
    }
}
if (-not $sqlRoot -or -not (Test-Path (Join-Path $sqlRoot 'include\sqlite3.h'))) {
    throw 'SQLite not found. Set env var SQLITE_ROOT to directory containing include/lib/bin.'
}

$inc = Join-Path $sqlRoot 'include'
$lib = Join-Path $sqlRoot 'lib\sqlite3.lib'
$dll = Join-Path $sqlRoot 'bin\sqlite3.dll'

$vc = $env:VCVARS_BAT
if (-not $vc) {
    $vsw = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vsw) {
        $vsDir = (& $vsw -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath)
        if ($vsDir) {
            $cand = Join-Path $vsDir.Trim() 'VC\Auxiliary\Build\vcvars64.bat'
            if (Test-Path $cand) { $vc = $cand }
        }
    }
}
if (-not $vc -or -not (Test-Path $vc)) {
    throw 'MSVC vcvars64.bat not found. Install Build Tools or set env var VCVARS_BAT.'
}

Copy-Item $dll -Destination (Join-Path $bin 'sqlite3.dll') -Force

$objs = @('data_store', 'recall', 'ranker', 'recsys_service', 'ab_eval', 'http_server')
$srcs = ($objs | ForEach-Object { "`"$root\src\$_.cpp`"" }) -join ' '
$objList = ($objs | ForEach-Object { "`"$bin\$_.obj`"" }) -join ' '
$flags = "/nologo /O2 /EHsc /std:c++17 /utf-8 /W3 /MP /DNOMINMAX /I`"$inc`" /I`"$root\src`""

$cmd = "`"$vc`" >nul && " +
    "cl $flags /c $srcs /Fo:`"$bin\\`" && " +
    "cl $flags $objList `"$root\src\main.cpp`" /Fe:`"$bin\up_recsys.exe`" /Fo:`"$bin\\`" /link `"$lib`" ws2_32.lib && " +
    "cl $flags $objList `"$root\tests\test_recsys.cpp`" /Fe:`"$bin\test_recsys.exe`" /Fo:`"$bin\\`" /link `"$lib`" ws2_32.lib"

Write-Host '[BUILD] Compiling common objects, up_recsys.exe, and test_recsys.exe...'
cmd /c $cmd
if ($LASTEXITCODE -ne 0) { throw 'Build failed' }
Write-Host '[BUILD] Success!'
