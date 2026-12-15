param(
    [Parameter(Mandatory=$true)][string]$Profile,
    [Parameter(Mandatory=$true)][string]$OutputDir,
    [float]$Scale = 3,
    [ValidateSet(2,4,8)][int]$Msaa = 2,
    [int]$FrameLimit = 0,
    [switch]$Ao,
    [switch]$NoTelemetry,
    [string]$Continuation = '',
    [string]$Trace = 'frametime,compile,window',
    [int]$Seconds = 30,
    [string]$Executable = 'build/windows-clang/LollipopChainsaw.exe',
    [switch]$NoCacheMerge,
    # With LOLLIPOP_TRACE hostprof: sample the CP and title frame threads over the window (LOLLIPOP_PROF=0,<seconds>).
    [switch]$Sample,
    [ValidateRange(20,600)][int]$LoadWaitSeconds = 20
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
Set-Location $root
if (Get-Process LollipopChainsaw -ErrorAction SilentlyContinue) { throw 'Close the existing game before benchmarking.' }
$profilePath = (Resolve-Path -LiteralPath $Profile).Path
New-Item -ItemType Directory -Force -Path $OutputDir | Out-Null
$outputPath = (Resolve-Path -LiteralPath $OutputDir).Path
if ($outputPath.StartsWith($profilePath.TrimEnd('\')+'\',[StringComparison]::OrdinalIgnoreCase)) {
    throw 'Benchmark output must not be inside the source profile.'
}
$sourceCache = Join-Path $profilePath 'shadercache'
$runProfile = Join-Path $outputPath 'profile'
if (Test-Path -LiteralPath $runProfile) { throw 'Use a new output directory for each benchmark.' }
# Every run starts from the same save. Only generated shader caches are merged
# back afterwards; kills/autosaves in a continuation cannot move the next run.
Copy-Item -LiteralPath $profilePath -Destination $runProfile -Recurse
$profilePath = $runProfile
$executablePath = (Resolve-Path -LiteralPath $Executable).Path
$settingsPath = Join-Path (Split-Path -Parent $executablePath) 'LollipopChainsaw.ini'
$settingsBytes = [IO.File]::ReadAllBytes($settingsPath)
[IO.File]::WriteAllBytes((Join-Path $outputPath 'settings-before.ini'), $settingsBytes)
$disc = Get-ChildItem -LiteralPath $root -Filter '*.iso' | Select-Object -First 1
if (!$disc) { throw 'No local disc image found.' }
$control = Join-Path $outputPath 'control.txt'
$continuationText = if ($Continuation) { Get-Content -LiteralPath $Continuation -Raw } else { '' }
# This route requires an existing checkpoint, with YES selected by default.
# Inspect loaded.bmp before accepting measurements; a menu/loading run is invalid.
@"
wait 18000
press start 250
wait 32000
press a 250
wait 14000
shot $outputPath/checkpoint-prompt.bmp
press a 250
wait $($LoadWaitSeconds * 1000)
shot $outputPath/loaded.bmp
wait 5000
clock
$(if ($Sample) {'profile'})
wait $($Seconds * 1000)
trainer status
shot $outputPath/final.bmp
wait 1000
$continuationText
quit
"@ | Set-Content -LiteralPath $control
$overrides = @{
    LOLLIPOP_DISC=$disc.FullName; LOLLIPOP_USER_DIR=$profilePath; LOLLIPOP_CONTROL=$control;
    LOLLIPOP_CONTROL_USER='0'; LOLLIPOP_RESOLUTION_SCALE=$Scale.ToString([cultureinfo]::InvariantCulture);
    LOLLIPOP_FRAME_RATE="$FrameLimit"; LOLLIPOP_VSYNC='false'; LOLLIPOP_MSAA="$Msaa";
    LOLLIPOP_AO=([bool]$Ao).ToString().ToLowerInvariant(); LOLLIPOP_TRACE=$Trace;
    LOLLIPOP_PROF=$(if ($Sample) {"0,$Seconds"} else {[Environment]::GetEnvironmentVariable('LOLLIPOP_PROF')})
}
$previous = @{}
$process = $null
try {
    foreach ($key in $overrides.Keys) { $previous[$key]=[Environment]::GetEnvironmentVariable($key); [Environment]::SetEnvironmentVariable($key,$overrides[$key]) }
    $overrides | ConvertTo-Json | Set-Content (Join-Path $outputPath 'settings.json')
    $process = Start-Process $executablePath -WorkingDirectory (Split-Path -Parent $executablePath) -WindowStyle Normal -PassThru -RedirectStandardOutput (Join-Path $outputPath 'stdout.log') -RedirectStandardError (Join-Path $outputPath 'trace.log')
    $deadline = (Get-Date).AddSeconds(180+$LoadWaitSeconds+$Seconds+$(if ($Continuation) {300} else {0}))
    while (!$process.HasExited -and (Get-Date) -lt $deadline) {
        if (!$NoTelemetry) {
            & nvidia-smi --query-gpu=timestamp,utilization.gpu,memory.used,clocks.gr,power.draw,temperature.gpu --format=csv,noheader | Add-Content (Join-Path $outputPath 'gpu.csv')
        }
        Start-Sleep -Seconds 2
        $process.Refresh()
    }
    if (!$process.HasExited) { throw 'Benchmark timed out; inspect the screenshots and trace.' }
    & python tools/frame_times.py (Join-Path $outputPath 'trace.log') --after '[control] clock' --before '[control] trainer status' | Tee-Object -FilePath (Join-Path $outputPath 'summary.json')
    if ($LASTEXITCODE) { throw 'No valid frame window.' }
} finally {
    if ($process -and !$process.HasExited) {
        Add-Content -LiteralPath $control 'quit'
        if (!$process.WaitForExit(5000)) { Stop-Process -Id $process.Id }
    }
    foreach ($key in $previous.Keys) { [Environment]::SetEnvironmentVariable($key,$previous[$key]) }
    # Window/UI events may save the effective environment overrides to the INI.
    [IO.File]::WriteAllBytes($settingsPath, $settingsBytes)
    $runCache = Join-Path $runProfile 'shadercache'
    if (!$NoCacheMerge -and (Test-Path -LiteralPath $runCache)) {
        New-Item -ItemType Directory -Force -Path $sourceCache | Out-Null
        Get-ChildItem -LiteralPath $runCache -File | Where-Object { $_.Extension -in '.dxbc','.translation' } | ForEach-Object {
            $destination = Join-Path $sourceCache $_.Name
            if (!(Test-Path -LiteralPath $destination)) { Copy-Item -LiteralPath $_.FullName -Destination $destination }
        }
    }
}
