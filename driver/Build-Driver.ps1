param(
    [ValidateSet('x64', 'ARM64')]
    [string]$Platform = 'x64'
)

$ErrorActionPreference = 'Stop'
$msbuild = Get-Command MSBuild.exe -ErrorAction SilentlyContinue
if (-not $msbuild) {
    throw 'Open a Visual Studio Developer PowerShell with the C++ workload, Windows SDK, and Windows Driver Kit installed.'
}

$project = Join-Path $PSScriptRoot 'CableScreenVirtualDisplay.vcxproj'
& $msbuild.Source $project /m /t:Build /p:Configuration=Release "/p:Platform=$Platform" /p:SignMode=Off
exit $LASTEXITCODE
