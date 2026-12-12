# Kompleksowa analiza projektu: stabilność, kompletność i możliwości ulepszeń

**Data analizy:** 2026-12-05 (aktualizacja i weryfikacja empiryczna: 2026-12-06)
**Zakres:** cały projekt — `src/`, `include/`, `lib/`, `proto/`, `db/`, `camera/`, `dome/`, `derotator/`, `focuser/`, `power/`, `sequencer/`, `weather/`, `notifications/`, `tests/`, `CMakeLists.txt`, `ascom/`, `config/`
**Charakter:** analiza statyczna + **build i uruchomienie testów** (weryfikacja empiryczna)

---

## 1. Podsumowanie wykonawcze

Projekt jest **rozbudowanym, dojrzałym prototypem inżynierskim** (sterownik montażu astronomicznego z pełnym ekosystemem: gRPC, INDI/ASCOM, CANopen, sekwencer, pogoda, powiadomienia, baza obiektów). Architektura jest w dużej mierze poprawna: warstwa HAL, modele numeryczne (TPOINT, Kalman, krzywa focusu, efemerydy, rotacja pola), maszyna stanów montażu i podział na procesy/subprocesy są przemyślane.

Względem audytu z 2026-12-03 **sześć problemów zostało naprawionych i zweryfikowanych**:

- ✅ **Biegun refrakcji** — [`src/core/astronomical_calculations.cpp:202`](../src/core/astronomical_calculations.cpp:202) ma teraz dolny próg `alt < -1° → 0`, epsilon na mianownik `alt + 5.11` i jawny test `std::isfinite(r)`. Commit `5fdb54b`.
- ✅ **`startTracking` blokujący RPC** — usunięto pętlę `while (targetReached())` w [`src/controllers/mount_controller.cpp:2409`](../src/controllers/mount_controller.cpp:2409); slejw asynchroniczny. Zweryfikowane: `test_mount_controller` 145/145, `test_hal_integration` 37/37.
- ✅ **Zawieszanie gRPC przy zamykaniu** — [`src/api/grpc_server.cpp:110`](../src/api/grpc_server.cpp:110) używa `Shutdown(deadline 2 s)` i wywołuje `service_->notifyShutdown()`; [`src/api/service_impl.cpp:293`](../src/api/service_impl.cpp:293) (`WatchState`) sprawdza `shutting_down_`; [`src/main.cpp:821`](../src/main.cpp:821) zatrzymuje napędy przed serwerem. Zweryfikowane: `TrackObject` i wszystkie testy `WatchState_*` kończą się czysto (exit 0).
- ✅ **Nieskuteczne limity osi HA** — usunięto zwijanie osi1 do `[-180°, 180°]` w [`computeSoftLimits()`](../src/controllers/mount_controller.cpp:356) i wyeliminowano `wrapHaTargetToLimits()`; limity `±270°` działają teraz na **niezawiniętej, home-referenced** współrzędnej HA ([`evaluateSoftLimits()`](../src/controllers/mount_controller.cpp:9377), [`targetExceedsSoftLimits()`](../src/controllers/mount_controller.cpp:9440)). Zweryfikowane 149/149 testów `test_mount_controller`, w tym 4 nowe testy granic `±270°` poza `±180°`.
- ✅ **Niespójna skala czasu (GMST vs GAST, UTC jako UT1)** — [`core/sidereal_time.h`](../include/core/sidereal_time.h) liczy teraz **GAST IAU 2006/2000A** przez `iauGst06a()`; UTC jest jawnie konwertowane na UT1/TT (`iauUtcut1()`, `iauUtctai()`, `iauTaitt()`) z konfigurowalnym `mount.dut1_seconds`. Te same skale obowiązują w alt/az, nutacji, ERA i efemerydach. Zweryfikowane 27/27 `test_astronomical_calculations` (4 nowe testy skal czasu), 149/149 `test_mount_controller`, 68/68 `test_ephemeris_tracker`, 37/37 `test_hal_integration`.
- ✅ **PEC: guardy i RMS** — [`startTraining()`](../src/models/pec_model.cpp:29) i [`setData()`](../src/models/pec_model.cpp:124) sanityzują `worm_cycle_seconds`/`sample_rate_hz`, [`getCorrectionAtTime()`](../src/models/pec_model.cpp:109) nie dzieli przez zero, a RMS jest liczone względem średniej ([`pec_model.cpp:96`](../src/models/pec_model.cpp:96)). Nowy `test_pec_model`: 6/6.

Wszystkie problemy **P0 i P1** z tabeli są naprawione; pozostają pozycje **P2**.

