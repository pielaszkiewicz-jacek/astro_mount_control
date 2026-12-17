#!/usr/bin/env bash
#
# setup_mount_service.sh — Pełna konfiguracja środowiska Astro Mount jako usług systemd.
#
# Skrypt wykonuje (idempotentnie):
#   1. Instalację zależności budowania (apt, opcjonalnie — patrz --skip-deps).
#   2. Utworzenie użytkownika systemowego (domyślnie: astro_mount_controller) wraz z
#      katalogiem domowym, jeśli jeszcze nie istnieje.
#   3. Utworzenie katalogu ~/development i sklonowanie repozytorium projektu.
#   4. Zbudowanie projektu (astro_mount_controller oraz pozostałe serwery gRPC).
#   5. Wdrożenie plików kontrolera do ~/astro-mount-controller (jak make localuser).
#   6. Zbudowanie i zainstalowanie sterowników INDI (astro_mount_indi_driver,
#      astro_mount_ccd) do /usr/bin + /usr/share/indi.
#   7. Zainstalowanie usług systemd dla pełnego stosu uruchamianych przy
#      starcie systemu (kolejność analogiczna do scripts/astro_env.sh):
#        - astro-mount.service     (kontroler montażu, gRPC 50051)
#        - astro-db.service        (baza obiektów, gRPC 50052)
#        - astro-weather.service   (pogoda, gRPC 50055)
#        - astro-gps.service       (GPS, gRPC 50059)
#        - astro-power.service     (zasilanie, gRPC 50056)
#        - astro-sequencer.service (sekwenser, gRPC 50057)
#        - astro-web.service       (proxy WWW, HTTP 8080)
#        - indiserver.service      (INDI server ze sterownikami)
#
# Użycie:
#   sudo ./scripts/setup_mount_service.sh [opcje]
#
# Opcje:
#   --user NAZWA        Użytkownik usługi (domyślnie: astro_mount_controller)
#   --home KATALOG      Katalog domowy użytkownika (domyślnie: /home/<user>)
#   --repo URL          Adres repozytorium git do sklonowania
#                       (przy adresie SSH następuje automatyczny fallback do HTTPS)
#   --mount-config FILE Konfiguracja montażu względem ~/astro-mount-controller
#                       (domyślnie: config/mount/canopen_stm42m.json)
#   --skip-deps         Nie instaluj zależności systemowych (apt)
#   --skip-build        Pomiń budowanie (użyj istniejącego katalogu development)
#   --help              Wyświetl tę pomoc
#
# Zmienne środowiskowe (alternatywnie do opcji):
#   ASTRO_USER, ASTRO_HOME, ASTRO_REPO_URL, ASTRO_MOUNT_CONFIG_REL,
#   ASTRO_WEATHER_CONFIG_REL, ASTRO_GPS_CONFIG_REL, ASTRO_POWER_CONFIG_REL,
#   ASTRO_SEQUENCER_CONFIG_REL, ASTRO_DB_FILE_REL
# ============================================================================

set -euo pipefail

# --- Konfiguracja domyślna ------------------------------------------------
ASTRO_USER="${ASTRO_USER:-astro_mount_controller}"
ASTRO_HOME="${ASTRO_HOME:-/home/${ASTRO_USER}}"
REPO_URL="${ASTRO_REPO_URL:-https://github.com/pielaszkiewicz-jacek/astro_mount_control.git}"
MOUNT_CONFIG_REL="${ASTRO_MOUNT_CONFIG_REL:-config/mount/canopen_stm42m.json}"
WEATHER_CONFIG_REL="${ASTRO_WEATHER_CONFIG_REL:-config/weather/weather_config.json}"
GPS_CONFIG_REL="${ASTRO_GPS_CONFIG_REL:-config/gps/gps_config.json}"
POWER_CONFIG_REL="${ASTRO_POWER_CONFIG_REL:-config/power/power_config.json}"
SEQUENCER_CONFIG_REL="${ASTRO_SEQUENCER_CONFIG_REL:-config/sequencer/sequencer_config.json}"
DB_FILE_REL="${ASTRO_DB_FILE_REL:-data/astronomy_objects.db}"

CTRL_DIR="${ASTRO_HOME}/astro-mount-controller"
DEV_DIR="${ASTRO_HOME}/development"
REPO_DIR="${DEV_DIR}/astro_mount_control"
BINARY="${CTRL_DIR}/bin/astro_mount_controller"

INSTALL_DEPS=true
DO_BUILD=true

# --- Kolory ---------------------------------------------------------------
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
CYAN='\033[0;36m'
NC='\033[0m'

