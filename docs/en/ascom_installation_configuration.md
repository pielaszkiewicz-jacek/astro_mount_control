# ASCOM Driver — Installation and Configuration

**Project:** AstroMountController
**Project file:** [`ascom/AstroMountTelescope.csproj`](../../ascom/AstroMountTelescope.csproj)
**Target:** `net48` (Windows)
**ProgId:** `AstroMount.Telescope`
**Chooser name:** `AstroMount Telescope Controller`

The driver is a thin COM/ASCOM layer on top of the mount controller's gRPC
service. All logic (astronomy, TPOINT, tracking, safety) runs inside the
`astro_mount_controller` process; the driver only translates ASCOM calls into
gRPC.

> Polish version of this document: [`docs/pl/ascom_instalacja_konfiguracja.md`](../pl/ascom_instalacja_konfiguracja.md).
> For the INDI driver and the feature mapping between INDI/ASCOM/gRPC see
> [`drivers.md`](drivers.md).

---

## 1. Requirements

### Windows machine (ASCOM client)

- Windows 10/11,
- .NET Framework 4.8 (built into Windows 10/11),
- **ASCOM Platform 6.6+**,
- an ASCOM client: NINA, Sequence Generator Pro, MaxIm DL, TheSkyX,
  ASCOM Device Hub, etc.,
- administrator rights to register the COM component.

### Mount controller

- a running `astro_mount_controller`,
- gRPC listening on port **50051** (default),
- network access from Windows to the controller (TCP 50051),
- TLS configured on the controller side if it is to be used.

---

## 2. Building the driver

### Build script (recommended)

The repository ships ready-made build and packaging scripts:

**Linux / macOS:**

```bash
./scripts/build_ascom.sh
```

**Windows (PowerShell):**

```powershell
.\scripts\build_ascom.ps1
```

**Windows (CMD):**

```bat
scripts\build_ascom.bat
```

The script:

1. locates `dotnet` (system-wide or `~/.dotnet`),
2. builds `ascom/AstroMountTelescope.csproj` in the `Release` configuration,
3. creates the package `dist/AstroMountTelescope-Release.zip` containing the DLL,
   the gRPC/ASCOM dependencies and an `INSTALL.md` file.

Bash script options:

```text
-c, --configuration Release|Debug   build configuration (default: Release)
    --no-package                    build only, no ZIP
    --clean                         remove ascom/bin and ascom/obj before building
    --install-sdk                   install a local .NET SDK into ~/.dotnet
-h, --help                          show help
```

Example:

```bash
./scripts/build_ascom.sh --clean
```

### Manual build

**Windows:**

```bat
cd ascom
dotnet build -c Release
```

**Linux / macOS (cross-platform build):**

A .NET SDK is required. The project targets `net48`, so on Linux the .NET
Framework reference assemblies (NuGet) are required — the SDK downloads them
automatically.

```bash
cd ascom
dotnet build -c Release
```

Output:

```text
ascom/bin/Release/net48/
├── AstroMountTelescope.dll
├── ASCOM.DeviceInterfaces.dll
├── ASCOM.Exceptions.dll
├── Google.Protobuf.dll
├── Grpc.Core.dll
├── Grpc.Core.Api.dll
├── grpc_csharp_ext.x64.dll
├── grpc_csharp_ext.x86.dll
├── libgrpc_csharp_ext.x64.so
└── ... (remaining dependencies)
```

> **Important:** copy the **entire** `net48` directory, not just
> `AstroMountTelescope.dll`. The driver loads its dependencies and the native
> gRPC libraries from its own directory.

---

## 3. Installing on Windows

### 3.0. GUI installer: `AstroMountAscomSetup.exe`

The simplest installation method is the ready-made GUI installer:

```text
dist/AstroMountAscomSetup.exe
```

The installer contains the driver **embedded as a payload** (DLL + all
gRPC/ASCOM dependencies), so it does not require a separate `net48` directory.

1. Copy `AstroMountAscomSetup.exe` to Windows.
2. Run it (UAC will request administrator rights).
3. Choose the installation directory (default `C:\Program Files\AstroMount`).
4. Click **Install**.

The installer automatically:

