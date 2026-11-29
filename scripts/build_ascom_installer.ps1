<#
.SYNOPSIS
    Build the standalone AstroMount ASCOM driver installer.

.DESCRIPTION
    Builds the ASCOM driver, embeds it into AstroMountAscomSetup.exe and copies
    the installer to dist\.  The resulting EXE is a Windows GUI installer with
    UAC elevation, COM registration (32/64-bit) and ASCOM profile setup.

.PARAMETER Configuration
    Release (default) or Debug.

.PARAMETER Clean
    Remove the driver and installer bin/obj folders before building.  Use this
    if a previous build left stale generated sources behind (e.g. the
    CS0579 "Duplicate ... attribute" error).

.PARAMETER InstallSdk
    Install a local .NET SDK into %USERPROFILE%\.dotnet when dotnet is missing.
#>
param(
    [ValidateSet('Release', 'Debug')]
    [string]$Configuration = 'Release',
    [switch]$Clean,
    [switch]$InstallSdk
)

$ErrorActionPreference = 'Stop'

$Root = Split-Path -Parent $PSScriptRoot
$InstallerDir = Join-Path $Root 'ascom\installer'
$ResourcesDir = Join-Path $InstallerDir 'Resources'
$PayloadZip = Join-Path $ResourcesDir 'driver_payload.zip'
$InstallerProject = Join-Path $InstallerDir 'AstroMountAscomSetup.csproj'
$DriverOut = Join-Path $Root "ascom\bin\$Configuration\net48"
$DistDir = Join-Path $Root 'dist'

function Resolve-Dotnet {
    $cmd = Get-Command dotnet -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }

    $local = Join-Path $env:USERPROFILE '.dotnet\dotnet.exe'
    if (Test-Path $local) {
        $env:DOTNET_ROOT = Split-Path $local
        return $local
    }

    if ($InstallSdk) {
        Write-Host '[installer] .NET SDK not found - installing local SDK 8.0'
        $installer = Join-Path $env:TEMP 'dotnet-install.ps1'
        Invoke-WebRequest 'https://dot.net/v1/dotnet-install.ps1' -OutFile $installer
        & $installer -Channel 8.0 -InstallDir (Join-Path $env:USERPROFILE '.dotnet')
        Remove-Item $installer -Force
        $env:DOTNET_ROOT = Join-Path $env:USERPROFILE '.dotnet'
        return (Join-Path $env:DOTNET_ROOT 'dotnet.exe')
    }

    throw 'dotnet not found. Install .NET SDK 8.0+ or rerun with -InstallSdk.'
}

$Dotnet = Resolve-Dotnet

$env:DOTNET_CLI_TELEMETRY_OPTOUT = '1'
$env:DOTNET_NOLOGO = '1'

# A stale ascom/obj left behind by an interrupted or misconfigured build can
# inject a second AssemblyAttributes.cs and trigger the CS0579 "Duplicate ...
# attribute" compile error.  Cleaning the installer project is cheap, so do it
# unconditionally; the driver project is cleaned when -Clean is requested.
$InstallerBin = Join-Path $InstallerDir 'bin'
$InstallerObj = Join-Path $InstallerDir 'obj'
Write-Host '[installer] cleaning installer bin/obj'
Remove-Item $InstallerBin -Recurse -Force -ErrorAction SilentlyContinue
Remove-Item $InstallerObj -Recurse -Force -ErrorAction SilentlyContinue

Write-Host '[installer] building ASCOM driver'
$DriverArgs = @{ Configuration = $Configuration; NoPackage = $true }
if ($Clean) { $DriverArgs['Clean'] = $true }
& (Join-Path $Root 'scripts\build_ascom.ps1') @DriverArgs
if ($LASTEXITCODE -ne 0) { throw "Driver build failed with exit code $LASTEXITCODE" }

$DriverDll = Join-Path $DriverOut 'AstroMountTelescope.dll'
if (-not (Test-Path $DriverDll)) {
    throw "Driver output not found: $DriverDll"
}

New-Item -ItemType Directory -Path $ResourcesDir -Force | Out-Null
$Stage = Join-Path ([System.IO.Path]::GetTempPath()) ('ascom-installer-payload-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $Stage -Force | Out-Null

try {
    Get-ChildItem $DriverOut -File | Where-Object {
        $_.Extension -notin '.pdb', '.so', '.dylib' -and
        $_.Name -notin 'install_ascom.ps1', 'install_ascom.cmd', 'INSTALL.md'
    } | ForEach-Object {
        Copy-Item $_.FullName $Stage -Force
    }

    if (-not (Test-Path (Join-Path $Stage 'AstroMountTelescope.dll'))) {
        throw 'No driver payload files were staged'
    }

    if (Test-Path $PayloadZip) { Remove-Item $PayloadZip -Force }
    Compress-Archive -Path (Join-Path $Stage '*') -DestinationPath $PayloadZip -Force
    Write-Host "[installer] payload: $PayloadZip"
}
finally {
    Remove-Item $Stage -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host '[installer] building installer EXE'
& $Dotnet build $InstallerProject -c $Configuration
if ($LASTEXITCODE -ne 0) { throw "Installer build failed with exit code $LASTEXITCODE" }

$InstallerExe = Join-Path $InstallerDir "bin\$Configuration\net48\AstroMountAscomSetup.exe"
if (-not (Test-Path $InstallerExe)) {
    throw "Installer EXE not produced: $InstallerExe"
}

New-Item -ItemType Directory -Path $DistDir -Force | Out-Null
$Target = Join-Path $DistDir 'AstroMountAscomSetup.exe'
Copy-Item $InstallerExe $Target -Force
Write-Host "[installer] EXE: $Target"