info()  { echo -e "${CYAN}${*}${NC}"; }
ok()    { echo -e "${GREEN}${*}${NC}"; }
warn()  { echo -e "${YELLOW}${*}${NC}" >&2; }
error() { echo -e "${RED}${*}${NC}" >&2; }

die() { error "$*"; exit 1; }

usage() {
    awk 'NR>1 { if ($0 ~ /^# =====/) exit; sub(/^# ?/, ""); print }' "$0"
    exit 0
}

# --- Parsowanie argumentów ------------------------------------------------
while [[ $# -gt 0 ]]; do
    case "$1" in
        --user)
            ASTRO_USER="$2"; shift 2 ;;
        --home)
            ASTRO_HOME="$2"; shift 2 ;;
        --repo)
            REPO_URL="$2"; shift 2 ;;
        --mount-config)
            MOUNT_CONFIG_REL="$2"; shift 2 ;;
        --skip-deps)
            INSTALL_DEPS=false; shift ;;
        --skip-build)
            DO_BUILD=false; shift ;;
        --help|-h)
            usage ;;
        *)
            die "Nieznana opcja: $1 (użyj --help)" ;;
    esac
done

# Ścieżki zależne od użytkownika wyliczamy dopiero po parsowaniu argumentów.
CTRL_DIR="${ASTRO_HOME}/astro-mount-controller"
DEV_DIR="${ASTRO_HOME}/development"
REPO_DIR="${DEV_DIR}/astro_mount_control"
BINARY="${CTRL_DIR}/bin/astro_mount_controller"
WEB_PROXY_DIR="${CTRL_DIR}/web.2/proxy"

# --- Wymagania wstępne ----------------------------------------------------
[ "$(id -u)" -eq 0 ] || die "Skrypt musi być uruchomiony jako root (sudo)."
command -v git >/dev/null 2>&1 || die "Brak polecenia 'git' — zainstaluj je najpierw."
command -v runuser >/dev/null 2>&1 || die "Brak polecenia 'runuser' (util-linux)."

info "=== Konfiguracja kontrolera montażu (systemd) ==="
info "Użytkownik : ${ASTRO_USER}"
info "Katalog dom: ${ASTRO_HOME}"
info "Kontroler  : ${CTRL_DIR}"
info "Repozytorium: ${REPO_URL}"

# --- 1. Zależności systemowe ----------------------------------------------
if [ "$INSTALL_DEPS" = true ] && command -v apt-get >/dev/null 2>&1; then
    info "[1/7] Instalowanie zależności systemowych (apt)..."
    export DEBIAN_FRONTEND=noninteractive
    # indiserver/libindi-dev/indi-* znajdują się w repozytorium 'universe',
    # którego często brakuje w obrazach ARM (np. Orange Pi 4 Pro).
    if command -v add-apt-repository >/dev/null 2>&1; then
        add-apt-repository -y universe || warn "Nie udało się dodać repozytorium universe."
    fi
    apt-get update -y
    apt-get install -y \
        build-essential cmake git pkg-config \
        libssl-dev libboost-all-dev libeigen3-dev nlohmann-json3-dev \
        libgrpc++-dev libprotobuf-dev protobuf-compiler protobuf-compiler-grpc \
        libsqlite3-dev libcurl4-openssl-dev uuid-dev \
        libspdlog-dev libfmt-dev libgtest-dev \
        libindi-dev libnova-dev libcfitsio-dev \
        indiserver \
        can-utils \
        nodejs npm
    ok "Zależności zainstalowane."
elif [ "$INSTALL_DEPS" = true ]; then
    warn "Nie znaleziono apt-get — pomijam instalację zależności."
fi

# --- 2. Użytkownik systemowy ----------------------------------------------
info "[2/7] Tworzenie użytkownika ${ASTRO_USER} (jeśli nie istnieje)..."
if id -u "$ASTRO_USER" >/dev/null 2>&1; then
    ok "Użytkownik ${ASTRO_USER} już istnieje."
    # Upewniamy się, że katalog domowy istnieje (np. konto utworzone bez home).
    if [ ! -d "$ASTRO_HOME" ]; then
        warn "Katalog domowy ${ASTRO_HOME} nie istnieje — tworzę."
        install -d -o "$ASTRO_USER" -g "$(id -gn "$ASTRO_USER")" "$ASTRO_HOME"
    fi
else
    useradd --create-home --home-dir "$ASTRO_HOME" --shell /bin/bash "$ASTRO_USER"
    ok "Utworzono użytkownika ${ASTRO_USER} z katalogiem domowym ${ASTRO_HOME}."
fi