- closes known ASCOM applications (NINA, Device Hub, PHD2, SGP, MaxIm, TheSkyX),
- extracts the driver and its dependencies,
- unblocks the files (MOTW),
- verifies that the DLL exposes `SetupDialog()` and `ITelescopeV3`,
- registers the DLL with `RegAsm` in both the 32- and 64-bit views,
- adds the `AstroMount.Telescope` entry to the ASCOM profile,
- displays the CLSID and `CodeBase`.

If the target directory is locked by a running process, the enabled option
installs into a timestamped directory:

```text
C:\Program Files\AstroMount-20261129-2130
```

The **Uninstall** button unregisters COM, removes the ASCOM profile entry and
deletes the driver directory.

#### Building the installer

Linux/macOS:

```bash
./scripts/build_ascom_installer.sh
# full clean (optional; useful after changing package versions):
./scripts/build_ascom_installer.sh --clean
```

Windows:

```powershell
.\scripts\build_ascom_installer.ps1
# full clean (optional; useful after changing package versions):
.\scripts\build_ascom_installer.ps1 -Clean
```

or:

```bat
scripts\build_ascom_installer.bat
scripts\build_ascom_installer.bat -Clean
```

The installer script always cleans `ascom/installer/bin` and `ascom/installer/obj`,
and the `--clean` / `-Clean` option additionally removes `ascom/bin` and
`ascom/obj`.

Result:

```text
dist/AstroMountAscomSetup.exe
```

The installer is a `net48` WinForms application — on Windows 10/11 .NET
Framework 4.8 is built in, so nothing extra needs to be installed.

### 3.0.1. PowerShell installer: `install_ascom.ps1` / `install_ascom.cmd`

The installation script [`scripts/install_ascom.ps1`](../../scripts/install_ascom.ps1)
is copied automatically by the build into the binary output directory:

```text
ascom/bin/Release/net48/install_ascom.ps1
ascom/bin/Release/net48/install_ascom.cmd
```

Both files are also included in the ZIP package next to `AstroMountTelescope.dll`.

**Easiest — run `install_ascom.cmd` as administrator** (right click →
**Run as administrator**). The wrapper launches PowerShell with
`-ExecutionPolicy Bypass`, so no system-wide policy change is required:

```bat
C:\AstroMount\net48\install_ascom.cmd
```

Equivalently in PowerShell (as administrator):

```powershell
Set-Location "C:\AstroMount\net48"
Set-ExecutionPolicy -Scope Process Bypass -Force
.\install_ascom.ps1
```

or as a single command:

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "C:\AstroMount\net48\install_ascom.ps1"
```

**When the target directory is locked by a running process**, install into a new
directory:

```powershell
# automatically creates C:\Program Files\AstroMount-<date-time>
.\install_ascom.ps1 -AutoNewInstallDir

