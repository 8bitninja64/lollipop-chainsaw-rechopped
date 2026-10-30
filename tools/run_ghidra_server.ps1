# Foreground, loopback-only server using an already installed GhidraMCP extension.
param(
    [Parameter(Mandatory=$true)][string]$GhidraHome,
    [Parameter(Mandatory=$true)][string]$PluginJar,
    [string]$Project = 'build/ghidra/LollipopXenon.gpr',
    [string]$Program = 'lollipop_mapped.bin'
)
$ErrorActionPreference = 'Stop'
$ghidraRoot = (Resolve-Path -LiteralPath $GhidraHome).Path.Replace('\','/')
$plugin = (Resolve-Path -LiteralPath $PluginJar).Path.Replace('\','/')
$projectPath = (Resolve-Path -LiteralPath $Project).Path.Replace('\','/')
$jars = @($plugin) + @(Get-ChildItem "$ghidraRoot/Ghidra/Framework/*/lib/*.jar",
    "$ghidraRoot/Ghidra/Features/*/lib/*.jar", "$ghidraRoot/Ghidra/Processors/*/lib/*.jar" |
    ForEach-Object { $_.FullName.Replace('\','/') })
$argsFile = Join-Path (Split-Path -Parent $projectPath) 'server.args'
@('-Xmx3g', ('"-Dghidra.home='+$ghidraRoot+'"'), '-Dapplication.name=Ghidra',
    '-classpath', ('"'+($jars -join ';')+'"'), 'com.xebyte.headless.GhidraMCPHeadlessServer',
    '--port', '8089', '--bind', '127.0.0.1', '--project', ('"'+$projectPath+'"'),
    '--program', ('"'+$Program+'"')) | Set-Content -LiteralPath $argsFile
& java "@$argsFile"
if ($LASTEXITCODE -ne 0) { throw "Ghidra server exited with $LASTEXITCODE" }
