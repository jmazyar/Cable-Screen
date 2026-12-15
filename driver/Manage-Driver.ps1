param(
    [Parameter(Mandatory)]
    [ValidateSet('Install', 'Download', 'Remove')]
    [string]$Action,
    [string]$InfPath
)

# Install stages a signed CableScreen driver from an INF the user picked.
# Download fetches a pinned, signed release of the open-source Virtual Display Driver
# (https://github.com/VirtualDrivers/Virtual-Display-Driver, MIT license), checks it and stages it.
# Remove takes both away. CableScreen creates the monitor itself only while a stream runs.

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$packageName = 'CableScreenVirtualDisplay.inf'
$deviceId = 'SWD\CableScreen\CableScreenVirtualDisplay'
$vddDeviceId = 'SWD\CableScreen\MttVDD'
$vddRelease = '26.12.3'
$vddSigner = 'CN=SignPath Foundation'
# Records the driver package CableScreen added, so Remove never deletes one it did not install.
$ownerKey = 'HKLM:\SOFTWARE\CableScreen'
$ownerValue = 'VirtualDisplayDriverPackage'
$vddPackages = @{
    x64   = '9238068c6288e05445381e7bfb111d71e1a554d44f5f9293d5156d181c83c066'
    ARM64 = '7cab01391c58219fd37d04d01114a1f9b55241c321b3b0b074ffbaa3868c2274'
}
$pnpUtil = Join-Path $env:SystemRoot 'System32\pnputil.exe'

function Invoke-PnpUtil {
    & $pnpUtil @args
    if ($LASTEXITCODE -eq 3010) {
        Write-Warning 'Windows requests a restart to finish this operation.'
    } elseif ($LASTEXITCODE -ne 0) {
        throw "PnPUtil failed with exit code $LASTEXITCODE."
    }
}

function Get-WindowsArchitecture {
    try {
        $architecture = [Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString()
    } catch {
        $architecture = if ($env:PROCESSOR_ARCHITEW6432) { $env:PROCESSOR_ARCHITEW6432 } else { $env:PROCESSOR_ARCHITECTURE }
    }
    switch ($architecture) {
        { $_ -in 'X64', 'AMD64' } { return 'x64' }
        'Arm64' { return 'ARM64' }
        default { throw "The virtual display driver is not available for $architecture Windows." }
    }
}

function Get-VddPackages {
    @(Get-WindowsDriver -Online | Where-Object {
        $_.ClassName -eq 'Display' -and $_.Driver -match '^oem\d+\.inf$' -and
        [IO.Path]::GetFileName($_.OriginalFileName) -eq 'MttVDD.inf'
    })
}

function Remove-Packages([scriptblock]$Match) {
    $packages = @(Get-WindowsDriver -Online | Where-Object { $_.ClassName -eq 'Display' -and $_.Driver -match '^oem\d+\.inf$' } | Where-Object $Match)
    foreach ($package in $packages) {
        Invoke-PnpUtil /delete-driver $package.Driver /uninstall
    }
}

$result = 0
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
            throw 'The CableScreen driver catalog must carry a valid signature.'
        }
        Invoke-PnpUtil /add-driver $inf.FullName
        Write-Host 'Driver staged. Choose Extend with virtual display in CableScreen to create the monitor.'
    } elseif ($Action -eq 'Download') {
        $architecture = Get-WindowsArchitecture
        $name = "VirtualDisplayDriver-$architecture.Driver.Only.zip"
        $url = "https://github.com/VirtualDrivers/Virtual-Display-Driver/releases/download/$vddRelease/$name"
        $folder = Join-Path ([IO.Path]::GetTempPath()) "CableScreen-VDD-$([Guid]::NewGuid())"
        New-Item -ItemType Directory -Path $folder | Out-Null
        try {
            $archive = Join-Path $folder $name
            Write-Host "Downloading Virtual Display Driver $vddRelease for $architecture..."
            [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
            Invoke-WebRequest -Uri $url -OutFile $archive -UseBasicParsing
            if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne $vddPackages[$architecture]) {
                throw 'The downloaded driver does not match the expected checksum. Nothing was installed.'
            }
            $files = Join-Path $folder 'driver'
            Expand-Archive -LiteralPath $archive -DestinationPath $files
            $signature = Get-AuthenticodeSignature -LiteralPath (Join-Path $files 'MttVDD.cat')
            if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.Subject -notlike "$vddSigner*") {
                throw 'The driver catalog does not carry the expected signature. Nothing was installed.'
            }
            $before = @(Get-VddPackages | ForEach-Object Driver)
            Write-Host 'Installing the signed driver. Approve the Windows Security prompt if it appears.'
            Invoke-PnpUtil /add-driver (Join-Path $files 'MttVDD.inf')
            # Claim only a package this run added; one that was already there belongs to someone else.
            $added = @(Get-VddPackages | Where-Object Driver -NotIn $before)
            if ($added.Count -eq 1) {
                New-Item -Path $ownerKey -Force | Out-Null
                Set-ItemProperty -Path $ownerKey -Name $ownerValue -Value $added[0].Driver
            }
        } finally {
            Remove-Item -LiteralPath $folder -Recurse -Force -ErrorAction SilentlyContinue
        }
        Write-Host 'Driver installed. Choose Extend with virtual display in CableScreen to create the monitor.' -ForegroundColor Green
    } else {
        $present = @(Get-PnpDevice -PresentOnly -Class Display | Where-Object InstanceId -In $deviceId, $vddDeviceId)
        if ($present) {
            throw 'Stop the active Extend with virtual display stream before removing the driver.'
        }
        foreach ($id in $deviceId, $vddDeviceId) {
            if (Get-PnpDevice -Class Display | Where-Object InstanceId -EQ $id) {
                Invoke-PnpUtil /remove-device $id
            }
        }
        Remove-Packages {
            $_.ProviderName -eq 'CableScreen' -and [IO.Path]::GetFileName($_.OriginalFileName) -eq $packageName
        }
        # Delete the Virtual Display Driver only if CableScreen installed it and no other device,
        # present or not, uses it; other apps may share the same package.
        $owned = (Get-ItemProperty -Path $ownerKey -Name $ownerValue -ErrorAction SilentlyContinue).$ownerValue
        $package = if ($owned) { Get-VddPackages | Where-Object Driver -EQ $owned }
        $others = @(Get-PnpDevice -Class Display | Where-Object {
            $_.InstanceId -ne $vddDeviceId -and
            ($_.HardwareID -contains 'MttVDD' -or $_.HardwareID -contains 'Root\MttVDD')
        })
        if ($package -and -not $others) {
            Invoke-PnpUtil /delete-driver $package.Driver /uninstall
        } elseif ($package) {
            Write-Host 'Kept the Virtual Display Driver because another app uses it.'
        } elseif (Get-VddPackages) {
            Write-Host 'Kept the Virtual Display Driver because CableScreen did not install it.'
        }
        if ($owned -and -not ($package -and $others)) {
            Remove-ItemProperty -Path $ownerKey -Name $ownerValue -ErrorAction SilentlyContinue
        }
        Write-Host 'CableScreen virtual display cleanup complete.'
    }
} catch {
    Write-Host $_.Exception.Message -ForegroundColor Red
    $result = 1
}

if ($Host.Name -eq 'ConsoleHost' -and [Environment]::UserInteractive) {
    Read-Host 'Press Enter to close' | Out-Null
}
exit $result