**Ocena ogólna:** kod jest **utrzymywalny w stopniu umiarkowanym** i **numerycznie zdyscyplinowany**, ale **nie gotowy do pracy bez nadzoru**. Główne ryzyka: dwa monolity i pozostałe P2 (m.in. CANopen `sleep_for`, brak timeoutów/sanitizerów w CI).

### Tabela priorytetów (skonsolidowana)

| Priorytet | Problem | Wpływ | Lokalizacja | Status |
|---|---|---|---|---|
| ~~P0~~ | ~~biegun refrakcji `alt = -5.11°`~~ | ~~`NaN` w pozycji/śledzeniu~~ | [`astronomical_calculations.cpp:202`](../src/core/astronomical_calculations.cpp:202) | ✅ naprawiony (`5fdb54b`) |
| ~~P0~~ | ~~`Shutdown()` bez deadline + `WatchState` bez flagi zamykania~~ | ~~proces nie kończy pracy; napędy nie zostają zatrzymane~~ | [`grpc_server.cpp:110`](../src/api/grpc_server.cpp:110), [`service_impl.cpp:293`](../src/api/service_impl.cpp:293) | ✅ naprawiony (2026-12-06) |
| ~~P0~~ | ~~zwijanie osi HA psuje limity `±270°`~~ | ~~brak ochrony przed skręceniem kabli / kolizją~~ | [`mount_controller.cpp:356`](../src/controllers/mount_controller.cpp:356), [`mount_controller.cpp:9440`](../src/controllers/mount_controller.cpp:9440) | ✅ naprawiony (2026-12-06) |
| ~~P1~~ | ~~`startTracking` synchronicznie slewtuje i blokuje RPC~~ | ~~timeouty INDI/ASCOM, 3 testy niezaliczone, testy HIL ~83 s~~ | [`mount_controller.cpp:2409`](../src/controllers/mount_controller.cpp:2409) | ✅ naprawiony (2026-12-06) |
| ~~P1~~ | ~~GMST liniowy vs GAST (SOFA), UTC jako UT1~~ | ~~błąd do ~16″ w kącie godzinnym~~ | [`sidereal_time.h`](../include/core/sidereal_time.h), [`astronomical_calculations.cpp:261`](../src/core/astronomical_calculations.cpp:261) | ✅ naprawiony (2026-12-06) |
| ~~P1~~ | ~~`detach()` przechwytujący `this`~~ | ~~use-after-free przy zamykaniu~~ | [`mount_controller.cpp:9594`](../src/controllers/mount_controller.cpp:9594) (supervisor) | ✅ naprawiony (2026-12-06) |
| ~~P1~~ | ~~PEC: brak guardu na `worm_cycle_seconds == 0`, RMS względem zera~~ | ~~`inf`/`NaN`, błędna statystyka~~ | [`pec_model.cpp:29`](../src/models/pec_model.cpp:29), [`pec_model.cpp:96`](../src/models/pec_model.cpp:96), [`pec_model.cpp:109`](../src/models/pec_model.cpp:109) | ✅ naprawiony (2026-12-06) |
| **P2** | monolity `mount_controller.cpp` (11 647 linii) i `service_impl.cpp` (2 611 linii) | koszt zmian, ryzyko regresji jednostek | patrz §6 | ❌ nadal obecne |
| **P2** | CANopen oparte na stałych `sleep_for` | kruche na obciążonym systemie | [`canopen_interface.cpp:177`](../src/controllers/canopen_interface.cpp:177) | ❌ nadal obecne |
| **P2** | testy integracyjne bez timeoutów / sanitizerów | flakiness, długie wiszenie CI | [`CMakeLists.txt:608`](../CMakeLists.txt:608) | ❌ nadal obecne |

---

## 2. Metodyka

- **Przegląd statyczny** źródeł i nagłówków.
- **Build:** `cmake --build build --parallel 4` — sukces (100%, wszystkie cele).
- **Testy szybkie:** `ctest --timeout 90 -E "GrpcIntegrationTest|MountControllerTest|HALIntegrationTest"` — **21/21 przeszło** w 10,76 s.
- **Testy problematyczne:** uruchomione osobno z `timeout` i logowaniem do pliku.
- Analiza wątków i cyklu życia: `join`/`detach`/`Shutdown`/kolejność niszczenia.
- Analiza numeryczna: jednostki, dziedziny funkcji, miejsca osobliwe, warunkowanie macierzy.

**Ograniczenia:** brak ASAN/UBSAN/TSAN, brak testów na fizycznym sprzęcie CANopen, brak walidacji względem zewnętrznego ephemeris (JPL Horizons / IMCCE).

---

## 3. Status budowy i testów (empiryczny, 2026-12-06)

