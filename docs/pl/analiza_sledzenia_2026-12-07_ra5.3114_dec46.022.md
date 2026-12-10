# Analiza telemetrii śledzenia — 2026-12-07/08

**Plik źródłowy:** `/mnt/f/tracking_target_ra5.3114_dec46.022_20261207_231805Z.csv`
**Cel:** RA 5.3114 h, Dec +46.022°
**Data analizy:** 2026-12-09
**Narzędzia:** analiza własna w Pythonie (bez zewnętrznych bibliotek) na surowych kolumnach CSV.
**Skrypt odtwarzający:** [`tools/analysis/analyze_tracking_csv.py`](../../tools/analysis/analyze_tracking_csv.py)
**Surowy wynik:** [`analiza_sledzenia_2026-12-07_ra5.3114_dec46.022_wyniki.txt`](analiza_sledzenia_2026-12-07_ra5.3114_dec46.022_wyniki.txt)

---

## 1. Zakres i jakość danych

| Parametr | Wartość |
|---|---:|
| Rozmiar pliku | 22 MB |
| Liczba wierszy danych | 122 688 |
| Liczba kolumn | 19 |
| Początek | 2026-12-07 23:18:05 UTC |
| Koniec | 2026-12-08 06:09:38 UTC |
| Czas trwania | 24 693 s = **6.859 h** |
| Średni interwał próbki | 0.201268 s |
| Średnia częstotliwość | **4.9685 Hz** |
| Brakujące sekundy | **0** (24 694 z 24 694 sekund obecne) |
| `tracking=1` | 100% wierszy |
| `guiding=1` | 0% |
| `slewing=1` | 0% |

**Uwaga o loggerze:** kolumny `tracking_error_ra_arcsec` i
`tracking_error_dec_arcsec` mają wartość `0.000` we **wszystkich** 122 688
wierszach. Logger ich nie wypełnia (por.
[`include/logging/tracking_csv_logger.h`](../../include/logging/tracking_csv_logger.h)).
Dlatego błędy śledzenia zostały obliczone niezależnie:

- `RA_error["] = (mount_ra_hours − target_ra_hours) · 15 · 3600 · cos(target_dec)`
- `Dec_error["] = (mount_dec_deg − target_dec_deg) · 3600`

Błąd RA jest podany jako błąd „na niebie” (uwzględnia `cos(Dec) ≈ 0.694`).
Surowy błąd kąta godzinnego byłby ~1.44× większy.

---

## 2. Stan przejściowy na początku sesji

| Czas | Obwiednia 60 s błędu RA | Wartość chwilowa |
|---:|---:|---:|
| 0 min | +67.8" | **+87.3"** |
| 5 min | −11.2" | −16.2" |
| 10 min | −6.3" | −16.8" |
| 15 min | −4.1" | +2.9" |
| 30 min | −2.3" | −2.2" |

Obwiednia 60 s wraca do ±10" od poziomu końcowego po **~79 s**, ale realne
ustabilizowanie następuje po **~5 min**. Pierwsze minuty sesji należy pomijać
w analizie jakości śledzenia.

---

## 3. Błąd w stanie ustalonym

Zakres analizy: po pierwszych 10 minutach, z wyłączeniem okien postoju osi
(patrz §4) oraz 10 s marginesu wokół nich.

| Metryka | RA | Dec |
|---|---:|---:|
| Wartość średnia | **−8.65"** | **−2.22"** |
| Mediana | **−10.2"** | **−2.10"** |
| Odchylenie standardowe | **7.9"** | **0.33"** |
| RMS względem średniej | **7.9"** | **0.33"** |
| Minimum | −24.3" | −3.64" |
| p5 | −16.9" | −2.98" |
| p50 | −10.2" | −2.10" |
| p95 | +4.5" | −2.10" |
| Maksimum | +65.3"* | −2.10" |
| Peak-to-peak | 89.6"* | 1.54" |

\* Maksimum RA wciąż zawiera ogon jednego z zamaskowanych zdarzeń.

Dodatkowe metryki:

- **Obwiednia 60 s:** średnia −7.37", std 5.83", p5 −12.87", p95 +1.63",
  zakres (z ogonami) −14.95" … +44.19".
- **Jitter 5 s (szybka składowa):** std **1.42"**, p5 −2.47", p95 +2.46",
  zakres −7.47" … +7.38".
- **Peak-to-peak w oknie 60 s (normalne okna):** mediana **16.4"**,
  p90 **29.1"**, p99 **72.3"**.
- **Procent czasu wokół średniej:** ±5" → 60.6%; ±10" → **91.1%**;
  ±15" → **96.0%**; ±20" → 97.6%.

### Dryf długoterminowy

Z median 10-minutowych (odpornie na pojedyncze skoki):

| Składowa | Dryf |
|---|---:|
| RA | **−0.047"/h** |
| Dec | **+0.098"/h** |

**Wniosek:** prędkość śledzenia jest ustawiona poprawnie — długoterminowy
dryf jest mniejszy niż 0.1"/h. Występuje natomiast stały offset punktowania
około **−9" w RA** i **−2.1" w Dec**, który należy korygować przez sync /
model TPoint, a nie przez zmianę prędkości.

---

## 4. Główny problem: chwilowe zatrzymania osi RA

Wykryto przerwy w ruchu osi1 polegające na braku zmiany pozycji serwo przy
stałej komendzie **1.5041 dps**. Krótkie przerwy 0.2–0.6 s są normalnym
efektem trybu pozycyjnego; poniżej zestawiono przerwy **≥1 s**.

| Przerwy | Liczba | Czas sumaryczny | Częstość | Udział czasu | Maks. |
|---|---:|---:|---:|---:|---:|
| ≥1 s | **757** | 1158.1 s | **110.4 / h** | **4.69%** | 8.25 s |
| ≥2 s | 136 | 361.9 s | 19.8 / h | 1.47% | 8.25 s |
| ≥3 s | 30 | 116.1 s | 4.4 / h | 0.47% | 8.25 s |
| ≥5 s | 3 | 19.1 s | 0.4 / h | 0.08% | 8.25 s |