# or point at a directory explicitly
.\install_ascom.ps1 -InstallDir "C:\Program Files\AstroMount-2"
```

The COM registration is then switched to the new directory. The old directory can
be removed after a reboot.

The script:

1. closes known ASCOM clients (NINA, Device Hub, PHD2, SGP, MaxIm, TheSkyX),
2. copies the **whole contents** of the source directory to `C:\Program Files\AstroMount\`,
3. unblocks the files (`Unblock-File`),
4. compares the SHA256 of source and target,
5. verifies in a separate process that the DLL exposes `SetupDialog()` and `ITelescopeV3`,
6. registers the DLL with `RegAsm` in both bitnesses,
7. adds the `Telescope Drivers\AstroMount.Telescope` entry to the ASCOM profile,
8. prints the CLSID and `CodeBase` so you can confirm the registration points at the new DLL.

If a file is locked by a process, the script prints a message and the
`handle64.exe` command. In that case use `-AutoNewInstallDir` or `-InstallDir`,
and after a reboot remove the old directory. A new version can also be
installed after a reboot **before** starting any ASCOM client.

### 3.1. Manual file copy

Copy the entire `ascom/bin/Release/net48` directory to the Windows machine, e.g. to:

```text
C:\Program Files\AstroMount\
```

### 3.2. Register the COM library

Open a **command prompt as administrator**.

**64-bit clients** (NINA 64-bit, SGP 64-bit):

```bat
C:\Windows\Microsoft.NET\Framework64\v4.0.30319\RegAsm.exe /codebase "C:\Program Files\AstroMount\AstroMountTelescope.dll"
```

**32-bit clients:**

```bat
C:\Windows\Microsoft.NET\Framework\v4.0.30319\RegAsm.exe /codebase "C:\Program Files\AstroMount\AstroMountTelescope.dll"
```

If you use both 32- and 64-bit clients, run both commands. For `AnyCPU`,
registration in both registry views is safe.

### 3.3. Add the ASCOM profile entry

ASCOM Platform 6 uses a 32-bit profile. Start **32-bit PowerShell**:

```powershell
C:\Windows\SysWOW64\WindowsPowerShell\v1.0\powershell.exe
```

Then:

```powershell
$p = New-Object -ComObject ASCOM.Utilities.Profile
$p.DeviceType = 'Telescope'
$p.Register('AstroMount.Telescope', 'AstroMount Telescope Controller')
```

Alternatively, add the entry directly in the registry (the default value of the
key is the name shown in the chooser):

```powershell
$key = 'HKLM:\SOFTWARE\WOW6432Node\ASCOM\Telescope Drivers\AstroMount.Telescope'
New-Item -Path $key -Force | Out-Null
Set-Item -Path $key -Value 'AstroMount Telescope Controller'
```

### 3.4. Verify the registration

Check that the following exist:

```text
HKCR\AstroMount.Telescope\CLSID
HKLM\SOFTWARE\WOW6432Node\ASCOM\Telescope Drivers\AstroMount.Telescope
```

You can also try creating the COM object:

```powershell
New-Object -ComObject AstroMount.Telescope
```

---

## 4. Configuring in an ASCOM client

1. Start the ASCOM client (NINA, SGP, MaxIm DL, TheSkyX, Device Hub).
2. Select the telescope **“AstroMount Telescope Controller”**.
3. Open **Setup**.
4. Set:
   - **gRPC Host** — the controller's IP address (e.g. `192.168.1.100`) or `localhost`,
   - **Port** — default `50051`,
   - **Use TLS (SSL)** — only when the controller has SSL enabled.
5. Click **Test Connection** — the driver calls `CheckHealth`.
6. Save the settings (**OK**) and connect to the mount.

The settings are stored in the user registry:

```text
HKEY_CURRENT_USER\Software\AstroMount\ASCOM
    Host    REG_SZ
    Port    REG_DWORD
    UseSsl  REG_DWORD
