# Audyt stabilności, poprawności numerycznej i złożoności projektu

**Data:** 2026-12-03  
**Zakres:** `src/`, `include/`, `tests/`, `CMakeLists.txt`, warstwa gRPC, HAL, modele numeryczne  
**Charakter:** analiza bez zmian w kodzie produkcyjnym

---

## 1. Podsumowanie wykonawcze

Projekt jest **dojrzałym prototypem / konstrukcją hobbystyczno-inżynierską**, a nie systemem gotowym do pracy bez nadzoru. Warstwa modeli numerycznych (TPOINT, Kalman, efemerydy, krzywa focusu, rotacja pola) jest napisana z dobrą dyscypliną: centrowanie danych, QR/LDLT zamiast jawnych odwrotności, guardy na `NaN/Inf`, clamping współczynników. To duży atut.

Jednocześnie audyt ujawnił **cztery klasy problemów o realnym znaczeniu**:

1. ✅ **Niespójna skala czasu — naprawione 2026-12-06.** Kontroler/INDI liczą teraz HA z GAST IAU 2006/2000A (`iauGst06a`), a UTC jest jawnie konwertowane na UT1/TT (`iauUtcut1`/`iauUtctai`/`iauTaitt`) z konfigurowalnym `mount.dut1_seconds`. Wcześniej liniowy GMST na UTC dawał do ~16″ (równanie równonocy) + ~13,5″ (DUT1).
2. **Błąd bezpieczeństwa w limitach programowych** — dla montażu EQUATORIAL oś HA jest zwijana do `[-180°, 180°]`, podczas gdy domyślne limity to `±270°`; w efekcie limity osi HA **nigdy nie zadziałają** podczas śledzenia.
3. **Nieosłonięty biegun refrakcji** przy `alt = -5.11°` — dzielenie przez zero daje `NaN`, którego obecny guard `r < 0` nie łapie.
4. **Zawieszanie się gRPC przy zamykaniu** — `Shutdown()` bez terminu czeka na nieskończony strumień `WatchState`; w audycie test integracyjny wisiał ponad 34 minuty.

**Ocena ogólna:** kod nadaje się do dalszego rozwoju, ale przed jakimkolwiek użyciem „pod niebo” wymaga napraw P0 (bezpieczeństwo + zawieszanie) i P1 (spójność czasu + semantyka `startTracking`). Monolity `mount_controller.cpp` (11 646 linii) i `service_impl.cpp` (2 610 linii) są głównymi kandydatami do rozbicia.

### Tabela priorytetów

| Priorytet | Problem | Wpływ | Lokalizacja |
|---|---|---|---|
| **P0** | `Shutdown()` bez deadline + `WatchState` | proces nie kończy pracy, nie dochodzi do zatrzymania napędów | [`src/api/grpc_server.cpp:118`](../src/api/grpc_server.cpp:118), [`src/api/service_impl.cpp:293`](../src/api/service_impl.cpp:293) |
| **P0** | biegun refrakcji `alt = -5.11°` | `NaN` w pozycji/śledzeniu | [`src/core/astronomical_calculations.cpp:213`](../src/core/astronomical_calculations.cpp:213) |
| ~~P0~~ | ~~zwijanie osi HA psuje limity `±270°`~~ — ✅ naprawione (2026-12-06) | ~~brak ochrony przed przejściem osi~~ | [`src/controllers/mount_controller.cpp:356`](../src/controllers/mount_controller.cpp:356), [`mount_controller.cpp:9440`](../src/controllers/mount_controller.cpp:9440) |
| **P0** | kolejność `Shutdown()` → `stub_.reset()` w teardownie | testy integracyjne wiszą | [`tests/test_grpc_integration.cpp:95`](../tests/test_grpc_integration.cpp:95) |
| ~~P1~~ | ~~GMST vs GAST vs UT1/DUT1~~ — ✅ naprawione (2026-12-06) | ~~błąd do ~16″ w HA~~ | [`include/core/sidereal_time.h`](../include/core/sidereal_time.h), [`src/core/astronomical_calculations.cpp:261`](../src/core/astronomical_calculations.cpp:261) |
| **P1** | `startTracking` synchronicznie slewtuje i blokuje RPC | timeouty INDI/ASCOM, niezgodność semantyki | [`src/controllers/mount_controller.cpp:2409`](../src/controllers/mount_controller.cpp:2409) |
| ~~P1~~ | ~~wątek `detach()` przechwytujący `this`~~ — ✅ naprawione (2026-12-06) | ~~use-after-free przy zamykaniu~~ | [`src/controllers/mount_controller.cpp:9594`](../src/controllers/mount_controller.cpp:9594) (supervisor) |
| **P1** | testy „sub-arcsecond” są samo-referencyjne | brak walidacji bezwzględnej | [`tests/test_subarcsecond_accuracy.cpp:37`](../tests/test_subarcsecond_accuracy.cpp:37) |
| **P2** | monolity kontrolera i API | koszt zmian, ryzyko regresji | patrz §6 |
| **P2** | sekwencje CANopen oparte na `sleep_for` | kruche na obciążonym systemie | [`src/controllers/canopen_interface.cpp:177`](../src/controllers/canopen_interface.cpp:177) |