Podczas przerw komenda pozostaje **1.5041 dps**, a rzeczywista prędkość
spada do **0 dps**. Błąd RA rośnie wtedy z prędkością **~10.4"/s**
(czyli 15.04"/s · cos 46°). Po wznowieniu napęd nadrabia zaległość z
prędkością około **1.75 dps**. Zależność jest widoczna wprost w danych:
np. 8.25 s postoju → skok błędu **+86.1"**.

### Największe postoje

| Start (UTC) | Czas | Błąd RA przed → po | ΔRA |
|---|---:|---:|---:|
| 05:43:07 | **8.25 s** | −11.29" → +74.81" | **+86.09"** |
| 02:03:46 | 5.43 s | −16.87" → +39.90" | +56.77" |
| 02:53:14 | 5.43 s | −5.21" → +51.60" | +56.81" |
| 23:34:49 | 4.63 s | −11.66" → +36.75" | +48.41" |
| 01:11:03 | 4.23 s | −16.12" → +28.05" | +44.17" |
| 04:19:51 | 4.23 s | +15.49" → +59.66" | +44.17" |
| 03:09:45 | 4.03 s | −16.95" → +25.24" | +42.18" |
| 06:06:47 | 4.03 s | −20.02" → +22.05" | +42.07" |
| 23:56:13 | 3.82 s | −13.80" → +26.06" | +39.86" |
| 00:10:29 | 3.82 s | −6.49" → +33.41" | +39.90" |
| 01:26:19 | 3.82 s | −8.02" → +31.98" | +40.01" |
| 03:16:47 | 3.82 s | −15.49" → +24.49" | +39.97" |
| 01:11:19 | 3.62 s | +17.55" → +55.42" | +37.87" |
| 03:23:37 | 3.62 s | −6.37" → +31.50" | +37.87" |
| 04:09:08 | 3.62 s | −13.20" → +24.64" | +37.83" |
| 05:15:12 | 3.62 s | −18.00" → +19.84" | +37.83" |
| 06:05:10 | 3.62 s | −15.11" → +22.80" | +37.91" |
| 23:55:32 | 3.42 s | −13.24" → +22.50" | +35.73" |
| 02:15:07 | 3.42 s | −16.16" → +19.61" | +35.77" |
| 02:26:37 | 3.42 s | −6.49" → +29.21" | +35.70" |

Wszystkie **13 zdarzeń z błędem RA > +30"** pokrywa się z tymi postojami
(23:18 — start sesji, 23:34, 00:10, 01:11, 01:26, 02:03, 02:53, 03:23,
03:24, 04:19, 05:09, 05:43).

**To jest dominujący składnik błędu śledzenia** — znacznie większy niż błąd
okresowy, kwantyzacja czy seeing.

---

## 5. Stabilność prędkości i kwantyzacja

- Komenda: **1.5041 dps** serwo = **15.047"/s** teleskopu (stała).
- Rzeczywista prędkość osi1: średnia **1.5046 dps**, std **0.387 dps**,
  RMS 1.554 dps, min −0.160, p5 0.637, p50 1.596, p95 1.757,
  p99 1.916, max 4.471 dps.

Rozkład rzeczywistej prędkości osi1:

| Zakres [dps] | Udział czasu |
|---|---:|
| < 0.1 | 2.0% |
| 0.1–0.5 | 2.7% |
| 0.5–1.0 | 6.1% |
| 1.0–1.4 | 7.3% |
| **1.4–1.6** | **46.9%** |
| **1.6–1.8** | **30.2%** |
| 1.8–2.2 | 4.7% |
| > 2.2 | 0.1% |

Pozycja serwo jest kwantowana skokiem **0.175781° = 1.758"** teleskopu.
Najczęstsze przyrosty pozycji osi1:

| Przyrost serwo | Odpowiednik teleskopu | Udział |
|---:|---:|---:|
| +0.351563° | 3.52" | 31.6% |
| +0.351562° | 3.52" | 31.6% |
| +0.175781° | 1.76" | 13.7% |
| 0.000000° | 0" | 9.2% |
| +0.527344° | 5.27" | 6.5% |
| +0.175782° | 1.76" | 4.6% |
| +0.527343° | 5.27" | 2.2% |
| +0.703125° | 7.03" | 0.5% |

Obraz jest typowy dla **trybu Profile Position**: napęd porusza się skokowo
(1–3 kwanty), a między aktualizacjami celu zdarzają się pauzy. Skutkuje to
sawtooth o amplitudzie kilku arcsekund i chwilowymi prędkościami 0–1.8 dps
przy stałej komendzie.

---

## 6. Błąd okresowy / PEC

Skonfigurowany okres ślimaka: **638 s**
([`config/pec/pec_config.json`](../../config/pec/pec_config.json)).
Po odfiltrowaniu wolnych składowych (filtr 10 s, cała sesja, po odjęciu trendu
liniowego) amplitudy sinusoid w błędzie RA:

| Okres | Amplituda |
|---:|---:|
| **638 s (PEC)** | **0.13"** |
| 566 s | **1.56"** |
| 319 s | 0.36" |
| **208 s** | **1.74"** |
| 106 s | 0.70" |
| 159.5 s | 0.16" |

Wartości te odtwarza skrypt
[`tools/analysis/analyze_tracking_csv.py`](../../tools/analysis/analyze_tracking_csv.py);
surowy wynik jest w
[`analiza_sledzenia_2026-12-07_ra5.3114_dec46.022_wyniki.txt`](analiza_sledzenia_2026-12-07_ra5.3114_dec46.022_wyniki.txt).

Periodogram obwiedni wskazuje maksima przy **208 s**, **566–570 s**,
290 s, 226 s oraz ~2722 s, o amplitudach ~1.1–1.4".

Dla Dec błąd okresowy jest pomijalny: harmoniczna 638 s ma 0.011",
319 s — 0.008".

**Wniosek:** składowa przy 638 s jest słaba. Dominujące wolne okresy to
~566–570 s i ~208 s. Warto zweryfikować rzeczywisty okres ślimaka przed
trenowaniem PEC, ale potencjalny zysk jest rzędu 1–2" i ma niższy priorytet
niż usunięcie postojów osi RA.

---

## 7. Wnioski

1. **Długoterminowe śledzenie jest dobre:** dryf RA −0.05"/h, Dec +0.10"/h;
   91% próbek w ±10" od średniej.
2. **Stały offset punktowania** ~−9" (RA) i ~−2.1" (Dec) — do korekty
   sync/TPoint; nie jest to błąd prędkości.
3. **Główny problem to postoje osi RA:** 757 zdarzeń ≥1 s, 110/h, 4.69%
   czasu, maks. 8.25 s; powodują skoki 40–90", które dominują w błędzie.
4. **Tryb pozycyjny powoduje stop-start:** kwantyzacja 1.758", std prędkości
   0.39 dps, 8% czasu ≤1 dps mimo stałej komendy.
5. **PEC przy 638 s jest słaby**; dominują ~566–570 s i ~208 s, ale ich
   amplitudy są małe względem postojów.
6. **Kolumny `tracking_error_*` w CSV są zawsze zerowe** — logger wymaga
   naprawy, aby analiza nie wymagała przeliczania błędów z pozycji.

---

## 8. Weryfikacja przyczyn (kod + konfiguracja)

Poniższa weryfikacja odnosi objawy z tej analizy do konkretnych miejsc w kodzie
i konfiguracji. Rozróżniono przyczyny **potwierdzone** (wynikają wprost z kodu
i danych) oraz **prawdopodobne** (wymagają logów kontrolera z sesji).

### 8.1 Potwierdzone: piłokształt i przestoje w trybie pozycyjnym

Konfiguracja [`config/mount/canopen_stm42m.json`](../../config/mount/canopen_stm42m.json):

| Parametr | Wartość | Znaczenie |
|---|---:|---|
| `tracking_mode` | `auto` | faktycznie **Profile Position** |
| `tracking_pos_update_hz` | 20 | nowy cel co **50 ms** |
| `tracking_pos_lead_seconds` | 2.0 | cel wyprzedzony o 2 s |
| `tracking_pos_velocity_margin` | **1.1** | prędkość profilu **110%** prędkości śledzenia |
| `tracking_pos_velocity_factor` | 1.0 | używany tylko do wyliczenia leadu |
| `tracking_pos_max_lead_seconds` | brak (domyślnie 2.0) | **min = max = 2.0 s** |

W kodzie:

- cel pozycji jest publikowany co 50 ms i liczony jako
  `HA = LST − RA + lead` ([`mount_controller.cpp:3763-3835`](../../src/controllers/mount_controller.cpp)),
- prędkość profilu to
  `pos_vel = |axis_rate| × tracking_pos_velocity_margin`
  ([`mount_controller.cpp:3918-3921`](../../src/controllers/mount_controller.cpp)),
- napęd w trybie Profile Position **zatrzymuje się na celu**; lead ma temu
  zapobiegać ([`analiza_petli_sledzenia.md`](analiza_petli_sledzenia.md), §3 i §7).

Przy `margin = 1.1` napęd jest o 10% szybszy od celu, więc **stopniowo dogania
lead i zatrzymuje się**, a po kolejnych aktualizacjach znów rusza — to jest
dokładnie piłokształt opisany wcześniej jako „drive faster → catches target →
stop”. Dokument [`analiza_petli_sledzenia.md`](analiza_petli_sledzenia.md) §3
wprost ostrzega: `tracking_pos_velocity_factor > 1` daje piłokształt, a `1.0`
jest stabilne. W tej konfiguracji efektywny mnożnik jest jednak **1.1**
(przez `tracking_pos_velocity_margin`), mimo że `tracking_pos_velocity_factor`
wynosi 1.0.

Dodatkowo **samostrojący lead jest praktycznie wyłączony**: kod ogranicza go
do `[tracking_pos_lead_seconds, tracking_pos_max_lead_seconds]`, a oba parametry
mają wartość 2.0 s. Adaptacja `adaptive_lead_s_` nie ma więc zakresu ruchu
([`mount_controller.cpp:3823-3833`](../../src/controllers/mount_controller.cpp),
[`mount_controller.cpp:3962-3975`](../../src/controllers/mount_controller.cpp)).

### 8.2 Potwierdzone: stały offset RA/Dec

- Offset RA ~−9" jest częściowo **celowym skutkiem leadu 2 s**. Przy pełnym
  dogonieniu celu 2 s × 15"/s × cos 46° ≈ **+20.8"** na niebie; obserwowane
  ~−9" oznacza, że napęd nie domyka całego leadu (albo offset jest częściowo
  kompensowany przez model/sync).