| Krok | Wynik |
|---|---|
| Build `cmake --build build --parallel 4` | ✅ 100% — wszystkie 33 cele zbudowane |
| `ctest` (21 testów szybkich) | ✅ **21/21 passed** (10,76 s) |
| `test_mount_controller` | ✅ **145/145 passed** (po naprawie R3) |
| `test_grpc_integration` | ✅ testy zamykania/strumieni przechodzą; cały zestaw wciąż długi (synchroniczne slewy w `DeterminePolePosition`/`ConcurrentSlewAndGetState`) |
| `test_hal_integration` | ✅ **37/37 passed** (po naprawie R3; wcześniej >120 s) |

### 3.1 Trzy testy `test_mount_controller` — przyczyna i naprawa

Przed naprawą R3 trzy testy padały z jednej przyczyny — **synchronicznego slewu w `startTracking`** (testy zakładały, że pozycja zostaje na parku, a kontroler najpierw slejtował do celu):

| Test | Objaw przed naprawą | Po naprawie R3 |
|---|---|---|
| `StartTrackingSetsTargets` ([`test_mount_controller.cpp:335`](../tests/test_mount_controller.cpp:335)) | diff 0,0181° > 0,01° (dryf LST podczas 4,3 s slewu) | ✅ OK (47 ms) |
| `SoftLimitWarningDuringTracking` ([`test_mount_controller.cpp:1980`](../tests/test_mount_controller.cpp:1980)) | deceleration_active true (axis2=45° po slewie) | ✅ OK (348 ms) |
| `SoftLimitStatusFields` ([`test_mount_controller.cpp:2242`](../tests/test_mount_controller.cpp:2242)) | distance_axis1 = 143,15° < 200 | ✅ OK (339 ms) |

Naprawa polegała na usunięciu pętli `while (targetReached())` w [`mount_controller.cpp:2427`](../src/controllers/mount_controller.cpp:2427) — `startTracking` wydaje teraz **asynchroniczne** polecenie slew i natychmiast zwraca sterowanie; pętla śledzenia oraz profil catch-up w trybie pozycyjnym doprowadzają montaż do celu w tle.

### 3.2 `test_grpc_integration` — naprawiony problem zamykania

Po naprawach R3 i R1 testy krytyczne dla zamykania kończą się czysto:

- `TrackObject` — ✅ 51 ms (wcześniej wisiał na synchronicznym slewie),
- `WatchState_ReceivesStreamOfUpdates` / `WatchState_ReflectsChangingState` / `WatchState_Cancellation` — ✅ 542/440/133 ms (wcześniej blokowały `Shutdown()` bez terminu).

Pełny zestaw nadal trwa długo, ale z powodu **synchronicznych slewów w ciałach testów** (`DeterminePolePosition` z procedurą dryfu, `ConcurrentSlewAndGetState` z wieloma slewami), a nie zamykania.

### 3.3 `test_hal_integration` — naprawiony

Przed naprawą `MountControllerWithHALStartTracking` trwał **83,5 s** (synchroniczny slew ~129° przy 1,6°/s). Po naprawie cały zestaw **37/37** przechodzi w granicach timeoutu.

---

## 4. Stabilność numeryczna

### 4.1 Naprawione

#### N2 (naprawione). Biegun refrakcji Saemundssona

[`src/core/astronomical_calculations.cpp:202`](../src/core/astronomical_calculations.cpp:202) — dodano:

```cpp
if (altitude < -1.0) return 0.0;              // poniżej horyzontu refrakcja nie ma sensu
double denom = alt_clamped + 5.11;
if (std::abs(denom) < 1e-9) denom = std::copysign(1e-9, denom);
double r = 1.02 / tan((alt_clamped + 10.3 / denom) * D2R);
if (!std::isfinite(r) || r < 0.0) r = 0.0;    // łapie NaN/Inf
```

Zweryfikowane: build OK, `AstronomicalCalculationsTest` przechodzi.

### 4.2 Pozostałe (niezmienione)

#### N1. Skala czasu: GMST liniowy vs GAST, UTC jako UT1 — ✅ naprawione (2026-12-06)

**Przyczyna (stan przed poprawką):** kontroler i INDI liczyły HA z liniowego GMST (IAU 1982) na UTC, a konwersje alt/az używały `iauGst94()` — dwa różne „nieba” w jednym procesie. Brakowało równania równonocy (~16,5″) i DUT1 (do ~13,5″).