---

## 2. Metodyka

- Przegląd kodu źródłowego i nagłówków (bez modyfikacji).
- Build: `cmake --build build -j2` — **sukces**.
- Uruchomienie `ctest -N` — **24 zestawy testów**.
- Uruchomienie zestawów pojedynczo, z izolacją wiszących przypadków (`timeout`, `--gtest_filter`).
- Analiza numeryczna „na papierze”: jednostki, dziedziny funkcji, miejsca osobliwe, warunkowanie macierzy.
- Analiza wątków i cyklu życia: `join`, `detach`, `Shutdown`, kolejność niszczenia.

**Ograniczenia audytu:** brak uruchomienia z ASAN/UBSAN/TSAN, brak testów na fizycznym sprzęcie CANopen, brak walidacji względem zewnętrznego ephemeris (JPL Horizons).

---

## 3. Status budowy i testów

| Zestaw | Wynik | Uwagi |
|---|---|---|
| Build (`cmake --build build -j2`) | ✅ OK | brak błędów kompilacji |
| `AstronomicalCalculationsTest` | ✅ 23/23 | potwierdzone w tej sesji |
| `TPOINTModelTest`, `FocusCurveTest`, `KalmanFilterTest`, `SubArcsecondAccuracyTest` | ✅ | testy numeryczne przechodzą |
| `MountCoordinatesTest`, `MountKinematicsTest`, `EphemerisTrackerTest` | ✅ | |
| `WatchdogTest`, `FieldRotationSt4Test`, `DerotatorTest` | ✅ | |
| `ConfigurationTest`, `LoggerTest`, `ConfigMonitorTest` | ✅ | |
| `WeatherTest`, `CanOpenWrapperTest`, `CanOpenFactoryTest`, `CanOpenHALTest` | ✅ | |
| `GamepadHALTest`, `SerialHALTest`, `EthernetHALTest` | ✅ | |
| `MountControllerTest` | ❌ / ⏱️ | 1 błąd asercji + przekroczenie 180 s |
| `HALIntegrationTest` | ⏱️ | pojedynczy test `MountControllerWithHALStartTracking` ~61 s |
| `GrpcIntegrationTest` | ❌ zawieszenie | wisiał >34 min, zabity `pkill -9` |

### Potwierdzony błąd asercji

```
tests/test_mount_controller.cpp:2242
Expected: (status.soft_limit_distance_axis1) > (200.0)
  actual: 175.44501408829549 vs 200
```

Przyczyna: `startTracking(12.0, 0.0)` **najpierw slewuje** do celu (log: `target is 94.56°/0.00° ... slewing before tracking`). Po slewie oś HA = 94.56°, więc odległość do limitu `+270°` wynosi `270 − 94.56 = 175.44°`. To **błąd założenia testu**, nie błąd arytmetyki limitów. Ujawnia jednak szerszy problem semantyczny `startTracking` (patrz R3).

### Zawieszenie gRPC — mechanizm

1. `WatchState` jest strumieniem długotrwałym: pętla `while (!context->IsCancelled())` + `writer->Write(...)` co ~100 ms — [`src/api/service_impl.cpp:293`](../src/api/service_impl.cpp:293), [`src/api/service_impl.cpp:375`](../src/api/service_impl.cpp:375).
2. `GrpcServer::stop()` wywołuje `server_->Shutdown()` **bez terminu**, potem `Wait()` — [`src/api/grpc_server.cpp:118`](../src/api/grpc_server.cpp:118).
3. W teardownie testu `server_->Shutdown()` jest wywoływane **przed** `stub_.reset()`, więc klient nie anuluje strumienia — [`tests/test_grpc_integration.cpp:95`](../tests/test_grpc_integration.cpp:95).
4. `Shutdown()` bez deadline czeka na zakończenie aktywnych RPC; strumień nie kończy się → zakleszczenie.

---

## 4. Poprawność numeryczna

### N1. Niespójna skala czasu: GMST liniowy vs GAST (SOFA), UTC jako UT1 — ✅ naprawione 2026-12-06

> **Status:** naprawione. `core/sidereal_time.h` liczy GAST IAU 2006/2000A z jawną konwersją UTC→UT1/TT i DUT1 z `mount.dut1_seconds`; alt/az, nutacja, ERA i efemerydy używają tych samych skal. Poniższy opis dokumentuje stan historyczny.

**Dowody (stan przed poprawką)**

