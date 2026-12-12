# Sterownik ASCOM — instalacja i konfiguracja

**Projekt:** AstroMountController
**Plik projektu:** [`ascom/AstroMountTelescope.csproj`](../../ascom/AstroMountTelescope.csproj)
**Target:** `net48` (Windows)
**ProgId:** `AstroMount.Telescope`
**Nazwa w chooserze:** `AstroMount Telescope Controller`

Sterownik jest cienką warstwą COM/ASCOM nad usługą gRPC kontrolera montażu.
Cała logika (astronomia, TPOINT, śledzenie, bezpieczeństwo) działa w procesie
`astro_mount_controller`; sterownik tłumaczy wywołania ASCOM na gRPC.

---

## 1. Wymagania

### Maszyna Windows (klient ASCOM)

- Windows 10/11,
- .NET Framework 4.8 (wbudowany w Windows 10/11),
- **ASCOM Platform 6.6+**,
- klient ASCOM: NINA, Sequence Generator Pro, MaxIm DL, TheSkyX,
  ASCOM Device Hub itd.,
- uprawnienia administratora do rejestracji COM.

### Kontroler montażu

- uruchomiony `astro_mount_controller`,
- gRPC nasłuchujące na porcie **50051** (domyślnie),
- sieciowy dostęp z Windows do kontrolera (TCP 50051),
- TLS skonfigurowany po stronie kontrolera, jeśli ma być używany.

---

## 2. Budowanie sterownika

### Skrypt budujący (zalecane)

Repozytorium zawiera gotowe skrypty budujące i pakujące sterownik:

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

Skrypt:

1. wykrywa `dotnet` (systemowy lub `~/.dotnet`),
2. buduje `ascom/AstroMountTelescope.csproj` w konfiguracji `Release`,
3. tworzy paczkę `dist/AstroMountTelescope-Release.zip` z DLL, zależnościami
   gRPC/ASCOM oraz plikiem `INSTALL.md`.

Opcje skryptu bash:

```text
-c, --configuration Release|Debug   konfiguracja builda (domyślnie Release)
    --no-package                    tylko build, bez ZIP
    --clean                         usuń ascom/bin i ascom/obj przed buildem
    --install-sdk                   zainstaluj lokalny .NET SDK w ~/.dotnet
-h, --help                          pomoc
```

Przykład:

```bash
./scripts/build_ascom.sh --clean
```

### Ręczne budowanie

**Windows:**

```bat
cd ascom
dotnet build -c Release
```

**Linux / macOS (build cross-platform):**

Wymagany jest .NET SDK. Projekt targetuje `net48`, więc na Linuxie wymagane są
pakiety referencyjne .NET Framework (NuGet) — SDK pobiera je automatycznie.

```bash
cd ascom
dotnet build -c Release
```