- Offset Dec ~−2.1" odpowiada w przybliżeniu jednemu kwantowi enkodera
  (**1.537"**) i nie ma charakteru dryfu (dryf Dec +0.1"/h).
- To nie jest błąd prędkości śledzenia — dryf z median 10-minutowych jest
  mniejszy niż 0.1"/h.

### 8.3 Potwierdzone: kolumny `tracking_error_*` są zawsze zerowe

`tracking_error_ra_` i `tracking_error_dec_` są tylko inicjalizowane, zapisywane
i odczytywane ze stanu; **nigdzie nie są aktualizowane w pętli śledzenia**
([`mount_controller.cpp:514-516`](../../src/controllers/mount_controller.cpp),
[`mount_controller.cpp:5411-5413`](../../src/controllers/mount_controller.cpp)).
`makeTrackingCsvSample()` kopiuje te zera do CSV
([`mount_controller.cpp:596-597`](../../src/controllers/mount_controller.cpp)).
To błąd loggera, a nie problem napędu.

### 8.4 Prawdopodobne: długie zamrożenia 3–8 s (wymaga logów)

CSV dowodzi, że podczas zamrożenia `servo_axis1_deg` się nie zmienia, a
`actual_rate_axis1_dps = 0`, przy stałej komendzie 1.5041 dps. To realne
zatrzymanie napędu, nie artefakt pomiaru. Kod wskazuje trzy mechanizmy, które
mogą je wywołać:

1. **RPDO2 „fire-and-forget” bez potwierdzenia CiA 402 (bit 12).**
   [`setPositionTargetPdo()`](../../src/controllers/canopen_interface.cpp:759)
   wysyła dwie ramki: `0x000F` (bit4=0), potem `0x003F` (bit4=1, bit5=1) i
   **nie czeka na set-point acknowledge (bit12)**. Komentarz w kodzie wprost
   mówi, że handshake bit12 został usunięty, bo powodował „Drive stall during
   tracking” ([`canopen_interface.cpp:801-806`](../../src/controllers/canopen_interface.cpp)).
   Bez ACK część setpointów może zostać zignorowana; napęd kończy ostatni
   zaakceptowany cel i stoi do czasu przyjęcia kolejnego.
2. **Brak real-time dla wątku IO.** `trackingIoWriterLoop()` próbuje ustawić
   `SCHED_FIFO`, ale przy braku `CAP_SYS_NICE`/`RLIMIT_RTPRIO` **kontynuuje na
   CFS** ([`mount_controller.cpp:1636-1653`](../../src/controllers/mount_controller.cpp)).
   W środowisku testowym dokładnie ten komunikat wystąpił. Opóźnienie wątku IO
   oznacza brak nowych setpointów; napęd dojeżdża do ostatniego celu i staje.
3. **Brak „change setpoint immediately” jako stanu ustalonego.** Ramka
   `0x003F` ma bit5=1 (zmiana natychmiastowa); przy aktualizacji co 50 ms i
   braku ACK może to powodować odrzucanie części setpointów.

Czego **nie** potwierdzono jako przyczyny:

- `speed_pid_adaptation_enabled` jest `false`, więc `applySpeedBasedPid()` nie
  wykonuje SDO w pętli ([`canopen_hal.cpp:272-290`](../../src/hal/canopen_hal/canopen_hal.cpp)).
- `switchMode()` jest cache’owany, więc nie ma 150 ms wyłączeń przy każdym
  setpoincie ([`canopen_interface.cpp:161`](../../src/controllers/canopen_interface.cpp)).
