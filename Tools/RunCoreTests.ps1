#Requires -Version 7.0

[CmdletBinding()]
param(
    [string[]] $ExtraScanDirs = @(),
    [switch] $OfflineDotnet
)

$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
$core = Split-Path -Parent $PSScriptRoot
$build = Join-Path $core 'build'
$results = [System.Collections.Generic.List[object]]::new()
$exitCode = 0

function Find-Program([string] $Name, [string] $Fallback) {
    $command = Get-Command $Name -CommandType Application -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($command) { return $command.Source }
    if ($Fallback -and (Test-Path -LiteralPath $Fallback -PathType Leaf)) { return $Fallback }
    throw "Required tool '$Name' was not found."
}

function Find-Python {
    $candidates = @(Get-Command python, python.exe, python3 -CommandType Application -All -ErrorAction SilentlyContinue |
        Select-Object -ExpandProperty Source -Unique)
    if ($IsWindows) {
        $candidates += @(
            "$env:LOCALAPPDATA/Programs/Python/Python313/python.exe"
            "$env:ProgramFiles/Python313/python.exe"
        )
    }
    foreach ($candidate in $candidates) {
        if ((Test-Path -LiteralPath $candidate -PathType Leaf) -and $candidate -notmatch '[/\\]WindowsApps[/\\]') {
            & $candidate -c 'import sys; sys.exit(sys.version_info.major != 3)' 2>$null
            if ($LASTEXITCODE -eq 0) { return $candidate }
        }
    }
    throw 'A working Python 3 installation was not found.'
}

function Invoke-CommandChecked([string] $Program, [string[]] $Arguments) {
    $display = @($Program) + $Arguments | ForEach-Object {
        if ($_ -match '\s') { '"{0}"' -f $_ } else { $_ }
    }
    Write-Host ($display -join ' ')
    $output = @(& $Program @Arguments 2>&1 | ForEach-Object {
        $line = $_.ToString()
        if ($line -notmatch '^\s*(Note: including file:|注意:\s*包含文件:)') {
            Write-Host $line
            $line
        }
    })
    $script:exitCode = $LASTEXITCODE
    if ($script:exitCode -ne 0) { throw "Command exited with code $script:exitCode." }
    return $output
}

function Invoke-Gate([string] $Name, [string] $Unit, [scriptblock] $Run) {
    $script:exitCode = 1
    Write-Host ([Environment]::NewLine + "[$Name]")
    try {
        $count = & $Run
        if ($count -le 0) { throw "No executed $Unit were reported." }
        $results.Add([pscustomobject]@{ Gate = $Name; ExitCode = 0; Count = $count; Unit = $Unit })
    } catch {
        if ($script:exitCode -eq 0) { $script:exitCode = 1 }
        $results.Add([pscustomobject]@{ Gate = $Name; ExitCode = $script:exitCode; Count = $null; Unit = $Unit })
        throw
    }
}

function Get-ReportedCount([string[]] $Output, [string] $Pattern) {
    $match = [regex]::Match(($Output -join [Environment]::NewLine), $Pattern)
    if ($match.Success) { return [int] $match.Groups[1].Value }
    return 0
}