**Rozwiązanie:** [`include/core/sidereal_time.h`](../include/core/sidereal_time.h) jest jedynym źródłem czasu gwiazdowego:
- UTC → UT1/TT przez `iauUtcut1()` + `iauUtctai()` + `iauTaitt()` (tablica sekund przestępnych SOFA),
- GAST IAU 2006/2000A przez `iauGst06a()` (nie liniowy GMST),
- DUT1 z konfiguracji `mount.dut1_seconds` (§6.1 `konfiguracja_sterownika.md`), walidacja `|DUT1| ≤ 0.9 s`,
- alt/az, nutacja, ERA i efemerydy używają jawnie UT1/TT zamiast UTC.

**Weryfikacja:** `test_astronomical_calculations` (27/27, w tym `TimeScalesConvertUtcToUt1AndTt`, `GastIncludesEquationOfTheEquinoxes`, `SiderealTimeRespondsToDut1`, `LastIsGastPlusLongitudeAndDrivesAltAz`), `test_mount_controller` 149/149, `test_ephemeris_tracker` 68/68, `test_hal_integration` 37/37.

**Uwaga eksploatacyjna:** `dut1_seconds = 0` jest bezpiecznym domyślnym, ale nie sub-arcsecond — wartość należy aktualizować z IERS Bulletin A / `finals2000A`.

#### N3. Limity osi HA — naprawione (EQUATORIAL)

**Przyczyna:** [`computeSoftLimits()`](../src/controllers/mount_controller.cpp:356) zwijał oś1 do `[-180°, 180°]` mimo limitów `±270°`; odległość do limitu była ≥ 90° zawsze, więc warning/decel/hard-limit nigdy nie zadziałały. Dodatkowo `wrapHaTargetToLimits()` zwijał cel do `[-180°, 180°]` i korygował o ±360° tylko poza `±270°` (czyli nigdy), a `targetExceedsSoftLimits()` porównywał wartość niezawiniętą — oba tory używały różnych układów współrzędnych.

**Rozwiązanie:** limity osi1 są **absolutne i home-referenced** na niezawiniętej współrzędnej multi-turn (`axis*_position_ / gear_ratio`). `computeSoftLimits()` składa wyłącznie oś2 (Dec-like). Gdy zakotwiczony cel wypada poza limitem, walidacja celu ([`targetExceedsSoftLimits()`](../src/controllers/mount_controller.cpp:9440)) najpierw **przestawia go na odpowiednik o pełny obrót wewnątrz zakresu** (ruch `< 360°`; oba końce są w dozwolonym nawinięciu, więc kabel nie przechodzi przez ogranicznik), a odrzuca dopiero wtedy, gdy żaden odpowiednik nie mieści się w limicie. Dodatkowo początkowa wersja odrzucała ruchy >270°, co po akumulacji współrzędnej HA w auto-bootstrap/TPOINT kończyło kalibrację błędem `target exceeds soft limits`. Przy starcie śledzenia logowany jest niezawinięty kąt HA, a stan poza limitem wymaga Home/Sync. Testy: `SoftLimitHaBeyond180WarningAndDeceleration`, `SoftLimitHaNegativeSideWarning`, `SoftLimitHaHardLimitBeyond180`, `SlewRetargetsLongUnwindWithinLimits`, `SlewRejectsHaTargetUnreachableWithinLimits`, `SlewRetargetsHaNearWrapBoundary`, `SlewRetargetsHaIntoLimitsAfterAutoBootstrapSequence`.

#### N4. Proper motion: clamp `cos δ` do 0.087

[`src/core/astronomical_calculations.cpp:772`](../src/core/astronomical_calculations.cpp:772) — tłumienie ruchu RA dla `|δ| > 85°`.

#### N5. PEC — nieosłonięte dzielenie i RMS względem zera — ✅ naprawione (2026-12-06)

**Przyczyna:** `getCorrectionAtTime()` dzieliło przez `worm_cycle_seconds` bez guardu (`inf`/`NaN`), `startTraining()` przyjmowało zero/ujemne/NaN `worm_cycle_s`/`sample_rate`, a RMS liczono jako `sqrt(Σx²/N)` (względem zera) zamiast odchylenia standardowego `sqrt(Σ(x−mean)²/N)`.

**Rozwiązanie:** [`startTraining()`](../src/models/pec_model.cpp:29) i [`setData()`](../src/models/pec_model.cpp:124) sanityzują okres/częstość do skończonych, dodatnich zakresów; [`getCorrectionAtTime()`](../src/models/pec_model.cpp:109) zwraca 0 przy niepoprawnym okresie; `addSample()` ignoruje wartości nie-skończone; RMS i peak liczone są względem średniej; DFT ma guardy na N=0, degeneraty i Nyquist oraz poprawną normalizację częściowego cyklu. Testy: `test_pec_model` (6/6).

#### N6. Planer ekspozycji — niespójny model SNR