Wynik:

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
└── ... (pozostałe zależności)
```

> **Ważne:** kopiuj **cały katalog** `net48`, nie tylko plik
> `AstroMountTelescope.dll`. Sterownik ładuje zależności i natywne biblioteki
> gRPC z własnego katalogu.

---

## 3. Instalacja na Windows

### 3.0. Instalator graficzny: `AstroMountAscomSetup.exe`

Najprostszy sposób instalacji to gotowy instalator graficzny:

```text
dist/AstroMountAscomSetup.exe
```

Instalator zawiera **wbudowany payload** sterownika (DLL + wszystkie zależności
gRPC/ASCOM), więc nie wymaga osobnego katalogu `net48`.

1. Skopiuj `AstroMountAscomSetup.exe` na Windows.
2. Uruchom go (UAC poprosi o uprawnienia administratora).
3. Wybierz katalog instalacji (domyślnie `C:\Program Files\AstroMount`).
4. Kliknij **Zainstaluj**.

Instalator automatycznie:

- zamyka znane aplikacje ASCOM (NINA, Device Hub, PHD2, SGP, MaxIm, TheSkyX),
- rozpakowuje sterownik i zależności,
- odblokowuje pliki (MOTW),
- sprawdza, czy DLL zawiera `SetupDialog()` i `ITelescopeV3`,
- rejestruje DLL przez `RegAsm` w wersji 32- i 64-bit,
- dodaje wpis `AstroMount.Telescope` w profilu ASCOM,
- pokazuje CLSID i `CodeBase`.

Jeśli katalog docelowy jest zablokowany przez działający proces, zaznaczona
opcja automatycznie instaluje do katalogu z datą:

```text
C:\Program Files\AstroMount-20261129-2130
```

Przycisk **Odinstaluj** wyrejestrowuje COM, usuwa wpis profilu ASCOM i katalog
sterownika.

#### Budowanie instalatora

Linux/macOS:

```bash
./scripts/build_ascom_installer.sh
# pełne czyszczenie (opcjonalne; przydatne po zmianie wersji pakietów):
./scripts/build_ascom_installer.sh --clean
```

Windows:

```powershell
.\scripts\build_ascom_installer.ps1
# pełne czyszczenie (opcjonalne; przydatne po zmianie wersji pakietów):
.\scripts\build_ascom_installer.ps1 -Clean
```

lub:

```bat
scripts\build_ascom_installer.bat
scripts\build_ascom_installer.bat -Clean
```

Skrypt instalatora zawsze czyści `ascom/installer/bin` i `ascom/installer/obj`,
a opcja `--clean` / `-Clean` dodatkowo usuwa `ascom/bin` i `ascom/obj`.

Wynik:

```text
dist/AstroMountAscomSetup.exe
```

Instalator jest aplikacją `net48` WinForms — na Windows 10/11 .NET Framework 4.8
jest wbudowany, więc nie trzeba nic dodatkowo instalować.

### 3.0.1. Instalator PowerShell: `install_ascom.ps1` / `install_ascom.cmd`

Skrypt instalacyjny [`scripts/install_ascom.ps1`](../../scripts/install_ascom.ps1)
jest automatycznie kopiowany przez build do katalogu z plikami binarnymi:

```text
ascom/bin/Release/net48/install_ascom.ps1
ascom/bin/Release/net48/install_ascom.cmd
```

Oba pliki są też w paczce ZIP obok `AstroMountTelescope.dll`.

**Najprościej — uruchom `install_ascom.cmd` jako administrator** (kliknij prawym
klawiszem -> **Uruchom jako administrator**). Wrapper uruchamia PowerShell z
`-ExecutionPolicy Bypass`, więc nie wymaga zmiany polityki systemowej:

```bat
F:\Release\net48\install_ascom.cmd
```

Równoważnie w PowerShell (jako administrator):

```powershell
Set-Location "F:\Release\net48"
Set-ExecutionPolicy -Scope Process Bypass -Force
.\install_ascom.ps1
```

lub jednym poleceniem:

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "F:\Release\net48\install_ascom.ps1"
```

**Gdy katalog docelowy jest zablokowany przez działający proces**, użyj
instalacji do nowego katalogu:

```powershell
# automatycznie utworzy C:\Program Files\AstroMount-<data-godzina>
.\install_ascom.ps1 -AutoNewInstallDir

# albo wskaż katalog ręcznie
.\install_ascom.ps1 -InstallDir "C:\Program Files\AstroMount-2"
```

Rejestracja COM zostanie przełączona na nowy katalog. Stary katalog można usunąć
po restarcie komputera.

Skrypt:

1. zamyka znane klienty ASCOM (NINA, Device Hub, PHD2, SGP, MaxIm, TheSkyX),
2. kopiuje **całą zawartość** katalogu źródłowego do `C:\Program Files\AstroMount\`,
3. odblokowuje pliki (`Unblock-File`),
4. porównuje SHA256 źródła i celu,
5. sprawdza w osobnym procesie, czy DLL zawiera `SetupDialog()` i `ITelescopeV3`,
6. rejestruje DLL przez `RegAsm` w obu bitnościach,
7. dodaje wpis `Telescope Drivers\AstroMount.Telescope` do profilu ASCOM,
8. wypisuje CLSID i `CodeBase`, żeby sprawdzić, czy rejestracja wskazuje nowy DLL.

Jeśli plik jest zablokowany przez proces, skrypt wypisze komunikat i polecenie
`handle64.exe`. Wtedy użyj `-AutoNewInstallDir` albo `-InstallDir`, a po restarcie
usuń stary katalog. Nową wersję można też zainstalować po restarcie **przed**
startem jakiegokolwiek klienta ASCOM.

### 3.1. Ręczne kopiowanie plików

Skopiuj cały katalog `ascom/bin/Release/net48` na maszynę Windows, np. do:

```text
C:\Program Files\AstroMount\
```

### 3.2. Zarejestruj bibliotekę COM

Uruchom **wiersz poleceń jako administrator**.

Klienci **64-bitowi** (NINA 64-bit, SGP 64-bit):

```bat
C:\Windows\Microsoft.NET\Framework64\v4.0.30319\RegAsm.exe /codebase "C:\Program Files\AstroMount\AstroMountTelescope.dll"
```

Klienci **32-bitowi**:

```bat
C:\Windows\Microsoft.NET\Framework\v4.0.30319\RegAsm.exe /codebase "C:\Program Files\AstroMount\AstroMountTelescope.dll"
```

Jeśli używasz klientów 32- i 64-bitowych, wykonaj oba polecenia. Dla `AnyCPU`
rejestracja w obu widokach rejestru jest bezpieczna.

### 3.3. Dodaj wpis do profilu ASCOM

ASCOM Platform 6 używa 32-bitowego profilu. Uruchom **32-bitowy PowerShell**:

```powershell
C:\Windows\SysWOW64\WindowsPowerShell\v1.0\powershell.exe
```

Następnie:

```powershell
$p = New-Object -ComObject ASCOM.Utilities.Profile
$p.DeviceType = 'Telescope'
$p.Register('AstroMount.Telescope', 'AstroMount Telescope Controller')
```

Równoważnie można dodać wpis bezpośrednio w rejestrze (domyślna wartość klucza
to nazwa widoczna w chooserze):

```powershell
$key = 'HKLM:\SOFTWARE\WOW6432Node\ASCOM\Telescope Drivers\AstroMount.Telescope'
New-Item -Path $key -Force | Out-Null
Set-Item -Path $key -Value 'AstroMount Telescope Controller'
```

### 3.4. Weryfikacja rejestracji

Sprawdź, czy istnieją:

```text
HKCR\AstroMount.Telescope\CLSID
HKLM\SOFTWARE\WOW6432Node\ASCOM\Telescope Drivers\AstroMount.Telescope
```

Możesz też spróbować utworzyć obiekt COM:

```powershell
New-Object -ComObject AstroMount.Telescope
```

---

## 4. Konfiguracja w kliencie ASCOM

1. Uruchom klienta ASCOM (NINA, SGP, MaxIm DL, TheSkyX, Device Hub).
2. Wybierz teleskop **„AstroMount Telescope Controller”**.
3. Otwórz **Setup**.
4. Ustaw:
   - **gRPC Host** — adres IP kontrolera (np. `192.168.1.100`) lub `localhost`,
   - **Port** — domyślnie `50051`,
   - **Use TLS (SSL)** — tylko gdy kontroler ma włączone SSL.
5. Kliknij **Test Connection** — sterownik wywoła `CheckHealth`.
6. Zapisz ustawienia (**OK**) i połącz się z montażem.

Ustawienia są zapisywane w rejestrze użytkownika:

```text
HKEY_CURRENT_USER\Software\AstroMount\ASCOM
    Host    REG_SZ
    Port    REG_DWORD
    UseSsl  REG_DWORD