```

This way the driver does not revert to the default `localhost` after the COM
object is recreated. To check:

```powershell
Get-ItemProperty "HKCU:\Software\AstroMount\ASCOM"
```

**If the controller runs on another computer, `localhost` is wrong** — the
Host field must contain the controller's IP, e.g. `192.168.0.107`.

### 4.1. Connection string

The configuration can also be supplied in a connection string:

```text
host=192.168.1.100;port=50051
```

Optionally:

```text
host=192.168.1.100;port=50051;ssl=1
```

Field meaning:

| Field | Meaning | Default |
|-------|---------|---------|
| `host` | gRPC controller address | `localhost` |
| `port` | gRPC port | `50051` |
| `ssl` / `tls` | `1` or `true` enables TLS | disabled |

### 4.2. Firewall

If the controller is on a different host, allow TCP `50051`:

- in the Windows firewall on the client machine (outbound traffic),
- in the controller host firewall/rules (inbound traffic).

### 4.3. Configuration and calibration management

The driver **Setup** window has three tabs:

| Tab | Contents |
|-----|----------|
| **Connection** | Host, port, TLS, **Test Connection** |
| **Controller** | Controller configuration in `key=value` format, **Refresh** / **Apply** buttons |
| **Maintenance** | Bootstrap, TPOINT, Home, Clear errors, Emergency stop, Gamepad, LX200, Encoders |

The configuration can also be managed from any ASCOM client through the standard
`Action(name, parameters)` method. Parameters use the form:

```text
key=value;key=value
```

or one pair per line.

#### Available actions

| Action | Meaning |
|--------|---------|
| `config_get` | Returns the full controller configuration (`key=value`). |
| `config_set` | Sets the given configuration fields and saves them in the controller. |
| `status_get` | Returns the mount state (RA/Dec, status, pier side, etc.). |
| `axis_status` | Axis positions and velocities. |
| `hal_config_get` | HAL configuration (protobuf text). |
| `bootstrap_status` | Bootstrap calibration status. |
| `bootstrap_run` | Runs bootstrap calibration. |
| `bootstrap_clear` | Clears bootstrap measurements. |
| `bootstrap_mode` | Sets the mode: `mode=manual|hybrid|automatic`. |
| `tpoint_status` | TPOINT model status. |
| `tpoint_run` | Runs TPOINT calibration. |
| `tpoint_clear` | Clears TPOINT measurements. |
| `gamepad_start` / `gamepad_stop` | Control the gamepad loop. |
| `lx200_start` / `lx200_stop` | LX200 server. |
| `encoders_enable` / `encoders_disable` | Encoders. |
| `home` | Sets the Home reference from the current axis position. |
| `emergency_stop` | Immediate stop of all axes. |
| `clear_errors` | Clears the error state. |
| `stop` / `park` / `unpark` | Basic control. |
| `save_state` / `load_state` | Save/load the controller state. |
| `temperature`, `pressure`, `humidity` | Environment readings. |
| `tracking_rate_ra`, `tracking_rate_dec` | Tracking rates. |
| `guider_status` | Guider state. |
| `derotator_status` | Derotator status placeholder (the derotator is a separate gRPC service). |

> **Note:** the full auto-bootstrap (slew → centering → confirmation) is
> orchestrated by the Web UI proxy. The C++ `RunAutomaticBootstrap` only validates
> preconditions, so auto-bootstrap is not exposed as an ASCOM action. Use the
> Web UI for automatic bootstrap.

#### `config_get` / `config_set` keys

```text
latitude, longitude, altitude
mount_type                 EQUATORIAL | ALT_AZ | CASUAL
tracking_mode
max_slew_rate, max_tracking_rate
slew_acceleration, tracking_acceleration
auto_track_after_slew, auto_track_after_calibration, auto_track_after_goto
ignore_errors
meridian_flip_enabled, soft_limits_enabled
enable_refraction_correction, enable_guider
guider_max_correction, guider_aggression
use_encoders, encoders_absolute, encoder_resolution
grpc_address, grpc_port, network_max_connections, network_enable_ssl
log_level, log_console_output
```

#### Example with ASCOM DriverAccess (C#/PowerShell)

```csharp
var scope = new ASCOM.DriverAccess.Telescope("AstroMount.Telescope");
scope.Connected = true;

string config = scope.Action("config_get", "");
scope.Action("config_set", "latitude=52.2297;longitude=21.0122;altitude=110");
scope.Action("bootstrap_status", "");
scope.Action("bootstrap_run", "");
scope.Action("home", "");