[`src/models/exposure_planner.cpp:65`](../src/models/exposure_planner.cpp:65) — `calculateExposureTime()` bez prądu ciemnego, `estimateSnr()` z prądem ciemnym; stałe `1000.0`/`10.0` nieudokumentowane; `std::clamp` maskuje degeneracje.

#### N7. Testy „sub-arcsecond” samo-referencyjne

[`tests/test_subarcsecond_accuracy.cpp:37`](../tests/test_subarcsecond_accuracy.cpp:37) — pipeline porównywany z samym sobą.

### 4.3 Nowe obserwacje numeryczne

#### N8. `FocusCurve::getFocusDepth()` — pętla bez gwarancji zbieżności

[`src/models/focus_curve.cpp:86`](../src/models/focus_curve.cpp:86) — pętla `for (step = 1; step < 50000; ++step)` z dwoma `evaluateAt()` na iterację. Przy zdegenerowanym modelu (np. `vcurve_c <= 0` lub ujemna `vcurve_a`) próg `min_hfd * 1.1` może być ujemny i warunek wyjścia nigdy nie zajdzie — funkcja zwróci sztucznie dużą głębię ostrości. Brak walidacji parametrów po dopasowaniu.

#### N9. `FieldRotationModel` — stała 15.041 vs 15.041067

[`src/models/field_rotation_model.cpp:39`](../src/models/field_rotation_model.cpp:39) używa `15.041`, a [`include/core/mount_kinematics.h`](../include/core/mount_kinematics.h) definiuje `360.0/86164.0905 ≈ 15.041067` — różnica ~0,24″/h.

#### N10. Kalman — bufor RTS `erase(begin())` co krok

[`src/models/kalman_filter.cpp:220`](../src/models/kalman_filter.cpp:220) — `rts_history_.erase(begin())` przy każdym kroku to O(n) dla `std::vector`; przy 50 elementach koszt znikomy, ale `std::deque` byłoby O(1).

### 4.4 Pozytywy numeryczne

- **TPOINT** — QR zamiast jawnych odwrotności, centrowanie, guardy `NaN/Inf`.
- **FocusCurve** ([`focus_curve.cpp:105`](../src/models/focus_curve.cpp:105)) — centrowanie `u = x − x̄` + `colPivHouseholderQr`, kontrola `allFinite()`.
- **Kalman** ([`kalman_filter.cpp:137`](../src/models/kalman_filter.cpp:137)) — forma Joseph + symetryzacja; [`kalman_filter.cpp:173`](../src/models/kalman_filter.cpp:173) — jawna kontrola `vectorD().minCoeff() > 0` przed `solve`; [`kalman_filter.cpp:123`](../src/models/kalman_filter.cpp:123) — renormalizacja kwaternionu.
- **`resolveDecTarget`** ([`include/core/mount_coordinates.h:36`](../include/core/mount_coordinates.h:36)) — poprawne rozwiązanie wieloobrotowej osi Dec.

---

## 5. Stabilność uruchomieniowa (runtime)

### 5.1 Potwierdzone empirycznie

#### R1 (naprawione). Zawieszenie przy zamykaniu gRPC (P0)

Naprawa (2026-12-06):

- [`src/api/grpc_server.cpp:110`](../src/api/grpc_server.cpp:110) — `server_->Shutdown(std::chrono::system_clock::now() + 2s)` zamiast bezterminowego `Shutdown()`, plus wywołanie `service_->notifyShutdown()` przed zamknięciem.
- [`src/api/service_impl.cpp:293`](../src/api/service_impl.cpp:293) — `WatchState` kończy pętlę na `!shutting_down_` (nowa metoda `notifyShutdown()` w [`include/api/service_impl.h`](../include/api/service_impl.h)).
- [`src/main.cpp:821`](../src/main.cpp:821) — najpierw `mount_controller->stop()` (zatrzymanie napędów), potem `grpc_server_instance->stop()`; usunięto `sleep_for(500ms)`.
- [`tests/test_grpc_integration.cpp:95`](../tests/test_grpc_integration.cpp:95) — teardown: `stub_.reset()` przed `Shutdown(deadline)`.

**Dowód:** `TrackObject` (51 ms) i `WatchState_*` (133–542 ms) kończą się czysto (exit 0).

#### R3 (naprawione). `startTracking()` blokował RPC synchronicznym slewem

[`src/controllers/mount_controller.cpp:2409`](../src/controllers/mount_controller.cpp:2409) — przy celu dalszym niż `4 × position_tolerance` kontroler slewował i **czekał** w pętli na `targetReached()` (nawet `timeout_s = est*3 + 5`). Skutki przed naprawą: `test_hal_integration` 83,5 s na jeden test, 3 awarie w `test_mount_controller`.