- Brak brakujących sekund w CSV i tylko 19 kolumn — plik jest kompletny.
- Przy 1 Mbit/s i 20 Hz × 4 ramki RPDO2 (~80 ramek/s) magistrala nie powinna
  być wąskim gardłem; ewentualny problem to latencja SLCAN/USB, nie przepustowość.

### 8.5 Prawdopodobne: okres PEC

`config/pec/pec_config.json` podaje 638 s, a dane wskazują na dominujące
składowe ~566–570 s i ~208 s. Konfiguracja montażu ma `worm_ratio: 360`, ale
`worm_wheel_teeth: 0`, więc **rzeczywisty okres ślimaka nie wynika z pliku
konfiguracyjnego**. To wymaga potwierdzenia sprzętowego (liczba zębów/przełożenie)
przed uznaniem PEC 638 s za poprawny.

### 8.6 Sygnatury w logach, które rozstrzygną 8.4

W logach kontrolera należy sprawdzić:

- `io writer thread: SCHED_FIFO promotion failed` — potwierdza CFS i ryzyko
  opóźnień wątku IO;
- `axis N diag: sw=0x.... bit12=... raw_vel=... est_vel=... 6081h=...`
  (log co ~5 s, [`canopen_hal.cpp:472-493`](../../src/hal/canopen_hal/canopen_hal.cpp)) —
  pokazuje, czy napęd przyjmuje setpointy (bit12) i z jaką prędkością 6081h
  faktycznie jedzie;
- `status word bit 11 'internal limit active'` — limit programowy 607Dh;
- `position command FAILED` / `Drive stall during tracking`.

Bez tych logów nie da się jednoznacznie rozstrzygnąć, czy 3–8 s zamrożenia
wynikają z odrzucanych setpointów (brak ACK), czy z opóźnienia wątku IO.
Oba mechanizmy są jednak realne w obecnym kodzie.

---

## 9. Rekomendacje (w kolejności priorytetów)

1. **Zdiagnozować postoje osi RA** (największy wpływ na jakość):
   - stan napędu CANopen: fault, following error, statusword, ewentualne
     wyłączenia mostka;
   - obciążenie magistrali CAN i czasy odpowiedzi SDO/PDO;
   - wątek aktualizacji celu i pętla sterująca — czy nie ma blokad;
   - harmonogram wątków: w środowisku testowym pojawił się komunikat
     o nieudanej promocji `SCHED_FIFO` (brak `CAP_SYS_NICE` /
     `RLIMIT_RTPRIO`) — może to powodować jitter i pauzy.
2. **W pierwszej kolejności zmienić `tracking_pos_velocity_margin` z 1.1 na
   ~1.0 (lub 0.98)**, aby napęd nie doganiał leadu i nie zatrzymywał się na
   celu. To bezpośrednia, potwierdzona przyczyna piłokształtu.
3. **Uaktywnić samostrojący lead:** ustawić `tracking_pos_max_lead_seconds`
   większe od `tracking_pos_lead_seconds` (np. 0.5 s i 4.0 s), zamiast obecnego
   `min = max = 2.0 s`, które blokuje adaptację.
4. **Rozwiązać odrzucanie setpointów:** dodać nieblokujące potwierdzenie
   CiA 402 bit12 (set-point acknowledge) albo sprawdzić, czy napęd przyjmuje
   każdą ramkę `New Setpoint`; obecny „fire-and-forget” bez ACK jest głównym
   kandydatem na 3–8 s zamrożenia.
5. **Zapewnić real-time wątkowi IO:** `CAP_SYS_NICE` / `RLIMIT_RTPRIO`, aby
   `trackingIoWriterLoop()` nie działał na CFS.
6. **Skorygować offset ~−9"/−2"** przez sync / model TPoint (po ustabilizowaniu
   pozycjonowania).
7. **Naprawić logger** tak, aby `tracking_error_ra_arcsec` i
   `tracking_error_dec_arcsec` były wypełniane rzeczywistymi wartościami.
8. **Zweryfikować okres PEC** (~566 s vs 638 s) i ewentualnie przetrenować
   model; traktować jako zagadnienie drugorzędne.
