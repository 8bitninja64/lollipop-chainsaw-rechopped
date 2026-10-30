# Run the existing route without inserting delays or captures before its final quit.
# Dumps/logs remain under ignored build/. Uses the normal game save/profile directory.
param(
    [string]$OutputDir = "build/street-audit",
    [string]$Exe = "build/windows-clang/LollipopChainsaw.exe",
    [string]$Iso = "Lollipop Chainsaw (USA, Europe) (En,Fr,De,Es,It,Pt,Ru).iso",
    [switch]$Results,
    [string]$Trace = 'file',
    [string]$ControlRoute = 'tests/control/street_blocker.txt',
    [string]$Continuation = '',
    [switch]$KeepRunning,
    [switch]$Hidden
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Push-Location -LiteralPath $root
$names = @('LOLLIPOP_CONTROL', 'LOLLIPOP_DISC', 'LOLLIPOP_SCRIPT_FILTER', 'LOLLIPOP_SCRIPT_RESULTS', 'LOLLIPOP_TRACE')
$previous = @{}
foreach ($name in $names) { $previous[$name] = [Environment]::GetEnvironmentVariable($name, 'Process') }
try {
    if (Test-Path -LiteralPath $OutputDir) { throw "Choose a new OutputDir; preserving existing evidence: $OutputDir" }
    $exePath = (Resolve-Path -LiteralPath $Exe).Path
    $isoPath = (Resolve-Path -LiteralPath $Iso).Path
    New-Item -ItemType Directory -Path "$OutputDir/shots", "$OutputDir/street" -Force | Out-Null
    $capture = (Resolve-Path -LiteralPath $OutputDir).Path.Replace('\', '/')
    $route = (Get-Content -LiteralPath $ControlRoute -Raw) -replace '(?m)^quit\s*$', ''
    $route = $route.Replace('shots/', "$capture/shots/")
    if ($Continuation) {
        $route += "`n" + (Get-Content -LiteralPath $Continuation -Raw).Replace('shots/', "$capture/shots/")
    }
    $route += "`nthreads`nscriptlog 3000`nwait 1000`n"
    $route += "dump 82EC0000 5B0000 $capture/street/data.bin`n"
    $route += "dump 10000000 10000000 $capture/street/heap1.bin`n"
    $route += "dump 40000000 5000000 $capture/street/heap4.bin`n"
    if (!$KeepRunning) { $route += "quit`n" }
    [IO.File]::WriteAllText("$capture/control.txt", $route)
    $manifest = [ordered]@{
        commit = (git rev-parse HEAD)
        branch = (git branch --show-current)
        worktree_status = @(git status --short)
        executable_sha256 = (Get-FileHash -LiteralPath $exePath).Hash
        module_sha256 = (Get-FileHash -LiteralPath (Join-Path (Split-Path $exePath) 'lollipop_game.dll')).Hash
        results = $Results.IsPresent
        trace = $Trace
        primitive_trace = $env:LOLLIPOP_PRIMITIVE_TRACE
        probe_shader = $env:LOLLIPOP_PROBE_VS
        probe_vertices = $env:LOLLIPOP_PROBE_VERTICES
        control_route = $ControlRoute
        continuation = $Continuation
        keep_running = $KeepRunning.IsPresent
        hidden = $Hidden.IsPresent
        note = 'Sequential dumps are not an atomic snapshot. Inspect screenshots before comparing runs.'
    }
    $manifest | ConvertTo-Json | Set-Content -LiteralPath "$capture/manifest.json"
    $env:LOLLIPOP_CONTROL = "$capture/control.txt"
    $env:LOLLIPOP_DISC = $isoPath
    $env:LOLLIPOP_SCRIPT_FILTER = '.Activated,.Deactivated'
    $env:LOLLIPOP_SCRIPT_RESULTS = if ($Results) { '1' } else { $null }
    $env:LOLLIPOP_TRACE = $Trace
    $windowStyle = if ($Hidden) { 'Hidden' } else { 'Normal' }
    $process = Start-Process -FilePath $exePath -WorkingDirectory $root -WindowStyle $windowStyle `
        -RedirectStandardOutput "$capture/stdout.log" -RedirectStandardError "$capture/trace.log" -PassThru
    Write-Output "Capturing PID $($process.Id) to $capture"
    $process.WaitForExit()
    if ($process.ExitCode -ne 0) { throw "Game exited with $($process.ExitCode); inspect $capture/trace.log" }
    Write-Output "Capture complete. Run: python tools/ue3_snapshot.py `"$capture/street`" > `"$capture/state.json`""
} finally {
    foreach ($name in $names) { [Environment]::SetEnvironmentVariable($name, $previous[$name], 'Process') }
    Pop-Location
}
