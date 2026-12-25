# Dot-source to get the Lair toolchain on PATH:  . .\scripts\env.ps1
# MSVC headers/libs + the project's own LLVM 22 (clang-cl) + the project's Python venv.
$ErrorActionPreference = 'Stop'
$LairRoot = Split-Path -Parent $PSScriptRoot
# VS 2022 first: it is the version ps3recomp documents.
$vc = @(
    'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat',
    'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat'
) | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $vc) { throw 'No Visual Studio C++ toolset found.' }
cmd /c "`"$vc`" >nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
}
$env:PATH = "$LairRoot\tools\venv\Scripts;$LairRoot\tools\llvm\bin;$env:PATH"
$env:PS3RECOMP_DIR = "$LairRoot\tools\ps3recomp"
Write-Host "MSVC: $vc"
Write-Host "clang-cl: $((Get-Command clang-cl).Source)"
Write-Host "python: $((Get-Command python).Source)"