function Get-CMakeTools([string] $BuildDirectory, [string] $Configuration) {
    $fallback = @{}
    $vsPath = $null
    if ($IsWindows) {
        $vswhere = "$([Environment]::GetEnvironmentVariable('ProgramFiles(x86)'))/Microsoft Visual Studio/Installer/vswhere.exe"
        if (Test-Path -LiteralPath $vswhere) {
            $vsArgs = @('-latest', '-prerelease', '-products', '*', '-requires',
                'Microsoft.VisualStudio.Component.VC.Tools.x86.x64', '-property', 'installationPath')
            $vsPath = & $vswhere @vsArgs | Select-Object -First 1
            if ($vsPath) {
                $vsCMake = Join-Path $vsPath 'Common7/IDE/CommonExtensions/Microsoft/CMake'
                $fallback = @{
                    cmake = Join-Path $vsCMake 'CMake/bin/cmake.exe'
                    ctest = Join-Path $vsCMake 'CMake/bin/ctest.exe'
                    ninja = Join-Path $vsCMake 'Ninja/ninja.exe'
                }
            }
        }
    }
    $cmake = Find-Program cmake $fallback.cmake
    $ctest = Find-Program ctest $fallback.ctest
    $cache = Join-Path $BuildDirectory 'CMakeCache.txt'
    $hasCache = Test-Path -LiteralPath $cache -PathType Leaf
    $generator = if ($hasCache) {
        $entry = Select-String -LiteralPath $cache -Pattern '^CMAKE_GENERATOR:INTERNAL=(.+)$'
        if ($entry) { $entry.Matches[0].Groups[1].Value }
    } else {
        $env:CMAKE_GENERATOR
    }
    $configure = @()
    if ($generator -match '^(Ninja|NMake|JOM)' -or !$generator) {
        $ninja = try { Find-Program ninja $fallback.ninja } catch { $null }
        if (($generator -or $ninja) -and $IsWindows -and $env:VSCMD_ARG_TGT_ARCH -ne 'x64' -and $vsPath) {
            Import-Module (Join-Path $vsPath 'Common7/Tools/Microsoft.VisualStudio.DevShell.dll')
            Enter-VsDevShell -VsInstallPath $vsPath -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' |
                Out-Host
        }
        if (!$generator -and $ninja -and (!$IsWindows -or (Get-Command cl.exe -ErrorAction SilentlyContinue))) {
            $generator = 'Ninja'
            $configure += '-G', $generator, "-DCMAKE_MAKE_PROGRAM=$ninja"
        }
    }
    if (($hasCache -and !(Select-String -Quiet -LiteralPath $cache -Pattern '^CMAKE_CONFIGURATION_TYPES:[^=]+=.')) -or
        $generator -eq 'Ninja') {
        $configure += "-DCMAKE_BUILD_TYPE=$Configuration"
    }
    if (!$hasCache -and $IsWindows -and (!$generator -or $generator -like 'Visual Studio*') -and
        !$env:CMAKE_GENERATOR_PLATFORM) {
        $configure += '-A', 'x64'
    }
    return @{ CMake = $cmake; CTest = $ctest; Configure = $configure }
}

function Invoke-CoreBuild(
    [hashtable] $Tools, [string] $BuildDirectory, [string] $Configuration,
    [string[]] $BuildOptions, [string[]] $ConfigureOptions = @()
) {
    $configure = @('-S', '.', '-B', $BuildDirectory, '-DBUILD_TESTING=ON') +
        $Tools.Configure + $ConfigureOptions
    $configured = Invoke-CommandChecked $Tools.CMake $configure
    $cache = Join-Path $BuildDirectory 'CMakeCache.txt'
    $multi = Select-String -LiteralPath $cache -Pattern '^CMAKE_CONFIGURATION_TYPES:[^=]+=(.+)$'
    if ($multi) {
        if ($Configuration -notin ($multi.Matches[0].Groups[1].Value -split ';')) {
            throw "The configured generator does not provide a $Configuration configuration."
        }
    } else {
        $buildType = "^CMAKE_BUILD_TYPE:[^=]+=$Configuration$"
        if (!(Select-String -Quiet -LiteralPath $cache -Pattern $buildType)) {
            $configured += Invoke-CommandChecked $Tools.CMake ($configure + "-DCMAKE_BUILD_TYPE=$Configuration")
            if (!(Select-String -Quiet -LiteralPath $cache -Pattern $buildType)) {
                throw "CMake did not configure the $Configuration build type."
            }
        }
    }
    $built = Invoke-CommandChecked $Tools.CMake (
        @('--build', $BuildDirectory, '--config', $Configuration, '--parallel') + $BuildOptions)
    if (($configured + $built) -match '(?i)(\bwarning(?:\s+[A-Z]+\d+)?\s*:|^CMake Warning)') {
        throw "CMake $Configuration configure or build reported warnings."
    }
}

