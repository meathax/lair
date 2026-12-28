# Incremental developer build:  .\scripts\build.ps1 [-Harness] [-Reconfigure] [-Dir NAME] [-Pgo GEN|FILE]   (the profile of scripts/pgo.sh is used when there is one)
# The form for players:         .\scripts\build.ps1 -Release   makes build\release: no console, no developer tools, no other runtime needed
param([switch]$Harness, [switch]$Reconfigure, [switch]$Release, [string]$Dir = $(if ($Release) {'release'} else {'port'}), [string]$Pgo = "$PSScriptRoot\..\work\pgo\lair.profdata")
. $PSScriptRoot\env.ps1 *> $null
# background shells start BelowNormal, which Windows keeps on the E-cores; children inherit this
(Get-Process -Id $PID).PriorityClass = 'Normal'
$b = "$LairRoot\build\$Dir"; New-Item -ItemType Directory -Force $b | Out-Null
if ($Pgo -ne 'GEN') { $Pgo = if (Test-Path $Pgo) { (Resolve-Path $Pgo).Path -replace '\\', '/' } else { '' } }
$dev = if ($Release) {'OFF'} else {'ON'}
# (a folder that was set up for the other form is set up again)
if ($Reconfigure -or -not (Test-Path "$b\build.ninja") -or -not (Select-String -Quiet -Path "$b\CMakeCache.txt" -Pattern "^LAIR_DEV:BOOL=$dev\s*$")) {
    cmake -S "$LairRoot\port" -B $b -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl `
        "-DLAIR_PGO=$Pgo" "-DLAIR_DEV=$dev" "-DLAIR_BOOT_HARNESS=$(if ($Harness) {'ON'} else {'OFF'})" "-DPython3_EXECUTABLE=$LairRoot\tools\venv\Scripts\python.exe" *> "$LairRoot\build\$Dir-configure.log"
    if ($LASTEXITCODE) { Get-Content "$LairRoot\build\$Dir-configure.log" -Tail 25; exit 1 }
}
$t = Get-Date
# rename the lifted bodies of the functions port/src replaces
python "$LairRoot\port\tools\hooks.py" "$LairRoot\work\lift\ppu"; if ($LASTEXITCODE) { exit 1 }
cmake --build $b *> "$LairRoot\build\$Dir-build.log"
$rc = $LASTEXITCODE
"exit $rc in $([int]((Get-Date) - $t).TotalSeconds) s"
if ($rc) { Select-String -Path "$LairRoot\build\$Dir-build.log" -Pattern 'error|undefined' | Select-Object -First 30 | ForEach-Object { $_.Line.Substring(0, [Math]::Min(300, $_.Line.Length)) } }
exit $rc