scope.Connected = false;
scope.Dispose();
```

In PowerShell (if `ASCOM.DriverAccess` is available):

```powershell
$scope = New-Object ASCOM.DriverAccess.Telescope("AstroMount.Telescope")
$scope.Connected = $true
$scope.Action("config_get", "")
$scope.Action("bootstrap_status", "")
$scope.Connected = $false
```

---

## 5. Verifying operation

1. After connecting, the client should show RA/Dec coordinates
   (from `GetState`, refreshed about every 1 s).
2. **Goto** → `SlewToCoordinates` / `SlewToHorizontal`,
3. **Sync** → `AddBootstrapMeasurement` + `RunBootstrapCalibration`,
4. **Abort** → `Stop`,
5. **Park/Unpark** → `Park` / `Unpark`,
6. **PulseGuide** → `SendGuiderCorrection`.

During an auto-bootstrap driven from the Web UI the ASCOM driver — like INDI —
should not add its own calibration measurements; the session is marked on the
controller side with the `auto_bootstrap_active` flag. Adding the analogous guard
to ASCOM `SyncToCoordinates` would require extending the C# driver to check this
flag.

---

## 6. Uninstalling

1. Unregister COM:

```bat
C:\Windows\Microsoft.NET\Framework64\v4.0.30319\RegAsm.exe /unregister "C:\Program Files\AstroMount\AstroMountTelescope.dll"
```

2. Remove the ASCOM profile entry (32-bit PowerShell):

```powershell
$p = New-Object -ComObject ASCOM.Utilities.Profile
$p.DeviceType = 'Telescope'
$p.Unregister('AstroMount.Telescope')
```

3. Delete the `C:\Program Files\AstroMount\` directory.

The GUI installer (`AstroMountAscomSetup.exe`) and the PowerShell installer
(`install_ascom.ps1`) perform all three steps when you click **Uninstall**.

---

## 7. Troubleshooting

| Symptom | Cause / solution |
|---------|------------------|
| `regasm` not found | Use the full path `C:\Windows\Microsoft.NET\Framework64\v4.0.30319\regasm.exe` (64-bit) or `...\Framework\...` (32-bit). |
| `error RA0000: Could not locate input assembly` | Usually a missing dependency in the driver directory, or only `AstroMountTelescope.dll` was copied. Copy the **entire** `net48` directory. Also check that the file is not blocked: `Unblock-File -Path "C:\Program Files\AstroMount\*"`. |
| `error CS0579: Duplicate 'System.Runtime.Versioning.TargetFrameworkAttribute'` (or other `Duplicate ... attribute`) | The driver project (`ascom/AstroMountTelescope.csproj`) used to include `ascom/installer/obj/**` (generated `AssemblyInfo.cs` and `.NETFramework,Version=v4.8.AssemblyAttributes.cs`) through its default `**/*.cs` glob. Fixed by `<DefaultItemExcludes>$(DefaultItemExcludes);installer/**</DefaultItemExcludes>` in [`ascom/AstroMountTelescope.csproj`](../../ascom/AstroMountTelescope.csproj). On an older repo version, update the `.csproj` or delete `ascom/installer/obj`. Do not manually add the `Microsoft.NETFramework.ReferenceAssemblies` package — the SDK adds it automatically. |
| `warning RA0000: Registering an unsigned assembly with /codebase...` | This is a **warning**, not an error — it is followed by `Types registered successfully`. Registration is correct. To remove the warning, sign the assembly with a strong name (`.snk`) and register again. |
| `MissingMethodException - Method AstroMount.AstroMountTelescope.SetupDialog not found` | An **old DLL** (from before `ITelescopeV3`/`SetupDialog` was added) is in `C:\Program Files\AstroMount\`. Close ASCOM clients, replace the files with the new ones from `dist/AstroMountTelescope-Release.zip`, unregister and re-register the DLL. If the file is locked, reboot. |
| `FileNotFoundException: System.Runtime.CompilerServices.Unsafe, Version=4.0.4.1` | The driver directory contains the wrong `System.Runtime.CompilerServices.Unsafe.dll` (6.0.0). Use the new package — it contains version **4.0.4.1** (package 4.5.3). The driver also has an `AssemblyResolve` handler that loads dependencies from its own directory. |
| `running scripts is disabled on this system` | ExecutionPolicy blocks `.ps1`. Run `install_ascom.cmd` as administrator or use `Set-ExecutionPolicy -Scope Process Bypass -Force`, then `.\install_ascom.ps1`. Do not change the policy globally unless necessary. |
| Driver does not appear in the chooser | Missing ASCOM profile entry or COM registration. Check the keys in section 3.4. |
| `REGDB_E_CLASSNOTREG` | Bitness mismatch — register the DLL with the same `RegAsm` bitness as the ASCOM client. |
| `Could not load file or assembly 'Grpc.Core'` | Only `AstroMountTelescope.dll` was copied. Copy the entire `net48` directory. |
| `RpcException: StatusCode="Unavailable", Detail="failed to connect to all addresses"` | The driver cannot reach the controller. Usually a wrong host/port, the controller is not running, `grpc_address` is set to `127.0.0.1`, or a firewall blocks it. Check `Test-NetConnection <IP> -Port 50051` on Windows and `ss -ltnp \| grep 50051` on the controller. |
| Test Connection fails | Check host/port, TLS and that the controller gRPC responds (`CheckHealth`). |
| No connection to the controller | Check the firewall and that `astro_mount_controller` is listening on `50051`. |
| Driver visible but no movement | Check the controller logs and mount state (`ERROR`, `PARKED`, soft limits). |

### 7.1. Unblocking files and process locks

**Unblocking after copying from a ZIP (MOTW / `Zone.Identifier`):**

```powershell
# single file
Unblock-File -Path "C:\Program Files\AstroMount\AstroMountTelescope.dll"

# whole driver directory
Get-ChildItem "C:\Program Files\AstroMount" -Recurse -File | Unblock-File
```

In the GUI: **File properties → General → Unblock** (the checkbox appears only
when the file has the “downloaded from the internet” marker).

Check the NTFS streams:

```powershell
Get-Item "C:\Program Files\AstroMount\AstroMountTelescope.dll" -Stream *
```

Remove the MOTW stream:

```powershell
Remove-Item "C:\Program Files\AstroMount\AstroMountTelescope.dll" -Stream Zone.Identifier
```

**Finding which process holds the file/DLL:**

```powershell
# Processes that have loaded a module with the given name
Get-Process | Where-Object {
    $_.Modules.FileName -like '*AstroMountTelescope.dll*'
} | Select-Object Id, ProcessName, Path
```

```cmd
:: command prompt as administrator
tasklist /m AstroMountTelescope.dll
```

More precisely — Sysinternals **Handle**:

```cmd
handle64.exe -accepteula AstroMountTelescope.dll
```

or Sysinternals **Process Explorer**:

1. Run Process Explorer as administrator.
2. **Find → Find Handle or DLL** (`Ctrl+F`).
3. Type `AstroMountTelescope.dll`.
4. The result shows the process and handle; end the process or reboot.

Alternatively **Resource Monitor** (`resmon.exe`) → **CPU** → **Associated
Handles** → type the file name.

**Most common processes locking the ASCOM DLL:**

- NINA, Sequence Generator Pro, MaxIm DL, TheSkyX,
- ASCOM Device Hub,
- ASCOM Remote,
- PHD2 (if it has a connection to the mount).

Close them before replacing the DLL. If the file is still locked:

```cmd
taskkill /F /IM "ASCOM.DeviceHub.exe"
taskkill /F /IM "ASCOM.Remote.exe"
taskkill /F /IM "NINA.exe"
taskkill /F /IM "PHD2.exe"
```

Also check background processes:

```powershell
Get-Process | Where-Object {
    $_.ProcessName -match 'ASCOM|NINA|PHD|SGP|MaxIm|SkyX|Chooser'
} | Select-Object Id, ProcessName, Path
```

**Fastest and most reliable way when the DLL is locked:**

1. Reboot (releases all handles to the DLL).
2. **Before starting any ASCOM client**, copy the new files:

```powershell
robocopy "C:\AstroMount\net48" "C:\Program Files\AstroMount" /E /R:0 /W:0
Unblock-File -Path "C:\Program Files\AstroMount\*"
```

3. Only then register the DLL and start the ASCOM client.

If replacing the DLL still fails despite closing the applications, reboot —
.NET Framework may keep the assembly loaded in the COM host process (`dllhost.exe`).

---

## 8. Key files

- [`ascom/AstroMountTelescope.csproj`](../../ascom/AstroMountTelescope.csproj)
- [`ascom/AstroMountTelescope.cs`](../../ascom/AstroMountTelescope.cs)
- [`ascom/GrpcClient.cs`](../../ascom/GrpcClient.cs)
- [`ascom/SetupDialog.cs`](../../ascom/SetupDialog.cs)
- [`ascom/StateCache.cs`](../../ascom/StateCache.cs)
- [`ascom/installer/AstroMountAscomSetup.csproj`](../../ascom/installer/AstroMountAscomSetup.csproj)
- [`ascom/installer/InstallerForm.cs`](../../ascom/installer/InstallerForm.cs)
- [`scripts/build_ascom.sh`](../../scripts/build_ascom.sh)
- [`scripts/build_ascom_installer.sh`](../../scripts/build_ascom_installer.sh)
- [`scripts/install_ascom.ps1`](../../scripts/install_ascom.ps1)
- [`proto/mount_controller.proto`](../../proto/mount_controller.proto)
- [`docs/pl/ascom_instalacja_konfiguracja.md`](../pl/ascom_instalacja_konfiguracja.md) (Polish detailed version)
- [`docs/en/drivers.md`](drivers.md) (INDI + ASCOM usage and feature mapping)