function Invoke-CTestPassed(
    [string] $CTest, [string] $BuildDirectory, [string] $Configuration,
    [string[]] $RequiredTests, [string[]] $TestOptions = @()
) {
    $report = Join-Path $BuildDirectory "ctest-$Configuration-$([guid]::NewGuid()).xml"
    $null = Invoke-CommandChecked $CTest (@('--test-dir', $BuildDirectory, '-C', $Configuration,
        '--output-on-failure', '--verbose', '--no-tests=error', '--output-junit', $report) + $TestOptions)
    $xml = [xml] (Get-Content -Raw -LiteralPath $report)
    $passed = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    foreach ($test in $xml.SelectNodes('/testsuite/testcase')) {
        $name = $test.GetAttribute('name')
        $status = $test.GetAttribute('status')
        if ($status -cne 'run' -or $test.SelectSingleNode('failure | error | skipped')) {
            throw "$Configuration CTest did not pass '$name' (JUnit status '$status')."
        }
        if (!$passed.Add($name)) { throw "$Configuration CTest reported '$name' more than once." }
    }
    foreach ($name in $RequiredTests) {
        if (!$passed.Contains($name)) { throw "$Configuration CTest did not report required test '$name'." }
    }
    Write-Host "Verified $($RequiredTests.Count) required CTest results in $Configuration."
    return $passed.Count
}

