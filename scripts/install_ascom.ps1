<#
.SYNOPSIS
    Install / update the AstroMount ASCOM telescope driver on Windows.

.DESCRIPTION
    Stops known ASCOM clients, copies the driver files from a build directory
    (or from the package root), unblocks them, verifies that the new DLL
    contains SetupDialog(), registers it with RegAsm in both 32- and 64-bit
    registry views, and adds the ASCOM profile entry.

    Run this script from an elevated PowerShell window.

.PARAMETER SourceDir
    Directory containing AstroMountTelescope.dll and its dependencies.
    Default: the directory containing this script (when run from the package),
    or F:\Release\net48 when that directory contains the driver.

.PARAMETER InstallDir
    Destination directory. Default: C:\Program Files\AstroMount

.PARAMETER ProgId
    COM ProgID. Default: AstroMount.Telescope

.PARAMETER DisplayName
    Name shown in the ASCOM chooser. Default: AstroMount Telescope Controller

.PARAMETER SkipStopProcesses
    Do not stop ASCOM client processes before copying.

.PARAMETER NoRegister
    Copy files only; skip RegAsm and the ASCOM profile entry.

.PARAMETER AutoNewInstallDir
    If the default install directory is locked by a running process, install to
    a new timestamped directory (e.g. C:\Program Files\AstroMount-20261129-2050)
    and register that copy instead.  The old directory can be removed after a
    reboot.

.EXAMPLE
    .\install_ascom.ps1 -SourceDir "F:\Release\net48"

.EXAMPLE
    .\install_ascom.ps1
#>
param(
    [string]$SourceDir = '',
    [string]$InstallDir = 'C:\Program Files\AstroMount',
    [string]$ProgId = 'AstroMount.Telescope',
    [string]$DisplayName = 'AstroMount Telescope Controller',
    [switch]$SkipStopProcesses,
    [switch]$NoRegister,
    [switch]$AutoNewInstallDir
)

$ErrorActionPreference = 'Stop'

function Assert-Administrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'Uruchom ten skrypt w PowerShell jako administrator.'
    }
}

function Stop-AscomProcesses {
    $names = @(
        'ASCOM.DeviceHub',
        'ASCOM.Remote',
        'ASCOM.Chooser',
        'ASCOM.Alpaca',
        'NINA',
        'PHD2',
        'SGP',
        'SequenceGenerator',
        'MaxIm_DL',
        'TheSkyX'
    )

    $stopped = New-Object System.Collections.Generic.List[string]

    foreach ($name in $names) {
        Get-Process -Name $name -ErrorAction SilentlyContinue | ForEach-Object {
            try {
                $proc = $_
                Stop-Process -Id $proc.Id -Force -ErrorAction Stop
                $stopped.Add("$($proc.ProcessName) ($($proc.Id))")
            } catch {
                Write-Warning "Nie udało się zatrzymać $($proc.ProcessName) ($($proc.Id)): $($_.Exception.Message)"
            }
        }
    }

    # Also stop any process that currently has the driver module loaded.
    Get-Process | ForEach-Object {
        $proc = $_
        try {
            $proc.Modules | Where-Object { $_.ModuleName -eq 'AstroMountTelescope.dll' } | ForEach-Object {
                try {
                    Stop-Process -Id $proc.Id -Force -ErrorAction Stop
                    $stopped.Add("$($proc.ProcessName) ($($proc.Id))")
                } catch {
                    Write-Warning "Nie udało się zatrzymać $($proc.ProcessName) ($($proc.Id)): $($_.Exception.Message)"
                }
            }
        } catch {
            # Protected process - ignore.
        }
    }

    if ($stopped.Count -gt 0) {
        Write-Host "[install] zatrzymano: $($stopped -join ', ')"
        Start-Sleep -Seconds 1
    } else {
        Write-Host '[install] brak uruchomionych znanych procesów ASCOM'
    }
}

function Resolve-SourceDir {
    if ($SourceDir) {
        return (Resolve-Path $SourceDir).Path
    }

    $candidates = @(
        $PSScriptRoot,
        'F:\Release\net48',
        (Join-Path $PSScriptRoot 'net48')
    )

    foreach ($candidate in $candidates) {
        if ($candidate -and (Test-Path (Join-Path $candidate 'AstroMountTelescope.dll'))) {
            return (Resolve-Path $candidate).Path
        }
    }

    throw 'Nie znaleziono AstroMountTelescope.dll. Podaj katalog przez -SourceDir.'
}

