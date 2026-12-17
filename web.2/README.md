# Astro Mount Control — Web UI 2.0 (TailAdmin shell + pełny zestaw funkcji)

Nowa wersja interfejsu webowego w katalogu `web.2`. Zewnętrzna warstwa
wizualna i nawigacja korzystają z systemu projektowego **TailAdmin** (ciemny
sidebar, sticky header, karty, formularze, tokeny `#465fff`, tryb ciemny i
nocny czerwony). Wnętrze paneli oraz logika funkcjonalna pochodzą z
dotychczasowej implementacji, dzięki czemu nowe UI ma **ten sam zakres
funkcji** co stare.

> `web.2/` jest **domyślnym** interfejsem webowym — uruchamia go
> [`../scripts/astro_env.sh`](../scripts/astro_env.sh) (komponent `web`),
> a `make localuser` kopiuje go do katalogu lokalnego. Katalog `web/`
> pozostaje **nietknięty** jako starsze UI/fallback (wybór przez
> `ASTRO_WEB_PROXY_DIR=web/proxy`).

## Co jest zachowane

- Wszystkie panele i komponenty oryginalnego UI: Status, Control, Settings,
  UI Settings, Calibration, Database, Sky Map, Tracking, Logging, Tests,
  Camera, Focuser, Guider, PEC, Derotator, Power, Sequencer, Dome, Weather,
  Pulley, PID, Notifications i LX200.
- Oryginalne moduły JS (`app.js`, `utils.js`, `i18n.js`, `api.js` oraz
  wszystkie `components/*.js`) zostały użyte bez zmian logiki.
- Oryginalny arkusz stylów trafił do `public/css/legacy.css`, a
  `tailadmin.css` nakłada na niego wygląd TailAdmin.
- [`skyMap.js`](public/js/components/skyMap.js) jest bajt w bajt identyczny
  z `web/public/js/components/skyMap.js` (ten sam SHA-256).
- Maksymalnie **dwie kolumny** na ekranach; panele mogą zajmować obie
  kolumny przez `.full-width`, `.ta-col-span-2` lub `.ta-col-span-all`.
  Poniżej 1024 px siatki przechodzą w jedną kolumnę.

## Nowości względem starego UI

- **Historia prędkości z kontrolera** — wykres w panelu Status korzysta z
  `GET /api/mount/velocity-history` (`MountController.GetVelocityHistory`),
  więc po przeładowaniu strony lub reconnectcie pokazuje pełne okno retencji.
  Bufor jest konfigurowany przez `velocity_history_duration_minutes`
  (domyślnie 10) i `velocity_history_sample_interval_ms` (domyślnie 1000 ms)
  w grupie **Velocity History** ustawień. Gdy endpoint nie jest dostępny,
  wykres awaryjnie korzysta z bieżących próbek statusu i wraca do historii
  kontrolera, gdy tylko zacznie odpowiadać.
- **Reset bazy obiektów** — karta **Database Initialization** i przycisk
  **Initialize Database** wywołują `POST /api/db/initialize`
  (`ObjectDatabaseService.InitializeDatabase`), przywracając pusty schemat.
  Pusta baza pozostaje pusta w UI — wbudowany katalog jest fallbackiem tylko
  przy niedostępnym serwisie gRPC.
- **Postęp szkolenia PEC na żywo** — panel PEC korzysta ze streamingu NDJSON z
  `POST /api/pec/train/start-stream`, pokazuje postęp i błąd chwilowy,
  wyświetla peak/RMS po zakończeniu, blokuje przyciski w trakcie i odświeża
  status.
- **Dedykowana zakładka GPS** — pozostaje widoczna także przy starszym proxy,
  które nie zwraca flagi `gps` w konfiguracji (GPS jest domyślnie włączony,
  dopóki nie jest jawnie wyłączony).

## Szybki start

Domyślnie (przez `astro_env.sh start`) uruchamiany jest właśnie ten katalog:

```bash
./scripts/astro_env.sh start web
# Panel WWW: http://localhost:8080
```

Ręcznie:

```bash
cd web.2/proxy
npm install          # zależności są już skopiowane w node_modules
cp .env.example .env # opcjonalnie
npm start
```

Aby uruchomić nowe UI równolegle ze starym (oba używają portu 8080):