- [`include/core/sidereal_time.h:15`](../include/core/sidereal_time.h:15) — `calculateGMST()` to liniowy wielomian IAU 1982.
- [`src/core/astronomical_calculations.cpp:244`](../src/core/astronomical_calculations.cpp:244) — `equatorialToHorizontal()` używa `iauGst94()` (GAST, radiany).
- [`src/core/astronomical_calculations.cpp:625`](../src/core/astronomical_calculations.cpp:625) — `calculateGMST()` deleguje do liniowego wzoru; komentarz jawnie mówi „UTC jako przybliżenie UT1”.
- [`src/models/ephemeris_tracker.cpp:863`](../src/models/ephemeris_tracker.cpp:863) — komentarz twierdzi „IAU 1994 model (~0.1 mas accuracy)”, co jest nieprawdą dla liniowego GMST.

**Wpływ**

- `GAST − GMST` = równanie równonocy; historycznie do ~1.1 s czasu → **do ~16.5″** kąta godzinnego.
- UTC ≈ UT1 z błędem do 0.9 s → **do ~13.5″**.
- Brak DUT1 i ruchu bieguna w całym projekcie (`grep` nie znajduje `dut1`, `polar_motion`).
- Kontroler, INDI i efemerydy liczą HA z GMST, a konwersja współrzędnych z GAST — dwa różne „nieba” w jednym procesie.

**Rekomendacja**

- Jedno źródło czasu: `iauUtcut1()` (UTC→UT1 z DUT1), `iauGst06a()`/`iauGst94()`, `iauEqeq94()`.
- Dodać do konfiguracji `dut1_s` i (opcjonalnie) `polar_motion_x/y`; domyślnie 0 z ostrzeżeniem.
- Usunąć liniowy `calculateGMST` z toru sterowania (może zostać wyłącznie do wyświetlania).
- Dodać test porównujący `LST` z obu ścieżek — obecnie nie ma takiego testu.

---

### N2. Biegun refrakcji Saemundssona przy `alt = -5.11°`

**Dowód** — [`src/core/astronomical_calculations.cpp:213`](../src/core/astronomical_calculations.cpp:213):

```cpp
double r = 1.02 / tan((alt_clamped + 10.3 / (alt_clamped + 5.11)) * D2R);
if (r < 0.0) r = 0.0;   // nie łapie NaN
```

- `alt_clamped = std::min(altitude, 85.0)` — brak dolnego ograniczenia.
- Dla `altitude = -5.11` mianownik `alt + 5.11 = 0` → `inf` → `tan(inf)` = `NaN`.
- `NaN < 0` jest fałszem, więc `NaN` przechodzi dalej do `alt`, `az`, orientacji montażu i telemetrii.
- Test jawnie dokumentuje ten bieg, ale **nie failuje** — [`tests/test_astronomical_calculations.cpp:199`](../tests/test_astronomical_calculations.cpp:199).

**Rekomendacja**

```cpp
if (altitude < -1.0) return 0.0;            // poniżej horyzontu refrakcja nie ma sensu
double denom = altitude + 5.11;
if (std::abs(denom) < 1e-6) denom = std::copysign(1e-6, denom);
double r = 1.02 / std::tan((altitude + 10.3 / denom) * D2R);
if (!std::isfinite(r) || r < 0.0) r = 0.0;
```

Długoterminowo: `iauRefco()` + `iauAtioq()` zamiast własnej formuły.

---

### N3. Limity programowe osi HA są nieskuteczne (EQUATORIAL) — ✅ naprawione 2026-12-06

> **Status:** naprawione. Oś1 nie jest już zwijana do `[-180°, 180°]`; limity `±270°` działają na niezawiniętej, home-referenced współrzędnej HA. Poniższy opis i kod dokumentują stan historyczny (przed poprawką). Szczegóły i testy: [`analiza_kompleksowa_stabilnosc_2026-12-05.md`](analiza_kompleksowa_stabilnosc_2026-12-05.md) §N3, [`konfiguracja_sterownika.md`](konfiguracja_sterownika.md) §6.4.

**Dowód (stan przed poprawką)**

- [`src/controllers/mount_controller.cpp:355`](../src/controllers/mount_controller.cpp:355): gdy `policy.fold_axis2 == true`, **oś1 też jest zwijana**:

```cpp
telescope_axis1 = std::fmod(telescope_axis1, 360.0);
if (telescope_axis1 < -180.0) telescope_axis1 += 360.0;
else if (telescope_axis1 > 180.0) telescope_axis1 -= 360.0;
```

