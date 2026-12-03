# Astro Mount Control — Web UI 2.0 (TailAdmin)

Nowa wersja interfejsu webowego zaimplementowana od zera w katalogu `web.2`
w oparciu o system projektowy **TailAdmin** (ciemny sidebar, jasne/ciemne
powierzchnie, karty z zaokrągleniami, akcent `#465fff`, typografia
Outfit/Inter). Interfejs jest w pełni offline — nie wymaga CDN ani kroku
budowania Tailwinda.

> `web/` (dotychczasowa implementacja) pozostaje **nietknięta**. Wszystkie
> nowe pliki znajdują się w `web.2/`.

## Najważniejsze cechy

- **Nowy shell TailAdmin**: stały lewy sidebar z sekcjami, sticky header,
  breadcrumb, przełącznik motywu (jasny / ciemny / nocny czerwony),
  skalowanie czcionki i ikon, tryb kompaktowy.
- **Pełny zakres funkcji**: Status, Sterowanie, Mapa nieba, Baza obiektów,
  Kalibracja (Bootstrap + TPOINT), Śledzenie efemeryd, Ustawienia, Logi,
  **Tests** (symulacja montażu, orientacja, macierz obrotu, transformacja
  współrzędnych, wstrzykiwanie błędów kalibracji, korekcje astrometryczne,
  testowe slew/tracking oraz konsola wyjściowa) i panele usług rozszerzonych
  (kamera, focuser, guider, PEC, derotator, kopuła, pogoda, zasilanie,
  sekwencer, krążek, PID, powiadomienia, LX200).
- **Ta sama implementacja mapy nieba**: `public/js/components/skyMap.js`
  jest niezmienionym plikiem z `web/public/js/components/skyMap.js`;
  biblioteka d3-celestial i jej dane zostały skopiowane do
  `web.2/public/vendor/d3-celestial/`.
- **Ten sam backend**: `proxy/server.js` to kopia dotychczasowego proxy
  Express/gRPC, serwująca statycznie `web.2/public`. API HTTP/JSON jest
  identyczne jak w `web/`.
- **Dwujęzyczność** EN/PL (przycisk `PL`/`EN` w nagłówku, wybór w Ustawieniach).

## Szybki start

```bash
cd web.2/proxy
npm install          # zależności są już skopiowane w node_modules
cp .env.example .env # opcjonalnie
npm start
```

Domyślnie serwer nasłuchuje na `http://localhost:8080`. Aby uruchomić nowe UI
**obok** starego (które również używa 8080), ustaw inny port:

```bash
cd web.2/proxy
PROXY_PORT=8081 npm start
# UI: http://localhost:8081
```

Backend gRPC (kontroler montażu, baza obiektów, usługi) musi być uruchomiony
tak jak dla `web/` — konfiguracja adresów jest dostępna w zakładce
**Ustawienia → Adresy połączeń**.

## Struktura

```
web.2/
├── README.md
├── data/                       # katalogi CSV (kopie z web/data) dla importu presetów
├── proxy/                      # kopia backendu Express/gRPC z web/proxy
│   ├── server.js
│   ├── routes/
│   ├── grpc/
│   └── ...
└── public/
    ├── index.html              # nowy shell TailAdmin + wszystkie panele
    ├── css/
    │   └── tailadmin.css       # system projektowy TailAdmin (offline)
    └── js/
        ├── utils.js            # formatowanie, parser współrzędnych, DOM
        ├── i18n.js             # słowniki EN/PL, tłumaczenie atrybutów data-i18n
        ├── api.js              # klient HTTP/JSON (wszystkie endpointy proxy)
        ├── app.js              # shell: nawigacja, polling, motywy, toasty
        └── components/
            ├── skyMap.js       # NIEZMIENIONY komponent d3-celestial
            ├── status.js       # telemetria + wykres prędkości osi
            ├── control.js      # slew, wyszukiwanie obiektów, jog-pad, home, stan
            ├── settings.js     # dynamiczny edytor konfiguracji + adresy + wygląd
            ├── calibration.js  # Bootstrap i TPOINT
            ├── database.js     # wyszukiwanie, szczegóły, tworzenie, import
            ├── tracking.js     # efemerydy, status, metryki
            ├── logging.js      # SSE logów kontrolera + logi przeglądarki
            ├── services.js     # generyczny renderer usług rozszerzonych
            └── tests.js        # pełna zakładka Tests (symulacja + diagnostyka)
```

## Zakładka Tests

Zakładka **Tests** odtwarza pełną funkcjonalność oryginalnej zakładki testowej:

- wybór typu montażu (EQUATORIAL / ALT_AZ / CASUAL),
- orientacja montażu CASUAL przez kąty osi → kwaternion,
- kąty Eulera (ZYX: yaw → pitch → roll) → macierz obrotu → kwaternion,
- transformacja współrzędnych obiektu referencyjnego do ramy teleskopu,
- nadpisywanie pozycji osi i synchronizacja z live status,
- wstrzykiwanie błędów kalibracji (polarna, nieprostopadłość, kolimacja,
  fleksja tuby, luz),
- korekcje astrometryczne (precesja, nutacja, aberracja, refrakcja),
- testowe akcje (slew równikowy/horyzontalny, tracking, meridian flip,
  dump stanu, reset symulacji),
- konsola wyjściowa oraz szybkie testy dostępności API.

Do poprawnego działania tests.js korzysta z tych samych endpointów proxy co
dotychczasowe UI; w kopii `web.2/proxy` dodano brakujący routing
`POST /api/axis/slew-horizontal`.

## Integracja mapy nieba

Komponent `skyMap.js` oczekuje dokładnie tych samych identyfikatorów DOM i
klas, co w `web/`. W `index.html` odtworzono kontrakt:

- `#panel-skymap`, `#skymap-panel`, `#skymap-container`
- `#skymap-source`, `#skymap-search-input`, `#skymap-search-btn`
- `#skymap-types-toggle`, `#skymap-types-menu`
- `#skymap-center-mount`, `#skymap-maximize`
- `#skymap-zoom-in/out/reset`, `#skymap-legend`
- `#skymap-popup` z `#skymap-popup-title`, `#skymap-popup-body`,
  `#skymap-popup-slew`, `#skymap-popup-track`

Dzięki temu mapa działa bez modyfikacji logiki: tryb Obserwator/Biegun,
źródło Baza/Biblioteka, filtrowanie typów, wyszukiwanie, centrowanie na
teleskopie, pełny ekran i podgląd obiektu.

## Uwagi o backendzie

Kopia proxy w `web.2/proxy` zawiera drobne poprawki zgodności z
`db/proto/object_database.proto` (dotyczą wyłącznie nowej kopii, `web/` jest
nietknięte):

- `GET /api/db/health` używa `GetDatabaseStats` zamiast nieistniejącego
  `HealthCheck`;
- ulubione korzystają z `AddToFavorites` / `RemoveFromFavorites`, a
  „Tonight best” z `GetTonightBestObjects`;
- dodano `POST /api/axis/slew-horizontal` (`SlewToHorizontal`) dla zakładki
  Tests.

## Skróty klawiszowe / UX

- Motyw przełącza przycisk księżyca w nagłówku (jasny → ciemny → nocny).
- `PL`/`EN` przełącza język bez przeładowania strony.
- Sidebar na desktopie można zwinąć przyciskiem w nagłówku; na mobile jest
  wysuwany z overlayem.
- Ustawienia zapisują motyw, skalę czcionki, skalę ikon i tryb kompaktowy w
  `localStorage`.
