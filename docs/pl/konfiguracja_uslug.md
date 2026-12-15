# Konfiguracja usług (API `ServiceConfigService`)

Wszystkie usługi wchodzące w skład kontrolera oraz samodzielne serwery
`weather`, `power` i `sequencer` udostępniają wspólny, generyczny interfejs
konfiguracji oparty na dokumencie JSON:

- [`proto/service_config.proto`](../../proto/service_config.proto) — definicja
  RPC `ListServices`, `GetConfig`, `UpdateConfig` oraz komunikatów.
- [`include/config/service_config_manager.h`](../../include/config/service_config_manager.h)
  i [`src/config/service_config_manager.cpp`](../../src/config/service_config_manager.cpp)
  — rejestr usług, walidacja JSON, zapis atomowy z backupem
  (`config/backup/<nazwa>_<data>.json`), wywołanie rekonfiguracji na żywo
  i automatyczny rollback pliku, gdy usługa odrzuci nową konfigurację.
- [`include/api/service_config_service.h`](../../include/api/service_config_service.h)
  i [`src/api/service_config_service.cpp`](../../src/api/service_config_service.cpp)
  — adapter gRPC.

## Usługi w procesie kontrolera (port 50051)

Rejestr w [`src/main.cpp`](../../src/main.cpp) udostępnia:

| Nazwa (`service`) | Plik konfiguracyjny | Rekonfiguracja na żywo |
|---|---|---|
| `dome` | `config/dome/dome_config.json` | tak (gdy usługa włączona) |
| `derotator` | `config/derotator/derotator_config.json` | tak (gdy usługa włączona) |
| `focuser` | `config/focuser/focuser_config.json` | tak (gdy usługa włączona) |
| `st4guider` | `config/st4guider/st4_guider_config.json` | tak (gdy usługa włączona) |
| `pec` | `config/pec/pec_config.json` | tak (gdy usługa włączona) |
| `camera` | `config/camera/camera_config.json` | tak |
| `notifications` | `config/notifications/notifications_config.json` | tak |
| `pulley` | `config/pulley/pulley_config.json` | tak |
| `pidcal` | `config/pidcal/pid_calibration_results.json` | nie (tylko odczyt) |

Usługi wyłączone w `external_services.*.enabled` nadal można edytować — zmiana
zostanie zapisana i będzie wymagać restartu kontrolera (`restart_required`).

## Samodzielne serwery (weather/power/sequencer)

Każdy z procesów rejestruje `ServiceConfigService` dla własnego pliku:

- `weather` → `config/weather/weather_config.json` (port 50055; zmiana reguł
  przez `SetWeatherRules` jest teraz zapisywana do pliku),
- `gps` → `config/gps/gps_config.json` (port 50059; niezależny serwer GPS),
- `power` → `config/power/power_config.json` (port 50056),
- `sequencer` → `config/sequencer/sequencer_config.json` (port 50057; zmiana
  parametrów połączenia wymaga restartu procesu).

## HTTP API (web.2 proxy)

- `GET /api/services` — lista usług (`service`, `config_path`, `editable`,
  `hot_reload`, `enabled`, `scope`).
- `GET /api/services/:service/config` — bieżąca konfiguracja (JSON).
- `PUT`/`POST /api/services/:service/config` — zapis; treść:
  `{ "config": { ... } }` lub bezpośrednio obiekt JSON. Odpowiedź zawiera
  `applied`, `restart_required`, `message` i `config_path`.

W interfejsie web.2 (zakładka Settings) nowa sekcja **Service Configuration**
pozwala wybrać usługę, odczytać i zapisać jej konfigurację JSON.