- Domyślne limity: `soft_limit_axis1_min = -270.0`, `soft_limit_axis1_max = 270.0` — [`include/config/configuration.h:114`](../include/config/configuration.h:114).
- Po zwinięciu `axis1 ∈ [-180, 180]`, więc `min(axis1+270, 270-axis1) ≥ 90°` **zawsze**. Warning/decel/hard-limit na osi HA nigdy nie zadziałają.
- [`src/controllers/mount_controller.cpp:9473`](../src/controllers/mount_controller.cpp:9473) (`targetExceedsSoftLimits`) **nie zwija** osi1 — czyli odrzucanie celów i ocena runtime używają różnych definicji.

**Wpływ**

- Brak ochrony przed przekroczeniem zakresu HA / skręceniem kabli podczas śledzenia.
- Niespójność: cel `HA = 269°` zostanie odrzucony, ale montaż pracujący w `HA = 175°` nigdy nie wejdzie w strefę ostrzeżenia.

**Rekomendacja**

- Rozdzielić polityki: `fold_axis1` (dla okresowej osi HA — ale z okresem **360°**, a nie zakresem limitów) i `fold_axis2`.
- Dla osi okresowej liczyć odległość do limitu z uwzględnieniem okresu i znaku ruchu, albo porównywać surowy multi-turn, tak jak `targetExceedsSoftLimits`.
- Ujednolicić obie funkcje w jeden helper i dodać testy graniczne: `HA = +270`, `-270`, `±269.9`, po pełnym obrocie.

---

### N4. Proper motion: clamp `cos δ` do 0.087

**Dowód** — [`src/core/astronomical_calculations.cpp:772`](../src/core/astronomical_calculations.cpp:772):

```cpp
double cos_dec = std::cos(dec_rad);
if (std::abs(cos_dec) < 0.087) cos_dec = std::copysign(0.087, cos_dec);
double ra1 = ra_rad + pm_ra_rad * dt_years / cos_dec;
```

**Wpływ**

- Dla `|δ| > 85°` wzmocnienie błędu RA do 11.5×, a właściwie **tłumienie** ruchu RA (użyto zbyt dużego mianownika) → systematyczny błąd pozycji przy gwiazdach polarnych.
- Dla gwiazd okołobiegunowych (Polaris) ma to znaczenie przy długich horyzontach czasowych.

**Rekomendacja**

- Liczyć proper motion wektorowo w przestrzeni 3D (pozycja + prędkość) i rzutować z powrotem; unika się dzielenia przez `cos δ`.
- Alternatywnie: dla `|δ| > 85°` wyłączyć składową RA i zgłosić ostrzeżenie, zamiast sztucznie ją tłumić.

---

### N5. PEC — brak guardu na `worm_cycle_seconds == 0`, faza względna — ✅ naprawione 2026-12-06

> **Status:** guardy okresu/częstotliwości i RMS względem średniej są zaimplementowane; pozostaje faza od enkodera (wymaga sprzętu). Poniższy opis dokumentuje stan historyczny.

**Dowody (stan przed poprawką)** — [`src/models/pec_model.cpp`](../src/models/pec_model.cpp):

- [`src/models/pec_model.cpp:58`](../src/models/pec_model.cpp:58): `time_since_ref / data_.worm_cycle_seconds` — brak sprawdzenia zera → `inf`/`NaN`.
- [`src/models/pec_model.cpp:93`](../src/models/pec_model.cpp:93): `double dt = 1.0 / data_.sample_rate_hz;` — **nieużywane** (martwy kod); brak guardu na `sample_rate_hz == 0`.
- [`src/models/pec_model.cpp:39`](../src/models/pec_model.cpp:39): `rms_error_arcsec` liczone jako `sqrt(Σx²/N)`, czyli względem zera, a nie względem średniej; `mean` jest policzone, ale nieużyte.
- Faza w `performFFT` jest względna do początku treningu, a nie do indeksu ślimaka/enkodera → po restarcie korekcja może być przesunięta w fazie.

**Rekomendacja**

- Guardy: `worm_cycle_seconds > 0`, `sample_rate_hz > 0`; w przeciwnym razie `return 0.0` i log błędu.
- RMS liczyć jako `sqrt(Σ(x−mean)²/N)`.
- Fazę wiązać z licznikiem obrotu ślimaka (enkoder/indeks), nie z czasem od startu treningu.

---

### N6. Planer ekspozycji — niespójny model i ukrywanie błędów przez clamp

**Dowód** — [`src/models/exposure_planner.cpp:65`](../src/models/exposure_planner.cpp:65):

- `calculateExposureTime()` ignoruje prąd ciemny, a `estimateSnr()` go uwzględnia → dwa różne modele SNR.
- Stałe empiryczne `1000.0` i `10.0` (fotony/s) nie są udokumentowane ani kalibrowane.
- `std::clamp(exposure, 1.0, 600.0)` maskuje degeneracje (np. apertura 0 → 1 s „poprawnego” czasu).
- `createCalibration(light_count, ...)` — parametr `light_count` nieużywany.

**Rekomendacja**