```bash
cd web.2/proxy
PROXY_PORT=8081 npm start
# UI: http://localhost:8081
```

## Struktura

```
web.2/
├── README.md
├── data/                       # katalogi CSV (kopie z web/data)
├── proxy/                      # kopia backendu Express/gRPC z web/proxy
│   ├── server.js
│   ├── routes/                 # + /api/axis/slew-horizontal, poprawki DB
│   ├── grpc/
│   └── ...
└── public/
    ├── index.html              # shell TailAdmin + oryginalne panele
    ├── img/
    │   └── rho_ophiuchi.jpg    # tło używane przez legacy.css
    ├── css/
    │   ├── legacy.css          # kopia web/public/css/style.css
    │   └── tailadmin.css       # nakładka wizualna TailAdmin
    ├── vendor/d3-celestial/    # niezmieniona biblioteka mapy nieba
    └── js/
        ├── logger.js
        ├── utils.js
        ├── i18n.js
        ├── api.js
        ├── app.js              # oryginalna logika aplikacji
        ├── shell.js            # responsywny sidebar + breadcrumb TailAdmin
        ├── data/               # linie/granice gwiazdozbiorów
        └── components/         # pełny, oryginalny zestaw komponentów
            ├── mountStatus.js
            ├── mountControl.js
            ├── settings.js
            ├── database.js
            ├── calibration.js
            ├── tracking.js
            ├── logging.js
            ├── debugTest.js
            ├── pec.js
            ├── power.js
            ├── guiderStatus.js
            ├── derotator.js
            ├── sequencer.js
            ├── camera.js
            ├── focuser.js
            ├── dome.js
            ├── weather.js
            ├── pulley.js
            ├── pidCalibration.js
            ├── lx200.js
            ├── notifications.js
            └── skyMap.js       # NIEZMIENIONY komponent d3-celestial
```

## Warstwa wizualna

- `legacy.css` dostarcza style specyficzne dla oryginalnych komponentów
  (siatki statusów, kalibracja, baza obiektów, logi, konsola testów itd.).
- `tailadmin.css` jest ładowany po nim i nadpisuje ogólne komponenty:
  karty, przyciski, inputy, badge, tabele, sidebar, header, toasty oraz
  siatki ekranów (maks. 2 kolumny).
- Motyw nocny (czerwony) z oryginalnego przycisku księżyca jest mapowany na
  tokeny TailAdmin przez `body.red-theme`.
- Suwaki rozmiaru czcionki/ikon z panelu **UI Settings** nadal działają
  (zmienne `--ui-scale` / `--icon-scale` z `legacy.css`).

## Backend

Kopia proxy w `web.2/proxy` zawiera poprawki i rozszerzenia (dotyczą tylko
nowej kopii):

- `GET /api/db/health` używa `GetDatabaseStats` zamiast nieistniejącego
  `HealthCheck`;
- ulubione korzystają z `AddToFavorites` / `RemoveFromFavorites`, a
  „Tonight best” z `GetTonightBestObjects`;
- dodano `POST /api/axis/slew-horizontal` (`SlewToHorizontal`) wymagany przez
  testowy slew horyzontalny w zakładce Tests;
- dodano `GET /api/mount/velocity-history` (`GetVelocityHistory`, parametry
  `start_time` / `end_time`) zwracający próbki prędkości z bufora kontrolera;
- dodano `POST /api/db/initialize` (`InitializeDatabase`) resetujący bazę do
  pustego schematu (operacja nieodwracalna);
- dodano `POST /api/pec/train/start-stream` — strumień NDJSON z postępem
  szkolenia PEC (`StartTraining`) na żywo;
- fallback do wbudowanego katalogu w `/api/db/*` jest używany wyłącznie przy
  niedostępnym serwisie gRPC — poprawna odpowiedź z pustą listą obiektów jest
  zwracana bez zmian, dzięki czemu po resecie baza pozostaje pusta.

## Uwagi

- Domyślnie ustawiony jest ciemny motyw TailAdmin, bliższy oryginalnemu
  wyglądowi; przycisk księżyca włącza dodatkowo nocny motyw czerwony.
- `shell.js` obsługuje tylko wysuwany sidebar na mobile i breadcrumb w
  nagłówku; cała logika zakładek, pollingu i komponentów pochodzi z
  oryginalnego `app.js`.
