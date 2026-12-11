# Astronomical Mount Controller Documentation

## Documentation Structure

```mermaid
flowchart TB
    classDef root fill:#37474f,stroke:#263238,stroke-width:3px,color:#ffffff
    classDef getting fill:#e3f2fd,stroke:#1565c0,stroke-width:2px,color:#0d47a1
    classDef coreDoc fill:#e8f5e9,stroke:#2e7d32,stroke-width:2px,color:#1b5e20
    classDef guide fill:#fff3e0,stroke:#e65100,stroke-width:2px,color:#bf360c
    classDef web fill:#fce4ec,stroke:#c62828,stroke-width:2px,color:#b71c1c

    README["📖 README.md<br/>Main entry point"]:::root
    
    subgraph START["🚀 Getting Started"]
        INTRO["📋 index.md<br/>Introduction & Features"]:::getting
        INSTALL["🔧 installation.md<br/>Build & Configuration"]:::getting
    end
    
    subgraph CORE["📚 Core Documentation"]
        ARCH["🏛️ architecture.md<br/>System Architecture"]:::coreDoc
        API["📡 api.md<br/>gRPC API Reference"]:::coreDoc
        MATH["🔢 mathematical_model.md<br/>Mathematical Models"]:::coreDoc
        HAL["🔌 hal_layer.md<br/>HAL Layer"]:::coreDoc
    end
    
    subgraph GUIDES["💡 Practical Guides"]
        EX["💻 examples.md<br/>Usage Examples"]:::guide
        APIEX["🧪 api_examples.md<br/>API Code Examples"]:::guide
        FLOW["📊 data_flow.md<br/>Data Flow Diagrams"]:::guide
    end
    
    subgraph CAN_DOCS["🔌 CAN Configuration"]
        CAN_OS["📄 can/can_u2c_config_opensuse.md<br/>openSUSE"]:::guide
        CAN_UB["📄 can/can_u2c_config_ubuntu_debian.md<br/>Ubuntu/Debian"]:::guide
        CAN_FED["📄 can/can_u2c_config_fedora.md<br/>Fedora/RHEL"]:::guide
        CAN_ARCH["📄 can/can_u2c_config_arch.md<br/>Arch Linux"]:::guide
    end
    
    subgraph WEB["🌐 Web Interface"]
        WDASH["🖥️ ../../web.2/README.md<br/>Web Dashboard Docs"]:::web
    end

    subgraph DRIVERS["🚗 Drivers & Integrations"]
        DRV["📄 drivers.md<br/>INDI + ASCOM"]:::guide
        ASCOM["📄 ascom_installation_configuration.md<br/>ASCOM install & config"]:::guide
    end

    README --> INTRO
    README --> INSTALL
    README --> ARCH
    README --> API
    README --> MATH
    README --> HAL
    README --> EX
    README --> APIEX
    README --> FLOW
    README --> DRV
    README --> ASCOM
    README --> CAN_OS
    README --> CAN_UB
    README --> CAN_FED
    README --> CAN_ARCH
    README --> WDASH
```

## Table of Contents