- Jeden model szumu (obejmujący dark current) używany w obu funkcjach.
- Zwracać `std::optional<double>` lub strukturę z flagą „invalid input” zamiast clampować bez informacji.
- Wydzielić stałe do konfiguracji/kalibracji.

---

### N7. Testy „sub-arcsecond” nie walidują dokładności bezwzględnej

**Dowód** — [`tests/test_subarcsecond_accuracy.cpp:37`](../tests/test_subarcsecond_accuracy.cpp:37):

```
// Expected apparent coordinates from our SOFA pipeline
// ... The true expected values are captured by running the pipeline itself,
// so the tolerance reflects numerical consistency rather than correctness.
```

**Wpływ**

- Test przechodzi, bo porównuje pipeline z samym sobą. Nie wykryje błędu w SOFA, w skali czasu, w refrakcji ani w konwersji jednostek.
- W połączeniu z N1 daje fałszywe poczucie „sub-arcsecond”.

**Rekomendacja**

- Dodać wektory referencyjne z JPL Horizons / IMCCE dla kilku epok i obiektów (w tym Polaris, obiekt nisko nad horyzontem, obiekt blisko bieguna).
- Osobny test porównujący `calculateLST()` (GMST) z `iauGst94()` + równanie równonocy — powinien ujawnić N1.

---

### N8. Drobne niespójności liczbowe

- `FieldRotationModel` używa stałej `15.041`, a `mount_kinematics.h` definiuje `kSiderealDegPerSec = 360.0/86164.0905 ≈ 15.041067` — różnica ~0.000067″/s (≈0.24″/h); warto ujednolicić — [`src/models/field_rotation_model.cpp:39`](../src/models/field_rotation_model.cpp:39).
- `calculateCasual()` zakłada `mount_up = {0,0,1}` jako „oś1 w górę”; dla konwencji `ALT_AZ_LIKE` i obróconych quaternionów wymaga to testu weryfikującego znak/definicję — [`src/models/field_rotation_model.cpp:142`](../src/models/field_rotation_model.cpp:142).
- `predicted_angle_10min` liniowo ekstrapoluje prędkość na 10 minut; przy dużych prędkościach błąd może być znaczący — to aproksymacja, ale brak adnotacji.
- `calculateEquatorial()` zawsze zwraca zero — OK, ale warto oznaczyć jako `[[nodiscard]]`/`constexpr`.

---

### N9. Rozproszone przeliczenia jednostek (servo / telescope / gear / home offset)

W `mount_controller.cpp` występują dziesiątki miejsc mnożących/dzielących przez `gear_ratio` i dodających/odejmujących `home_offset_*`. Komentarze w kodzie dokumentują co najmniej kilka historycznych błędów jednostek (np. „single-revolution rotation after calibration”, „axes spin after calibration”). To najczęstsze źródło regresji numerycznych w tym projekcie.

**Rekomendacja:** wprowadzić typy `ServoAngle`, `TelescopeAngle`, `AxisPosition` z jawnymi operatorami konwersji i jedną klasę `AxisTransform` (gear + home offset + inwersja + wrap). Docelowo usunąć surowe `double` z sygnatur publicznych.

---

## 5. Stabilność uruchomieniowa

### R1. Zawieszenie przy zamykaniu gRPC (P0)

- `stop()`: `server_->Shutdown()` bez terminu + `server_->Wait()` — [`src/api/grpc_server.cpp:118`](../src/api/grpc_server.cpp:118).
- `WatchState` nie kończy się bez anulowania klienta — [`src/api/service_impl.cpp:293`](../src/api/service_impl.cpp:293).
- W `main()` `grpc_server_instance->stop()` jest **przed** `mount_controller->shutdown()` — [`src/main.cpp:826`](../src/main.cpp:826). Jeśli `stop()` wisieć, napędy nie zostaną zatrzymane — to problem bezpieczeństwa, nie tylko testów.

**Rekomendacja**

```cpp
server_->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
```

Dodatkowo:
- flaga `shutting_down_` sprawdzana w `WatchState` (oprócz `IsCancelled()`),
- w testach najpierw `context.TryCancel()` / `stub_.reset()`, potem `Shutdown(deadline)`,
- w `main()` najpierw `mount_controller->stop()` (albo `shutdown()` z gwarancją zatrzymania osi), potem serwer.

---

### R2. Teardown testów integracyjnych w złej kolejności (P0)

[`tests/test_grpc_integration.cpp:95`](../tests/test_grpc_integration.cpp:95):

```cpp
void TearDown() override {
    server_->Shutdown();   // bez deadline
    stub_.reset();         // za późno — strumień wciąż aktywny
```

**Rekomendacja:** `stub_.reset()`/`context.TryCancel()` przed `Shutdown(deadline)`; dodać `TIMEOUT` do wszystkich testów w `CMakeLists.txt` (obecnie tylko `GrpcIntegrationTest` ma 1800 s — [`CMakeLists.txt:608`](../CMakeLists.txt:608)).

