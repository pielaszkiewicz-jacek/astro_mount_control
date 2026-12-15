# Service configuration (`ServiceConfigService` API)

Every service hosted by the controller as well as the standalone `weather`,
`power` and `sequencer` servers expose a common JSON-based configuration
contract:

- [`proto/service_config.proto`](../../proto/service_config.proto) — defines
  `ListServices`, `GetConfig`, `UpdateConfig`.
- [`include/config/service_config_manager.h`](../../include/config/service_config_manager.h)
  and [`src/config/service_config_manager.cpp`](../../src/config/service_config_manager.cpp)
  — service registry, JSON validation, atomic file write with backup
  (`config/backup/<name>_<date>.json`), live reconfigure callback and automatic
  rollback when the service rejects the new configuration.
- [`include/api/service_config_service.h`](../../include/api/service_config_service.h)
  and [`src/api/service_config_service.cpp`](../../src/api/service_config_service.cpp)
  — gRPC adapter.

## In-process services (port 50051)

Registered in [`src/main.cpp`](../../src/main.cpp): `dome`, `derotator`,
`focuser`, `st4guider`, `pec`, `camera`, `notifications`, `pulley` (live
reconfigure when enabled) and `pidcal` (read-only results). Disabled services
can still have their JSON edited; the response then reports
`restart_required=true`.

## Standalone servers

`weather` (50055), `gps` (50059), `power` (50056) and `sequencer` (50057) each
register a single-entry `ServiceConfigService` for their own config file. Weather
rules updated through `SetWeatherRules` are persisted to `weather_config.json`.

## HTTP API (web.2 proxy)

- `GET /api/services`
- `GET /api/services/:service/config`
- `PUT`/`POST /api/services/:service/config` with `{ "config": { ... } }`

The web.2 Settings tab includes a **Service Configuration** section (service
selector + JSON editor).
