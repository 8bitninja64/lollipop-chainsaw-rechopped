# Builds tests/dxbc_emit_diff.cpp (the DXBC emitter's differential test against FXC) and runs
# it. Arguments after the named parameters go to the test:
#   tools/run_dxbc_diff.ps1 <dir with .translation files> [--limit N] [--filter HASH] [--verbose]
#                           [--dump DIR] [--hw] [--tol X] [--vertex|--all] [--self-test]
#   tools/run_dxbc_diff.ps1 -Emitter <other emitter.cpp> <dir> ...
#   tools/run_dxbc_diff.ps1 -BuildOnly
# -OutDir: where the exe and objects go (default build/dxbc_diff). -DebugBuild: /Od /Zi.
# Relative paths are taken from the current directory (defaults from the repository root).
# Exit code: the test's (0 only when no shader is invalid, rejected or mismatching).
# Parsed by hand: a param() block would bind the directory positionally, and an advanced
# script would take the test's --verbose as PowerShell's -Verbose.
$Emitter = ""; $OutDir = ""; $BuildOnly = $false; $DebugBuild = $false
$testArgs = @()
for ($i = 0; $i -lt $args.Count; ++$i) {
  switch -CaseSensitive ($args[$i]) {
    "-Emitter" { $Emitter = $args[++$i] }
    "-OutDir" { $OutDir = $args[++$i] }
    "-BuildOnly" { $BuildOnly = $true }
    "-DebugBuild" { $DebugBuild = $true }
    default { $testArgs += [string]$args[$i] }
  }
}
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
function Resolve-FromHere([string]$path, [string]$default) {
  if (-not $path) { return Join-Path $root $default }
  if ([IO.Path]::IsPathRooted($path)) { return $path }
  return [IO.Path]::GetFullPath((Join-Path (Get-Location).Path $path))
}
$emitterPath = Resolve-FromHere $Emitter "runtime/gpu/xenos/dxbc_emitter.cpp"
$outPath = Resolve-FromHere $OutDir "build/dxbc_diff"
if (-not (Test-Path $emitterPath)) { throw "Emitter source not found: $emitterPath (pass -Emitter)" }
New-Item -ItemType Directory -Force $outPath | Out-Null

Push-Location $root
try {
  . (Join-Path $root "tools/vsenv.ps1") | Out-Null
  $exe = Join-Path $outPath "dxbc_emit_diff.exe"
  $optimize = @(if ($DebugBuild) { "/Od", "/Zi" } else { "/O2" })
  & clang-cl /nologo /std:c++20 /EHsc @optimize tests/dxbc_emit_diff.cpp runtime/gpu/xenos/translator.cpp `
      runtime/gpu/xenos/ucode.cpp $emitterPath /Iruntime /Fe: $exe "/Fo$outPath/" `
      /link d3d11.lib d3dcompiler.lib dxgi.lib dxguid.lib
  if ($LASTEXITCODE -ne 0) { throw "build failed ($LASTEXITCODE)" }
} finally {
  Pop-Location
}
if ($BuildOnly) { Write-Host "Built $exe"; exit 0 }
& $exe @testArgs
exit $LASTEXITCODE