**Naprawa (2026-12-06):** usunięto pętlę oczekiwania — `startTracking` wydaje asynchroniczne polecenie `setPosition(max_slew_rate, slew_acceleration)` i natychmiast zwraca sterowanie. Profil catch-up w trybie pozycyjnym oraz pętla śledzenia doprowadzają montaż do celu w tle; postęp jest widoczny przez `WatchState`. Zweryfikowane: `test_mount_controller` 145/145, `test_hal_integration` 37/37.

**Uwaga:** docelowo (P1) warto jeszcze rozdzielić `startTrackingAtCurrentPosition()` od `slewAndTrack()` i dodać konfigurację `slew_before_track` (domyślnie `false` dla INDI/ASCOM), aby w pełni odwzorować semantykę INDI `TelescopeTrack`.

#### R7. `WatchState` kopiuje pełną konfigurację co iterację

[`src/api/service_impl.cpp:307`](../src/api/service_impl.cpp:307) — `controller_.getConfiguration()` w pętli 10 Hz; wystarczy odczytać `gear_ratio` raz.

### 5.2 Potwierdzone statycznie (niezmienione)

#### R2. Teardown testów integracyjnych w złej kolejności

[`tests/test_grpc_integration.cpp:95`](../tests/test_grpc_integration.cpp:95) — `Shutdown()` przed `stub_.reset()`.

#### R4. `detach()` przechwytujący `this` — ✅ naprawione (2026-12-06)

**Przyczyna:** auto-restart po błędzie numerycznym tworzył `std::thread([this,...]{ sleep_for(250ms); startTracking(...); }).detach();`. Wątek nie był joinowany, więc mógł przeżyć `shutdown()`/destruktor i wywołać `startTracking()` na zwolnionym `Impl` (use-after-free), a dodatkowo mógł wznowić tracking po Stop.

**Rozwiązanie (wariant B):** kontroler posiada teraz własny wątek **supervisor** ([`supervisorLoop()`](../src/controllers/mount_controller.cpp:9594)), który:
- jest tworzony w `initialize()` i **joinowany w `shutdown()`/`~Impl()`**,
- przechowuje odroczony restart w kolejce i czeka na `condition_variable` (anulowanie natychmiastowe, nie ślepe 250 ms),
- ma licznik generacji: `stop()`, `slewTo*()`, `park()`, `unpark()`, `home()`, `syncToEquatorial()` i `startTracking()` unieważniają oczekujący restart (i czekają na ewentualną akcję w toku, więc ostatnia komenda wygrywa),
- przed wznowieniem czyści stan ERROR przez `clearErrors()`.

Testy: `AutoRestartRunsFromSupervisor`, `AutoRestartIsCancelledByStop`, `AutoRestartPendingShutdownIsSafe`; pełny `test_mount_controller` 152/152.

#### R5. CANopen oparte na `sleep_for`

[`src/controllers/canopen_interface.cpp:177`](../src/controllers/canopen_interface.cpp:177) — bez oczekiwania na `status_word`.

#### R6. Połknięte wyjątki w torze sterowania

[`src/controllers/mount_controller.cpp:2397`](../src/controllers/mount_controller.cpp:2397) — `catch (const std::exception&) {}` ignoruje błąd odczytu pozycji HAL.

#### R8. Margines 500 ms w `main()` to proteza

[`src/main.cpp:830`](../src/main.cpp:830) — `sleep_for(500ms)` po `stop()`; po naprawie R1 powinien zniknąć.

#### R9. Obsługa sygnałów — poprawna, ale bez `sigaction`

[`src/main.cpp:75`](../src/main.cpp:75) — handler ustawia wyłącznie `std::atomic<bool>` (poprawnie async-signal-safe), ale użycie `signal()` zamiast `sigaction` jest mniej deterministyczne; krytycznie: faktyczne zatrzymanie napędów zależy od tego, czy `grpc stop()` powróci (R1).

### 5.3 Pozytywy runtime

- [`mount_controller.cpp:1737`](../src/controllers/mount_controller.cpp:1737) — `recursive_mutex` serializuje `startTracking` (poprawka realnego wyścigu INDI).
- [`mount_controller.cpp:11089`](../src/controllers/mount_controller.cpp:11089) — jawny porządek zatrzymywania IO writer → IO reader → work thread.
- [`mount_controller.cpp:11203`](../src/controllers/mount_controller.cpp:11203) — destruktor wywołuje `shutdown()`.
- [`service_impl.cpp:34`](../src/api/service_impl.cpp:34) — flaga `shutting_down_` + poprawne dołączanie `auto_track_thread_`.
- [`main.cpp:75`](../src/main.cpp:75) — handler sygnałów async-signal-safe.

