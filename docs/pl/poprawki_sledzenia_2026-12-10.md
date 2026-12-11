# Propozycje poprawek po analizie śledzenia 2026-12-07/08

**Dokument źródłowy:** [`analiza_sledzenia_2026-12-07_ra5.3114_dec46.022.md`](analiza_sledzenia_2026-12-07_ra5.3114_dec46.022.md)
**Data:** 2026-12-10
**Zakres:** konkretne zmiany w kodzie i konfiguracji, uporządkowane według wpływu na jakość śledzenia.

Weryfikacja opisanych niżej miejsc została wykonana na bieżącym kodzie (`mount_controller.cpp`, `canopen_interface.cpp`, `canopen_hal.cpp`, `configuration.cpp`, `main.cpp`) oraz plikach `config/mount/canopen_stm42m.json` i `config/pec/pec_config.json`.

> **Założenie sprzętowe (potwierdzone przez użytkownika):** na każdej osi jest **przekładnia harmoniczna 1:360**; montaż **nie ma ślimaka**. Pola `worm_ratio` / `worm_teeth` / `worm_wheel_teeth` w konfiguracji są nazwami legacy — `worm_ratio: 360` oznacza przełożenie harmoniczne. Konsekwencje dla PEC opisuje §10.1.

---

## 0. Status wdrożenia (2026-12-10)

Na życzenie „bez P0-1” wdrożono zmiany kodowe i konfiguracyjne niezależne od zmiany leadu/marginesu:

| Element | Status | Pliki |
|---|---|---|
| P0-2 — `tracking_pos_max_lead_seconds` | **wdrożone** (load/save/default/propagacja + walidacja) | [`configuration.h`](../../include/config/configuration.h), [`configuration.cpp`](../../src/config/configuration.cpp), [`main.cpp`](../../src/main.cpp), [`canopen_stm42m.json`](../../config/mount/canopen_stm42m.json) |
| P0-3 — profil prędkości z deadbandem | **wdrożone** (z uchybem korygowanym o lead) | [`mount_controller.cpp`](../../src/controllers/mount_controller.cpp) |
| P0-4 — odczyt 606Ch i szybszy TPDO | **wdrożone** (diag SDO + `pdo_update_rate: 20`) | [`canopen_hal.cpp`](../../src/hal/canopen_hal/canopen_hal.cpp), [`canopen_stm42m.json`](../../config/mount/canopen_stm42m.json) |
| P0-5 — błędy śledzenia w CSV | **wdrożone** (liczone w `getStatus()`) | [`mount_controller.cpp`](../../src/controllers/mount_controller.cpp) |
| P1-7 — real-time wątku IO | **wdrożone** (drop-in systemd) | [`rt.conf`](../../deploy/systemd/astro-mount.service.d/rt.conf) |
| P2-9 — okres PEC | **częściowo** (komentarz + 239 s; wymaga potwierdzenia stopnia ≈1.15) | [`pec_config.json`](../../config/pec/pec_config.json) |
| P0-1 — lead/margin | **świadomie pominięte** | — |
| P1-6 — handshake bit12 | **odłożone** (wymaga testu na sprzęcie; ryzyko regresji „Drive stall during tracking”) | — |
| P2-10 — rozszerzenie CSV | **odłożone** (zmiana łamiąca format; wymaga aktualizacji skryptu analizy) | — |
| P1-8 — sync/TPoint | **operacyjne** (po wdrożeniu P0-3) | — |

### 0.1 Poprawka po pierwszym teście: fałszywy „Drive stall” na osi Dec

Pierwsza sesja po wdrożeniu zakończyła się błędem **`Drive stall — position feedback frozen`**. Przyczyna nie leżała w napędzie, tylko w detektorze z [`mount_controller.cpp:4410`](../../src/controllers/mount_controller.cpp):

```cpp
const bool dec_stalled = (pos_vel_axis2 > 0.05) && (std::abs(moved2) < 0.5);
```