function Verify-DriverDll {
    param([string]$DllPath)

    $checkScript = @"
`$ErrorActionPreference = 'Stop'
`$asm = [Reflection.Assembly]::LoadFrom('$DllPath')
`$type = `$asm.GetType('AstroMount.AstroMountTelescope')
if (`$null -eq `$type) { exit 2 }
if (`$null -eq `$type.GetMethod('SetupDialog')) { exit 3 }
if (-not (`$type.GetInterfaces().Name -contains 'ITelescopeV3')) { exit 4 }
exit 0
"@

    $powershell = Join-Path $env:WINDIR 'System32\WindowsPowerShell\v1.0\powershell.exe'
    & $powershell -NoProfile -ExecutionPolicy Bypass -Command $checkScript
    switch ($LASTEXITCODE) {
        0 { return }
        2 { throw 'DLL nie zawiera typu AstroMount.AstroMountTelescope.' }
        3 { throw 'DLL nie zawiera metody SetupDialog() — to nadal stara wersja.' }
        4 { throw 'DLL nie implementuje ITelescopeV3 — to nadal stara wersja.' }
        default { throw "Weryfikacja DLL nie powiodła się (kod $LASTEXITCODE)." }
    }
}

function Register-Driver {
    param([string]$DllPath)

    $regasms = @(
        (Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\RegAsm.exe'),
        (Join-Path $env:WINDIR 'Microsoft.NET\Framework\v4.0.30319\RegAsm.exe')
    )

    foreach ($regasm in $regasms) {
        if (-not (Test-Path $regasm)) {
            Write-Warning "Pominięto brakujący RegAsm: $regasm"
            continue
        }

        Write-Host "[install] rejestracja: $regasm"
        # Old version may not be registered in this view - ignore unregister errors.
        & $regasm /unregister $DllPath 2>&1 | Out-Null
        & $regasm /codebase $DllPath
        if ($LASTEXITCODE -ne 0) {
            throw "RegAsm nie powiódł się: $regasm (kod $LASTEXITCODE)"
        }
    }
}

function Register-AscomProfile {
    param([string]$ProgId, [string]$DisplayName)

    # ASCOM Platform 6 stores the profile in the 32-bit registry view.
    $base = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
        [Microsoft.Win32.RegistryHive]::LocalMachine,
        [Microsoft.Win32.RegistryView]::Registry32)
    try {
        $key = $base.CreateSubKey("SOFTWARE\ASCOM\Telescope Drivers\$ProgId")
        $key.SetValue('', $DisplayName)
        $key.Close()
    }
    finally {
        $base.Close()
    }

    Write-Host "[install] profil ASCOM: Telescope Drivers\$ProgId = $DisplayName"
}

function Show-Registration {
    param([string]$ProgId, [string]$ExpectedDll)

    $progKey = "Registry::HKEY_CLASSES_ROOT\$ProgId\CLSID"
    if (-not (Test-Path $progKey)) {
        Write-Warning "Brak klucza COM: $progKey"
        return
    }

    $clsid = (Get-Item $progKey).GetValue('')
    Write-Host "[install] CLSID: $clsid"

    $inproc = "Registry::HKEY_CLASSES_ROOT\CLSID\$clsid\InprocServer32"
    if (Test-Path $inproc) {
        $props = Get-ItemProperty $inproc
        if ($props.CodeBase) {
            Write-Host "[install] CodeBase: $($props.CodeBase)"
            try {
                $codePath = ([uri]$props.CodeBase).LocalPath
                if ($codePath -and ($codePath -ne $ExpectedDll)) {
                    Write-Warning "CodeBase wskazuje inny plik niż '$ExpectedDll'!"
                }
            } catch {
                Write-Warning "Nie można przetłumaczyć CodeBase na ścieżkę: $($props.CodeBase)"
            }
        }
    }
}

Assert-Administrator

$source = Resolve-SourceDir
$sourceDll = Join-Path $source 'AstroMountTelescope.dll'

Write-Host "[install] źródło: $source"
Write-Host "[install] cel:    $InstallDir"

if (-not (Test-Path $sourceDll)) {
    throw "Brak pliku: $sourceDll"
}

if (-not $SkipStopProcesses) {
    Stop-AscomProcesses
}

New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null

$copyError = $null
try {
    Copy-Item (Join-Path $source '*') $InstallDir -Recurse -Force -ErrorAction Stop
} catch {
    $copyError = $_.Exception.Message

    if ($AutoNewInstallDir) {
        $newDir = "$InstallDir-" + (Get-Date -Format 'yyyyMMdd-HHmmss')
        Write-Warning "Katalog '$InstallDir' jest zablokowany. Instaluję do nowego katalogu: $newDir"
        New-Item -ItemType Directory -Path $newDir -Force | Out-Null
        Copy-Item (Join-Path $source '*') $newDir -Recurse -Force -ErrorAction Stop
        $InstallDir = $newDir
        $copyError = $null
    }
}

if ($copyError) {
    $message = @"
Nie można podmienić plików w '$InstallDir'.

$copyError

Zamknij wszystkie aplikacje ASCOM lub zrestartuj komputer, a następnie uruchom
ten skrypt ponownie. Jeśli problem nadal występuje, użyj opcji -AutoNewInstallDir,
która instaluje nową kopię w osobnym katalogu i rejestruje ją zamiast starej.

Możesz też znaleźć proces trzymający DLL:

    handle64.exe -accepteula AstroMountTelescope.dll

albo w Process Explorer: Find -> Find Handle or DLL.
"@
    throw $message
}

Get-ChildItem $InstallDir -Recurse -File | Unblock-File

$destDll = Join-Path $InstallDir 'AstroMountTelescope.dll'
$srcHash = (Get-FileHash $sourceDll -Algorithm SHA256).Hash
$dstHash = (Get-FileHash $destDll -Algorithm SHA256).Hash

if ($srcHash -ne $dstHash) {
    throw "Kopia nie powiodła się: hash źródła i celu są różne.`nŹródło: $srcHash`nCel:    $dstHash"
}

Write-Host "[install] SHA256: $dstHash"
Verify-DriverDll -DllPath $destDll

if (-not $NoRegister) {
    Register-Driver -DllPath $destDll
    Register-AscomProfile -ProgId $ProgId -DisplayName $DisplayName
    Show-Registration -ProgId $ProgId -ExpectedDll $destDll
}

Write-Host ''
Write-Host '[install] Gotowe.'
Write-Host 'Uruchom klienta ASCOM, wybierz "AstroMount Telescope Controller", otwórz Setup, ustaw host/port i kliknij Test Connection.'