---

## 6. Złożoność i kandydaci do refaktoru

Łączna wielkość `src/` + `include/`: **ponad 50 000 linii**. Największe pliki:

| Plik | Linie | Propozycja |
|---|---:|---|
| [`src/controllers/mount_controller.cpp`](../src/controllers/mount_controller.cpp) | **11 647** | `MountStateMachine`, `TrackingLoop`, `SlewExecutor`, `SafetyLimits`, `CalibrationController`, `ParkingController`, `MeridianFlipController`, `HardwareFacade`, `GamepadController`, `TelemetryPublisher` |
| [`src/api/service_impl.cpp`](../src/api/service_impl.cpp) | **2 611** | serwisy domenowe: Mount, Tracking, Calibration, Configuration, Database, Subsystem |
| [`src/models/ephemeris_tracker.cpp`](../src/models/ephemeris_tracker.cpp) | **1 836** | `ephemeris_interpolator`, `ephemeris_cache`, `tracker_manager` |
| [`src/models/tpoint_model.cpp`](../src/models/tpoint_model.cpp) | **1 282** | `tpoint_terms`, `tpoint_fit`, `tpoint_io` |
| [`src/config/configuration.cpp`](../src/config/configuration.cpp) | **1 224** | podział per sekcja + walidacja schematu |
| [`src/hal/serial_hal/serial_hal.cpp`](../src/hal/serial_hal/serial_hal.cpp) | **1 202** | kodek protokołu + I/O |
| [`src/hal/ethernet_hal/ethernet_hal.cpp`](../src/hal/ethernet_hal/ethernet_hal.cpp) | **1 137** | kodek + reconnect |
| [`src/models/kalman_filter.cpp`](../src/models/kalman_filter.cpp) | **1 054** | zostawić; ewentualnie RTS smoothing |
| [`include/hal/hal_config.h`](../include/hal/hal_config.h) | **1 012** | podział per urządzenie |
| [`tests/test_mount_controller.cpp`](../tests/test_mount_controller.cpp) | **3 247** | podział per funkcja |

### Proponowany porządek refaktoru

Najpierw `SafetyLimits` i `HardwareFacade` (największe ryzyko błędów jednostek `servo/telescope/gear/home_offset`), potem `TrackingLoop`. Zachować publiczne API `MountController` jako fasadę.

### Typy kątów

Wprowadzić `ServoAngle`, `TelescopeAngle`, `AxisPosition` z jawnymi operatorami konwersji i klasę `AxisTransform` (gear + home offset + inwersja + wrap). Docelowo usunąć surowe `double` z sygnatur publicznych.

---

## 7. Kompletność

### 7.1 Inwentarz podsystemów

| Warstwa | Komponenty | Status |
|---|---|---|
| Sterowanie montażem | `MountController` | ✅ monolit |
| HAL | serial, ethernet, canopen, mf7025v2, simulated, gamepad, st4, dome, derotator, focuser, camera | ✅ szeroki wybór |
| Modele numeryczne | TPOINT, Kalman, efemerydy, focus, rotacja pola, PEC, planer ekspozycji | ✅ obecne |
| Astronomia | SOFA, koordynaty, kinematyka, czas gwiazdowy | ⚠️ skala czasu (P1) |
| API | gRPC + protobuf | ✅ pełne; ⚠️ zamykanie |
| Integracje | INDI, ASCOM, LX200, PHD2/ST4 | ✅ obecne |
| Subsystemy in-process | dome, derotator, focuser, camera, st4, pec, pulley, pidcal | ✅ hostowane |
| Procesy zewnętrzne | weather, power, sequencer, object database | ✅ osobne binarki |
| Powiadomienia | email, webhook, MQTT, log | ✅ |
| Konfiguracja | JSON + `ConfigMonitor` + backup | ✅ dojrzałe |
| Testy | 23 pliki GTest | ⚠️ luki pokrycia |

### 7.2 Luki w kompletności

| # | Luka | Skutek |
|---|---|---|
| C1 | Brak testów dla `power_manager`, `notification_engine`, `exposure_planner`, `weather_rules`, `observation_sequencer`, `st4_guider`, `object_database_service`, `derotator_controller`, `dome_controller` | regresje niezauważone |
| C2 | Brak testów HIL dla CANopen/serial | zachowanie na sprzęcie niezweryfikowane |
| C3 | Brak DUT1 i ruchu bieguna w konfiguracji | niemożliwe sub-arcsecond |
| C4 | Brak walidacji efemeryd względem JPL Horizons / IMCCE | dokładność nieudowodniona |
| C5 | Brak presetów sanitizerów (ASAN/UBSAN/TSAN) | UB i wyścigi przechodzą niezauważone |
| C6 | Brak timeoutów CTest dla większości testów | zawieszenie blokuje CI na 1500 s |
| C7 | Brak smoke-testu usług in-process | regresje rejestracji gRPC niezauważone |
| C8 | Dokumentacja EN częściowa | utrudniony onboarding |

