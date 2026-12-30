# Makes the release: the runtime (LollipopChainsaw.exe and its DLLs) plus the kit the first start
# compiles the game module with (the generator, scripts, configuration, headers). It never
# contains game code or data: the player's own disc provides those.
#   powershell -ExecutionPolicy Bypass -File tools/package.ps1 [-BuildDir build/windows-clang] [-Out dist/LollipopChainsaw] [-RecompHub <folder>] [-Zip]
# -RecompHub: an unpacked Recomp Hub release (tools/fetch_recomp_hub.py windows prints its folder), shipped
# unmodified as the game's launcher, launcher.exe (docs/LAUNCHER.md). A release needs it.
param(
  [string]$BuildDir = "build/windows-clang",
  [string]$Out = "dist/LollipopChainsaw",
  [string]$BuildReceipt = "",
  [string]$RecompHub = "",
  [switch]$Zip
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Set-Location -LiteralPath $root
# Never recursively delete an arbitrary caller-supplied directory or traverse a junction.
$dist = [IO.Path]::GetFullPath((Join-Path $root "dist"))
$Out = [IO.Path]::GetFullPath((Join-Path $root $Out))
if (-not $Out.StartsWith($dist + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) {
  throw "Package output must be a child of $dist"
}
$check = $Out
while ($check -and $check -ne $root) {
  if ((Test-Path -LiteralPath $check) -and ((Get-Item -LiteralPath $check).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
    throw "Package output must not traverse a reparse point: $check"
  }
  $check = Split-Path -Parent $check
}
if (-not (Test-Path "$BuildDir/LollipopChainsaw.exe")) { throw "Build the runtime first: tools/build.ps1 (-SkipRecomp is enough)." }
$tools = (Resolve-Path "..\_Tools\XenonRecomp").Path
$generator = Join-Path $tools "build-lollipop\XenonRecomp\XenonRecomp.exe"
if (-not (Test-Path $generator)) { throw "The generator is missing: run tools/build.ps1 first." }

if (Test-Path -LiteralPath $Out) { Remove-Item -LiteralPath $Out -Recurse -Force }
New-Item -ItemType Directory -Force $Out | Out-Null
function Copy-To([string]$destination, [string[]]$sources) {
  New-Item -ItemType Directory -Force (Join-Path $Out $destination) | Out-Null
  foreach ($source in $sources) { Copy-Item -Force $source (Join-Path $Out $destination) }
}

# The runtime and the libraries it loads (the game module is built on the player's PC).
Copy-To "." @("$BuildDir/LollipopChainsaw.exe", "assets/gamecontrollerdb.txt", "README.md", "COPYING",
  "INSTALL.md", "KNOWN_ISSUES.md")
# Explicit runtime dependencies: never sweep arbitrary local DLLs into a release.
Copy-To "." @("SDL3.dll", "avcodec-tenchu-62.dll", "avformat-tenchu-62.dll",
  "avutil-tenchu-60.dll", "libwinpthread-1.dll" | ForEach-Object { Join-Path $BuildDir $_ })
# The Visual C++ runtime, app-local, for PCs without the redistributable.
. "$PSScriptRoot\vsenv.ps1"
$redist = Get-ChildItem "$env:VCToolsRedistDir\x64\Microsoft.VC*.CRT" -Directory | Select-Object -First 1
Copy-To "." @("msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll" | ForEach-Object { Join-Path $redist.FullName $_ })

# The launcher and its description of this game; the game also starts without them.
Copy-To "." @("recomp-hub.toml")
if ($RecompHub) {
  foreach ($name in "recomp-hub.exe", "LICENSE", "THIRD_PARTY_NOTICES.txt") {
    if (-not (Test-Path -LiteralPath "$RecompHub/$name" -PathType Leaf)) { throw "Recomp Hub folder: $name is missing." }
  }
  Copy-Item -Force -LiteralPath "$RecompHub/recomp-hub.exe" "$Out/launcher.exe"
  Copy-Item -Force -LiteralPath "$RecompHub/LICENSE" "$Out/LICENSE-launcher.txt"
  # The launcher's About page looks for this name next to it.
  Copy-Item -Force -LiteralPath "$RecompHub/THIRD_PARTY_NOTICES.txt" "$Out/THIRD_PARTY_NOTICES.txt"
} else { Write-Warning "No -RecompHub: this package has no launcher (not for a release)." }

# The kit: generator, scripts and export tables.
Copy-To "tools" @($generator, "tools/recompile.py", "tools/xex_image.py", "tools/compile_module.py",
  "tools/make_module.ps1", "tools/prerequisites.ps1", "tools/python.ps1", "tools/setup_generator.py")
# Python and the compiler for the first start, so players install nothing (pinned, checked by SHA-256).
. "$PSScriptRoot\python.ps1"
Invoke-Python tools/bundle_windows_tools.py "$Out/tools"
if ($LASTEXITCODE) { throw "Bundling the first-start tools failed." }
Copy-To "tools/xbox" @("$tools/XenonUtils/xbox/xboxkrnl_table.inc", "$tools/XenonUtils/xbox/xam_table.inc")
# The generator's corresponding source: the pinned upstream commit (tools/setup_generator.py) and these patches.
Copy-To "tools/patches" @(Get-ChildItem "tools/patches/*" | ForEach-Object FullName)
Copy-To "config" @("config/lollipop.toml", "config/lollipop_switch_tables.toml",
  "config/lollipop_switch_tables_manual.toml", "config/overrides.txt")
Copy-To "runtime/guest" @("runtime/guest/ppc_context.template.h", "runtime/guest/ppc_config.h",
  "runtime/guest/module_abi.h", "runtime/guest/module_rt.cpp")
$simde = Join-Path $tools "thirdparty\simde"
Copy-To "third_party/simde" (@(Get-ChildItem "$simde/*.h" | ForEach-Object FullName) + @("$simde/COPYING"))
Copy-To "third_party/simde/x86" @(Get-ChildItem "$simde/x86/*.h" | ForEach-Object FullName)

# Licenses of the bundled components.
$licenses = "licenses"
Copy-To "$licenses/ffmpeg" @(Get-ChildItem "build/deps/ffmpeg/*" -File -Include "COPYING*", "LICENSE*", "PROVENANCE*" | ForEach-Object FullName)
# FFmpeg is modified (the XMA decoder option): the script holds the patch, the pinned source and the build.
Copy-To "$licenses/ffmpeg" @("tools/build_xma_codec.py")
Copy-To "$licenses/sdl3" @(Get-ChildItem "build/deps/SDL3/*" -File -Include "LICENSE*" | ForEach-Object FullName)
Copy-To "$licenses/imgui" @("build/deps/imgui/LICENSE.txt")
# XenonRecomp.exe: MIT, plus the components linked into it; the patch series (GPLv3, from The
# Darkness Recomp) and binutils' PowerPC disassembler (GPL-2.0-or-later) make the binary GPL.
# Its corresponding source: tools/setup_generator.py (pinned upstream commit) and tools/patches.
Copy-To "$licenses/xenonrecomp" @("$tools/LICENSE.md")
Copy-Item -Force "$tools/thirdparty/xxHash/LICENSE" "$Out/$licenses/xenonrecomp/xxHash-LICENSE"
Copy-Item -Force "$tools/thirdparty/tomlplusplus/LICENSE" "$Out/$licenses/xenonrecomp/tomlplusplus-LICENSE"
Copy-Item -Force "$tools/thirdparty/fmt/LICENSE" "$Out/$licenses/xenonrecomp/fmt-LICENSE"
Copy-Item -Force "$tools/thirdparty/libmspack/libmspack/COPYING.LIB" "$Out/$licenses/xenonrecomp/libmspack-COPYING.LIB"
Copy-Item -Force "$tools/thirdparty/tiny-AES-c/unlicense.txt" "$Out/$licenses/xenonrecomp/tiny-AES-c-UNLICENSE.txt"
Get-Content -LiteralPath "$tools/thirdparty/TinySHA1/TinySHA1.hpp" -TotalCount 30 |
  Set-Content -LiteralPath "$Out/$licenses/xenonrecomp/TinySHA1-NOTICE.txt" -Encoding ascii
Set-Content -LiteralPath "$Out/$licenses/xenonrecomp/README.txt" -Encoding ascii -Value @(
  "tools/XenonRecomp.exe is hedge-dev's XenonRecomp (MIT, LICENSE.md) at the commit pinned in",
  "tools/setup_generator.py with the patches in tools/patches (GPLv3, from The Darkness Recomp),",
  "built with MSVC. It links binutils' PowerPC disassembler (GPL-2.0-or-later; see COPYING at the",
  "top of this release), xxHash (BSD-2-Clause), toml++ (MIT), fmt (MIT), libmspack (LGPL-2.1)",
  "TinySHA1 (ISC-style notice), and tiny-AES-c (Unlicense). Source: https://github.com/hedge-dev/XenonRecomp plus the",
  "patches; tools/setup_generator.py reproduces the tree.")
Copy-To "$licenses/simde" @("$simde/COPYING")
# The first start's tools. Python's own license is in tools/python/LICENSE.txt; Zig's archive keeps every
# license inside, the ones of what ends up in or beside the compiled game code are also put here.
Invoke-Python tools/bundle_windows_tools.py "$Out/$licenses" --licenses
if ($LASTEXITCODE) { throw "Copying the first-start tools' licenses failed." }
Copy-To "$licenses" @("third_party_licenses/README.md", "third_party_licenses/GPL-2.0.txt", "third_party_licenses/LGPL-2.1.txt",
  "third_party_licenses/FidelityFX-CAS.txt", "third_party_licenses/XeGTAO.txt", "third_party_licenses/Xenia.txt",
  "third_party_licenses/SDL_GameControllerDB.txt")

# This records the packaging workspace, not a claim that an existing EXE was built
# from it: that is only known when the build ran from a clean checkout of this commit.
$sourceCommit = (git rev-parse HEAD).Trim()
if ($LASTEXITCODE) { throw "Cannot record source commit." }
$sourceChanges = @(git status --porcelain)
if ($LASTEXITCODE) { throw "Cannot record workspace state." }
$buildInfo = @{
  schema = 1
  packagingCommit = $sourceCommit
  packagingWorkspaceDirty = ($sourceChanges.Count -ne 0)
  binarySourceVerified = $false
  executableSha256 = (Get-FileHash -LiteralPath "$Out/LollipopChainsaw.exe" -Algorithm SHA256).Hash.ToLowerInvariant()
}
if ($BuildReceipt) {
  $receipt = Get-Content -LiteralPath $BuildReceipt -Raw | ConvertFrom-Json
  if ($receipt.runtime_sha256 -ne $buildInfo.executableSha256 -or
      $receipt.runtime_commit -notmatch '^[0-9a-f]{40}$' -or
      $receipt.source_archive_sha256 -notmatch '^[0-9a-f]{64}$' -or
      @($receipt.source_changes).Count -ne 0) {
    throw "Build receipt does not match this executable or a clean source export."
  }
  # A maintainer-generated receipt records an observed build; it is not a signature
  # or independent proof of reproducibility, and it never approves publication.
  $buildInfo.runtimeCommit = $receipt.runtime_commit
  $buildInfo.sourceArchiveSha256 = $receipt.source_archive_sha256
  $buildInfo.buildReceiptMatchesExecutable = $true
  Copy-To "." @($BuildReceipt)
}
$buildInfo | ConvertTo-Json | Set-Content -LiteralPath "$Out/build-info.json" -Encoding UTF8

# Never ship anything derived from the game. The one object file is MinGW-w64's DLL startup code.
$startup = Join-Path (Resolve-Path -LiteralPath $Out).Path "tools\winrt\dllcrt2.obj"
$forbidden = '^(lollipop_game\.(dll|lib|exp|pdb)|ppc_recomp\.\d+\.cpp|ppc_func_mapping\.cpp|ppc_module\.cpp|ppc_recomp_shared\.h|default\.xex|LollipopChainsaw\.ini)$'
$bad = Get-ChildItem -Recurse -File $Out | Where-Object { $_.FullName -ne $startup } | Where-Object { $_.Name -match $forbidden -or $_.Extension -in ".iso", ".xex", ".obj", ".pdb" }
if ($bad) { throw "Refusing to package game-derived files: $($bad.FullName -join ', ')" }

Invoke-Python tools/verify_package.py $Out --write-manifest
if ($LASTEXITCODE) { throw "Package verification failed." }
Invoke-Python tools/verify_package.py $Out
if ($LASTEXITCODE) { throw "Manifest verification failed." }

$size = (Get-ChildItem -Recurse -File $Out | Measure-Object Length -Sum).Sum / 1MB
Write-Host ("Packaged {0} ({1:N1} MB)" -f $Out, $size)
if ($Zip) {
  $archive = "dist/LollipopChainsaw-windows-x64.zip"
  if (Test-Path $archive) { Remove-Item -Force $archive }
  # Windows PowerShell's Compress-Archive stores backslash separators (unzip and other tools warn);
  # Windows' bsdtar writes standard zip entries.
  $archiveFull = [IO.Path]::GetFullPath((Join-Path $root $archive))
  $entries = @(Get-ChildItem -LiteralPath $Out -Name)
  & "$env:SystemRoot\System32\tar.exe" -a -c -f $archiveFull -C $Out @entries
  if ($LASTEXITCODE) { throw "tar failed to write $archive." }
  $hash = (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash.ToLowerInvariant()
  # LF: sha256sum -c takes a carriage return as part of the file name.
  [IO.File]::WriteAllText("$archiveFull.sha256", "$hash  $([IO.Path]::GetFileName($archive))`n")
  Write-Host ("Wrote {0} ({1:N1} MB)" -f $archive, ((Get-Item $archive).Length / 1MB))
}