# --- 3. Klonowanie repozytorium -------------------------------------------
# Klonowanie/pull bez interaktywnych promptów: akceptujemy klucz hosta
# (StrictHostKeyChecking=accept-new), wyłączamy pytania o hasło (BatchMode,
# GIT_TERMINAL_PROMPT=0). Gdy adres SSH zawiedzie (np. brak klucza na
# urządzeniu), automatycznie próbujemy publicznego adresu HTTPS.
git_env() {
    runuser -u "$ASTRO_USER" -- env \
        GIT_TERMINAL_PROMPT=0 \
        GIT_SSH_COMMAND="ssh -o StrictHostKeyChecking=accept-new -o BatchMode=yes" \
        "$@"
}

info "[3/7] Katalog development: ${DEV_DIR}"
install -d -o "$ASTRO_USER" -g "$(id -gn "$ASTRO_USER")" "$DEV_DIR"

if [ ! -d "$REPO_DIR/.git" ]; then
    info "Klonuję repozytorium do ${REPO_DIR}..."
    if ! git_env git clone "$REPO_URL" "$REPO_DIR"; then
        warn "Klonowanie nie powiodło się (${REPO_URL})."
        HTTPS_URL="$(printf '%s' "$REPO_URL" | sed -e 's#^git@github.com:#https://github.com/#')"
        if [ "$HTTPS_URL" != "$REPO_URL" ]; then
            warn "Próbuję przez HTTPS: ${HTTPS_URL}"
            git_env git clone "$HTTPS_URL" "$REPO_DIR" \
                || die "Klonowanie repozytorium nie powiodło się. Podaj działający adres przez --repo."
        else
            die "Klonowanie repozytorium nie powiodło się. Podaj działający adres przez --repo."
        fi
    fi
    ok "Repozytorium sklonowane."
else
    info "Repozytorium już istnieje — aktualizuję (git pull --ff-only)..."
    git_env git -C "$REPO_DIR" pull --ff-only \
        || warn "Aktualizacja repozytorium nie powiodła się — kontynuuję z istniejącym kodem."
    ok "Repozytorium zaktualizowane."
fi

# --- 4. Budowanie projektu -------------------------------------------------
if [ "$DO_BUILD" = true ]; then
    info "[4/7] Budowanie projektu (cmake + make)..."
    runuser -u "$ASTRO_USER" -- bash -lc "
        set -euo pipefail
        cd '${REPO_DIR}'
        cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
        cmake --build build -j\$(nproc)
    "
    ok "Projekt zbudowany."
else
    info "[4/7] Pomijam budowanie (--skip-build)."
fi

# --- 5. Wdrożenie plików kontrolera ---------------------------------------
info "[5/7] Wdrażanie plików kontrolera do ${CTRL_DIR}..."
runuser -u "$ASTRO_USER" -- bash -lc "
    set -euo pipefail
    cd '${REPO_DIR}'
    make localuser ASTRO_MOUNT_HOME='${CTRL_DIR}'
"
[ -x "$BINARY" ] || die "Po wdrożeniu nie znaleziono ${BINARY}."
ok "Pliki kontrolera wdrożone do ${CTRL_DIR}."

# Zależności proxy WWW (web.2/proxy) — katalog jest wdrażany przez make localuser
# bez node_modules, więc instalujemy je tutaj (analogicznie do wymagań astro_env.sh).
if [ -f "${WEB_PROXY_DIR}/package.json" ]; then
    if command -v npm >/dev/null 2>&1; then
        info "Instalowanie zależności proxy WWW (npm install)..."
        runuser -u "$ASTRO_USER" -- bash -lc "
            set -euo pipefail
            cd '${WEB_PROXY_DIR}'
            npm install --omit=dev
        "
        ok "Zależności proxy WWW zainstalowane."
    else
        warn "Brak npm — pomijam instalację zależności proxy WWW."
    fi
fi

# --- 6. Sterowniki INDI ----------------------------------------------------
if [ "$DO_BUILD" = true ]; then
    info "[6/7] Budowanie sterowników INDI (astro_mount_indi_driver, astro_mount_ccd)..."
    runuser -u "$ASTRO_USER" -- bash -lc "
        set -euo pipefail
        cd '${REPO_DIR}/indi'
        cmake -S . -B build
        cmake --build build -j\$(nproc)
    "
    ok "Sterowniki INDI zbudowane."
else
    info "[6/7] Pomijam budowanie INDI (--skip-build)."
fi

info "Instalowanie sterowników INDI do /usr/bin + /usr/share/indi..."
cmake --install "${REPO_DIR}/indi/build"
ok "Sterowniki INDI zainstalowane."