1. [Introduction](index.md) - System overview and key features
2. [System Architecture](architecture.md) - Detailed component descriptions and data flow
3. [API Documentation](api.md) - Complete gRPC API documentation with examples
4. [Installation and Configuration](installation.md) - System installation and configuration guide (includes CMake presets and openSUSE setup)
5. [INDI and ASCOM Drivers](drivers.md) - Build, configure and use the INDI and ASCOM drivers; feature mapping
6. [ASCOM Driver — Installation and Configuration](ascom_installation_configuration.md) - GUI/PowerShell installers, COM registration, ASCOM profile and `Action()` management API
7. [HAL Layer](hal_layer.md) - Hardware Abstraction Layer documentation
8. [Usage Examples](examples.md) - Practical examples in C++ and Python
9. [Object Database](api.md#object-database-api) - Astronomical object database (SQLite + gRPC)
10. [Web Dashboard](../../web.2/README.md) - Browser-based mount control interface (HTTP/JSON proxy + SPA)
11. [CAN Bus Configuration - openSUSE](can/can_u2c_config_opensuse.md) - CAN bus setup on openSUSE with U2C converter
12. [CAN Bus Configuration - Ubuntu/Debian](can/can_u2c_config_ubuntu_debian.md) - CAN bus setup on Ubuntu/Debian with U2C converter
13. [CAN Bus Configuration - Fedora/RHEL](can/can_u2c_config_fedora.md) - CAN bus setup on Fedora/RHEL/CentOS with U2C converter
14. [CAN Bus Configuration - Arch Linux](can/can_u2c_config_arch.md) - CAN bus setup on Arch Linux/Manjaro with U2C converter


## Quick Start

### Building from Source

```bash
# Clone repository
git clone https://github.com/your-org/astro-mount-controller.git
cd astro-mount-controller

# Build with CMake presets (recommended)
cmake --preset release
cmake --build --preset release

# — or manually —
# mkdir build && cd build && cmake .. -DCMAKE_BUILD_TYPE=Release && make -j$(nproc)

# Run (simulated HAL by default)
./build/bin/astro_mount_controller
```

> On openSUSE, [`scripts/setup_opensuse.sh`](../../scripts/setup_opensuse.sh) installs
> all build dependencies (gRPC, protobuf, Eigen, SQLite, libcurl, OpenSSL, spdlog,
> GTest, INDI, canutils and optionally Node.js). Available presets: `release`,
> `debug`, `relwithdebinfo` (see [`CMakePresets.json`](../../CMakePresets.json)).

### Basic Usage (Python)

```python
import grpc
from proto import mount_controller_pb2
from proto import mount_controller_pb2_grpc

# Connection
channel = grpc.insecure_channel('localhost:50051')
stub = mount_controller_pb2_grpc.MountControllerServiceStub(channel)

# Slew to Vega
coords = mount_controller_pb2.Coordinates(ra=18.6156, dec=38.7836)
stub.SlewToCoordinates(coords)
```

## Key Features

### Precise Tracking
- Sub-arcsecond tracking accuracy
- Automatic TPOINT calibration
- Extended Kalman filter for continuous calibration

### Web Interface
- Browser-based SPA with HTTP/JSON proxy (Node.js/Express)
- 6-tab interface: Status, Control, Settings, Calibration, Database, Tracking
- Real-time mount status with 1-second polling
- Full configuration management with import/export
- Object database with catalog presets (Messier, NGC, IC, HYG, Caldwell)
- Two-stage calibration (Bootstrap + TPOINT) with reference object search
- Ephemeris tracking for moving objects (satellites, comets, asteroids)
- Night-vision red theme and mobile layout toggle

### Advanced Mathematical Models
- Full TPOINT model (21 parameters)
- Astronomical calculations with refraction correction
- Coordinate system transformations

### Hardware Integration
- CANopen interface (CiA 301, CiA 402)
- Absolute encoder support
- Autoguiding system integration

### API
- Complete gRPC API (60+ RPC methods)
- HTTP/JSON REST API via proxy (~40 endpoints)
- Support for multiple simultaneous clients
- Protobuf serialization

## Documentation Structure

### `index.md`
Main introductory document containing:
- System overview
- Key features
- Architecture diagram
- Component descriptions

### `architecture.md`
Detailed architecture description:
- System layers
- Components and their responsibilities
- Data flow
- Resource management
- Error handling

### `api.md`
Complete API documentation:
- Protobuf data structures
- gRPC methods with parameters and return values
- Usage examples in different languages
- Error handling

### `installation.md`
Installation guide:
- System requirements
- Dependency installation
- Building from source
- System configuration
- Troubleshooting

### `examples.md`
Practical examples:
- Initialization and configuration
- Mount control
- TPOINT calibration
- Autoguider integration
- Advanced scenarios

## Support and Contact

### Issue Reporting
- **GitHub Issues**: [https://github.com/your-org/astro-mount-controller/issues](https://github.com/your-org/astro-mount-controller/issues)
- **Email**: support@astro-mount-controller.org

### Community
- **Forum**: [https://forum.astro-mount-controller.org](https://forum.astro-mount-controller.org)
- **Discord**: [https://discord.gg/astro-mount](https://discord.gg/astro-mount)

## License

Astronomical Mount Controller is available under the MIT License. Details in the [LICENSE](../../LICENSE) file.

## Version

This documentation applies to version **1.0.0** of Astronomical Mount Controller.

---

*Last updated: April 4, 2026*