```

Dzięki temu po ponownym utworzeniu obiektu COM sterownik nie wraca do
domyślnego `localhost`. Sprawdzenie:

```powershell
Get-ItemProperty "HKCU:\Software\AstroMount\ASCOM"
```

**Jeśli kontroler działa na innym komputerze, `localhost` jest błędem** —
w polu Host musi być IP kontrolera, np. `192.168.0.107`.

### 4.1. Connection string

Konfigurację można też podać w connection stringu:

```text
host=192.168.1.100;port=50051
```

Opcjonalnie:

```text
host=192.168.1.100;port=50051;ssl=1
```

Znaczenie pól:

| Pole | Znaczenie | Domyślnie |
|------|-----------|-----------|
| `host` | adres kontrolera gRPC | `localhost` |
| `port` | port gRPC | `50051` |
| `ssl` / `tls` | `1` lub `true` włącza TLS | wyłączone |

### 4.2. Firewall

Jeśli kontroler jest na innym hoście, zezwól na TCP `50051`:

- w zaporze Windows na komputerze klienta (ruch wychodzący),
- w zaporze/regułach hosta kontrolera (ruch przychodzący).

### 4.3. Zarządzanie konfiguracją i kalibracją

Okno **Setup** sterownika ma trzy zakładki:

| Zakładka | Zawartość |
|----------|-----------|
| **Connection** | Host, port, TLS, **Test Connection** |
| **Controller** | Konfiguracja kontrolera w formacie `key=value`, przyciski **Refresh** / **Apply** |
| **Maintenance** | Bootstrap, TPOINT, Home, Clear errors, Emergency stop, Gamepad, LX200, Encoders |

Konfigurację można też obsługiwać z dowolnego klienta ASCOM przez standardową
metodę `Action(name, parameters)`. Parametry mają postać:

```text
key=value;key=value
```

lub jedna para na linię.

#### Dostępne akcje

| Akcja | Znaczenie |
|-------|-----------|
| `config_get` | Zwraca pełną konfigurację kontrolera (`key=value`). |
| `config_set` | Ustawia podane pola konfiguracji i zapisuje je w kontrolerze. |
| `status_get` | Zwraca stan montażu (RA/Dec, status, pier side, itd.). |
| `axis_status` | Pozycje i prędkości osi. |
| `hal_config_get` | Konfiguracja HAL (tekst protobuf). |
| `bootstrap_status` | Status kalibracji bootstrap. |
| `bootstrap_run` | Uruchamia kalibrację bootstrap. |
| `bootstrap_clear` | Czyści pomiary bootstrap. |
| `bootstrap_mode` | Ustawia tryb: `mode=manual|hybrid|automatic`. |
| `tpoint_status` | Status modelu TPOINT. |
| `tpoint_run` | Uruchamia kalibrację TPOINT. |
| `tpoint_clear` | Czyści pomiary TPOINT. |
| `gamepad_start` / `gamepad_stop` | Sterowanie pętlą gamepada. |
| `lx200_start` / `lx200_stop` | Serwer LX200. |
| `encoders_enable` / `encoders_disable` | Enkodery. |
| `home` | Ustawia referencję Home z bieżącej pozycji osi. |
| `emergency_stop` | Natychmiastowy stop wszystkich osi. |
| `clear_errors` | Czyści stan błędu. |
| `stop` / `park` / `unpark` | Podstawowe sterowanie. |
| `save_state` / `load_state` | Zapis/odczyt stanu kontrolera. |
| `temperature`, `pressure`, `humidity` | Odczyt środowiska. |
| `tracking_rate_ra`, `tracking_rate_dec` | Prędkości śledzenia. |
| `guider_status` | Stan guidera. |

> **Uwaga:** pełny auto-bootstrap (slew → centrowanie → potwierdzenie) jest
> orkiestrowany przez proxy Web UI. C++ `RunAutomaticBootstrap` tylko waliduje
> warunki, dlatego auto-bootstrap nie jest wystawiony jako akcja ASCOM. Do
> automatycznego bootstrapu używaj Web UI.

#### Klucze `config_get` / `config_set`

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

#### Przykład z ASCOM DriverAccess (C#/PowerShell)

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

W PowerShell (jeśli dostępny jest `ASCOM.DriverAccess`):

```powershell
$scope = New-Object ASCOM.DriverAccess.Telescope("AstroMount.Telescope")
$scope.Connected = $true
$scope.Action("config_get", "")
$scope.Action("bootstrap_status", "")
$scope.Connected = $false
```

---

## 5. Sprawdzenie działania

1. Po połączeniu w kliencie powinny pojawić się współrzędne RA/Dec
   (odczyt z `GetState`, odświeżanie co ~1 s).
2. **Goto** -> `SlewToCoordinates` / `SlewToHorizontal`,
3. **Sync** -> `AddBootstrapMeasurement` + `RunBootstrapCalibration`,
4. **Abort** -> `Stop`,
5. **Park/Unpark** -> `Park` / `Unpark`,
6. **PulseGuide** -> `SendGuiderCorrection`.

W trakcie auto-bootstrapu prowadzonego z Web UI sterownik ASCOM — podobnie jak
INDI — nie powinien dodawać własnych pomiarów kalibracyjnych; sesja jest
oznaczona po stronie kontrolera flagą `auto_bootstrap_active`. Jeśli potrzebna
jest analogiczna blokada w ASCOM `SyncToCoordinates`, wymaga to rozszerzenia
sterownika C# o sprawdzenie tej flagi.

---

## 6. Odinstalowanie

1. Wyrejestruj COM:

```bat
C:\Windows\Microsoft.NET\Framework64\v4.0.30319\RegAsm.exe /unregister "C:\Program Files\AstroMount\AstroMountTelescope.dll"
```

2. Usuń wpis profilu ASCOM (32-bitowy PowerShell):

```powershell
$p = New-Object -ComObject ASCOM.Utilities.Profile
$p.DeviceType = 'Telescope'
$p.Unregister('AstroMount.Telescope')
```

3. Usuń katalog `C:\Program Files\AstroMount\`.

---

## 7. Rozwiązywanie problemów

| Objaw | Przyczyna / rozwiązanie |
|-------|-------------------------|
| `regasm` nie znaleziony | Użyj pełnej ścieżki `C:\Windows\Microsoft.NET\Framework64\v4.0.30319\regasm.exe` (64-bit) lub `...\Framework\...` (32-bit). |
| `error RA0000: Nie można zlokalizować zestawu wejściowego` | Najczęściej brakuje jednej z zależności w katalogu sterownika albo skopiowano tylko `AstroMountTelescope.dll`. Skopiuj **cały** katalog `net48`. Sprawdź też, czy plik nie jest zablokowany: `Unblock-File -Path "C:\Program Files\AstroMount\*"`. |
| `error CS0579: Duplicate 'System.Runtime.Versioning.TargetFrameworkAttribute' attribute` (lub inne `Duplicate ... attribute`) | Projekt sterownika (`ascom/AstroMountTelescope.csproj`) obejmował domyślnym globem `**/*.cs` także `ascom/installer/obj/**` — czyli wygenerowane `AssemblyInfo.cs` i `.NETFramework,Version=v4.8.AssemblyAttributes.cs` instalatora. Błąd pojawiał się dopiero po pierwszym zbudowaniu instalatora. Naprawione przez `<DefaultItemExcludes>$(DefaultItemExcludes);installer/**</DefaultItemExcludes>` w [`ascom/AstroMountTelescope.csproj`](../../ascom/AstroMountTelescope.csproj). Jeśli widzisz ten błąd na starszej wersji repo, zaktualizuj plik `.csproj` albo usuń `ascom/installer/obj`. Nie dodawaj ręcznie pakietu `Microsoft.NETFramework.ReferenceAssemblies` — SDK dodaje go sam. |
| `warning RA0000: Zarejestrowanie niepodpisanego zestawu przy użyciu opcji /codebase...` | To **ostrzeżenie**, nie błąd — po nim pojawia się `Typy zostały zarejestrowane pomyślnie`. Rejestracja jest poprawna. Aby usunąć ostrzeżenie, podpisz zestaw silną nazwą (`.snk`) i zarejestruj ponownie. |
| `MissingMethodException - Nie można odnaleźć metody AstroMount.AstroMountTelescope.SetupDialog` | W `C:\Program Files\AstroMount\` leży **stara wersja DLL** (sprzed dodania `ITelescopeV3`/`SetupDialog`). Zamknij klienty ASCOM, podmień pliki na nowe z `dist/AstroMountTelescope-Release.zip`, wyrejestruj i zarejestruj DLL ponownie. Jeśli plik jest zablokowany, zrestartuj komputer. |
| `FileNotFoundException: System.Runtime.CompilerServices.Unsafe, Version=4.0.4.1` | W katalogu sterownika jest zła wersja `System.Runtime.CompilerServices.Unsafe.dll` (6.0.0). Użyj nowej paczki — zawiera wersję **4.0.4.1** (pakiet 4.5.3). Sterownik ma też `AssemblyResolve`, który ładuje zależności z własnego katalogu. |
| `running scripts is disabled on this system` | Polityka ExecutionPolicy blokuje `.ps1`. Uruchom `install_ascom.cmd` jako administrator albo: `Set-ExecutionPolicy -Scope Process Bypass -Force`, a następnie `.\install_ascom.ps1`. Nie zmieniaj polityki globalnie, jeśli nie jest to konieczne. |
| Sterownik nie pojawia się w chooserze | Brak wpisu profilu ASCOM lub rejestracji COM. Sprawdź klucze z punktu 3.4. |
| `REGDB_E_CLASSNOTREG` | Niezgodna bitność — zarejestruj DLL tym samym `RegAsm`, co bitność klienta ASCOM. |
| `Could not load file or assembly 'Grpc.Core'` | Skopiowany został tylko `AstroMountTelescope.dll`. Skopiuj cały katalog `net48`. |
| `RpcException: StatusCode="Unavailable", Detail="failed to connect to all addresses"` | Sterownik nie może połączyć się z kontrolerem. Najczęściej zły host/port, kontroler nie działa, `grpc_address` ustawione na `127.0.0.1` albo blokuje firewall. Sprawdź `Test-NetConnection <IP> -Port 50051` na Windows i `ss -ltnp \| grep 50051` na kontrolerze. |
| Test Connection nie przechodzi | Sprawdź host/port, TLS oraz czy kontroler gRPC odpowiada (`CheckHealth`). |
| Brak połączenia z kontrolerem | Sprawdź firewall i czy `astro_mount_controller` nasłuchuje na `50051`. |
| Sterownik widoczny, ale brak ruchu | Sprawdź logi kontrolera i stan montażu (`ERROR`, `PARKED`, limity soft). |

### 7.1. Odblokowanie plików i blokady procesów

**Odblokowanie po skopiowaniu z ZIP (MOTW / `Zone.Identifier`):**

```powershell
# pojedynczy plik
Unblock-File -Path "C:\Program Files\AstroMount\AstroMountTelescope.dll"

# cały katalog sterownika
Get-ChildItem "C:\Program Files\AstroMount" -Recurse -File | Unblock-File
```

W GUI: **Właściwości pliku -> Ogólne -> Odblokuj** (checkbox pojawia się tylko
wtedy, gdy plik ma znacznik „pobrany z internetu”).

Sprawdzenie strumieni NTFS:

```powershell
Get-Item "C:\Program Files\AstroMount\AstroMountTelescope.dll" -Stream *
```

Usunięcie strumienia MOTW:

```powershell
Remove-Item "C:\Program Files\AstroMount\AstroMountTelescope.dll" -Stream Zone.Identifier
```

**Sprawdzenie, który proces trzyma plik/DLL:**

```powershell
# Procesy, które mają załadowany moduł o podanej nazwie
Get-Process | Where-Object {
    $_.Modules.FileName -like '*AstroMountTelescope.dll*'
} | Select-Object Id, ProcessName, Path
```

```cmd
:: wiersz poleceń jako administrator
tasklist /m AstroMountTelescope.dll
```

Bardziej precyzyjnie — Sysinternals **Handle**:

```cmd
handle64.exe -accepteula AstroMountTelescope.dll
```

lub Sysinternals **Process Explorer**:

1. Uruchom Process Explorer jako administrator.
2. **Find -> Find Handle or DLL** (`Ctrl+F`).
3. Wpisz `AstroMountTelescope.dll`.
4. Wynik pokaże proces i uchwyt; zakończ proces lub zrestartuj komputer.

Alternatywnie **Resource Monitor** (`resmon.exe`) -> **CPU** -> **Associated
Handles** -> wpisz nazwę pliku.

**Najczęstsze procesy blokujące DLL ASCOM:**

- NINA, Sequence Generator Pro, MaxIm DL, TheSkyX,
- ASCOM Device Hub,
- ASCOM Remote,
- PHD2 (jeśli ma połączenie z montażem).

Zamknij je przed podmianą DLL. Jeśli plik nadal jest zablokowany:

```cmd
taskkill /F /IM "ASCOM.DeviceHub.exe"
taskkill /F /IM "ASCOM.Remote.exe"
taskkill /F /IM "NINA.exe"
taskkill /F /IM "PHD2.exe"
```

Sprawdź też procesy w tle:

```powershell
Get-Process | Where-Object {
    $_.ProcessName -match 'ASCOM|NINA|PHD|SGP|MaxIm|SkyX|Chooser'
} | Select-Object Id, ProcessName, Path
```

**Najszybszy i najpewniejszy sposób, gdy DLL jest zablokowany:**

1. Zrestartuj komputer (uwalnia wszystkie uchwyty do DLL).
2. **Przed uruchomieniem jakiegokolwiek klienta ASCOM** skopiuj nowe pliki:

```powershell
robocopy "F:\Release\net48" "C:\Program Files\AstroMount" /E /R:0 /W:0
Unblock-File -Path "C:\Program Files\AstroMount\*"
```

3. Dopiero potem zarejestruj DLL i uruchom klienta ASCOM.

Gdy podmiana DLL się nie udaje mimo zamknięcia aplikacji, zrestartuj komputer —
.NET Framework może trzymać zestaw załadowany w procesie hosta COM (`dllhost.exe`).

---

## 8. Pliki kluczowe

- [`ascom/AstroMountTelescope.csproj`](../../ascom/AstroMountTelescope.csproj)
- [`ascom/AstroMountTelescope.cs`](../../ascom/AstroMountTelescope.cs)
- [`ascom/GrpcClient.cs`](../../ascom/GrpcClient.cs)
- [`ascom/SetupDialog.cs`](../../ascom/SetupDialog.cs)
- [`proto/mount_controller.proto`](../../proto/mount_controller.proto)
- [`docs/pl/integracja_indi_ascom.md`](integracja_indi_ascom.md)
