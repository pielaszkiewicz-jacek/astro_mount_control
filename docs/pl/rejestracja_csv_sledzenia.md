# Rejestracja telemetrii śledzenia do CSV

Funkcja zapisuje telemetrię montażu do plików CSV podczas **śledzenia (tracking)**,
**guidowania** oraz **ruchu otwartego (slew / park / meridian flip)**. Poza tymi
trybami zapis jest wstrzymany.

> Mechanizm jest **domyślnie wyłączony** (`tracking_log_enabled = false`).
> Wątek zapisujący nie jest uruchamiany, dopóki opcja nie zostanie włączona.
>
> W aktywnej konfiguracji sprzętowej
> [`config/mount/canopen_stm42m.json`](../../config/mount/canopen_stm42m.json)
> jest włączony (`tracking_log_enabled = true`, katalog `logs/tracking`,
> interwał 200 ms), aby rejestrować także przebieg slewów.

## Włączenie

1. Otwórz zakładkę **Settings**.
2. W przełączniku zakresu parametrów wybierz **Zaawansowane**.
3. Rozwiń grupę **Tracking CSV Log**.
4. Ustaw:
   - **Enable Tracking CSV Log** — `true`,
   - **Log Directory** — katalog docelowy (domyślnie `/var/log/astro-mount/tracking`),
   - **Sample Interval (ms)** — interwał próbkowania (domyślnie `500` ms = 2 Hz).
5. Kliknij **Save** w grupie. Zmiana działa bez restartu kontrolera.

Odpowiednik w pliku konfiguracyjnym (sekcja `mount`):

```json
{
  "mount": {
    "tracking_log_enabled": true,
    "tracking_log_directory": "/var/log/astro-mount/tracking",
    "tracking_log_interval_ms": 500
  }
}
```

## Pliki

- Nazwa: `tracking_<obiekt>_<YYYYMMDD_HHMMSSZ>.csv`.
- **Nowy plik jest tworzony przy zmianie śledzonego obiektu.** Dla trackingu
  równikowego identyfikatorem obiektu jest para RA/Dec celu; dla trackingu
  efemeryd używany jest `object_id`/`object_name`.
- Plik jest zamykany, gdy ustaną zarówno śledzenie, jak i guidowanie.

## Kolumny CSV

| Kolumna | Opis |
|---|---|
| `timestamp` | Data i czas UTC w formacie ISO-8601 |
| `tracking` | `1` gdy aktywne śledzenie, inaczej `0` |
| `guiding` | `1` gdy aktywne guidowanie, inaczej `0` |
| `slewing` | `1` gdy trwa slew / park / meridian flip, inaczej `0` |
| `object` | Nazwa/identyfikator obiektu (`slew` dla ruchu otwartego) |
| `mount_ra_hours` | Bieżące RA montażu [h] (po korektach) |
| `mount_dec_deg` | Bieżące Dec montażu [°] |
| `telescope_axis1_deg`, `telescope_axis2_deg` | Pozycje osi teleskopu [°] |
| `servo_axis1_deg`, `servo_axis2_deg` | Pozycje osi serwo/napędu [°] |
| `target_ra_hours`, `target_dec_deg` | Cel śledzenia RA [h] / Dec [°] |
| `commanded_rate_axis1_dps`, `commanded_rate_axis2_dps` | Zadane prędkości osi [°/s] |
| `actual_rate_axis1_dps`, `actual_rate_axis2_dps` | Rzeczywiste prędkości osi [°/s] |
| `tracking_error_ra_arcsec`, `tracking_error_dec_arcsec` | Błędy śledzenia [arcsec] |

## Uwagi

- Katalog jest tworzony automatycznie.
- Zapis odbywa się w osobnym wątku, więc nie blokuje pętli śledzenia.
- Wyłączenie opcji zamyka bieżący plik i zatrzymuje zapis.