Przed P0-3 prędkość profilu osi Dec w trybie siderealnym wynosiła **0**, więc ta gałąź nigdy się nie uzbrajała. Po P0-3 drobna korekta Dec (offset ~2") daje `pos_vel_axis2` rzędu 0.05–0.07 dps; przy kwantyzacji sprzężenia 0.1758° ruch w oknie 10 s mógł wypaść poniżej 0.5°, co detektor uznawał za zamrożony napęd.

Log z tej sesji potwierdził to wprost:

```
Tracking target: ... Delta: axis1=6.41° axis2=-0.01° | HA lead=2.0s vel1=1.5041 vel2=0.0539°/s
Drive stall during tracking (RA moved 14.94°, Dec moved -0.15° in 10s ...)
```

Czyli RA jechała poprawnie, a `dec_stalled` zadziałał na korekcie Dec o wartości 0.15°.

**Pierwsza próba poprawki była błędna.** Wyłączyłem detekcję Dec na podstawie `axis2_rate_ == 0` / typu EQUATORIAL, ale to nieprawda: EQUATORIAL z niedoskonałą osią polarną, refrakcją, flexure i TPoint ma **niezerowe korekty Dec dokładnie tak samo jak CUSTOM**. Różnica między układami to tylko macierz obrotu i orientacja początkowa — więc nie wolno klasyfikować korekt Dec jako „brak śledzenia”.

Poprawka (właściwa):

1. **Detektor nie rozróżnia układu montażu.** Zamiast tego odróżnia **skok komendy** od **ciągłego śledzenia**: jeżeli target przeskoczy między dwoma checkami o >5° servo (RA) albo >0.2° servo (~2" na Dec), okno obserwacji jest restartowane. To normalne dla nowego obiektu, guider pulse, TPoint/flexure — napęd dostaje pełny czas na dojście. Ciągły ruch celu przez 10 s przy nieruchomym napędzie nadal jest wykrywany jako prawdziwy postój.
2. **Człon proporcjonalny jest addytywny, nie `max()`.** Log pokazał `Delta axis1=6.41°` przy `vel1=1.5041` — czyli `max(base, err/T)` nic nie dodawało, bo `3.4°/3 s = 1.13` jest mniejsze od bazy `1.504`. Teraz `v = base + err/T`, więc uchyb 3–4° jest realnie domykany (z ograniczeniem `tracking_rate_cap`).

3. **Dodatkowy warunek fizyczny dla Dec:** sesja może się zatrzymać tylko wtedy, gdy końcowy uchyb Dec przekracza **0.5° servo (5")**. Drobna korekta wewnątrz okna pozycjonowania napędu (kilka arcsec) nie jest postojem i nie może kończyć sesji.

Log błędu zawiera teraz `target moved`, `residual`, `vel` i `moved` dla obu osi, żeby przyszłe zdarzenia były jednoznaczne.

**Uwaga o wdrożeniu:** log z 2026-12-10 23:37:53 (`... while motion commanded`) pochodzi ze **starego binarium** — nowy komunikat zawiera pola `target moved`/`residual`/`vel`. Weryfikacja, czy działa nowy build:

```sh
strings build/bin/astro_mount_controller | grep -F 'target moved'
```

Brak wyniku oznacza, że na hoście montażu nadal działa stara kopia.

### 0.2 Kolejny test: fault napędu przy starcie trackingu z dużym uchybem

Log z 2026-12-10 23:54:31:

```
Tracking target: ... Delta: axis1=-925.08° axis2=468.81° | HA lead=2.0s vel1=340.0000 vel2=340.0000°/s
HAL safety monitor triggered: axis1: drive fault (status word 0x1228 [FAULT|quick-stop|remote|bit12], emcy=0x2300)
```

To **nie był** detektor stall. Kontroler rozpoczął śledzenie nowego obiektu (RA 5.5334 h / Dec −0.299°) około **2.5° od aktualnej pozycji** i próbował domknąć uchyb profilem catch-up:

- `startTracking()` dla dużego uchybu używał `TRACK_POS_VEL = max_slew_rate = 4000 dps` i `slew_acceleration = 10000°/s²`; `exactStopVelocity()` dawało ~2400 dps,
- pętla śledzenia ograniczała catch-up do `max_tracking_rate × 200 = 340 dps`, wciąż z przyspieszeniem `10000°/s²`,
- napęd odciął się na kontroli prądu: `EMCY 0x2300`, status `0x1228 FAULT|quick-stop`.

Poprawka — niezależne, konfigurowalne ograniczenia catch-upu:

```json
"tracking_catchup_velocity_factor": 20.0,
"tracking_catchup_acceleration": 500.0
```

- `tracking_catchup_velocity_factor` — mnożnik `max_tracking_rate` (20 × 1.7 = **34 dps** zamiast 340/2400),
- `tracking_catchup_acceleration` — limit przyspieszenia profilem korekcyjnym (**500°/s²** zamiast 10000),
- stosowane zarówno w `startTracking()` dla dalekiego celu, jak i w obu pętlach catch-up (EQUATORIAL i ALT_AZ/CASUAL),
- przy uchybie > 1° kontroler loguje WARN z faktycznie używaną prędkością/przyspieszeniem.

Skutek operacyjny: śledzenie obiektu oddalonego o ~2.5° dochodzi teraz łagodnie w ~25 s zamiast strzelać pełnym profilem slew i wywalać fault. Dla szybkiego przemieszczenia należy użyć normalnego goto/slew, a potem trackingu. Wartości 20/500 można podnieść w JSON po potwierdzeniu limitów prądowych napędu.

---

## 1. Podsumowanie priorytetów

| # | Problem z analizy | Potwierdzona przyczyna | Proponowana zmiana | Priorytet | Oczekiwany efekt |
|---|---|---|---|---|---|
| P0-1 | Postoje osi RA, skoki 40–90" | `margin = 1.1` dogania lead i staje; `margin = 1.0` nie odzyskuje lagu | `lead: 2.0 → 0.4 s` **przy margin 1.1 i `max_lead = 0.4`**; `margin 1.0` tylko krótki test diagnostyczny | **P0** | ~5× mniejszy skok/offset bez utraty nadążania |
| P0-2 | „Samostrojący lead” nie działa | `tracking_pos_max_lead_seconds` **nie jest wczytywany** z JSON ani kopiowany do `MountConfig` | dodać pole do load/save/defaults + `main.cpp` | **P0** | adaptacja leadu realnie możliwa |
| P0-3 | Piłokształt / stop-start | stały `pos_vel = rate × margin` zamiast sterowania uchybem | profil prędkości z deadbandem i stałą czasową | **P0** | ciągły ruch, ograniczony lag, brak postojów |
| P0-4 | Fałszywy obraz „0 dps” i „kwantyzacji” | TPDO1 niesie 6041h+6064h; 6064h ma rozdzielczość użytkową ~64 counts (0.1758°), `raw_vel` w logu **zawsze 0** | dodać odczyt 606Ch, zwiększyć `pdo_update_rate` | **P0** | telemetria odróżnia rzeczywisty postój od kwantyzacji |
| P0-5 | `tracking_error_*` zawsze zerowe | pola tylko inicjalizowane i przepisywane | liczyć błąd w `getStatus()` / wspólnym helperze | **P0** | analiza bez ręcznego przeliczania |
| P1-6 | Zamrożenia 3–8 s | „fire-and-forget” RPDO2 bez potwierdzenia bit12 | nieblokujący handshake + licznik timeoutów | **P1** | brak cichych odrzuceń setpointów |
| P1-7 | Jitter wątku IO | brak `CAP_SYS_NICE` / `RLIMIT_RTPRIO` → CFS | drop-in systemd + weryfikacja `chrt` | **P1** | stabilne 200 Hz wysyłki |
| P1-8 | Offset −9"/−2.1" | lead 2 s + brak sync po poprawkach | sync / TPoint po P0 | **P1** | błąd systematyczny < 2" |
| P2-9 | PEC 638 s vs 566/208 s | przekładnia **harmoniczna 1:360** (nie ślimak); PEC nie jest wpięty w korektę montażu | wyliczyć okres z obrotu generatora fali, zweryfikować ewentualny stopień pasowy, retrain | **P2** | ewentualnie 1–2" zysku |
| P2-10 | Brak danych do rozstrzygnięcia §8.4 | CSV nie ma uchybu pozycji, statusword, latencji IO | rozszerzyć CSV i log diag | **P2** | diagnostyka bez zgadywania |

---

## 2. P0-1 — konfiguracja pozycyjna: co jest bezpieczne, a co tylko diagnostyczne

W [`config/mount/canopen_stm42m.json:445-449`](../../config/mount/canopen_stm42m.json) są obecnie:

```json
"tracking_mode": "auto",
"tracking_pos_lead_seconds": 2.0,
"tracking_pos_update_hz": 20,
"tracking_pos_velocity_factor": 1.0,
"tracking_pos_velocity_margin": 1.1,
```

### 2.1 Bezpieczna zmiana na pełną sesję: mniejszy lead przy `margin = 1.1`

```json
"tracking_mode": "auto",
"tracking_pos_lead_seconds": 0.4,
"tracking_pos_update_hz": 20,
"tracking_pos_velocity_factor": 1.0,
"tracking_pos_velocity_margin": 1.1,
"tracking_pos_max_lead_seconds": 4.0,
```

Samo zmniejszenie leadu z 2.0 s do 0.4 s daje **~5× mniejszą amplitudę piłokształtu i offsetu**, bo przy `margin > 1` napęd dojeżdża do celu (włącznie z leadem), a maksymalny błąd w cyklu jest rzędu samego leadu:

```
błąd_peak ≈ lead × 15.047"/s × cos(46°) = 0.4 × 15.047 × 0.694 ≈ 4.2"
```

To zachowuje zdolność odzyskiwania postojów (patrz 2.2), a jednocześnie eliminuje skoki 40–90" pochodzące z leadu 2 s. `tracking_pos_max_lead_seconds: 4.0` ma sens **dopiero po P0-2**.

### 2.2 Dlaczego `margin = 1.0` **nie może** być rozwiązaniem docelowym

To jest odpowiedź na pytanie „czy napęd nie przestanie nadążać”: **tak, przy `margin = 1.0` przestanie odzyskiwać uchyb**.

- Prędkość profilu jest wtedy **dokładnie równa** prędkości celu. Napęd nie ma żadnego zapasu, więc każdy postój, wzrost oporu czy opóźnienie zostawia **trwały** lag — cel nadal jedzie, a napęd jedzie z tą samą prędkością, więc różnicy nie da się już zamknąć.
- Skala problemu z tej sesji: łączny czas postojów ≥1 s to **1158.1 s**. Gdyby żaden nie był odzyskany, narastający lag wyniósłby:

```
1158.1 s × 15.047"/s ≈ 17 427" ≈ 4.84° na niebie
```

- Wbudowany mechanizm „catch-up” tego nie uratuje: próg wejścia to
  `close1 = max(position_tolerance, 0.05) × ha_gear × 4`
  ([`mount_controller.cpp:4066`](../../src/controllers/mount_controller.cpp)), czyli przy `position_tolerance = 0.1` i `ha_gear = 360` daje **144° servo = 0.4° teleskopu (24′)**. To próg dla Slew & Track, a nie dla uchybu śledzenia rzędu kilku arcsekund.
- Przy `margin < 1.0` (np. 0.98) sytuacja jest jeszcze gorsza: lag rośnie **w sposób ciągły**, niezależnie od postojów.

Dlatego `margin = 1.0` wolno użyć **wyłącznie jako krótki test diagnostyczny (≤10 min)**, żeby potwierdzić, że piłokształt znika. Nie należy zostawiać go na całą sesję.

### 2.3 Rozwiązanie docelowe: P0-3 (płynne nadążanie z zapasem)

P0-3 usuwa dylemat „albo piłokształt, albo brak nadążania”, bo prędkość profilu ma:

- **dolną granicę = prędkość śledzenia** — napęd zawsze nadąża za ruchem siderealnym, więc lag nie rośnie sam z siebie;
- **człon proporcjonalny od uchybu** powyżej deadbandu — każdy postój/opór jest domykany z zapasem prędkości, bez zatrzymywania;
- **górne ograniczenie** = `tracking_rate_cap` — brak rozbieżności.

Po wdrożeniu P0-3 lead można dodatkowo zmniejszyć do **0.1–0.2 s**, bo nie musi już pełnić roli „bufora przeciw zatrzymaniom”.

Weryfikacja 2.1: ten sam cel i długość sesji, następnie [`tools/analysis/analyze_tracking_csv.py`](../../tools/analysis/analyze_tracking_csv.py). Kryterium: brak zdarzeń z ΔRA > 20", mediana błędu RA w granicach ±5", brak narastającego trendu offsetu w czasie.

### 2.4 Czy P0-1 i P0-2 nadal mają sens? — tak, ale w rozdzielonych rolach

Po uwadze o braku nadążania należy rozdzielić to, co w P0-1 było połączone:

| Element | Status | Uzasadnienie |
|---|---|---|
| **P0-2** — wczytanie `tracking_pos_max_lead_seconds` | **Zostaje, obowiązkowe** | To niezależny błąd konfiguracji: wartość wpisana w JSON jest obecnie **cicho ignorowana**. Bez poprawki nie da się ani ograniczyć, ani rozszerzyć adaptacyjnego leadu, a walidacja nie ostrzeże o `max <= min`. |
| **P0-1a** — `lead: 2.0 → 0.4 s` przy `margin = 1.1` | **Zostaje, niskie ryzyko** | Nie rusza zdolności odzyskiwania lagu (margin pozostaje >1), a zmniejsza amplitudę piłokształtu i offset ~5×. Można wdrożyć od razu, bez rekompilacji. |
| **P0-1b** — `margin: 1.1 → 1.0` | **Wypada jako rozwiązanie docelowe** | Pozostaje wyłącznie jako 10-minutowy test diagnostyczny. Docelowo rolę „nadążania z zapasem” przejmuje P0-3. |
| **P0-3** — profil prędkości z deadbandem | **Zostaje, rozwiązanie właściwe** | Jako jedyne jednocześnie: nie zatrzymuje napędu i odzyskuje uchyb po postojach. |

Zależności:

- **P0-1a wymaga P0-2, żeby utrzymać się w czasie.** Sam wpis `lead = 0.4` działa tylko na starcie: `base_lead = max(0.4, 1.0 × 0.05 + 0.25) = 0.4`, więc pierwszy `POS_LEAD = 0.4`. Ale adaptacja w [`mount_controller.cpp:3971-3972`](../../src/controllers/mount_controller.cpp) **podnosi** `adaptive_lead_s_` o 0.01 przy każdej aktualizacji, gdy chwilowy lag spadnie poniżej `configured_lead × 0.5`. Przy `lead = 0.4` próg to 0.2 s, a napęd z `margin 1.1` w momentach dojścia do celu ma lag ≈0 — więc lead będzie **ratchetował z powrotem do `max_lead = 2.0`** w ciągu kilku–kilkunastu sekund. Bez P0-2 nie da się tego zatrzymać, bo `max_lead` jest ignorowane i zawsze wynosi 2.0.
- **Praktyczny wniosek:** bez P0-2 obniżenie leadu nie utrzyma się. Należy **wdrożyć P0-2 razem z P0-1a** i ustawić `max_lead` blisko `lead` (np. `lead = max_lead = 0.4`), żeby adaptacja nie miała dokąd rosnąć. Uwaga: `tracking_pos_velocity_factor = 0.0` tego nie rozwiąże — kod traktuje wartości ≤0 jako `1.0` ([`mount_controller.cpp:3778-3779`](../../src/controllers/mount_controller.cpp)).
- **P0-3 nie wymaga P0-1b** i ją zastępuje. Po P0-3 `margin` przestaje być mechanizmem nadążania (staje się co najwyżej mnożnikiem bazy), a lead można zbić do 0.1–0.2 s.
- **P0-2 i P0-5 (logger)** są niezależne od P0-1 i P0-3 i powinny wejść pierwsze, bo bez nich każdy kolejny test jest trudniejszy do zmierzenia.

Innymi słowy: P0-2 ma sens bezwarunkowo, P0-1 ma sens **tylko w wariancie 2.1 (sam lead)**, a wariant `margin = 1.0` należy traktować jako narzędzie diagnostyczne, nie poprawkę.

---

## 3. P0-2 — `tracking_pos_max_lead_seconds` nie jest wczytywany (błąd konfiguracji)

To najważniejszy błąd „cichy”. Pole istnieje w [`include/config/mount_config.h:201`](../../include/config/mount_config.h) z domyślną wartością `2.0`, ale:

- [`src/config/configuration.cpp:282-285`](../../src/config/configuration.cpp) **nie zawiera** `tracking_pos_max_lead_seconds`,
- [`src/config/configuration.cpp:562-566`](../../src/config/configuration.cpp) **nie zapisuje** go,
- [`src/config/configuration.cpp:962-965`](../../src/config/configuration.cpp) **nie ustawia** go w defaultach,
- [`src/main.cpp:269-271`](../../src/main.cpp) **nie kopiuje** go z `MountConfig` do konfiguracji kontrolera.

Skutek: `configured_lead_s = 2.0`, `max_lead_s = 2.0`, więc `adaptive_lead_s_` ma zakres ruchu **zero** — rekomendacja nr 3 z analizy jest obecnie niewykonalna mimo poprawnego wpisu w JSON.

### 3.1 `include/config/configuration.h`

Po [`configuration.h:161`](../../include/config/configuration.h):

```cpp
double tracking_pos_velocity_factor{1.0};
double tracking_pos_lead_seconds{0.5};
double tracking_pos_max_lead_seconds{2.0};   // górna granica adaptacyjnego leadu
double tracking_pos_velocity_margin{1.0};
```

### 3.2 `src/config/configuration.cpp` — load

Po linii 283:

```cpp
config.tracking_pos_lead_seconds = mount.value("tracking_pos_lead_seconds", 0.5);
config.tracking_pos_max_lead_seconds = mount.value("tracking_pos_max_lead_seconds", 2.0);
config.tracking_pos_velocity_margin = mount.value("tracking_pos_velocity_margin", 1.0);
```

### 3.3 `src/config/configuration.cpp` — save

Po linii 564:

```cpp
mount["tracking_pos_lead_seconds"] = config.tracking_pos_lead_seconds;
mount["tracking_pos_max_lead_seconds"] = config.tracking_pos_max_lead_seconds;
mount["tracking_pos_velocity_margin"] = config.tracking_pos_velocity_margin;
```

### 3.4 `src/config/configuration.cpp` — defaults

Po linii 963:

```cpp
mount_default.tracking_pos_lead_seconds = 0.5;
mount_default.tracking_pos_max_lead_seconds = 2.0;
mount_default.tracking_pos_velocity_margin = 1.0;
```

### 3.5 `src/main.cpp` — propagacja

Po linii 270:

```cpp
mount_cfg.tracking_pos_lead_seconds = cfg_mount.tracking_pos_lead_seconds;
mount_cfg.tracking_pos_max_lead_seconds = cfg_mount.tracking_pos_max_lead_seconds;
mount_cfg.tracking_pos_velocity_margin = cfg_mount.tracking_pos_velocity_margin;
```

### 3.6 Walidacja

W [`validateTrackingConfig()`](../../src/controllers/mount_controller.cpp:9811) dodać ostrzeżenie, gdy `max_lead < lead`:

```cpp
if (config_.mount_config.tracking_pos_max_lead_seconds <=
    config_.mount_config.tracking_pos_lead_seconds) {
    MOUNT_LOG_WARN("tracking_pos_max_lead_seconds ({} s) <= tracking_pos_lead_seconds "
                   "({} s): adaptive lead has no range; running with a fixed lead.",
                   config_.mount_config.tracking_pos_max_lead_seconds,
                   config_.mount_config.tracking_pos_lead_seconds);
}
```

---

## 4. P0-3 — profil prędkości oparty na uchybie zamiast stałego marginesu

### 4.1 Problem w kodzie

W [`mount_controller.cpp:3911-3921`](../../src/controllers/mount_controller.cpp) prędkość profilu jest stała:

```cpp
const double base_rate_axis1 = ...;
double pos_vel_axis1 = std::clamp(base_rate_axis1 * pos_vel_margin * snap_rate_factor,
                                  0.0, tracking_rate_cap);
```

Zwiększenie `pos_vel_margin` ponad 1.0 powoduje stop-start; ustawienie 1.0 pozostawia nieograniczony (choć stały) lag po każdej zmianie obciążenia. Rozwiązaniem jest prędkość profilu zależna od chwilowego uchybu, ale **nigdy mniejsza niż prędkość śledzenia**.

### 4.2 Proponowana logika

Obliczenia `catch_res1/catch_res2` są już dostępne w [`mount_controller.cpp:4078-4079`](../../src/controllers/mount_controller.cpp), po wyznaczeniu `ref1/ref2`. Należy przenieść wyliczenie `pos_vel_axis1/2` **za** ten fragment i zastąpić je helperem:

```cpp
// Profil prędkości w trybie pozycyjnym: minimalna prędkość = prędkość
// śledzenia (napęd nigdy nie staje), a nadwyżka uchybu jest domykana w
// zadanym czasie. Deadband w stopniach servo (jeden kwant 6064h to
// ~0.1758° servo) zapobiega pompowaniu prędkości przez szum pomiarowy.
constexpr double kTrackLagTimeConstantS = 3.0;
constexpr double kTrackLagDeadbandServoDeg = 0.10;

auto trackingProfileVelocity = [&](double base_rate, double residual_servo) {
    double v = base_rate;
    if (residual_servo > kTrackLagDeadbandServoDeg) {
        v = std::max(v, residual_servo / kTrackLagTimeConstantS);
    }
    return std::clamp(v * snap_rate_factor, 0.0, tracking_rate_cap);
};

double pos_vel_axis1 = have_act
    ? trackingProfileVelocity(base_rate_axis1, catch_res1)
    : std::clamp(base_rate_axis1 * snap_rate_factor, 0.0, tracking_rate_cap);
double pos_vel_axis2 = have_act
    ? trackingProfileVelocity(base_rate_axis2, catch_res2)
    : std::clamp(base_rate_axis2 * snap_rate_factor, 0.0, tracking_rate_cap);
```

Właściwości:

- dla uchybu ≤ 0.1° servo prędkość wynosi dokładnie `base_rate` — brak cyklicznego przyspieszania i zatrzymywania;
- przy leadzie 2 s uchyb ≈ 3° servo → prędkość ≈ `1.504 + 3.0/3.0 = 2.5 dps` (≈1.66× sidereal), lag domyka się w ~3 s;
- przy leadzie 0.4 s uchyb ≈ 0.6° servo → prędkość ≈ `1.504 + 0.2 = 1.7 dps` (≈1.13× sidereal), czyli łagodny zapas wystarczający do domknięcia leadu bez widocznego przyspieszenia;
- po zbliżeniu do deadbandu prędkość wraca do `base_rate`, więc napęd **zwalnia do prędkości śledzenia, a nie do zera**;
- **zaimplementowano korektę o lead:** uchyb sterujący to `|target − actual| − |lead|`, więc regulator odzyskuje tylko rzeczywistą stratę (postój, wzrost oporu), a nie zamierzone wyprzedzenie. Dzięki temu offset nie pogarsza się mimo pozostawienia `lead = 2.0 s`;
- brak zależności od `tracking_pos_velocity_margin` — parametr można pozostawić jako mnożnik bazowy (domyślnie 1.0) lub oznaczyć jako deprecated.

Uwaga implementacyjna: `catchup_active_axis1_` i blok „exact-stop catch-up” ([`4152-4159`](../../src/controllers/mount_controller.cpp)) nadal działają i nadpisują `pos_vel_axis1` przez `std::max(...)`. To jest pożądane dla dużych uchybów (Slew & Track), ale próg `close1` należy sprawdzić, aby nie przełączał trybu przy normalnym leadzie.

### 4.3 Alternatywa awaryjna

Jeśli po P0-3 nadal będą 3–8 s zamrożenia, to nie jest to już piłokształt, a problem komunikacji/napędu — patrz P1-6.

---

## 5. P0-4 — telemetria: odróżnić kwantyzację od rzeczywistego postoju

### 5.1 Kluczowa obserwacja

`0.175781°` servo to dokładnie **64 counts** przy `encoder_counts_per_degree = 364.08888889` (64 / 364.0889 = 0.17578). Jest to rozdzielczość **użytkowa obiektu 6064h**, a nie rozdzielczość celu:

- cel (`607Ah`) jest liczony jako `position_deg × 364.0889`, więc jego zdolność rozdzielcza to ~0.00275° servo (≈0.03" na niebie) — cel **nie jest** zgrubny;
- `pdo_update_rate = 100` ms w [`config/mount/canopen_stm42m.json:139`](../../config/mount/canopen_stm42m.json), a kwant 0.1758° przy 1.5 dps trwa ~117 ms — dlatego próbki pokazują naprzemiennie 0, 0.35, 0.7, 1.05 dps. Te wartości w CSV są **artefaktem próbkowania i kwantyzacji 6064h**, a nie rzeczywistą prędkością.

To wyjaśnia:
- 2.0% czasu „< 0.1 dps” i 9.2% przyrostów „0.000000°” — częściowo aliasing;
- „jitter 5 s” 1.42" — w dużej mierze szum kwantyzacji pozycji.

**Nie należy optymalizować sterowania pod te liczby.** Trzeba najpierw zmierzyć rzeczywistą prędkość.

### 5.2 Minimalna poprawka diagnostyczna (bez zmiany PDO)

W bloku diag [`canopen_hal.cpp:478-494`](../../src/hal/canopen_hal/canopen_hal.cpp) `raw_vel` pochodzi z `st.actual_velocity`, które na ścieżce PDO jest **zawsze 0**. Dodać odczyt SDO 606Ch raz na 5 s, obok 6081h:

```cpp
uint32_t profile_vel = 0, actual_vel = 0;
uint8_t psize = 0;
if (iface) {
    iface->readSDO(static_cast<uint8_t>(axis_id_), 0x6081, 0x00, profile_vel, psize);
    iface->readSDO(static_cast<uint8_t>(axis_id_), 0x606C, 0x00, actual_vel, psize);
}
CANOPEN_LOG_INFO(
    "axis {} diag: sw=0x{:04X} bit12={} raw_vel={} est_vel={:.3f}°/s "
    "pos={:.1f}° 6081h={} 606Ch={}",
    axis_id_, st.status_word, (st.status_word & 0x1000) ? 1 : 0,
    static_cast<int32_t>(actual_vel), actual_velocity_.load(),
    actual_position_.load(), static_cast<int32_t>(profile_vel),
    static_cast<int32_t>(actual_vel));
```

### 5.2.1 Uwaga z pierwszego testu

W logu po wdrożeniu odczyt `606Ch` przez SDO zwrócił **0** na obu osiach (`raw_vel=0 (606Ch=0)`), mimo że RA jechała ~1.5 dps. Oznacza to, że ten konkretny STM42M nie udostępnia `606Ch` w oczekiwanej postaci (albo wymaga innego indeksu/skalowania). Nie wpływa to na detekcję postoju — ta opiera się na pozycji `6064h` — ale do dalszej diagnostyki trzeba sprawdzić `6069h` (velocity sensor actual) lub mapowanie TPDO z `606Ch`.

### 5.3 Docelowa poprawka telemetrii

1. `pdo_update_rate: 100 → 20` ms, o ile obciążenie magistrali na to pozwala (TPDO1 to 1 ramka na 20 ms na oś; przy 1 Mbit/s jest to pomijalne).
2. Rozszerzyć mapowanie TPDO2 (0x1A01) o `606Ch` (actual velocity, 4 B) — albo dodać osobny event-driven TPDO, aby nie przekroczyć 8 B na TPDO1.
3. W `updateStatus()` skrócić okno estymacji prędkości z pozycji, gdy dostępne jest 606Ch — wtedy `actual_velocity_` bierze wartość z napędu, a nie z delty 64-count.

Efekt: analiza przestanie raportować „postoje 0.2–0.6 s” tam, gdzie napęd jedzie, a prawdziwe zamrożenia 1–8 s staną się jednoznaczne.

---

## 6. P0-5 — naprawa zerowych kolumn `tracking_error_*`

### 6.1 Przyczyna

`tracking_error_ra_` i `tracking_error_dec_` są tylko:
- inicjalizowane ([`514-516`](../../src/controllers/mount_controller.cpp)),
- przepisywane do statusu ([`5412-5413`](../../src/controllers/mount_controller.cpp), [`9368-9369`](../../src/controllers/mount_controller.cpp)),
- zapisywane/odczytywane w stanie ([`7334-7335`](../../src/controllers/mount_controller.cpp), [`7433-7434`](../../src/controllers/mount_controller.cpp)).

Nigdzie nie są wyliczane, więc CSV zawsze zawiera `0.000`.

### 6.2 Poprawka w `getStatus()`

W [`getStatus()`](../../src/controllers/mount_controller.cpp:5295) po wyliczeniu `ra_hours` i `dec_deg` ([`5513-5514`](../../src/controllers/mount_controller.cpp)):

```cpp
if (state_ == MountStatus::State::TRACKING ||
    state_ == MountStatus::State::MERIDIAN_FLIP) {
    // RA: różnica w godzinach, zawinięta do [-12, +12], przeliczona na
    // sekundy łuku NA NIEBIE (cos Dec) — zgodnie z metodyką analizy CSV.
    double dra_h = std::remainder(ra_hours - tracking_target_ra_hours_, 24.0);
    status.tracking_error_ra = dra_h * 15.0 * 3600.0 *
        std::cos(tracking_target_dec_deg_ * M_PI / 180.0);
    status.tracking_error_dec =
        (dec_deg - tracking_target_dec_deg_) * 3600.0;
} else {
    status.tracking_error_ra = 0.0;
    status.tracking_error_dec = 0.0;
}
```

Następnie **usunąć** wcześniejsze bezwarunkowe przypisania w [`5412-5413`](../../src/controllers/mount_controller.cpp):

```cpp
status.tracking_error_ra = tracking_error_ra_;
status.tracking_error_dec = tracking_error_dec_;
```

### 6.3 Spójność z `notifyStatusChanged()` i stanem

Aby subskrybenci callbacków dostawali te same wartości, wydzielić helper (np. `computeTrackingErrorArcsec(ra, dec, &ra_err, &dec_err)`) i użyć go również w [`notifyStatusChanged()`](../../src/controllers/mount_controller.cpp:9342). Pola `tracking_error_ra_/dec_` można:
- pozostawić dla kompatybilności wstecznej zapisu stanu (będą zerami), albo
- usunąć z serializacji i z klasy po potwierdzeniu, że nic ich nie konsumuje (obecnie tylko `getStatus()`/`notifyStatusChanged()`).

**Ważne:** nic w torze bezpieczeństwa nie czyta `tracking_error_ra/dec` (watchdog używa własnych pól), więc wypełnienie tych wartości nie zmienia zachowania zabezpieczeń.

### 6.4 Skutek

- CSV `tracking_error_ra_arcsec` / `tracking_error_dec_arcsec` staną się zgodne z przeliczaniem z pozycji (różnica < 0.1").
- Zniknie potrzeba liczenia błędów w [`analyze_tracking_csv.py`](../../tools/analysis/analyze_tracking_csv.py) — skrypt może je tylko walidować.

---

## 7. P1-6 — nieblokujące potwierdzenie setpointu (bit12)

### 7.1 Problem

[`setPositionTargetPdo()`](../../src/controllers/canopen_interface.cpp:759) wysyła dwie ramki (`bit4=0`, potem `bit4=1`) i nie sprawdza `set-point acknowledge` (bit12). Komentarz w kodzie ([`801-806`](../../src/controllers/canopen_interface.cpp)) potwierdza, że klasyczny handshake powodował „Drive stall during tracking”. Obecne rozwiązanie jest szybkie, ale **cicho gubi setpointy**, gdy napęd nie zdąży przetworzyć poprzedniego.

Statusword z bit12 jest już dostępny bez transakcji CAN przez [`getCachedDriveStatus()`](../../include/controllers/canopen_interface.h:69) (`pdo_cache_[node].status_word`, mapowane jako 6041h w TPDO1).

### 7.2 Propozycja: handshake bez blokowania

W `CanOpenInterface` dodać per-node stan:

```cpp
struct SetpointAckState {
    std::chrono::steady_clock::time_point waiting_since{};
    uint64_t skipped{0};
    uint64_t timeouts{0};
};
SetpointAckState setpoint_ack_[128];
```

W `setPositionTargetPdo()`, przed wysłaniem nowej krawędzi:

```cpp
CanOpenStatus st;
const bool have_sw = getCachedDriveStatus(axis_id, st);
const bool ack_busy = have_sw && (st.status_word & 0x1000) != 0;

if (ack_busy) {
    auto& s = setpoint_ack_[node];
    if (s.waiting_since.time_since_epoch().count() == 0) {
        s.waiting_since = std::chrono::steady_clock::now();
    }
    const double waited =
        std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                      s.waiting_since).count();
    if (waited < 0.200) {
        ++s.skipped;      // napęd jeszcze nie przyjął poprzedniego setpointu
        return true;      // pomiń tę aktualizację, nie blokuj wątku IO
    }
    ++s.timeouts;         // bit12 wisi > 200 ms — wymuś sekwencję i zaloguj
    CANOPEN_LOG_WARN("setPositionTargetPdo: node {} bit12 stuck for {:.0f} ms "
                     "(skipped={}, timeouts={}); forcing new setpoint",
                     node, waited * 1000.0, s.skipped, s.timeouts);
} else {
    setpoint_ack_[node].waiting_since = {};
}
```

Po wysłaniu `f2` (`kCwNewSetpoint`) ustawić `waiting_since = now`, jeśli bit12 nie był jeszcze widoczny.

Zalecenia dodatkowe:

- Zwiększyć odstęp między `f1` i `f2` z ~2 ms do co najmniej jednego cyklu napędu (5–10 ms) — można to zrobić, rozbijając wysyłkę na dwa ticki wątku IO (200 Hz = 5 ms): `f1` w ticku N, `f2` w ticku N+1. To gwarantuje, że napęd zobaczy opadające zbocze bit4 przed kolejnym narastającym.
- Dodać do statusu/liczników: `setpoint_skipped_total`, `setpoint_timeout_total`. Bez tego problem pozostaje niewidoczny.
- Parametryzacja: `pdo_setpoint_ack` (bool, domyślnie `true` po testach) i `pdo_setpoint_timeout_ms` (domyślnie 200).

### 7.3 Ograniczenie

`pdo_update_rate = 100 ms` oznacza, że bit12 jest próbkowany rzadziej niż cel jest aktualizowany (20 Hz). Dlatego P1-6 **wymaga** P0-4 (szybszy TPDO). Bez tego handshake będzie fałszywie „zajęty” i zacznie pomijać setpointy.

---

## 8. P1-7 — real-time dla wątku IO

[`trackingIoWriterLoop()`](../../src/controllers/mount_controller.cpp:1636) próbuje `SCHED_FIFO`, ale przy braku uprawnień kończy na CFS z ostrzeżeniem ([`1648-1653`](../../src/controllers/mount_controller.cpp)).

### 8.1 Drop-in systemd

Dodać np. `deploy/systemd/astro-mount.service.d/rt.conf`:

```ini
[Service]
LimitRTPRIO=40
LimitMEMLOCK=infinity
AmbientCapabilities=CAP_SYS_NICE
```

Wartość `LimitRTPRIO` musi być ≥ `io_realtime_priority` (obecnie 40 w [`config/mount/canopen_stm42m.json:406`](../../config/mount/canopen_stm42m.json)).

### 8.2 Weryfikacja

Po starcie:

```sh
chrt -p $(pgrep -f astro_mount | head -1)     # wątek główny
ps -L -o pid,tid,class,rtprio,comm -p $(pgrep -f astro_mount | head -1)
```

Oczekiwane: wątek `track-io` z `SCHED_FIFO` i `rtprio=40`, oraz log `io writer thread: SCHED_FIFO priority 40 enabled`.

### 8.3 Dodatkowa diagnostyka

W wątku IO mierzyć opóźnienie wybudzenia:

```cpp
const auto wake = std::chrono::steady_clock::now();
std::this_thread::sleep_until(next_tick);
const double late_ms = std::chrono::duration<double, std::milli>(
    std::chrono::steady_clock::now() - next_tick).count();
```

i publikować maksimum/percentyl (np. w statusie lub CSV). To bezpośrednio odpowiada na pytanie z §8.4 analizy, czy zamrożenia pochodzą z opóźnień wątku.

---

## 9. P1-8 — korekta offsetu ~−9"/−2.1"

Po wdrożeniu P0-1…P0-3 offset powinien spaść do ≈ `lead × 15"/s × cos Dec` (dla lead 0.4 s ≈ 4.2"). Dalej:

1. Wykonać sync na gwiazdę po ustabilizowaniu pozycjonowania (nie w trakcie sekwencji postojów).
2. Jeśli mount ma model TPoint, wykonać kalibrację wielogwiazdową — offset RA/Dec jest stały, więc model go wchłonie.
3. Nie korygować offsetu przez zmianę prędkości śledzenia — dryf jest < 0.1"/h, więc zmiana prędkości pogorszyłaby sprawę.
4. Opcjonalnie: dodać do `tools/analysis` raport mediany błędu z pierwszych 10 minut i sugerowaną poprawkę sync (bez automatycznego zapisu).

**Uwaga:** dopóki postoje osi RA występują, offset mierzony z całej sesji jest zawyżony o ogon zdarzeń — analiza sama to zaznacza (maks. RA +65.3" to ogon zamaskowanego zdarzenia).

---

## 10. P2-9 — PEC: okres i faktyczne zastosowanie

### 10.1 Okres błędu cyklicznego przy przekładni harmonicznej 1:360

Montaż **nie ma ślimaka** — na każdej osi jest przekładnia harmoniczna o przełożeniu **1:360**. To prostuje dwie rzeczy z analizy i z tego dokumentu:

- pola `worm_ratio`, `worm_teeth`, `worm_wheel_teeth` w konfiguracji to **nazwy legacy**. `worm_ratio: 360` odpowiada przełożeniu harmonicznemu, a `worm_teeth: 0` / `worm_wheel_teeth: 0` są poprawne — **nie należy ich uzupełniać liczbą zębów**, bo zębów nie ma.
- `worm_cycle_seconds: 638` w [`config/pec/pec_config.json:4`](../../config/pec/pec_config.json) **nie ma uzasadnienia fizycznego** dla przekładni harmonicznej.

Okres błędu cyklicznego przekładni harmonicznej powtarza się **raz na obrót generatora fali** (czyli raz na obrót wału wejściowego):

```
T_in = 360° / ω_servo
```

Przy prędkości śledzenia `ω_servo = 1.5041 dps` daje to **≈239.3 s** (jeden obrót silnika = 1° osi teleskopu = 4 minuty RA). Druga harmoniczna przypada na **≈119.7 s**.

Zmierzone w analizie dominujące okresy to **208 s** i **106 s**. Stosunek `239.3 / 208 ≈ 1.15` oraz `119.7 / 106 ≈ 1.13`, czyli oba prążki leżą niżej o ten sam czynnik. To sugeruje **dodatkowy stopień redukcji ≈1.15:1 po stronie silnika** (pasek/pas lub przekładnia w `pulley/`) przed przekładnią harmoniczną. Wtedy rzeczywisty okres wejściowy wynosi ≈208 s, a druga harmoniczna ≈104 s — co zgadza się z tabelą z §6 analizy (208 s i 106 s).

Pozostałe wartości wymagają rozstrzygnięcia, a nie dopasowania „na oko”:

| Zmierzony okres | Interpretacja |
|---|---|
| **208 s** | najbardziej prawdopodobny okres obrotu generatora fali (z uwzględnieniem stopnia ≈1.15) |
| **106 s** | druga harmoniczna 208 s (`208 / 2 = 104`) — zgodne w granicach rozdzielczości periodogramu |
| 566 s | **nie jest** harmoniczną 208 s; kandydaci: okres obiegu paska/pas, beat lub dryf termiczny — wymaga identyfikacji z danymi 606Ch i położenia |
| 638 s | brak podstaw fizycznych dla harmonic 1:360 — nie używać |

Propozycja:

1. **Nie uzupełniać** `worm_teeth` / `worm_wheel_teeth` — przy harmonicznej są nieistotne. Zamiast tego udokumentować w konfiguracji, że `worm_ratio` oznacza przełożenie harmoniczne.
2. Sprawdzić mechanicznie, czy między silnikiem a generatorem fali jest pasek/pas (katalog `pulley/`, konfiguracja napędu). Jeśli tak — podać przełożenie; jeśli nie — przyjąć `T_in = 360 / ω_servo ≈ 239 s`.
3. Ustawić `worm_cycle_seconds` na **208 s** (jeśli potwierdzi się stopień ≈1.15) albo **239 s** (przekładnia bezpośrednia) i dopiero potem trenować PEC. `638 s` usunąć.
4. W modelu TPoint pole `cyclic_error_period: 360.0` ([`config/mount/canopen_stm42m.json:355`](../../config/mount/canopen_stm42m.json)) jest już poprawne koncepcyjnie: 360° **servo** = jeden obrót silnika. Warto tylko dopisać to w komentarzu, bo nazwa sugeruje ślimak. Amplituda `cyclic_error_amplitude` jest tam ustawiona na `0.0` (linia 354), więc korekta cykliczna TPoint obecnie nie działa.
5. Retraining PEC dopiero **po** usunięciu postojów z P0-1…P0-3 — inaczej skoki 40–90" zdominują estymację harmonicznych.

### 10.2 PEC nie jest wpięty w korektę montażu

[`pec/src/pec_service_impl.cpp`](../../pec/src/pec_service_impl.cpp:59-73) trenuje model na **syntetycznych** próbkach (`error_arcsec` z żądania gRPC), a `getCorrection()` nie jest wołane w pętli śledzenia. Oznacza to, że włączenie PEC **nie zmienia** ruchu montażu. To funkcja demonstracyjna, a nie aktywna korekta.

Propozycja:

- oznaczyć w API/UI status „PEC: trained but not applied”, aby nie sugerować aktywnej kompensacji;
- jeśli PEC ma działać: dodać składnik korekty do `new_axis1_target` z fazą liczoną od rzeczywistego położenia osi i okresu obrotu generatora fali (208 s lub 239 s — patrz 10.1), z ograniczeniem amplitudy i wyłączeniem podczas slew;
- priorytet niski: potencjalny zysk 1–2", podczas gdy postoje dają 40–90".

---

## 11. P2-10 — rozszerzenie CSV i logów diagnostycznych

Aby zamknąć §8.4/§8.6 analizy bez zgadywania, dodać do [`TrackingCsvSample`](../../include/logging/tracking_csv_logger.h:21) i [`mount_controller.cpp:574`](../../src/controllers/mount_controller.cpp) nowe kolumny:

| Kolumna | Znaczenie |
|---|---|
| `pos_error_axis1_deg` | `target − actual` (servo deg) dla osi RA |
| `pos_error_axis2_deg` | `target − actual` (servo deg) dla osi Dec |
| `lead_seconds` | bieżący `POS_LEAD_SECONDS` (weryfikacja adaptacji) |
| `pos_vel_axis1_dps` | bieżąca prędkość profilu (weryfikacja P0-3) |
| `statusword_axis1` | 6041h (bit11 limit, bit12 ACK, bit3 fault) |
| `statusword_axis2` | 6041h osi Dec |
| `pdo_age_ms` | wiek ostatniej próbki TPDO (detekcja zawieszenia linku) |
| `io_wake_late_ms` | opóźnienie wybudzenia wątku IO (P1-7) |
| `setpoint_skipped` | licznik pominiętych setpointów (P1-6) |
| `setpoint_timeouts` | licznik timeoutów bit12 (P1-6) |

Wymaga to zmiany nagłówka w [`tracking_csv_logger.cpp:24-25`](../../src/logging/tracking_csv_logger.cpp) i wiersza w [`tracking_csv_logger.cpp:188-191`](../../src/logging/tracking_csv_logger.cpp). To zmiana łamiąca format — [`analyze_tracking_csv.py`](../../tools/analysis/analyze_tracking_csv.py) musi czytać kolumny po nazwie, a nie po indeksie.

Alternatywa mniej inwazyjna: zapisywać te metryki w osobnym pliku `*.diag.csv` o niskiej częstotliwości (1 Hz), zostawiając główny CSV bez zmian.

---

## 12. Kolejność wdrożenia i kryteria akceptacji

| Krok | Zmiana | Kryterium sukcesu |
|---|---|---|
| 1 | P0-2 (load `max_lead`) + P0-5 (logger) | CSV ma niezerowe błędy; `max_lead` widoczny w konfiguracji |
| 2 | P0-1 bezpieczne (lead 0.4 przy **margin 1.1**) | brak skoków ΔRA > 20"; mediana RA w ±5"; brak narastania offsetu |
| 3 | P0-3 (profil z deadbandem) | prędkość rzeczywista nigdy nie spada do 0 przy `tracking=1`; brak postojów ≥1 s |
| 4 | P0-4 (606Ch + szybszy TPDO) | `raw_vel` ≠ 0; potwierdzenie, że część „postojów” to kwantyzacja |
| 5 | P1-7 (RT) | `track-io` na SCHED_FIFO; `io_wake_late_ms` p99 < 2 ms |
| 6 | P1-6 (ACK) | `setpoint_timeouts = 0`; brak zamrożeń 3–8 s |
| 7 | P1-8 (sync/TPoint) | offset RA/Dec < 2"; dryf nadal < 0.1"/h |
| 8 | P2-9/10 | PEC okres zgodny ze sprzętem; diagnostyka kompletna |

Uwaga do kolejności: jeśli P0-3 ma wejść od razu, **krok 2 można pominąć**. Jeśli krok 2 jest wykonywany, musi zawierać P0-2 i `max_lead = 0.4` — samo `lead = 0.4` bez ograniczenia `max_lead` zostanie wypchnięte z powrotem do 2.0 przez adaptację (patrz 2.4). Kroki 1 (P0-2 + P0-5) pozostają obowiązkowe niezależnie od wariantu.

Po każdym kroku uruchomić tę samą sesję referencyjną (RA 5.3114 h, Dec +46.022°) i porównać z [`analyze_tracking_csv.py`](../../tools/analysis/analyze_tracking_csv.py). Kryteria globalne po kroku 6:

- 0 zdarzeń postoju ≥1 s na godzinę (obecnie 110/h);
- p95 błędu RA w oknie 60 s < 10" (obecnie 29");
- 100% próbek w ±15" od średniej (obecnie 96%);
- dryf RA/Dec bez zmian (< 0.1"/h).

---

## 13. Ryzyka i rzeczy, których nie należy robić

1. **Nie zostawiać `tracking_pos_velocity_margin = 1.0` na pełną sesję** — napęd nie ma wtedy żadnego zapasu prędkości i nie odzyskuje lagu po postojach; przy 1158 s postojów z tej sesji teoretyczny narastający błąd to ~4.8°. To ustawienie tylko do krótkiego testu diagnostycznego (≤10 min).
2. **Nie ustawiać `margin < 1.0`** bez logiki z P0-3 — lag rośnie w sposób ciągły.
3. **Nie zwiększać `pos_vel_margin` powyżej 1.1** „dla dogonienia” — to jest bezpośrednia przyczyna piłokształtu; zamiast tego użyć P0-3.
4. **Nie zmieniać rozdzielczości celu (364.09 counts/deg)** — cel jest już drobnoziarnisty; problemem jest telemetria 6064h i sposób sterowania.
5. **Nie trenować PEC przed usunięciem postojów** — skoki 40–90" zdominują model i zepsują estymację harmonicznych.
6. **Nie zwiększać `pdo_update_rate` bez sprawdzenia obciążenia magistrali** — 20 ms to 50 ramek/s na oś TPDO plus RPDO; przy 1 Mbit/s powinno być bezpieczne, ale trzeba potwierdzić brakiem błędów CAN.
7. **Nie traktować `actual_rate_axis1_dps = 0` jako dowodu postoju** — przy kwantyzacji 6064h i próbkowaniu 100 ms jest to oczekiwane. Dowodem są dopiero 606Ch i statusword z P0-4.
8. **Nie wpisywać `worm_teeth` / `worm_wheel_teeth` dla przekładni harmonicznej** — to pola legacy; przy 1:360 są bez znaczenia, a wpisanie tam zębów wprowadzi błędny okres PEC. Okres błędu cyklicznego wynika z obrotu generatora fali (208 s lub 239 s), nie z liczby zębów.