---

### R3. `startTracking()` jest synchronicznym slewem i blokuje RPC (P1)

**Dowód** — [`src/controllers/mount_controller.cpp:2409`](../src/controllers/mount_controller.cpp:2409):

- Jeśli cel jest dalej niż `4 × position_tolerance`, kontroler wysyła `setPosition(max_slew_rate)` i **czeka w pętli** na `targetReached()` aż do `timeout_s` (est. 3× czas + 5 s), [`src/controllers/mount_controller.cpp:2427`](../src/controllers/mount_controller.cpp:2427).
- `TrackObject` (grpc) i INDI `TrackObject` wywołują `startTracking()` synchronicznie → unary RPC może trwać dziesiątki sekund.
- Semantyka odbiega od INDI `TelescopeTrack` (powinno włączyć śledzenie w bieżącej pozycji, bez slewu).
- ASCOM `Tracking = true` obchodzi to, odczytując bieżące RA/Dec i wysyłając `TrackObject` — ale między odczytem a slewe­m mija czas, więc montaż „dogania” nieaktualną pozycję — [`ascom/AstroMountTelescope.cs:399`](../ascom/AstroMountTelescope.cs:399).

**Rekomendacja**

- Rozdzielić `startTrackingAtCurrentPosition()` i `slewAndTrack()`; `TrackObject` powinien używać pierwszej.
- Slewy realizować asynchronicznie (wątek roboczy) i zwracać natychmiast; stan `SLEWING` + `WatchState` informuje o postępie.
- Dodać konfigurację `slew_before_track` (domyślnie `false` dla INDI/ASCOM).

---

### R4. `std::thread(...).detach()` przechwytujący `this` (P1) — ✅ naprawione 2026-12-06

> **Status:** naprawione. Auto-restart działa na kontrolerowym wątku supervisor, który jest joinowany w `shutdown()` i unieważniany przez generację komend (Stop/slew/park/startTracking). Poniższy opis dokumentuje stan historyczny.

[`src/controllers/mount_controller.cpp:4817`](../src/controllers/mount_controller.cpp:4817):

```cpp
std::thread([this, ...]() {
    std::this_thread::sleep_for(250ms);
    this->startTracking(...);
}).detach();
```

Jeśli kontroler zostanie zniszczony w ciągu 250 ms (zatrzymanie, wyjątek, koniec testu), wątek wywoła metodę na zwolnionym obiekcie → UB. `stop()` nie może dołączyć tego wątku, bo nie jest przechowywany.

**Rekomendacja:** przechowywać uchwyt (np. `std::jthread` w wektorze „recovery threads”) i dołączać w `stop()`; albo użyć licznika `shared_from_this`/`weak_ptr`.

---

### R5. Sekwencje CANopen oparte na stałych `sleep_for` (P2)

- [`src/controllers/canopen_interface.cpp:177`](../src/controllers/canopen_interface.cpp:177): `Shutdown → sleep 50ms → SwitchOn → sleep 50ms → EnableOp → sleep 50ms`.
- Podobnie w `enableOperation`, `resetFault`, `quickStop` itd.
- Na obciążonym systemie 50 ms może nie wystarczyć; stan drives jest potem odczytywany asynchronicznie, więc błąd może zostać wykryty późno.

**Rekomendacja:** po każdym kroku czekać na oczekiwany `status_word` z timeoutem (np. 500 ms) i logować stan przy błędzie; `sleep_for` zostawić tylko jako odstęp między próbami.

---

### R6. Połknięte wyjątki w torze sterowania (P2)

W `startTracking` odczyt pozycji HAL jest w `try { ... } catch (const std::exception&) {}` (np. [`src/controllers/mount_controller.cpp:2397`](../src/controllers/mount_controller.cpp:2397)). Wyjątek jest ignorowany, `have_cur` pozostaje `false`, a dalsza logika działa bez informacji o błędzie sprzętu.

**Rekomendacja:** logować wyjątek i ustawiać stan błędu/ostrzeżenia; nie kontynuować slewu na podstawie nieaktualnej pozycji.

---

### R7. Testy: czas rzeczywisty, brak timeoutów, brak sanitizerów (P2)

- Wiele testów używa `sleep_for(300ms)` i zakłada, że w tym czasie „nic się nie zmieni” — to źródło flakiness (potwierdzone w `SoftLimitStatusFields`).
- Tylko `GrpcIntegrationTest` ma jawny `TIMEOUT 1800`; pozostałe mają domyślny timeout CTest (1500 s), więc zawieszenie blokuje CI na 25 min.
- Brak uruchomień ASAN/UBSAN/TSAN w konfiguracji.

**Rekomendacja**

