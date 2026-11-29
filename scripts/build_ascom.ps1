<#
.SYNOPSIS
    Build and package the AstroMount ASCOM telescope driver.

.DESCRIPTION
    Builds ascom/AstroMountTelescope.csproj (net48) and creates a ZIP package
    in dist/ containing the driver DLL, its gRPC/ASCOM dependencies and the
    installation instructions.

.PARAMETER Configuration
    Build configuration: Release (default) or Debug.

.PARAMETER NoPackage
    Build only; do not create the ZIP package.

.PARAMETER Clean
    Remove ascom/bin and ascom/obj before building.

.PARAMETER InstallSdk
    Install a local .NET SDK into %USERPROFILE%\.dotnet when dotnet is missing.

.EXAMPLE
    .\scripts\build_ascom.ps1

.EXAMPLE
    .\scripts\build_ascom.ps1 -Configuration Debug -Clean
#>
param(
    [ValidateSet('Release', 'Debug')]
    [string]$Configuration = 'Release',

    [switch]$NoPackage,
    [switch]$Clean,
    [switch]$InstallSdk
)

$ErrorActionPreference = 'Stop'

$Root = Split-Path -Parent $PSScriptRoot
$Project = Join-Path $Root 'ascom\AstroMountTelescope.csproj'
$AscomDir = Join-Path $Root 'ascom'

if (-not (Test-Path $Project)) {
    throw "Project not found: $Project"
}

function Resolve-Dotnet {
    $cmd = Get-Command dotnet -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }

    $local = Join-Path $env:USERPROFILE '.dotnet\dotnet.exe'
    if (Test-Path $local) {
        $env:DOTNET_ROOT = Split-Path $local
        return $local
    }

    if ($InstallSdk) {
        Write-Host '[ascom] .NET SDK not found - installing local SDK 8.0'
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

if ($Clean) {
    Write-Host '[ascom] cleaning ascom/bin and ascom/obj'
    Remove-Item (Join-Path $AscomDir 'bin') -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item (Join-Path $AscomDir 'obj') -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host "[ascom] using: $Dotnet"
& $Dotnet --version

Write-Host "[ascom] building $Project ($Configuration)"
& $Dotnet build $Project -c $Configuration
if ($LASTEXITCODE -ne 0) { throw "dotnet build failed with exit code $LASTEXITCODE" }

$OutDir = Join-Path $AscomDir "bin\$Configuration\net48"
$Dll = Join-Path $OutDir 'AstroMountTelescope.dll'
if (-not (Test-Path $Dll)) {
    throw "Build finished but $Dll was not produced"
}

Write-Host "[ascom] DLL: $Dll"

# Keep the PowerShell installer next to the binaries so it can be run directly
# from the build output directory (or from the extracted package).
$InstallScript = Join-Path $Root 'scripts\install_ascom.ps1'
$InstallCmd = Join-Path $Root 'scripts\install_ascom.cmd'
if (Test-Path $InstallScript) {
    Copy-Item $InstallScript (Join-Path $OutDir 'install_ascom.ps1') -Force
    Write-Host "[ascom] installer: $(Join-Path $OutDir 'install_ascom.ps1')"
}
if (Test-Path $InstallCmd) {
    Copy-Item $InstallCmd (Join-Path $OutDir 'install_ascom.cmd') -Force
    Write-Host "[ascom] installer wrapper: $(Join-Path $OutDir 'install_ascom.cmd')"
}

if ($NoPackage) {
    Write-Host '[ascom] packaging skipped (-NoPackage)'
    exit 0
}

$DistDir = Join-Path $Root 'dist'
$PackagePath = Join-Path $DistDir "AstroMountTelescope-$Configuration.zip"
$InstallDoc = Join-Path $Root 'docs\pl\ascom_instalacja_konfiguracja.md'

New-Item -ItemType Directory -Path $DistDir -Force | Out-Null
$Stage = Join-Path ([System.IO.Path]::GetTempPath()) ('ascom-pkg-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $Stage -Force | Out-Null

try {
    Copy-Item (Join-Path $OutDir '*') $Stage -Recurse -Force
    if (Test-Path $InstallDoc) {
        Copy-Item $InstallDoc (Join-Path $Stage 'INSTALL.md') -Force
    }
    if (Test-Path $InstallScript) {
        Copy-Item $InstallScript (Join-Path $Stage 'install_ascom.ps1') -Force
    }
    if (Test-Path $InstallCmd) {
        Copy-Item $InstallCmd (Join-Path $Stage 'install_ascom.cmd') -Force
    }

    # The package is deployed to Windows; drop non-Windows gRPC natives.
    Get-ChildItem $Stage -File | Where-Object { $_.Extension -in '.so', '.dylib' } |
        Remove-Item -Force -ErrorAction SilentlyContinue

    if (Test-Path $PackagePath) { Remove-Item $PackagePath -Force }
    Compress-Archive -Path (Join-Path $Stage '*') -DestinationPath $PackagePath -Force
}
finally {
    Remove-Item $Stage -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host "[ascom] package: $PackagePath"
