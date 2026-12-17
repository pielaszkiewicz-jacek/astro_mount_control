# Integracja INDI i ASCOM — konfiguracja i użycie

**Projekt:** AstroMountController
**Data:** 2026-08-15
**Dotyczy:** driver INDI (C++, [`indi/`](../../indi)) oraz driver ASCOM (C#, [`ascom/`](../../ascom)).

> Pełna instrukcja instalacji i konfiguracji sterownika ASCOM (instalator GUI,
> instalator PowerShell, rejestracja COM, akcje `Action()`) znajduje się w
> [`ascom_instalacja_konfiguracja.md`](ascom_instalacja_konfiguracja.md).

---

## Spis treści

1. [Architektura integracji](#1-architektura-integracji)
2. [Wymagania](#2-wymagania)
3. [Wspólny krok: uruchomienie kontrolera](#3-wspólny-krok-uruchomienie-kontrolera)
4. [INDI — budowa, konfiguracja, użycie](#4-indi--budowa-konfiguracja-użycie)
5. [ASCOM — budowa, konfiguracja, użycie](#5-ascom--budowa-konfiguracja-użycie)
6. [Mapowanie funkcji (INDI ↔ ASCOM ↔ gRPC)](#6-mapowanie-funkcji)
7. [Troubleshooting](#7-troubleshooting)
8. [Pliki kluczowe](#8-pliki-kluczowe)
9. [Sterownik INDI CCD (astro_mount_ccd)](#9-sterownik-indi-ccd-astro_mount_ccd)

---

## 1. Architektura integracji

```mermaid
flowchart LR
    subgraph Klienci
        K["KStars / Ekos / INDI Control Panel"]
        A["NINA / SGP / MaxIm DL / SkyX / PHD2"]
    end
    subgraph Sterowniki
        I["astro_mount_indi_driver (C++)"]
        AS["AstroMountTelescope.dll (C#)"]
    end
    subgraph Komunikacja
        IS["INDI server / indiserver"]
        AC["ASCOM Platform / Alpaca"]
    end
    subgraph Kontroler
        M["astro_mount_controller<br/>gRPC :50051"]
    end
    K --> IS
    IS --> I
    I -->|gRPC| M
    A --> AC
    AC --> AS
    AS -->|gRPC| M
```

- **Oba sterowniki są „cienkie”** — cała logika (astronomia, TPOINT, Kalman, bezpieczeństwo) działa w `astro_mount_controller`; sterowniki tylko tłumaczą wywołania na gRPC.
- **Port gRPC domyślnie:** `50051` (można zmienić; patrz niżej).
- **INDI:** driver rejestruje się w `indiserver`, który dystrybuuje zdarzenia do klientów (KStars/Ekos).
- **ASCOM:** driver to biblioteka COM rejestrowana w ASCOM Platform; klient (NINA itd.) łączy się przez wybór urządzenia w chooserze.

---

## 2. Wymagania

### Dla INDI (zwykle Linux / RPi)
- **INDI SDK ≥ 2.0** (`libindi-dev`): `sudo apt install libindi-dev`
  (na Debian/Ubuntu INDI jest wykrywane przez **pkg-config** — `libindi.pc`; driver używa pkg-config z fallbackiem na `find_package(INDI)` dla buildów 2.x dostarczających `INDIConfig.cmake`)
- **libnova-dev** (zależność nagłówków INDI):
  `sudo apt install libnova-dev`
- **protobuf + gRPC** (dev):
  `sudo apt install protobuf-compiler libprotobuf-dev libgrpc-dev libgrpc++-dev protobuf-compiler-grpc`
- **cmake ≥ 3.16**, kompilator C++17
- **indiserver + klient** (np. KStars/Ekos lub INDI Control Panel)

Kompletna instalacja zależności na Debian/Ubuntu:
```bash
sudo apt install libindi-dev libnova-dev indiserver \
  protobuf-compiler libprotobuf-dev libgrpc-dev libgrpc++-dev protobuf-compiler-grpc \
  cmake build-essential
```

### Dla ASCOM (Windows)
- **.NET SDK** (do budowy) oraz **ASCOM Platform ≥ 6** (na maszynie docelowej)
- Dla Mono (opcjonalnie): `mono-devel` + `msbuild`
- Klient: NINA, Sequence Generator Pro, MaxIm DL, SkyX, ASCOM Device Hub itd.

> Uwaga: **rejestracja COM (regasm) jest dostępna tylko na Windows.** Na Linux/Mono kod ASCOM można skompilować, ale nie zarejestrować w ASCOM.

---

## 3. Wspólny krok: uruchomienie kontrolera

Zbuduj i uruchom kontroler (pełny build projektu, patrz [`docs/pl/installation.md`](installation.md)):

```bash
# build (z katalogu projektu)
cmake --build build -j6
# uruchomienie (z katalogu projektu)
./build/bin/astro_mount_controller config/mount/default.json
```

Zweryfikuj, że gRPC nasłuchuje:

```bash
grpc_cli call localhost:50051 CheckHealth "service: 'mount_controller'"
```

> Do testów z HAL-em symulowanym użyj [`config/mount/emulation.json`](../../config/mount/emulation.json).

---

## 4. INDI — budowa, konfiguracja, użycie

### 4.1 Budowa

Driver INDI ma **własny** [`CMakeLists.txt`](../../indi/CMakeLists.txt) — nie jest częścią głównego builda:

```bash
cd indi
mkdir -p build && cd build
cmake .. -DCMAKE_PREFIX_PATH=/usr
make -j$(nproc)
```

Powstaje plik wykonywalny `astro_mount_indi_driver`. Instalacja jest teraz
**w pełni automatyczna** ([`indi/CMakeLists.txt`](../../indi/CMakeLists.txt)):
instaluje binarkę do **`/usr/bin`** (domyślny prefiks to `/usr`), kopiuje
metadane `astro_mount_indi_driver.xml` do katalogu INDI oraz **jednorazowo
dopisuje wpis `<device>` do `/usr/share/indi/drivers.xml`** (idempotentnie):

```bash
# z katalogu indi/build:
sudo cmake --install .
```

> **Dlaczego `/usr/bin`, a nie `/usr/local/bin`?**
> KStars uruchamia `indiserver` z własnym, okrojonym `PATH` (sesja graficzna),
> w którym `/usr/local/bin` może **nie występować**. Gdy binarka leży tylko w
> `/usr/local/bin`, `indiserver` zgłasza `execlp: No such file or directory`
> i sterownik nie startuje z poziomu listy teleskopów, mimo że jest widoczny
> w KStars (wpis w `drivers.xml` jest poprawny). Umieszczenie binarki w `/usr/bin`
> gwarantuje, że `indiserver` zawsze ją znajdzie.

> **Ważne — rejestracja w KStars/Ekos:** samo skopiowanie pliku wykonywalnego nie wystarczy.
> (`sudo cmake --install .` robi to automatycznie — patrz wyżej; poniżej opis
> rejestracji ręcznej dla instalacji bez CMake.)
> KStars/Ekos buduje listę dostępnych driverów na podstawie `/usr/share/indi/drivers.xml`
> (format `<driversList>`). Dodaj wpis naszego urządzenia w grupie `Telescopes`, bo inaczej
> w profilu Ekos (zakładka Mount) zobaczysz tylko „Find telescope”, a nie „AstroMount”:
>
> ```xml
> <devGroup group="Telescopes">
>     <device label="AstroMount" manufacturer="AstroMountController">
>         <driver name="AstroMount">astro_mount_indi_driver</driver>
>         <version>2.0</version>
>     </device>
> </devGroup>
> ```
>
> Wpis jest też dostarczany jako [`indi/astro_mount_indi_driver.xml`](../../indi/astro_mount_indi_driver.xml).
>
> **Rejestracja jednym poleceniem** (wstawia powyższy blok do grupy `Telescopes`
> w `/usr/share/indi/drivers.xml`):
>
> ```bash
> sudo python3 - <<'EOF'
> p = '/usr/share/indi/drivers.xml'
> s = open(p).read()
> entry = '''        <device label="AstroMount" manufacturer="AstroMountController">
>             <driver name="AstroMount">astro_mount_indi_driver</driver>
>             <version>2.0</version>
>         </device>
> '''
> if 'astro_mount_indi_driver' not in s:
>     s = s.replace('<devGroup group="Telescopes">',
>                   '<devGroup group="Telescopes">\n' + entry, 1)
>     open(p, 'w').write(s)
>     print('OK — dodano wpis')
> else:
>     print('Wpis już istnieje')
> EOF
> ```
>
> **Weryfikacja przed uruchomieniem KStars** — sprawdź, że `indiserver` ładuje
> sterownik (niezależnie od wpisu na liście teleskopów):
>
> ```bash
> indiserver -v astro_mount_indi_driver
> # Ctrl+C po zobaczeniu linii "Driver astro_mount_indi_driver: pid=..."
> ```
>
> Do uruchomienia z listy teleskopów potrzeba **dwóch** rzeczy:
> 1. binarka `astro_mount_indi_driver` w katalogu `/usr/bin` (gdzie `indiserver`
>    szuka driverów — patrz sekcja 4.1),
> 2. wpis w `/usr/share/indi/drivers.xml` (powyżej).
>
> Sam plik `astro_mount_indi_driver.xml` skopiowany do `/usr/share/indi/drivers/`
> **nie wystarcza** — KStars/Ekos czyta monolityczny `drivers.xml`.

### 4.2 Konfiguracja adresu kontrolera

#### a) Wartości domyślne (zmienne środowiskowe)

Driver inicjalizuje host/port gRPC ze **zmiennych środowiskowych** przy starcie ([`astro_mount_driver.cpp`](../../indi/astro_mount_driver.cpp:13)):

| Zmienna | Domyślnie | Opis |
|---------|-----------|------|
| `GRPC_HOST` | `localhost` | Host kontrolera gRPC |
| `GRPC_PORT` | `50051` | Port kontrolera gRPC |

```bash
export GRPC_HOST=192.168.1.100
export GRPC_PORT=50051
indiserver astro_mount_indi_driver
```

#### b) Konfiguracja przez UI (właściwości INDI)

Od poprawki „konfiguracja INDI z UI" driver definiuje **właściwości edytowalne w kliencie INDI** (KStars/Ekos/INDI Control Panel), widoczne od razu po załadowaniu (nie wymagają połączenia):

| Właściwość | Typ | Znaczenie |
|------------|-----|-----------|
| **GRPC_CONNECTION** (HOST, PORT) | Text (IP_RW) | Host i port kontrolera gRPC |
| **GRPC_TLS** (ENABLE / DISABLE) | Switch | Włącza TLS/SSL dla połączenia gRPC |
| **GRPC_CONNECTION_STATUS** | Text (IP_RO) | Status połączenia („Connected to host:port” / „Not connected”) |

Ustawienia wpisuje się w **Connection tab** klienta INDI. Zmiany zapisują `m_grpcHost`/`m_grpcPort`/`m_grpcUseSsl` i są stosowane przy następnym **Connect** ([`applyConnectionConfig()`](../../indi/astro_mount_driver.cpp:836) przebudowuje klienta gRPC przed `m_grpc->connect()`).

### 4.3 Uruchomienie

Driver eksportuje symbole loaderowe (`ISGetProperties`, `ISNewSwitch`, …) — uruchamia się go **przez indiserver**:

```bash
# lokalnie, z driverem w PATH lub ścieżce:
indiserver -v astro_mount_indi_driver

# jeśli zainstalowany w katalogu driverów INDI:
indiserver -v astro_mount_indi_driver
```

### 4.4 Połączenie z klienta (KStars / Ekos)

#### Krok 1 — rejestracja drivera w KStars/Ekos (jednorazowo)

KStars/Ekos pokazuje w profilu tylko driver'y wpisane w `/usr/share/indi/drivers.xml`.
Jeśli w zakładce **Mount** widzisz tylko **„Find telescope”**, dodaj wpis (raz):

```bash
sudo python3 - <<'EOF'
p = '/usr/share/indi/drivers.xml'
s = open(p).read()
entry = '''        <device label="AstroMount" manufacturer="AstroMountController">
            <driver name="AstroMount">astro_mount_indi_driver</driver>
            <version>2.0</version>
        </device>
'''
if 'astro_mount_indi_driver' not in s:
    s = s.replace('<devGroup group="Telescopes">',
                  '<devGroup group="Telescopes">\n' + entry, 1)
    open(p, 'w').write(s)
    print('OK')
else:
    print('już istnieje')
EOF
```

Po zmianie zrestartuj KStars/Ekos i indiserver.

#### Krok 2 — profil Ekos

1. KStars → **Ekos** → **Profile Editor**.
2. Utwórz/edytuj profil i w sekcji **Mount** wybierz **AstroMount**.
3. Zapisz profil i kliknij **Start INDI** (indiserver uruchomi drivera).

#### Krok 3 — uruchom kontroler gRPC

Driver to tylko „cienki” mostek — logika działa w kontrolerze, który musi nasłuchiwać:

```bash
# realny sprzęt:
./build/bin/astro_mount_controller config/mount/default.json
# test bez sprzętu (HAL symulowany):
./build/bin/astro_mount_controller config/mount/emulation.json
```

Zweryfikuj: `grpc_cli call localhost:50051 CheckHealth "service: 'mount_controller'"`.

#### Krok 4 — połącz

1. W Ekos (zakładka **Mount**) kliknij **Connect**.
2. Sprawdź w panelu INDI `GRPC_CONNECTION_STATUS` — musi pokazać `Connected to <host>:<port>`.
3. Po połączeniu pojawią się właściwości `EQUATORIAL_EOD_COORD`, `ON_COORD_SET`, `TELESCOPE_MOTION_NS/WE`, `TELESCOPE_PARK` itd.

> Bez udanego `Connect()` (kontroler gRPC nieosiągalny) właściwości sterujące nie są definiowane i KStars nie pokaże GoTo.

#### Krok 5 — GoTo do obiektu

- **Mapa nieba:** kliknij prawym przyciskiem na obiekt → **GoTo** / **Slew to object**.
- **Ekos → Mount:** wpisz RA/Dec (lub wybierz cel) i kliknij **GoTo**; montaż musi być **Unparked** i w stanie IDLE/TRACKING.
- **Ręcznie (INDI Control Panel):** `ON_COORD_SET = SLEW`, wpisz RA/Dec w `EQUATORIAL_EOD_COORD` (JNow).

#### Krok 6 — logowanie diagnostyczne

Driver ma przełącznik **DEBUG** (grupa `Options`). Włącz go, aby otrzymywać szczegółowe logi
(`ISNewNumber/Switch/Text`, poll stanu, RA/Dec/LST/Alt/Az, korekcje guidera, pomiary bootstrap).
Logi INFO/ERROR są widoczne zawsze; logi DEBUG tylko po włączeniu DEBUG.

### 4.5 Dostępne funkcje INDI

| Funkcja | Gdzie w INDI | RPC na kontrolerze |
|---------|--------------|--------------------|
| **Goto (RA/Dec)** | `EQUATORIAL_EOD_COORD` | `SlewToCoordinates` |
| **Goto (J2000)** | `EQUATORIAL_J2000` (RW) | `SlewToCoordinates` (po precesji J2000→JNow) |
| **Goto (Alt/Az)** | `HORIZONTAL_COORD` | `SlewToHorizontal` |
| **Sync** | `EQUATORIAL_EOD_COORD` | `AddBootstrapMeasurement` + `RunBootstrapCalibration` (ignored while auto-bootstrap is active) |
| **MoveNS / MoveWE** | `TELESCOPE_MOTION_NS/WE` | `ControlAxis` (velocity) / `StopAxis` |
| **Abort** | `TELESCOPE_ABORT_MOTION` | `Stop` |
| **Park / Unpark** | `TELESCOPE_PARK` | `Park` / `Unpark` |
| **Meridian flip** | `Flip()` (klient INDI) | `ExecuteMeridianFlip` |
| **Prowadzenie impulsowe** | `GuideNSNP` / `GuideWENP` | `SendGuiderCorrection` |
| **Śledzenie (tryb/tempo)** | `TELESCOPE_TRACK_MODE/RATE/STATE` | `TrackObject` (z `tracking_mode` i `custom_track_rate_*`) |
| **Bootstrap** | `BOOTSTRAP_CALIBRATION` (RUN/CLEAR/STATUS) | `AddBootstrapMeasurement`, `RunBootstrapCalibration`, `GetBootstrapStatus` |
| **Auto-bootstrap** | `AUTO_BOOTSTRAP` (RUN/STATUS) | `RunAutomaticBootstrap`, `GetAutoBootstrapStatus` |

> **Uwaga (korekta przez INDI podczas auto-bootstrapu):** gdy sesja auto-bootstrapu
> prowadzona przez Web UI jest aktywna, sterownik INDI wykrywa flagę
> `ControllerState.auto_bootstrap_active` i **ignoruje** `Sync` oraz ręczne
> `BOOTSTRAP_CALIBRATION` (zwraca sukces, ale nie dodaje pomiaru ani nie uruchamia
> kalibracji). Wycentrowany montaż jest i tak zapisywany przez przycisk
> **Potwierdź Pomiar** w Web UI, który odczytuje aktualną pozycję osi. Zapobiega
> to dokładaniu zdublowanych pomiarów i kalibracji w połowie sesji.
| **TPOINT status** | `TPOINT_STATUS` (read-only) | z `GetState().tpoint_params` |
| **TPOINT kalibracja** | `TPOINT_CALIBRATION` (RUN/CLEAR/STATUS) | `AddTPointMeasurement`, `RunTPointCalibration`, `ClearTPointMeasurements`, `GetTPointParameters` |
| **Enkodery** | `ENCODERS` (ENABLE/DISABLE) | `EnableEncoders` / `DisableEncoders` |
| **Home (referencja)** | `HOME` (SET_REFERENCE) | `Home` |
| **Emergency stop** | `EMERGENCY_STOP` (TRIGGER) | `EmergencyStop` |
| **Zapis/odczyt stanu** | `CONTROLLER_STATE` (SAVE/LOAD) | `SaveState` / `LoadState` |
| **Gamepad** | `GAMEPAD` (START/STOP) | `StartGamepad` / `StopGamepad` |
| **LX200** | `LX200` (START/STOP) | `StartLx200` / `StopLx200` |
| **Stan/awaria** | `MOUNT_STATUS` (read-only, IPS_ALERT przy ERROR) | z `GetState().status` |
| **Environment** | `ENVIRONMENT` (temp/ciśnienie/wilgotność) | z `GetState()` |
| **Lokalizacja** | `GEOGRAPHIC_COORD` | `GetConfiguration`/`UpdateConfiguration` |
| **Czas** | `TIME_UTC` (uwzględniany w LST i konwersjach) | — (kontroler używa czasu systemowego) |

Stan odpytywany co ~1 s (`TimerHit` → `GetState`); RA/Dec przeliczane z pozycji montażu (LST w [`IndiPropertyMapper`](../../indi/IndiPropertyMapper.cpp)).
Szczegółowe logi diagnostyczne: przełącznik **DEBUG** (grupa `Options`).

---

## 5. ASCOM — budowa, konfiguracja, użycie

### 5.1 Budowa

Plik projektu: [`AstroMountTelescope.csproj`](../../ascom/AstroMountTelescope.csproj) (target `net48`).

```bash
# Linux/macOS lub Windows — build + paczka (dist/AstroMountTelescope-Release.zip)
./scripts/build_ascom.sh

# albo bezpośrednio (wynik: ascom/bin/Release/net48/)
cd ascom && dotnet build -c Release
```

Efekt: `ascom/bin/Release/net48/AstroMountTelescope.dll` wraz z zależnościami
(`Grpc.Core.dll`, `Google.Protobuf.dll`, `ASCOM.DeviceInterfaces.dll`, natywne
`grpc_csharp_ext.*.dll`). Na Windows kopiuj **cały** katalog `net48`, nie tylko DLL.

### 5.2 Instalacja i rejestracja (Windows)

**Wymagania:** Windows 10/11, .NET Framework 4.8, ASCOM Platform 6.6+,
uruchomiony `astro_mount_controller` oraz dostęp sieciowy do TCP `50051`.

**Najprościej — instalator GUI** `dist/AstroMountAscomSetup.exe` (payload
sterownika wbudowany w EXE, bez osobnego katalogu `net48`):

1. Skopiuj `AstroMountAscomSetup.exe` na Windows i uruchom (UAC poprosi o uprawnienia).
2. Wybierz katalog (domyślnie `C:\Program Files\AstroMount`) i kliknij **Zainstaluj**.
3. Instalator zamyka klienty ASCOM, rozpakowuje sterownik, odblokowuje pliki,
   rejestruje DLL przez `RegAsm` (32/64-bit), dodaje wpis profilu ASCOM i pokazuje CLSID/`CodeBase`.

Instalator buduje się przez [`scripts/build_ascom_installer.sh`](../../scripts/build_ascom_installer.sh)
(Linux/macOS), `build_ascom_installer.ps1` (PowerShell) albo `build_ascom_installer.bat` (CMD).

**Alternatywnie — instalator PowerShell** [`scripts/install_ascom.ps1`](../../scripts/install_ascom.ps1)
(uruchom `install_ascom.cmd` jako administrator; obsługuje `-AutoNewInstallDir` i `-InstallDir`).

**Ręcznie:**

1. Skopiuj **cały katalog** `ascom/bin/Release/net48` na Windows, np. do
   `C:\Program Files\AstroMount\`. Sterownik ładuje zależności z tego samego
   katalogu, więc nie kopiuj tylko samego `AstroMountTelescope.dll`.
2. Zarejestruj bibliotekę COM (wiersz poleceń **jako administrator**) — dla klientów
   64- i 32-bitowych:
   ```bat
   C:\Windows\Microsoft.NET\Framework64\v4.0.30319\RegAsm.exe /codebase "C:\Program Files\AstroMount\AstroMountTelescope.dll"
   C:\Windows\Microsoft.NET\Framework\v4.0.30319\RegAsm.exe /codebase "C:\Program Files\AstroMount\AstroMountTelescope.dll"
   ```
3. Dodaj wpis do profilu ASCOM, aby sterownik pojawił się w chooserze (32-bitowy
   PowerShell, bo ASCOM Platform 6 używa 32-bitowego profilu):
   ```powershell
   $p = New-Object -ComObject ASCOM.Utilities.Profile
   $p.DeviceType = 'Telescope'
   $p.Register('AstroMount.Telescope', 'AstroMount Telescope Controller')
   ```
4. Uruchom klienta ASCOM — na liście teleskopów wybierz
   **„AstroMount Telescope Controller”** (ProgId `AstroMount.Telescope`), otwórz
   **Setup**, ustaw host/port i kliknij **Test Connection**.

> Jeśli port kontrolera jest filtrowany, zezwól na TCP `50051` w zaporze
> Windows/na hoście kontrolera.

> Pełny opis instalacji, odinstalowania, blokad DLL i rozwiązywania problemów:
> [`ascom_instalacja_konfiguracja.md`](ascom_instalacja_konfiguracja.md).

### 5.3 Konfiguracja przez UI (okno Setup)

Od poprawki N13 driver ma **własne okno konfiguracyjne** (Windows Forms, [`SetupDialog.cs`](../../ascom/SetupDialog.cs)) z trzema zakładkami:

| Zakładka | Zawartość |
|----------|-----------|
| **Connection** | gRPC Host, Port, Use TLS (SSL), **Test Connection** |
| **Controller** | Konfiguracja kontrolera w formacie `key=value`, **Refresh** / **Apply** |
| **Maintenance** | Bootstrap, TPOINT, Home, Clear errors, Emergency stop, Gamepad, LX200, Encoders |

1. W aplikacji ASCOM (NINA, SGP, MaxIm, SkyX, ASCOM Device Hub): wybierz **AstroMount Telescope Controller**.
2. Kliknij **Setup** (otwiera `ActionSetup()` → `SetupDialog`).
3. Na zakładce **Connection** ustaw host/port i TLS — **Test Connection** sprawdzi `CheckHealth`.
4. **OK** — zapis konfiguracji i przebudowa klienta gRPC.

### 5.4 Konfiguracja przez connection string

Równoważnie (np. w chooserze ASCOM) można ustawić connection string w formacie:

```
host=192.168.1.100;port=50051
```

Opcjonalne pola: `ssl=1` (lub `tls=1`) włącza TLS.

### 5.5 Połączenie i sterowanie

1. **Connect** — driver tworzy kanał gRPC, weryfikuje `CheckHealth` i uruchamia `StateCache` (odpytywanie `GetState()` co 1 s).
2. Sterowanie (interfejs `ITelescopeV3`):

| Funkcja | Właściwość/metoda ASCOM |
|---------|--------------------------|
| **Goto** | `SlewToCoordinatesAsync(ra, dec)` / `SlewToTargetAsync` |
| **Sync** | `SyncToCoordinates(ra, dec)` |
| **Abort** | `AbortSlew()` |
| **Park / Unpark** | `Park()` / `Unpark()` |
| **Prowadzenie** | `PulseGuide(direction, durationMs)` |
| **Pozycja** | `RightAscension`, `Declination` (z cache) |
| **Stan** | `Slewing`, `Tracking`, `SideOfPier` |
| **Alt/Az** | `SlewToAltAz(alt, az)` |
| **Lokalizacja** | `SiteLatitude`, `SiteLongitude`, `SiteElevation` |

### 5.6 Akcje zarządzania (`Action()`)

Driver udostępnia `Action(name, parameters)` odwzorowujące właściwości zarządzania
z drivera INDI: `config_get`, `config_set`, `status_get`, `axis_status`,
`bootstrap_status` / `bootstrap_run` / `bootstrap_clear` / `bootstrap_mode`,
`tpoint_status` / `tpoint_run` / `tpoint_clear`, `gamepad_start` / `gamepad_stop`,
`lx200_start` / `lx200_stop`, `encoders_enable` / `encoders_disable`, `home`,
`emergency_stop`, `clear_errors`, `stop` / `park` / `unpark`, `save_state` /
`load_state`, `temperature` / `pressure` / `humidity`, `tracking_rate_ra` /
`tracking_rate_dec`, `guider_status` oraz `derotator_status`.
Pełna lista i przykłady: [`ascom_instalacja_konfiguracja.md`](ascom_instalacja_konfiguracja.md#43-zarządzanie-konfiguracją-i-kalibracją).

---

## 6. Mapowanie funkcji

| Funkcja | gRPC RPC | INDI | ASCOM |
|---------|----------|------|-------|
| Slew RA/Dec | `SlewToCoordinates` | Goto | `SlewToCoordinatesAsync` |
| Slew Alt/Az | `SlewToHorizontal` | — | `SlewToAltAz` |
| Sync / bootstrap | `AddBootstrapMeasurement`+`RunBootstrapCalibration` | Sync / BOOTSTRAP | `SyncToCoordinates` |
| Stop / Abort | `Stop` | Abort | `AbortSlew` |
| Park | `Park` | Park | `Park` |
| Unpark | `Unpark` | Unpark | `Unpark` |
| Ruch osi | `ControlAxis` | MoveNS/MoveWE | — (Faza 3) |
| Prowadzenie | `PulseGuide` (guider) | — | `PulseGuide` |
| Pozycja | `GetState` | `EQUATORIAL_EOD_COORD` | `RightAscension`/`Declination` |
| Konfiguracja | `GetConfiguration`/`UpdateConfiguration` | `UpdateLocation` | `SiteLatitude/...` |

---

## 7. Troubleshooting

### INDI
- **`CMake Error: find_package(INDI)` / „Could not find INDIConfig.cmake”:** INDI nie jest zainstalowane. Driver wykrywa INDI przez **pkg-config** (`libindi.pc`) z fallbackiem na `find_package(INDI)` — po instalacji pakietu konfiguracja przechodzi:
  ```bash
  sudo apt install libindi-dev
  pkg-config --modversion libindi   # musi zwrócić wersję
  ```
  Jeśli INDI jest zainstalowane gdzie indziej: `cmake .. -DCMAKE_PREFIX_PATH=/sciezka/do/indi`.
- **Connect nie działa / brak połączenia gRPC:** upewnij się, że driver jest zbudowany z poprawką `Connect()` (N12) i że kontroler działa. Sprawdź `GRPC_HOST`/`GRPC_PORT` lub właściwości `GRPC_CONNECTION` w UI.
- **Brak drivera na liście w KStars:** `sudo cmake --install build` w katalogu `indi`, potem restart indiserver; sprawdź `indiserver -v` (verbose).
- **Brak INDI SDK przy budowie:** zainstaluj `libindi-dev`; `pkg-config --modversion libindi` musi zwrócić wersję.
- **Pozycja się nie odświeża:** sprawdź logi drivera (`LOG_ERROR` przy `pollController`); możliwy problem z dostępnością portu lub odrzuconym połączeniem.

### ASCOM
- **`regasm` nie znaleziony:** użyj Developer Command Prompt dla Visual Studio, albo pełnej ścieżki `C:\Windows\Microsoft.NET\Framework64\v4.0.30319\regasm.exe` (64-bit) / `...\Framework\...` (32-bit).
- **Driver nie pojawia się w chooserze:** sprawdź rejestrację COM (`HKCR\AstroMount.Telescope\CLSID`), wpis profilu `HKLM\SOFTWARE\WOW6432Node\ASCOM\Telescope Drivers\AstroMount.Telescope` oraz czy `dotnet build -c Release` się udał (wymagane NuGet: ASCOM.DeviceInterfaces, Grpc.Core, Google.Protobuf).
- **`REGDB_E_CLASSNOTREG` przy tworzeniu obiektu:** niezgodna bitność — zarejestruj DLL regasm z tego samego zestawu (`Framework`/`Framework64`), co klient ASCOM.
- **Test Connection nie przechodzi:** sprawdź host/port, TLS oraz czy kontroler gRPC nasłuchuje (gRPC `CheckHealth`).
- **TLS:** `ssl=1` wymaga kontrolera skonfigurowanego z certyfikatami (`certs/`) i `ENABLE_SSL=true` w proxy/kontrolerze; domyślnie użyj `ssl=0`.
- **Linux/Mono:** rejestracja COM niedostępna — użyj na Windows lub przez ASCOM Remote/Alpaca.

---

## 8. Pliki kluczowe

- **INDI:** [`indi/astro_mount_driver.cpp`](../../indi/astro_mount_driver.cpp), [`indi/astro_mount_driver.h`](../../indi/astro_mount_driver.h), [`indi/MountGrpcClient.cpp`](../../indi/MountGrpcClient.cpp), [`indi/IndiPropertyMapper.cpp`](../../indi/IndiPropertyMapper.cpp), [`indi/CMakeLists.txt`](../../indi/CMakeLists.txt)
- **ASCOM:** [`ascom/AstroMountTelescope.cs`](../../ascom/AstroMountTelescope.cs), [`ascom/SetupDialog.cs`](../../ascom/SetupDialog.cs), [`ascom/GrpcClient.cs`](../../ascom/GrpcClient.cs), [`ascom/StateCache.cs`](../../ascom/StateCache.cs), [`ascom/ConversionHelper.cs`](../../ascom/ConversionHelper.cs), [`ascom/AstroMountTelescope.csproj`](../../ascom/AstroMountTelescope.csproj)
- **Wspólne:** [`proto/mount_controller.proto`](../../proto/mount_controller.proto), [`src/main.cpp`](../../src/main.cpp) (hosting gRPC 50051)

---

## 9. Sterownik INDI CCD (astro_mount_ccd)

Obok sterownika montażu dostępny jest **sterownik INDI CCD** — [`indi/astro_mount_ccd.cpp`](../../indi/astro_mount_ccd.cpp).
Łączy się przez gRPC z usługą `CameraService` (hostowaną w-procesie na porcie `50051`) i wystawia kamerę
klientom INDI (KStars/Ekos) jako standardowe urządzenie CCD.

### Wymagania dodatkowe

- **cfitsio** — nagłówek `<fitsio.h>` jest wymagany przez INDI `indiccd.h`:
  ```bash
  # Debian/Ubuntu
  sudo apt install libcfitsio-dev
  # openSUSE
  sudo zypper install cfitsio-devel
  ```
- Sterownik INDI SDK (jak dla montażu) oraz gRPC/protobuf.

### Budowa

```bash
cmake -S indi -B indi/build
cmake --build indi/build -j"$(nproc)"
```

Budowa tworzy dodatkowo binarkę `astro_mount_ccd` (cel CMake `astro_mount_ccd`).

### Instalacja i rejestracja

```bash
sudo cmake --install indi/build
```

Instaluje binarkę do `/usr/bin`, plik [`astro_mount_ccd.xml`](../../indi/astro_mount_ccd.xml) do
`/usr/share/indi` oraz idempotentnie rejestruje urządzenie **„AstroMount CCD”** w grupie `CCDs`
pliku `/usr/share/indi/drivers.xml` (patrz [`register_driver.cmake.in`](../../indi/register_driver.cmake.in)).

### Konfiguracja i użycie

- Endpoint gRPC: zmienne środowiskowe `GRPC_HOST` / `GRPC_PORT` (domyślnie `localhost:50051`).
- W profilu KStars/Ekos dodaj **CCD** → „AstroMount CCD”.
- Po połączeniu sterownik pobiera parametry czujnika (`GetCameraInfo`) i wystawia właściwości CCD:
  ekspozycja, binning, subframe, frame type, upload, temperatura, `CCD_GAIN`, `CCD_OFFSET`,
  `FILTER_SLOT` / `FILTER_NAME`.

> Domyślnie `CameraService` używa kamery **symulowanej** („Simulated Camera”). Po włączeniu
> mostu INDI (sekcja poniżej) sterownik odbiera obraz z rzeczywistej kamery INDI
> (np. PlayerOne/ZWO/QHY) przez `indiserver`.

Instrukcja dla openSUSE (pełny proces instalacji) znajduje się w
[`docs/pl/instalacja_opensuse.md`](instalacja_opensuse.md).

### Most INDI → gRPC (sterowanie rzeczywistą kamerą z kontrolera)

`CameraService` może sterować **rzeczywistą kamerą INDI** (np. PlayerOne
`indi_playerone`, ZWO `indi_asi`) jako klient indiserver. Gdy most jest włączony,
zakładka Camera Control, plate-solver i sekwencer działają na prawdziwym obrazie
zamiast na symulacji.

Włączenie — zmienne środowiskowe kontrolera (`astro_mount_controller`):

```bash
CAMERA_INDI_DEVICE="PlayerOne"    # nazwa urządzenia INDI (wymagane, włącza most)
CAMERA_INDI_HOST="localhost"      # host indiserver (domyślnie localhost)
CAMERA_INDI_PORT=7624             # port indiserver (domyślnie 7624)
```

Przykład uruchomienia:

```bash
# 1. indiserver z driverem kamery (osobny proces)
indiserver indi_playerone

# 2. kontroler z mostem kamery
CAMERA_INDI_DEVICE="PlayerOne" ./build/bin/astro_mount_controller config/mount/default.json
```

Bez `CAMERA_INDI_DEVICE` kontroler pozostaje przy symulowanej kamerze.
Implementacja mostu: [`camera/indi_camera_client.cpp`](../../camera/indi_camera_client.cpp)
(klient `INDI::BaseClient`) oraz [`CameraServiceImpl`](../../camera/src/camera_service_impl.cpp)
(przekierowanie ekspozycji/filtra/chłodzenia do INDI). Budowa kontrolera wymaga
teraz pakietu `libindi` (wykrywany przez pkg-config).