- Dodać `set_tests_properties(... PROPERTIES TIMEOUT 60)` dla testów jednostkowych, 300 s dla integracyjnych.
- Oznaczyć testy integracyjne etykietą `LABELS integration` i uruchamiać osobno.
- Dodać preset CMake `sanitizers` i job CI.
- Zamienić „śpij i sprawdź” na pętle `wait_until(predicate, timeout)`.

---

### R8. Kolejność zamykania w `main()` (P1)

[`src/main.cpp:826`](../src/main.cpp:826) — `grpc_server_instance->stop()` przed `mount_controller->shutdown()`; dodatkowo `sleep_for(500ms)` jako „margines bezpieczeństwa” [`src/main.cpp:830`](../src/main.cpp:830). Jeśli serwer nie zamknie się w 2 s (po naprawie R1), należy mimo wszystko zatrzymać napędy.

**Rekomendacja:** odwrócić kolejność lub dodać `mount_controller->stop()` przed `grpc stop()`, a `shutdown()` wykonać w `finally`/RAII.

---

## 6. Złożoność i kandydaci do przepisania

Łącznie `src/` + `include/`: **50 537 linii**. Największe pliki:

| Plik | Linie | Ocena | Propozycja |
|---|---:|---|---|
| [`src/controllers/mount_controller.cpp`](../src/controllers/mount_controller.cpp) | **11 646** | monolit: stan, śledzenie, slew, kalibracja, parkowanie, meridian flip, gamepad, soft-limity, telemetria | rozbić na 8–10 modułów (patrz niżej) |
| [`src/api/service_impl.cpp`](../src/api/service_impl.cpp) | **2 610** | 68 metod w jednej klasie, wszystkie domeny gRPC | rozdzielić serwisy domenowe |
| [`src/models/ephemeris_tracker.cpp`](../src/models/ephemeris_tracker.cpp) | **1 836** | interpolacja + cache + tracker + manager w jednym pliku | wydzielić `ephemeris_interpolator`, `ephemeris_cache`, `tracker_manager` |
| [`src/models/tpoint_model.cpp`](../src/models/tpoint_model.cpp) | **1 282** | OK numerycznie (QR), ale duży | wydzielić `tpoint_terms`, `tpoint_fit`, `tpoint_io` |
| [`src/config/configuration.cpp`](../src/config/configuration.cpp) | **1 224** | parsowanie i serializacja wszystkich sekcji | podzielić per sekcja + walidacja schematu |
| [`src/hal/serial_hal/serial_hal.cpp`](../src/hal/serial_hal/serial_hal.cpp) | **1 202** | protokół + I/O + enkodery | wydzielić kodek protokołu |
| [`src/hal/ethernet_hal/ethernet_hal.cpp`](../src/hal/ethernet_hal/ethernet_hal.cpp) | **1 137** | jak wyżej | wydzielić kodek + reconnect |
| [`src/models/kalman_filter.cpp`](../src/models/kalman_filter.cpp) | **1 053** | dobrze zabezpieczony numerycznie | pozostawić; ewentualnie wydzielić RTS smoothing |
| [`include/hal/hal_config.h`](../include/hal/hal_config.h) | **1 012** | wszystkie konfiguracje HAL w jednym nagłówku | podzielić per urządzenie |
| [`src/controllers/canopen_interface.cpp`](../src/controllers/canopen_interface.cpp) | **862** | sekwencje stanów + PDO cache | wydzielić `cia402_state_machine` |
| [`tests/test_mount_controller.cpp`](../tests/test_mount_controller.cpp) | **3 247** | jeden plik na wszystkie funkcje kontrolera | podzielić per funkcja (tracking, safety, calibration, park) |

### Proponowany podział `mount_controller.cpp`

1. `MountStateMachine` — dopuszczalne przejścia, `ERROR`, `PARKED`, `SLEWING`, `TRACKING`.
2. `TrackingLoop` — wątek obliczeniowy, `TrackingTelemetry`, watchdog, auto-restart.
3. `SlewExecutor` — slewy, `targetReached`, timeouty, profil prędkości.
4. `SafetyLimits` — `computeSoftLimits`, `evaluateSoftLimits`, `targetExceedsSoftLimits` (jedna definicja).
5. `CalibrationController` — TPOINT, bootstrap, drift alignment, polar alignment.
6. `ParkingController` — park/unpark, pozycje domowe.
7. `MeridianFlipController` — detekcja i wykonanie flipa.
8. `HardwareFacade` — jedyne miejsce dotykające HAL (enkodery, silniki, safety monitor).
9. `GamepadController` — pętla gamepada.
10. `TelemetryPublisher` — publikacja statusu/telemetrii.

To nie jest „przepisanie od zera”, tylko **wydzielenie odpowiedzialności** z zachowaniem publicznego API `MountController`. Kolejność: najpierw `SafetyLimits` i `HardwareFacade` (największe ryzyko błędów jednostek), potem `TrackingLoop`.

