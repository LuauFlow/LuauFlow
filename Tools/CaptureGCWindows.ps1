# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
# Invoke from Core. Only the bounded kernel logger lifetime needs elevation.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$OutDir,
    [string]$GuestExe,
    [string]$WinExe = 'build/LuauFlowPerf.exe',
    [string]$Distro = 'Debian',
    [switch]$TraceOnly
)
$ErrorActionPreference = 'Stop'
$folder = [IO.Path]::GetFullPath($OutDir, (Get-Location).Path)
$etl = Join-Path $folder 'kernel.etl'
$xperf = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\Windows Performance Toolkit\xperf.exe'
if (!(Test-Path -LiteralPath $xperf)) { throw 'Install Windows Performance Toolkit first' }
if ($TraceOnly) {
    if (!(Test-Path -LiteralPath $folder -PathType Container) -or (Get-ChildItem -LiteralPath $folder -Force)) {
        throw 'Expected a fresh output directory'
    }
    try {
        $current = & $xperf -loggers 'NT Kernel Logger'
        if ($current -match 'Logger Name') { throw 'Kernel logger in use' }
        & $xperf -on PROC_THREAD+CSWITCH+DISPATCHER+DPC+INTERRUPT+HARD_FAULTS+ALL_FAULTS -buffersize 1024 -minbuffers 64 -maxbuffers 128 -f $etl *> "$folder/start.log"
        if ($LASTEXITCODE) { throw 'xperf failed to start' }
        try {
            & $xperf -loggers 'NT Kernel Logger' > "$folder/metadata.log"
            'ready' | Set-Content "$folder/ready.txt"
            $until = [Diagnostics.Stopwatch]::StartNew()
            while ($until.Elapsed.TotalSeconds -lt 75 -and !(Test-Path -LiteralPath "$folder/stop.request")) {
                Start-Sleep -Milliseconds 100
            }
        } finally {
            $session = & $xperf -loggers 'NT Kernel Logger'
            if (!($session | Where-Object { $_.TrimEnd().EndsWith(": $etl", [StringComparison]::OrdinalIgnoreCase) })) {
                throw 'Logger ownership changed, refusing to stop a different trace'
            }
            & $xperf -stop *> "$folder/stop.log"
            if ($LASTEXITCODE) { throw 'xperf failed to stop' }
        }
    } catch {
        $_ | Out-File "$folder/failed.txt"
        exit 1
    }
    exit 0
}
if (!(Test-Path -LiteralPath $WinExe -PathType Leaf)) { throw 'Missing Windows benchmark' }
if (Test-Path -LiteralPath $folder) { throw 'Refusing to overwrite previous results' }
New-Item -ItemType Directory -Path $folder | Out-Null
$argsList = "-NoProfile -NonInteractive -File ""$PSCommandPath"" -TraceOnly -OutDir ""$folder"""
$logger = Start-Process -FilePath (Join-Path $PSHOME 'pwsh.exe') -WindowStyle Hidden -Verb RunAs -ArgumentList $argsList -PassThru
try {
    $watch = [Diagnostics.Stopwatch]::StartNew()
    while (!(Test-Path -LiteralPath "$folder/ready.txt")) {
        if ($logger.HasExited -or $watch.Elapsed.TotalSeconds -gt 15) { throw 'Kernel tracing unavailable' }
        Start-Sleep -Milliseconds 100
    }
    $times = [ordered]@{ frequency = [Diagnostics.Stopwatch]::Frequency
        hash = (Get-FileHash -LiteralPath $WinExe).Hash
        start = [Diagnostics.Stopwatch]::GetTimestamp() }
    & $WinExe pressure 0 0 600 36000 0 0 1024 2 1 0 > "$folder/sample.csv" 2> "$folder/sample.log"
    if ($LASTEXITCODE) { throw 'Windows probe failed' }
    $times.winEnd = [Diagnostics.Stopwatch]::GetTimestamp()
    if ($GuestExe) {
        python -B Tools/CaptureGCTrace.py --exe $GuestExe --distro $Distro --mode multi --out "$folder/guest"
        if ($LASTEXITCODE) { throw 'Guest probe failed' }
    }
    if ($logger.HasExited) { throw 'Short capture' }
    $times.end = [Diagnostics.Stopwatch]::GetTimestamp()
    $times | ConvertTo-Json | Set-Content "$folder/bracket.json"
} finally {
    'stop' | Set-Content "$folder/stop.request"
    $logger.WaitForExit()
}
if ($logger.ExitCode) { throw 'Kernel logger error' }
& $xperf -i $etl -o "$folder/stats.log" -a tracestats
if ($LASTEXITCODE) { throw 'Missing loss statistics' }
& $xperf -i $etl -o "$folder/events.csv" -a dumper
if ($LASTEXITCODE) { throw 'Missing event dump' }
