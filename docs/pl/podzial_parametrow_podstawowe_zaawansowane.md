# Propozycja podziału parametrów Web UI — Podstawowe / Zaawansowane

Dokument opisuje proponowany podział grup i pól konfiguracji kontrolera
widocznych w zakładce **Settings** ([`settings.js`](../../web.2/public/js/components/settings.js:18)).
Celem jest uproszczenie interfejsu: zwykły użytkownik widzi tylko parametry
niezbędne do uruchomienia i codziennej pracy, a wszystkie ustawienia sprzętowe,
kalibracyjne i tuningowe trafiają do sekcji zaawansowanej.

## Sposób prezentacji w UI (rekomendacja)

1. **Dwie pod-zakładki / przełącznik** na górze karty konfiguracji:
   - `Podstawowe` — domyślnie aktywna,
   - `Zaawansowane` — ukryta za przełącznikiem (np. checkbox „Pokaż zaawansowane").
2. Grupy z listy **Podstawowe** renderowane zawsze.
3. Grupy z listy **Zaawansowane** renderowane tylko po włączeniu trybu zaawansowanego.
4. Dla grup mieszanych (Logging, Network, Encoders, Telescope) w trybie
   podstawowym pokazywane są tylko wybrane pola — reszta pojawia się w trybie
   zaawansowanym.
5. Preferencja trybu zapisywana w `localStorage` (nie w konfiguracji kontrolera).

---

## 1. Parametry PODSTAWOWE

### 1.1. Grupy w całości podstawowe

| Grupa (ID) | Etykieta | Pola |
|---|---|---|
| `mount_location` | Lokalizacja montażu | `latitude`, `longitude`, `altitude` |
| `mount_general` | Montaż — ogólne | `mount_type`, `max_slew_rate`, `max_tracking_rate`, `slew_acceleration`, `tracking_acceleration`, `auto_track_after_goto`, `ignore_errors` |
| `mount_environmental` | Montaż — środowisko | `default_temperature`, `default_pressure`, `default_humidity` |
| `mount_tolerances` | Tolerancje | `position_tolerance`, `rate_tolerance` |
| `mount_meridian_flip` | Meridian Flip | `meridian_flip_enabled`, `meridian_flip_delay_minutes`, `meridian_flip_hysteresis_degrees`, `meridian_flip_timeout_seconds` |
| `mount_soft_limits` | Limity programowe | `soft_limits_enabled`, `soft_limit_axis1/2_min/max`, `soft_limit_warning_degrees`, `soft_limit_deceleration_degrees`, `soft_limit_tracking_rate_factor` |
| `mount_park` | Pozycja parkowania | `park_position_axis1`, `park_position_axis2` |
| `mount_atmosphere` | Korekcja atmosferyczna | `enable_refraction_correction` |
| `mount_tracking_mode` | Tryb śledzenia EQ | `equatorial_tracking_velocity_mode` |
| `calibration` | Kalibracja / Auto-bootstrap | `auto_track_after_slew`, `auto_track_after_calibration` |
| `lx200` | Interfejs LX200 | `lx200_enabled`, `lx200_port`, `lx200_baud_rate` |
| `hal_gamepad` | Gamepad | `hal_gamepad_device_path`, `hal_gamepad_deadzone`, `hal_gamepad_sensitivity`, `hal_gamepad_poll_interval_ms`, `hal_gamepad_autostart` |

### 1.2. Grupy mieszane — pola podstawowe

| Grupa (ID) | Pola podstawowe | Uwaga |
|---|---|---|
| `network` | `grpc_address`, `grpc_port` | adres/port połączenia z proxy/UI |
| `logging` | `log_level`, `log_console_output` | poziom logów i wypis na konsolę |
| `mount_encoders` | `use_encoders` | samo włączenie enkoderów |
| `telescope` | `focal_length`, `aperture`, `tube_length` | dane potrzebne do modelu TPOINT |

---

## 2. Parametry ZAAWANSOWANE

### 2.1. Grupy w całości zaawansowane

| Grupa (ID) | Etykieta | Uwagi |
|---|---|---|
| `canopen` | CANopen | interfejs, node ID, baud, SYNC, mapowanie PDO, rewind |
| `ha_axis_params` | Parametry fizyczne osi HA | enkoder, przekładnia, błąd cykliczny, luz, sztywność |
| `dec_axis_params` | Parametry fizyczne osi Dec | j.w. dla osi Dec |
| `mount_orientation` | Orientacja montażu (kwaternion) | `qx, qy, qz, qw` |
| `kalman` | Filtr Kalmana | szumy Q/R, adaptacja, próg innowacji |
| `tpoint` | Kalibracja TPOINT | terminy, minima pomiarów, residua |
| `field_rotation` | Rotacja pola | w tym pola runtime nadpisywane przez kontroler |
| `servo_init` | Inicjalizacja Servo (SDO) | sekwencja JSON SDO |
| `tracking_log` | Rejestracja CSV śledzenia | `tracking_log_enabled`, `tracking_log_directory`, `tracking_log_interval_ms` |
| `velocity_history` | Historia prędkości | `velocity_history_duration_minutes`, `velocity_history_sample_interval_ms` |
| `hal` | HAL — ogólne | typ interfejsu, CAN, heartbeat, mapowanie PDO |
| `hal_mf7025v2` | HAL — MF7025v2 | protokół LingKong, PID adaptacyjny, trace CAN |
| `hal_pid_params` | HAL — regulator PID | Kp, Ki, Kd, limity, anti-windup |
| `hal_safety` | HAL — monitoring bezpieczeństwa | limity napięć, monitoring, E-Stop |
| `split_tracking_loop` | Split tracking loop i PDO | calc/io Hz, realtime, PDO fast path, tracking_mode |
| `loop_timing` | Loop timing | `controller_poll_ms`, `tracking_update_ms` |
| `guider` | Guider (legacy) | ciąg połączenia, korekcja, ekspozycja, binning |
| `hal_axes` | HAL — inwersja kierunku osi | `hal_axis0/1_invert_direction` |

### 2.2. Grupy mieszane — pola zaawansowane

| Grupa (ID) | Pola zaawansowane |
|---|---|
| `network` | `network_max_connections`, `network_enable_ssl`, `network_ssl_cert_path`, `network_ssl_key_path` |
| `logging` | `log_directory`, `log_rotation_days`, `log_max_file_size_mb` |
| `mount_encoders` | `encoders_absolute`, `encoder_resolution_config` |
| `telescope` | `camera_model`, `pixel_size`, `sensor_width`, `sensor_height` |

---

## 3. Podsumowanie liczbowe

| Poziom | Grupy w całości | Grupy mieszane (widoczne pola) |
|---|---|---|
| Podstawowe | 12 | 4 (tylko wybrane pola) |
| Zaawansowane | 18 | 4 (pozostałe pola) |

Łącznie wszystkie obecne grupy z [`CONFIG_GROUPS`](../../web.2/public/js/components/settings.js:18)
zostają zachowane — zmienia się wyłącznie sposób ich prezentacji.

---

## 4. Status implementacji

Podział został wdrożony po stronie Web UI:

- [`settings.js`](../../web.2/public/js/components/settings.js:479) zawiera mapy
  `GROUP_TIER` i `FIELD_TIER` oraz funkcje `getTierMode()` / `setTierMode()`
  i filtry `isGroupVisibleInTier()` / `isFieldVisibleInTier()`.
- [`renderConfig()`](../../web.2/public/js/components/settings.js:1733) i
  [`createGroupElement()`](../../web.2/public/js/components/settings.js:1747)
  filtrują grupy oraz pola wg wybranego zakresu.
- W nagłówku karty konfiguracji w [`index.html`](../../web.2/public/index.html:749)
  dodano listę rozwijaną `#cfg-tier-select` (Podstawowe / Zaawansowane).
- Wybór jest zapisywany w `localStorage` pod kluczem `astroMountConfigTier`
  (preferencja przeglądarki, nie element konfiguracji kontrolera).
- Tryb **Zaawansowane** pokazuje wszystkie grupy i pola; tryb **Podstawowe**
  pokazuje tylko grupy podstawowe oraz podstawowe pola grup mieszanych.
- Ukryte w trybie podstawowym pola nie są wysyłane w payloadzie zapisu grupy;
  backend (`UpdateConfiguration`) startuje od istniejącej konfiguracji, więc ich
  wartości pozostają zachowane.