$pushed = $false
try {
    # Resolve caller-relative paths before moving to the directory containing .luaurc.
    $extra = @($ExtraScanDirs | ForEach-Object { (Resolve-Path -LiteralPath $_).Path })
    Push-Location -LiteralPath $core
    $pushed = $true
    $python = Find-Python
    Invoke-Gate 'Protocol consistency' 'schemas' {
        $scan = @('Tools/LuauFlowBufferGen.py', '--scan', 'Protocols')
        foreach ($directory in $extra) { $scan += '--scan', $directory }
        $output = Invoke-CommandChecked $python ($scan + @('--check', '--verbose'))
        $schemas = @(@($output) -match '^[^\s]+: SchemaHash=0x[0-9A-F]{16}$')
        foreach ($name in 'Core', 'CorePresentation', 'CoreRealtime', 'CoreDeterminism') {
            if (!($schemas -match ('^{0}: ' -f $name))) { throw "Protocol check did not report $name." }
        }
        return $schemas.Count
    }
    Invoke-Gate 'Generator tests' 'tests' {
        $output = Invoke-CommandChecked $python @('-m', 'pytest', 'Tools/tests')
        return Get-ReportedCount $output '(?m)\b(\d+) passed\b'
    }
    Invoke-Gate 'C# protocol tests' 'tests' {
        $dotnet = Find-Program dotnet
        $report = "core-$([guid]::NewGuid()).trx"
        $arguments = @('test', 'csharp/LuauFlow.Protocol.Tests', '-c', 'Release',
            '--logger', "trx;LogFileName=$report", '--results-directory', $build)
        if ($OfflineDotnet) { $arguments += '--no-restore' }
        $null = Invoke-CommandChecked $dotnet $arguments
        $xml = [xml] (Get-Content -Raw -LiteralPath (Join-Path $build $report))
        return [int] $xml.TestRun.ResultSummary.Counters.executed
    }
    Invoke-Gate 'C++ Core' 'tests' {
        $tools = Get-CMakeTools $build 'Release'
        Invoke-CoreBuild $tools $build 'Release' @('--clean-first')
        # Required core, protocol, and determinism tests.
        $smokeTest = 'Core.CAbiSmoke'
        $releaseTests = @(
            'Protocol.FullCoreSchema'
            'Protocol.CrossLangBinaryFixture'
            'Protocol.ExtendedTypesAndStrictReject'
            'Core.SchedulerWithoutPresentationAndZeroGC'
            'Core.CompletionAuthorityMatrix'
            'Core.CancellationAndHandoff'
            'Core.CAbiCallbackGuards'
            'CApi.SharedHost'
            'Core.LookAtInvalidation'
            'Core.ConfigValidationAndPresets'
            'Core.MultiFrameWithGC'
            'Core.GrowTwiceAndExactOverflow'
            'Core.FrameErrorFaultsRuntime'
            'Core.SyncFailureReceiptInDispatch'
            $smokeTest
            'Core.OomProtectedBoundary'
            'Core.NumericFormulaEvalAndSandbox'
            'Core.NativeFramePreflight'
            'Core.BufferRoundtrip10K'
            'Core.BufferBatchView10K'
            'Core.BufferBatchForward10K'
            'Core.MixedBatchDispatch'
            'Core.BatchLifetime'
            'Core.BatchOverflow'
            'Core.BatchFixedLayouts'
            'Core.PerformanceTrace'
            'Core.SchemaHashPolicies'
            'Core.HotReloadAtomicTransaction'
            'Core.DebuggerPausedThreadStack'
            'Core.HandleGenerationAndPayload'
            'Core.GhostTokenAndConcurrentWait'
            'Core.EventPayloadSnapshot'
            'Core.RuntimeQueueConfig'
            'Core.EntityErrorIsolation'
            'Core.WatchdogAndErrorIsolation'
            'Core.WatchdogClockSampling'
            'Core.WatchdogPhaseBudgets'
            'Core.WatchdogReloadRollback'
            'Core.ModuleLoadTiming'
            'Core.TimerOrdering'
            'Core.AdaptiveGC'
            'Core.Soak10MinGC'
            'Det.WhitelistAndAstGuard'
            'Det.FixedPointVectors'
            'Det.WorkerShuffleAndLifecycleOrder'
            'Det.10KFramesHashMatch'
            'Core.Toolchain'
            'Core.CoreData'
            'Core.RuntimeCAPI'
        )
        $releaseCount = Invoke-CTestPassed $tools.CTest $build 'Release' $releaseTests

        $debugBuild = Join-Path $build 'debug-smoke'
        $debugTools = Get-CMakeTools $debugBuild 'Debug'
        $debugConfigure = @()
        # Keep the validated source checkout when Release obtained Luau through FetchContent.
        $source = Select-String -LiteralPath (Join-Path $build 'CMakeCache.txt') -Pattern '^Luau_SOURCE_DIR:STATIC=(.+)$'
        if ($source) { $debugConfigure += "-DLUAUFLOW_LUAU_SOURCE_DIR=$($source.Matches[0].Groups[1].Value)" }
        Invoke-CoreBuild $debugTools $debugBuild 'Debug' @('--clean-first', '--target', 'LuauFlowCoreAcceptanceTest') $debugConfigure
        $null = Invoke-CTestPassed $debugTools.CTest $debugBuild 'Debug' @($smokeTest) @('-R', "^$([regex]::Escape($smokeTest))$")
        return $releaseCount
    }
    Invoke-Gate 'Luau static analysis' 'files' {
        $lsp = Find-Program luau-lsp
        $files = @(Get-ChildItem -LiteralPath 'Scripts' -Recurse -Filter '*.luau' -File |
            Sort-Object FullName | ForEach-Object { $_.FullName })
        if ($files.Count -gt 0) {
            $null = Invoke-CommandChecked $lsp (@('analyze', '--platform=standard') + $files)
        }
        return $files.Count
    }
} catch {
    [Console]::Error.WriteLine($_)
    if ($exitCode -eq 0) { $exitCode = 1 }
} finally {
    if ($pushed) { Pop-Location }
    if ($results.Count) { $results | Format-Table -AutoSize | Out-Host }
}
exit $exitCode