---

## 8. Plan działania

### P0 — natychmiast

1. ~~`GrpcServer::stop()`: `Shutdown(deadline 2 s)`; `shutting_down_` w `WatchState`; teardown: anuluj klienta~~ — ✅ zrobione (R1).
2. ~~`computeSoftLimits`: rozdzielić zwijanie osi1 i osi2; ujednolicić z `targetExceedsSoftLimits`; testy graniczne `±270°`~~ — ✅ zrobione (2026-12-06): oś1 na współrzędnej niezawiniętej, usunięty `wrapHaTargetToLimits()`, 4 nowe testy granic poza `±180°`.
3. ~~Naprawić semantykę `startTracking`~~ — ✅ zrobione: slejw asynchroniczny; pozostaje rozdzielenie API `startTrackingAtCurrentPosition` vs `slewAndTrack` (patrz P1.5).
4. Dodać `TIMEOUT` do wszystkich testów CTest; oznaczyć integracyjne etykietą `integration`.

### P1 — 2–4 tygodnie

5. ~~Jedna skala czasu: UT1/DUT1 + GAST; usunąć liniowy GMST z toru sterowania; test zgodności `LST`~~ — ✅ zrobione (2026-12-06): `iauGst06a()` + `DUT1` + testy skal czasu.
5a. Rozdzielić publiczne API `startTrackingAtCurrentPosition()` od `slewAndTrack()`; dodać konfigurację `slew_before_track` (domyślnie `false` dla INDI/ASCOM) — pełna zgodność z semantyką INDI `TelescopeTrack`.
6. ~~Usunąć `detach()` w auto-restarcie; przechowywać i joinować wątki~~ — ✅ zrobione (2026-12-06): supervisor + generacja komend + join w `shutdown()`.
7. ~~PEC: guardy `worm_cycle_seconds`/`sample_rate_hz`, RMS względem średniej~~ — ✅ zrobione (2026-12-06); pozostaje faza od enkodera (wymaga sprzętu).
8. Testy referencyjne JPL Horizons / IMCCE.
9. Walidacja `FocusCurve` po dopasowaniu.

### P2 — 1–2 miesiące

11. Refaktor `mount_controller.cpp` wg §6.
12. Refaktor `service_impl.cpp` na serwisy domenowe.
13. `AxisTransform` + typy kątów.
14. CANopen: oczekiwanie na `status_word` z timeoutem.
15. CI: ASAN/UBSAN/TSAN, nightly.
16. Wspólny helper `StoppableThread` dla HAL; `std::deque` w buforze RTS Kalmana.

### P3 — porządki

17. Aktualizacja dokumentacji (usunąć nieprawdziwe „IAU 1994 0.1 mas” i „sub-arcsecond” bez walidacji).
18. `clang-tidy`/`cppcheck` w CI, limit rozmiaru pliku, `CODEOWNERS`.
19. Zamiana `bool + std::string` na `std::expected`/kody błędów.
20. Uzupełnienie dokumentacji EN.

---

## 9. Werdykt

- **Budowa:** zdrowa — build w pełni przechodzi.
- **Modele numeryczne:** dobre praktyki, ale testy nie walidują dokładności bezwzględnej.
- **Czas i współrzędne:** niespójne (GMST vs GAST, brak DUT1) — najpoważniejszy problem „naukowy”.
- **Bezpieczeństwo:** limity osi HA nieskuteczne; biegun refrakcji **naprawiony**.
- **Uruchomienie/zamykanie:** zawieszanie gRPC przy zamykaniu **naprawione** (deadline 2 s + `notifyShutdown()`); `startTracking` **nie blokuje już RPC** (testy 145/145 i 37/37).
- **Kompletność:** szeroka funkcjonalnie, ale brak testów HIL, sanitizerów i walidacji zewnętrznej.
- **Złożoność:** dwa monolity (11,6k i 2,6k linii) są głównym kosztem zmian.

Po naprawach P0 i P1 projekt może realistycznie aspirować do pracy **półautomatycznej z nadzorem operatora**. Do pracy bez nadzoru i do obrony deklaracji sub-arcsecond konieczna jest walidacja względem zewnętrznego ephemeris oraz testy sprzętowe w pętli (HIL).