# --- 7. Usługi systemd (pełny stos) ----------------------------------------
info "[7/7] Instalowanie usług systemd (pełny stos)..."

# Generator prostych jednostek (db/weather/gps/power/sequencer/web).
gen_service() {
    local unit="$1" desc="$2" after="$3" wd="$4" exec_start="$5"
    cat > "/etc/systemd/system/${unit}" <<EOF
[Unit]
Description=${desc}
After=${after}
Wants=network.target

[Service]
Type=simple
User=${ASTRO_USER}
Group=${ASTRO_USER}
WorkingDirectory=${wd}
ExecStart=${exec_start}
Restart=on-failure
RestartSec=5
StandardOutput=journal
StandardError=journal
SyslogIdentifier=${unit%.service}

[Install]
WantedBy=multi-user.target
EOF
}

# Kontroler montażu — z real-time schedulingiem i dostępem do gniazda CAN.
cat > /etc/systemd/system/astro-mount.service <<EOF
[Unit]
Description=Astronomical Mount Controller
After=network.target ch340-slcand.service
Wants=network.target

[Service]
Type=simple
User=${ASTRO_USER}
Group=${ASTRO_USER}
WorkingDirectory=${CTRL_DIR}
ExecStart=${BINARY} ${MOUNT_CONFIG_REL}
ExecReload=/bin/kill -HUP \$MAINPID
Restart=on-failure
RestartSec=5
TimeoutStopSec=30
StartLimitInterval=5min
StartLimitBurst=3

# Realtime scheduling for the track-io thread + raw CAN socket access.
LimitRTPRIO=40
LimitMEMLOCK=infinity
AmbientCapabilities=CAP_SYS_NICE CAP_NET_RAW

StandardOutput=journal
StandardError=journal
SyslogIdentifier=astro-mount

[Install]
WantedBy=multi-user.target
EOF

gen_service astro-db.service \
    "Astro Mount Object Database" \
    "network.target" \
    "${CTRL_DIR}" \
    "${CTRL_DIR}/bin/astro_object_database_server --address 0.0.0.0:50052 --db ${DB_FILE_REL}"

gen_service astro-weather.service \
    "Astro Mount Weather Server" \
    "network.target" \
    "${CTRL_DIR}" \
    "${CTRL_DIR}/bin/astro_weather_server --address 0.0.0.0:50055 --config ${WEATHER_CONFIG_REL}"

gen_service astro-gps.service \
    "Astro Mount GPS Server" \
    "network.target" \
    "${CTRL_DIR}" \
    "${CTRL_DIR}/bin/astro_gps_server --address 0.0.0.0:50059 --config ${GPS_CONFIG_REL}"

gen_service astro-power.service \
    "Astro Mount Power Server" \
    "network.target" \
    "${CTRL_DIR}" \
    "${CTRL_DIR}/bin/astro_power_server --address 0.0.0.0:50056 --config ${POWER_CONFIG_REL}"

gen_service astro-sequencer.service \
    "Astro Mount Sequencer Server" \
    "network.target" \
    "${CTRL_DIR}" \
    "${CTRL_DIR}/bin/astro_sequencer_server --address 0.0.0.0:50057 --config ${SEQUENCER_CONFIG_REL}"

gen_service astro-web.service \
    "Astro Mount Web Proxy" \
    "network.target astro-mount.service" \
    "${WEB_PROXY_DIR}" \
    "/usr/bin/node server.js"

cat > /etc/systemd/system/indiserver.service <<EOF
[Unit]
Description=INDI Server (AstroMount drivers)
After=network.target astro-mount.service
Wants=network.target

[Service]
Type=simple
User=${ASTRO_USER}
Group=${ASTRO_USER}
ExecStart=/usr/bin/indiserver -v astro_mount_indi_driver astro_mount_ccd
Restart=on-failure
RestartSec=5
StandardOutput=journal
StandardError=journal
SyslogIdentifier=indiserver

[Install]
WantedBy=multi-user.target
EOF

SERVICES=(astro-mount astro-db astro-weather astro-gps astro-power astro-sequencer astro-web indiserver)

systemctl daemon-reload
for svc in "${SERVICES[@]}"; do
    systemctl enable --now "${svc}.service"
done

ok "Usługi zainstalowane i uruchomione (startują też przy starcie systemu)."
echo ""
info "Sprawdzenie statusu:"
for svc in "${SERVICES[@]}"; do
    info "  systemctl status ${svc}.service"
done
info "Logi (przykład):"
info "  journalctl -u astro-mount.service -f"
info "  journalctl -u indiserver.service -f"
