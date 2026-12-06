param(
    [Parameter(Mandatory)]
    [ValidateSet('Install', 'Remove')]
    [string]$Action,
    [string]$InfPath,
    [switch]$NoPause
)

$ErrorActionPreference = 'Stop'
$packageName = 'CableScreenVirtualDisplay.inf'
$deviceId = 'SWD\CableScreen\CableScreenVirtualDisplay'
$pnpUtil = Join-Path $env:SystemRoot 'System32\pnputil.exe'

function Invoke-PnpUtil {
    & $pnpUtil @args
    if ($LASTEXITCODE -eq 3010) {
        $script:restartNeeded = $true
        Write-Warning 'Windows requests a restart to finish this operation.'
    } elseif ($LASTEXITCODE -ne 0) {
        throw "PnPUtil failed with exit code $LASTEXITCODE."
    }
}

$result = 0
$restartNeeded = $false
try {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = [Security.Principal.WindowsPrincipal]::new($identity)
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'Run this operation as an administrator.'
    }

    if ($Action -eq 'Install') {
        $inf = Get-Item -LiteralPath $InfPath
        if ($inf.Name -ne $packageName -or $inf.PSIsContainer) {
            throw "Select the signed $packageName package."
        }
        $catalog = Join-Path $inf.DirectoryName 'CableScreenVirtualDisplay.cat'
        if ((Get-AuthenticodeSignature -LiteralPath $catalog).Status -ne 'Valid') {
            $result = 2
            throw 'The CableScreen driver catalog must carry a valid signature.'
        }
        # /add-driver without /install only stages the package in the driver store.
        # The software device created by CableScreen needs the package installed
        # before SwDeviceCreate can bind the IddCx driver to it.
        Invoke-PnpUtil /add-driver $inf.FullName /install
        Write-Host 'Driver installed. Select Virtual Extend and press Start.'
    } else {
        if (Get-PnpDevice -PresentOnly -Class Display | Where-Object InstanceId -EQ $deviceId) {
            $result = 3
            throw 'Stop the active Virtual Extend session before removing the driver.'
        }
        if (Get-PnpDevice -Class Display | Where-Object InstanceId -EQ $deviceId) {
            Invoke-PnpUtil /remove-device $deviceId
        }
        $packages = @(Get-WindowsDriver -Online | Where-Object {
            $_.ProviderName -eq 'CableScreen' -and $_.ClassName -eq 'Display' -and
            [IO.Path]::GetFileName($_.OriginalFileName) -eq $packageName -and
            $_.Driver -match '^oem\d+\.inf$'
        })
        foreach ($package in $packages) {
            Invoke-PnpUtil /delete-driver $package.Driver /uninstall
        }
        Write-Host 'CableScreen virtual display cleanup complete.'
    }
} catch {
    Write-Host $_.Exception.Message -ForegroundColor Red
    if ($result -eq 0) { $result = 1 }
}

if ($result -eq 0 -and $restartNeeded) { $result = 3010 }

if (-not $NoPause -and $Host.Name -eq 'ConsoleHost' -and [Environment]::UserInteractive) {
    Read-Host 'Press Enter to close' | Out-Null
}
exit $result