### Proponowany podział `service_impl.cpp`

- `MountService` (slew/stop/park/state),
- `TrackingService` (TrackObject, WatchState, tracking config),
- `CalibrationService` (TPOINT, bootstrap, alignment),
- `ConfigurationService` (get/update/export/import),
- `DatabaseService` (obiekty, wyszukiwanie, ulubione),
- `SubsystemService` (dome, derotator, focuser, camera, PEC, power, pulley, pidcal).

Każdy z własnym `proto`/rejestracją; `MountControllerServiceImpl` staje się fasadą.

---

## 7. Plan działania

### P0 — natychmiast (bezpieczeństwo i zawieszanie)

1. `GrpcServer::stop()`: `Shutdown(deadline 2 s)`; flaga `shutting_down_` w `WatchState`; test teardown: najpierw anuluj klienta.
2. `applyAtmosphericRefraction`: dolny guard `alt < -1° → 0`, epsilon na `alt + 5.11`, `isfinite` check.
3. `computeSoftLimits`: rozdzielić zwijanie osi1 i osi2; ujednolicić z `targetExceedsSoftLimits`; testy graniczne `±270°`.
4. Naprawić test `SoftLimitStatusFields` (uwzględnić slew wywołany przez `startTracking`) lub zmienić semantykę `startTracking`.
5. Dodać `TIMEOUT` do wszystkich testów CTest; oznaczyć integracyjne.

### P1 — 2–4 tygodnie

6. ~~Jedna skala czasu: UT1/DUT1 + GAST; usunąć liniowy GMST z toru sterowania; test zgodności `LST`~~ — ✅ zrobione (2026-12-06).
7. `startTracking` asynchroniczny + `startTrackingAtCurrentPosition()`; poprawić INDI/ASCOM.
8. ~~Usunąć `detach()` w auto-restarcie; przechowywać i joinować wątki~~ — ✅ zrobione (2026-12-06).
9. ~~PEC: guardy `worm_cycle_seconds`/`sample_rate_hz`, RMS względem średniej~~ — ✅ zrobione (2026-12-06); pozostaje faza od enkodera.
10. Testy referencyjne względem JPL Horizons (kilka epok, Polaris, nisko nad horyzontem).

### P2 — 1–2 miesiące

11. Refaktor `mount_controller.cpp` według podziału z §6 (najpierw `SafetyLimits`, `HardwareFacade`).
12. Refaktor `service_impl.cpp` na serwisy domenowe.
13. `AxisTransform` + typy kątów; usunięcie surowych przeliczeń `gear/home_offset` z logiki.
14. CANopen: oczekiwanie na `status_word` z timeoutem zamiast `sleep_for`.
15. CI: ASAN/UBSAN/TSAN, testy integracyjne na etykiecie, nightly.

### P3 — porządki

16. Aktualizacja dokumentacji: usunąć nieprawdziwe twierdzenia („IAU 1994 0.1 mas”, „sub-arcsecond” bez walidacji).
17. `clang-tidy`/`cppcheck` w CI, limit rozmiaru pliku, `CODEOWNERS` dla modułów numerycznych.
18. Zamiana `bool + std::string` na `std::expected`/kody błędów w API wewnętrznym.

---

## 8. Załącznik — komendy reprodukcji

```bash
# build
cmake --build build -j2

# lista testów
cd build && ctest -N

# pojedynczy, problematyczny test
timeout 90 ./build/bin/test_mount_controller \
  --gtest_filter='MountControllerTest.SoftLimitStatusFields'

# testy numeryczne
timeout 120 ./build/bin/test_astronomical_calculations
timeout 120 ./build/bin/test_subarcsecond_accuracy

# test integracyjny (uwaga: obecnie może wisieć)
timeout 120 ./build/bin/test_grpc_integration
```

---

## 9. Werdykt

- **Budowa:** zdrowa.
- **Modele numeryczne:** dobre praktyki, ale testy nie walidują dokładności bezwzględnej.
- **Czas i współrzędne:** niespójne; to najpoważniejszy problem „naukowy”.
- **Bezpieczeństwo:** limity osi HA nieskuteczne; refrakcja może wprowadzić `NaN`.
- **Uruchomienie/zamykanie:** gRPC potrafi zawiesić proces przed zatrzymaniem napędów.
- **Złożoność:** dwa monolity (11,6k i 2,6k linii) utrudniają utrzymanie i są źródłem regresji jednostek.

Po naprawach P0 i P1 projekt może realistycznie aspirować do pracy półautomatycznej z nadzorem operatora. Do pracy bez nadzoru i do deklaracji sub-arcsecond potrzeba jeszcze walidacji względem zewnętrznego ephemeris oraz testów sprzętowych w pętli (HIL).
