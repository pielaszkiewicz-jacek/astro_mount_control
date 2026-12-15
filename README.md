# Astronomical Mount Controller

[![Build Status](https://img.shields.io/badge/build-passing-brightgreen.svg)](.)
[![Tests](https://img.shields.io/badge/tests-24%2F24%20passing-brightgreen.svg)](tests/)
[![C++](https://img.shields.io/badge/C%2B%2B-17-blue.svg)](https://isocpp.org/)
[![C#](https://img.shields.io/badge/C%23-ASCOM%20Driver-green.svg)](https://ascom-standards.org/)
[![INDI](https://img.shields.io/badge/INDI-2.0%2B-orange.svg)](https://indilib.org/)
[![gRPC](https://img.shields.io/badge/gRPC-1.60%2B-blue.svg)](https://grpc.io/)
[![License](https://img.shields.io/badge/license-MIT-green.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/platform-Linux%20%7C%20ARM-lightgrey.svg)](docs/en/installation.md)

A high-precision astronomical mount controller with sub-arcsecond tracking accuracy, TPOINT model calibration, extended Kalman filter, CANopen/CiA 402 hardware interface, and complete gRPC API for remote operation. Includes native **ASCOM** (C#) telescope and **INDI** (C++) telescope + CCD camera drivers for seamless integration with astronomy software ecosystems.

---

## Features

### 🎯 Precision Tracking
- **Sub-arcsecond tracking** accuracy with real-time corrections
- **TPOINT model** (21+ parameters) for mount geometry error compensation
- **Extended Kalman filter** for continuous state estimation and calibration
- **Automatic meridian flip** with configurable hysteresis and delay
- **3-zone soft limit system** with warning, deceleration, and hard-stop zones

### 🧭 Mount Types & Unified Kinematics
- **EQUATORIAL**, **ALT_AZ** and **CASUAL** (arbitrary quaternion-oriented) mount support
- **Unified tracking engine** — [`MountKinematics`](include/core/mount_kinematics.h) computes position-dependent rates for all mount types (equatorial is the constant-Jacobian special case)
- **Tracking command selector** (`mount.tracking_mode`: `auto` / `position` / `velocity`)
- **Pier-side aware Dec folding** and multi-turn target resolution ([`mount_coordinates.h`](include/core/mount_coordinates.h))
- **Shared sidereal-time source** for controller and INDI driver ([`sidereal_time.h`](include/core/sidereal_time.h))

### 🔄 Coordinate Systems & Corrections
- **Full astronomical correction chain**: precession, nutation, aberration, light-time, gravitational deflection
- **Atmospheric refraction** (Saastamoinen model + Saemundsson formula)
- **Field rotation compensation** for Alt-Az mounts with configurable derotator
- **Equatorial ↔ Hour Angle ↔ Horizontal** transformations

### ⚙️ Hardware Abstraction
- **CANopen/CiA 402** interface for industrial servo/stepper drives
- **MF7025v2 (LingKong BLDC)** — proprietary CAN protocol V2.36, fully stabilized (thread-safe, dead-node detection, error logging)
- **Serial HAL** — RS-232/485 Modbus RTU with CRC16 and connection monitoring
- **Ethernet HAL** — Modbus TCP with configurable retry
- **Gamepad HAL** — Linux evdev joystick with hotplug, speed presets, mock-testable
- **Simulated HAL** — for testing and development (no hardware required)
- **Extensible HAL architecture** supporting custom implementations
- **Absolute and incremental encoder** support

### 🌐 Remote Control & Integration
- **Complete gRPC API** for remote operation from any language
- **Python and C++ client libraries** with full examples
- **Object database** (SQLite + gRPC) for astronomical catalog management
- **Ephemeris tracking** for comets, asteroids, and satellites
- **Autoguider integration** (PHD2, Ekos, ASCOM-compatible)
- **ASCOM Telescope Driver** (C#, ITelescopeV3) — MoveAxis, PulseGuide, Park, TPOINT status, environmental queries, plus a GUI/PowerShell installer and an `Action()` management API (config, bootstrap, TPOINT, home, gamepad, LX200, encoders, emergency stop)
- **INDI Telescope Driver** (C++) — full Ekos/KStars integration with TPOINT_STATUS, environment, MoveNS/MoveWE
- **INDI Camera (CCD) Driver** (C++) — exposures, cooling, filter wheel via gRPC CameraService
- **Derotator** — exposed via the in-process `DerotatorService`; no separate ASCOM/INDI rotator driver ships in this repository

### 🧩 Hybrid Service Architecture (in-process on :50051, external services config-gated)
- **In-process subsystems** (hosted inside `astro_mount_controller`, all served on the unified gRPC port **50051**):
  - **Dome** ([`dome/`](dome/)) — dome control on the unified port **50051**, auto-sync with mount azimuth (fed in-process via `setMountAzimuth()`)
  - **Derotator** ([`derotator/`](derotator/)) — field derotation on the unified port **50051**, receives mount position updates in-process via `setMountPosition()`
  - **Focuser** ([`focuser/`](focuser/)) — focuser control and auto-focus on the unified port **50051**
  - **Camera** ([`camera/`](camera/)) — INDI bridge to `indiserver` (ZWO/QHY/PlayerOne), exposures, cooling, filter wheel on the unified port **50051**
  - **ST4 Guider** ([`st4guider/`](st4guider/)) — PHD2 autoguiding on the unified port **50051**
  - **PEC** ([`pec/`](pec/)) — periodic error correction on the unified port **50051**
  - **Pulley** ([`pulley/`](pulley/)) — simulated linear actuator on the unified port **50051**
  - **PID Calibration** ([`pidcal/`](pidcal/)) — PID loop tuning on the unified port **50051**
  - **Notifications** ([`src/notifications/`](src/notifications/)) — email/webhook/MQTT/log channels on the unified port **50051**
- **Stand-alone services** (separate processes):
  - **Weather service** ([`weather/`](weather/)) — gRPC weather monitoring on port **50055**, rain/wind/cloud sensors, OpenWeatherMap/Weather.gov/IMGW API sources, auto-park on dangerous conditions, notification engine integration
  - **GPS service** ([`gps/`](gps/)) — standalone gRPC GPS receiver service on port **50059** (NMEA serial or simulated), independent of the weather service
  - **Power service** ([`power/`](power/)) — gRPC power management on port **50056**, battery voltage/current monitoring, low-battery auto-park
  - **Sequencer** ([`sequencer/`](sequencer/)) — observation plans on port **50057**
  - **Object database** ([`db/`](db/)) — SQLite catalog on port **50052**
- **Configuration:** in-process subsystems are controlled via `ExternalIntegrationConfig` in `config/mount/default.json` (dome/derotator/focuser/ST4/PEC are `"enabled": false` by default; camera/pulley/PID/notifications are always hosted). Weather, GPS, power, sequencer and object database are separate processes.

### 🛡️ Safety & Reliability
- **11 NaN/Inf propagation guards** in tracking loop
- **Watchdog timer** — 5s iteration timeout → automatic ERROR state
- **CAN dead-node detection** — 5 consecutive failures → emergency stop (MF7025v2)
- **Thread-safe design** — shared_mutex + atomic flags + re-entrancy guard
- **~340 unit/integration tests** covering edge cases, concurrency, invalid inputs
- **State machine** with safe transitions and error recovery
- **Configurable logging** with rotation and multiple levels
- **Systemd service** integration for headless operation
- **SSL/TLS** support for secure gRPC connections

---

## Quick Start

### Prerequisites
- Linux (Ubuntu 22.04+, Debian 12+, RHEL 9+, or any distribution with C++17 support)
- C++17 compiler (GCC 11+, Clang 14+)
- CMake 3.15+
- gRPC and Protocol Buffers
- SOFA library (included as submodule)

### Build & Run

```bash
# Clone
git clone https://github.com/your-org/astro-mount-controller.git
cd astro-mount-controller

# Configure and build with CMake presets (recommended: release/debug/relwithdebinfo)
cmake --preset release
cmake --build --preset release

# — or manually —
# mkdir build && cd build && cmake .. -DCMAKE_BUILD_TYPE=Release && make -j$(nproc)

# Run from the project root (simulated hardware by default)
./build/bin/astro_mount_controller

# Run tests
ctest --preset release -V
```

> On openSUSE, [`scripts/setup_opensuse.sh`](scripts/setup_opensuse.sh) installs
> all build dependencies (gRPC, protobuf, Eigen, SQLite, libcurl, OpenSSL, spdlog,
> GTest, INDI, canutils and optionally Node.js). See
> [`CMakePresets.json`](CMakePresets.json) for the available presets.

### Basic Python Client

```python
import grpc
from proto import mount_controller_pb2
from proto import mount_controller_pb2_grpc

# Connect to running controller
channel = grpc.insecure_channel('localhost:50051')
stub = mount_controller_pb2_grpc.MountControllerServiceStub(channel)

# Slew to M31 (Andromeda Galaxy)
from google.protobuf import empty_pb2
coords = mount_controller_pb2.Coordinates(ra=0.7117, dec=41.2692)
stub.SlewToCoordinates(coords)

# Monitor state
state = stub.GetState(empty_pb2.Empty())
print(f"Status: {state.status}, Position: axis1={state.current_position.axis1:.4f}°")
```

---

## Documentation

| Document | Description |
|----------|-------------|
| [`docs/en/index.md`](docs/en/index.md) | Full system overview, architecture, and feature guide |
| [`docs/en/architecture.md`](docs/en/architecture.md) | Detailed architecture with component descriptions and data flow |
| [`docs/en/installation.md`](docs/en/installation.md) | Installation for Ubuntu, Debian, RHEL, OpenSUSE, ARM/Raspberry Pi |
| [`docs/en/api.md`](docs/en/api.md) | Complete gRPC API reference |
| [`docs/en/api_examples.md`](docs/en/api_examples.md) | API usage examples in C++ and Python |
| [`docs/en/examples.md`](docs/en/examples.md) | Practical usage scenarios and tutorial |
| [`docs/en/mathematical_model.md`](docs/en/mathematical_model.md) | Mathematical models: TPOINT, Kalman filter, coordinate transforms |
| [`docs/en/hal_layer.md`](docs/en/hal_layer.md) | Hardware Abstraction Layer documentation |
| [`docs/en/data_flow.md`](docs/en/data_flow.md) | Data flow diagrams for all subsystems |
| [`docs/en/developer_onboarding.md`](docs/en/developer_onboarding.md) | Developer onboarding guide |
| [`docs/en/drivers.md`](docs/en/drivers.md) | INDI and ASCOM driver usage, build and feature mapping |
| [`docs/en/ascom_installation_configuration.md`](docs/en/ascom_installation_configuration.md) | ASCOM driver installation (GUI/PowerShell installers), COM registration and `Action()` management API |
| [`docs/pl/ascom_instalacja_konfiguracja.md`](docs/pl/ascom_instalacja_konfiguracja.md) | ASCOM driver — instalacja i konfiguracja (rejestracja COM, profil ASCOM) |
| [`docs/pl/integracja_indi_ascom.md`](docs/pl/integracja_indi_ascom.md) | Integracja INDI i ASCOM — budowa, konfiguracja, użycie |
| [`docs/pl/analiza_typow_montazu.md`](docs/pl/analiza_typow_montazu.md) | Mount types (EQUATORIAL/ALT_AZ/CASUAL) and unification analysis |
| [`docs/pl/wyznaczanie_predkosci_sledzenia.md`](docs/pl/wyznaczanie_predkosci_sledzenia.md) | Tracking-rate derivation and unified kinematics |
| [`docs/pl/propozycja_podzialu_watku_sledzenia.md`](docs/pl/propozycja_podzialu_watku_sledzenia.md) | Split tracking loop (calc + I/O threads) design |
| [`web.2/README.md`](web.2/README.md) | Web dashboard documentation (HTTP/JSON proxy + SPA) |
| [`docs/pl/`](docs/pl/) | Polish language documentation |

---

## Architecture Overview

The system follows a **hybrid architecture**: the mount controller is the central process and hosts the dome, derotator, focuser, camera, ST4 guider, PEC, pulley, PID calibration and notification subsystems **in-process**, while the weather, power, sequencer and object-database services run as independent processes communicating via gRPC.

```mermaid
flowchart TB
    %% Styles
    classDef client fill:#e1f5fe,stroke:#0288d1,stroke-width:2px
    classDef api fill:#e8f5e9,stroke:#388e3c,stroke-width:2px
    classDef core fill:#fff3e0,stroke:#f57c00,stroke-width:2px
    classDef model fill:#fce4ec,stroke:#d32f2f,stroke-width:2px
    classDef hal fill:#f3e5f5,stroke:#7b1fa2,stroke-width:2px
    classDef hw fill:#efebe9,stroke:#4e342e,stroke-width:2px
    classDef svc fill:#e0f2f1,stroke:#00796b,stroke-width:2px

    subgraph CLIENTS["Client Layer"]
        PY["Python Client<br/>(gRPC stub)"]
        CPP["C++ Client<br/>(gRPC stub)"]
        WEB["Web Dashboard<br/>(HTTP/JSON proxy)"]
    end

    subgraph INPROC["In-process subsystems (in astro_mount_controller, unified on :50051)"]
        DOME["DomeService<br/>Dome control"]
        DEROT["DerotatorService<br/>Field derotation"]
        FOCUSER["FocuserService<br/>Focuser control"]
        CAMERA["CameraService<br/>INDI bridge"]
        ST4["ST4GuiderService<br/>PHD2 guider"]
        PEC["PecService<br/>Periodic error"]
        PULLEY["PulleyService<br/>Linear actuator"]
        PIDCAL["PidCalibrationService<br/>PID tuning"]
        NOTIF["NotificationService<br/>Alerts"]
    end

    subgraph SVC["Stand-alone Services (config-gated, disabled by default)"]
        WEATHER["astro_weather_server<br/>:50055<br/>Weather monitoring"]
        POWER["astro_power_server<br/>:50056<br/>Power management"]
    end

    subgraph API["gRPC API Layer"]
        GRPC["MountControllerServiceImpl<br/>60+ RPC methods<br/>:50051"]
    end

    subgraph CORE["Mount Controller (main.cpp + controllers/)"]
        MC["MountController<br/>State Machine<br/>9 states"]
        MODELS["Embedded Models:"]
        TPOINT["TPOINT Model<br/>21 params / QR solver"]
        KF["Kalman Filter<br/>EKF / Joseph form"]
        EPHEM["Ephemeris Tracker<br/>Moving objects"]
        ASTRO["Astro Calculations<br/>SOFA transforms"]
        INPROCSVC["In-process subsystems:<br/>Dome / Derotator / Focuser / Camera<br/>ST4 / PEC / Pulley / PIDCal / Notifications"]
        CLIENTSVC["Integration Clients:<br/>WeatherClient / PowerStub"]
    end

    subgraph HAL["Hardware Abstraction Layer"]
        HAL_IF["HALInterface"]
        CAN_IMPL["CANopen (CiA 402)<br/>Servo drives"]
        MF_IMPL["MF7025v2 BLDC<br/>Proprietary CAN"]
        SIM_IMPL["Simulated<br/>Testing/Dev"]
        SERIAL_IMPL["Serial<br/>Modbus RTU/ASCII"]
        ETH_IMPL["Ethernet<br/>Modbus TCP"]
        GAMEPAD["Gamepad<br/>Joystick/manual"]
    end

    subgraph HW["Physical Hardware"]
        MOT["Motors<br/>Stepper / Servo"]
        ENC["Encoders<br/>Absolute / Incremental"]
        SENS["Sensors<br/>Temp / Pressure"]
    end

    CLIENTS -->|gRPC| GRPC
    GRPC --> MC
    MC --> HAL_IF
    MC --> CLIENTSVC
    MC --> INPROCSVC
    INPROCSVC --> INPROC
    CLIENTSVC -->|gRPC :50055| WEATHER
    CLIENTSVC -->|gRPC :50056| POWER
    HAL_IF --> CAN_IMPL
    HAL_IF --> SIM_IMPL
    HAL_IF --> SERIAL_IMPL
    HAL_IF --> ETH_IMPL
    CAN_IMPL --> HW

    class PY,CPP,WEB client
    class DOME,DEROT,FOCUSER,CAMERA,ST4,PEC,PULLEY,PIDCAL,NOTIF,WEATHER,POWER svc
    class GRPC api
    class MC,MODELS,INPROCSVC core
    class TPOINT,KF,EPHEM,ASTRO model
    class HAL_IF,CAN_IMPL,SIM_IMPL,SERIAL_IMPL,ETH_IMPL hal
    class MOT,ENC,SENS hw
```

**Key components:**
- [`src/controllers/mount_controller.cpp`](src/controllers/mount_controller.cpp) — Core controller with state machine, tracking loop, meridian flip, soft limits, and 11 NaN/Inf guards
- [`src/main.cpp`](src/main.cpp) — Orchestrates the main process: creates mount controller, gRPC server, hosts dome/derotator/focuser/camera/ST4/PEC/pulley/PID-calibration/notifications in-process, and creates optional weather/power external clients based on config
- [`src/api/grpc_server.cpp`](src/api/grpc_server.cpp) — gRPC server that registers the mount controller service plus all in-process subsystem services on the unified port 50051
- [`src/config/configuration.cpp`](src/config/configuration.cpp) — JSON-based configuration with 25+ field validations and external services section
- [`src/models/tpoint_model.cpp`](src/models/tpoint_model.cpp) — TPOINT pointing error model with QR decomposition solver
- [`src/models/kalman_filter.cpp`](src/models/kalman_filter.cpp) — Extended Kalman filter with Joseph form covariance update
- [`src/core/astronomical_calculations.cpp`](src/core/astronomical_calculations.cpp) — SOFA-based coordinate transforms and corrections
- [`include/core/mount_kinematics.h`](include/core/mount_kinematics.h) — Unified tracking-rate engine for EQUATORIAL/ALT_AZ/CASUAL
- [`include/core/mount_coordinates.h`](include/core/mount_coordinates.h) — Pier-side Dec folding and multi-turn target resolution
- [`include/core/sidereal_time.h`](include/core/sidereal_time.h) — Shared GMST/LST calculations
- [`proto/mount_controller.proto`](proto/mount_controller.proto) — gRPC service definition (60+ RPCs)
- [`dome/src/dome_service_impl.cpp`](dome/src/dome_service_impl.cpp) — In-process dome service (unified port 50051)
- [`derotator/src/derotator_service_impl.cpp`](derotator/src/derotator_service_impl.cpp) — In-process derotator service (unified port 50051)
- [`focuser/src/focuser_service_impl.cpp`](focuser/src/focuser_service_impl.cpp) — In-process focuser service (unified port 50051)
- [`camera/src/camera_service_impl.cpp`](camera/src/camera_service_impl.cpp) — In-process camera service (INDI bridge, unified port 50051)
- [`indi/astro_mount_ccd.cpp`](indi/astro_mount_ccd.cpp) — INDI CCD driver (Ekos/KStars) → CameraService
- [`include/controllers/weather_client.h`](include/controllers/weather_client.h) — Weather service gRPC client with auto-park on danger
- [`src/controllers/weather_client.cpp`](src/controllers/weather_client.cpp) — Weather polling loop, notification integration, auto-park callback

---

## Project Structure

```
├── ascom/             # ASCOM Telescope driver (C#, ITelescopeV3) + gRPC client
│   └── installer/         # GUI installer (AstroMountAscomSetup.exe, embedded payload)
├── config/            # JSON configuration files (organized by subsystem)
│   ├── mount/            # Mount HAL configs (default.json, canopen*.json, mf7025v2*.json, emulation.json, test_no_hardware.json)
│   ├── weather/          # weather_config.json (stand-alone service)
│   ├── power/            # power_config.json (stand-alone service)
│   ├── dome/             # dome_config.json (in-process subsystem)
│   ├── derotator/        # derotator_config.json (in-process subsystem)
│   ├── focuser/          # focuser_config.json (in-process subsystem)
│   ├── st4guider/        # st4_guider_config.json (in-process subsystem)
│   ├── pec/              # pec_config.json, pec_data.json (in-process subsystem)
│   ├── pidcal/           # pid_calibration_results.json (in-process subsystem)
│   ├── sequencer/        # sequencer_config.json (stand-alone service)
│   └── backup/           # archived config snapshots
├── db/                # Object database (SQLite + gRPC)
│   ├── proto/
│   ├── src/
│   └── include/
├── derotator/         # Derotator subsystem - in-process in mount controller (unified port 50051)
│   ├── proto/
│   ├── include/
│   └── src/
├── docs/              # Documentation (en + pl)
├── dome/              # Dome subsystem - in-process in mount controller (unified port 50051)
│   ├── proto/
│   ├── include/
│   └── src/
├── examples/          # Python and C++ examples
├── focuser/           # Focuser subsystem - in-process in mount controller (unified port 50051)
│   ├── include/
│   └── src/
├── camera/            # Camera subsystem - in-process INDI bridge (unified port 50051)
│   ├── include/
│   └── src/
├── st4guider/         # ST4 autoguider subsystem - in-process (unified port 50051)
├── pec/               # Periodic error correction subsystem - in-process (unified port 50051)
├── pulley/            # Simulated linear actuator subsystem - in-process (unified port 50051)
├── pidcal/            # PID calibration subsystem - in-process (unified port 50051)
├── include/           # C++ headers
│   ├── config/
│   ├── controllers/   # incl. weather_client.h, power_manager.h
│   ├── core/
│   ├── hal/
│   ├── logging/
│   ├── models/
│   ├── notifications/
│   └── weather/
├── indi/              # INDI Telescope + Camera (CCD) drivers (C++, Ekos/KStars)
├── lib/               # Bundled libraries (canopen_wrapper)
├── power/             # Stand-alone power management gRPC service (port 50056)
│   ├── include/
│   └── src/
├── proto/             # Shared gRPC protobuf definitions
│   ├── mount_controller.proto
│   ├── camera.proto, focuser.proto, notification.proto
│   ├── pec.proto, pid_calibration.proto, power.proto, pulley.proto
│   ├── sequencer.proto, st4_guider.proto, weather.proto
│   └── (dome/derotator protos live in their subsystem directories)
├── scripts/           # Build scripts + systemd service files
│   ├── astro-mount-controller.service
│   ├── astro-weather-server.service
│   └── astro-power-server.service
├── sofa/              # SOFA library (IAU standards)
├── src/               # C++ implementation
│   ├── api/
│   ├── config/
│   ├── controllers/   # incl. weather_client.cpp
│   ├── core/
│   ├── hal/
│   ├── logging/
│   ├── models/
│   ├── notifications/
│   └── weather/
├── tests/             # Test suites (24 test executables)
├── weather/           # Stand-alone weather monitoring gRPC service (port 50055)
├── gps/               # Stand-alone GPS receiver gRPC service (port 50059)
│   ├── include/
│   └── src/
├── web.2/             # Web UI 2.0 (TailAdmin shell + SPA) — default web dashboard
│   ├── proxy/
│   └── public/
└── web/               # Legacy web UI (Express proxy + SPA) — fallback
    ├── proxy/
    └── public/
```

---

## Test Status

All **24/24 test executables pass** with full NaN/Inf guard coverage.

| Test Suite | Status |
|------------|--------|
| `test_mount_controller` | ✅ State machine, tracking, NaN guards |
| `test_mount_kinematics` | ✅ Unified tracking rates (EQ/ALT_AZ/CASUAL) |
| `test_mount_coordinates` | ✅ Dec folding / pier-side resolution |
| `test_tpoint_model` | ✅ 17 test cases |
| `test_astronomical_calculations` | ✅ Full coverage |
| `test_configuration` | ✅ Validation tests |
| `test_kalman_filter` | ✅ State estimation |
| `test_focus_curve` | ✅ Focus curve fitting |
| `test_ephemeris_tracker` | ✅ Moving object tracking |
| `test_hal_integration` | ✅ HAL interface tests |
| `test_grpc_integration` | ✅ API server tests |
| `test_subarcsecond_accuracy` | ✅ Accuracy verification |
| `test_field_rotation_st4` | ✅ Field rotation / ST4 tests |
| `test_derotator` | ✅ Derotator control tests |
| `test_weather` | ✅ Weather service tests |
| `test_watchdog` | ✅ Watchdog timeout tests |
| `test_canopen_factory` | ✅ CANopen factory tests |
| `test_canopen_hal` | ✅ CANopen HAL tests |
| `test_canopen_wrapper` | ✅ CANopen wrapper tests |
| `test_config_monitor` | ✅ Config monitoring tests |
| `test_ethernet_hal` | ✅ Ethernet HAL tests |
| `test_gamepad_hal` | ✅ Gamepad HAL tests |
| `test_serial_hal` | ✅ Serial HAL tests |
| `test_logger` | ✅ Logger tests |

---

## Contributing

1. Read the [Developer Onboarding Guide](docs/en/developer_onboarding.md)
2. Check existing [Issues](https://github.com/your-org/astro-mount-controller/issues)
3. Fork the repository and create a feature branch
4. Write tests for new functionality
5. Submit a pull request

---

## License

[MIT License](LICENSE) — see LICENSE file for details.

---

## Support

- 📖 [Full Documentation](docs/en/index.md)
- 🐛 [Issue Tracker](https://github.com/your-org/astro-mount-controller/issues)
- 💬 [Discussion Forum](https://forum.astro-mount-controller.org)
- 📧 [Email](mailto:support@astro-mount-controller.org)
