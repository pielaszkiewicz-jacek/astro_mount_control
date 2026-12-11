#!/usr/bin/env bash
#
# setup_opensuse.sh — przygotowanie systemu openSUSE (Tumbleweed/Leap)
# do kompilacji i uruchamiania Astro Mount Controller.
#
# Instaluje komplet narzędzi i bibliotek wymaganych przez CMakeLists.txt:
#   - kompilator C/C++17, CMake, make, pkg-config
#   - gRPC + protobuf (protoc, grpc_cpp_plugin)
#   - nlohmann/json, Eigen3, SQLite3, libcurl, OpenSSL, uuid
#   - spdlog + fmt, GoogleTest, INDI (libindi)
#   - canutils (SocketCAN) oraz Node.js (panel WWW, opcjonalnie)
#
# Użycie:
#   sudo ./scripts/setup_opensuse.sh            # pełna instalacja (z WWW)
#   sudo ./scripts/setup_opensuse.sh --no-web   # bez Node.js/npm
#
# Skrypt można uruchomić bez sudo — sam podniesie uprawnienia.
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

WITH_WEB=true
for arg in "$@"; do
    case "$arg" in
        --no-web) WITH_WEB=false ;;
        -h|--help)
            sed -n '2,20p' "$0" | sed 's/^# \?//'
            exit 0
            ;;
        *)
            echo "Nieznana opcja: $arg" >&2
            exit 1
            ;;
    esac
done

if [ "${EUID}" -ne 0 ]; then
    echo "→ Ponowne uruchomienie z uprawnieniami root (sudo)..."
    exec sudo -E bash "$0" "$@"
fi

echo "=== Astro Mount Controller — konfiguracja systemu openSUSE ==="
echo "Projekt: ${PROJECT_DIR}"
echo ""

echo "→ Odświeżanie repozytoriów zypper..."
zypper --non-interactive --gpg-auto-import-keys refresh

PACKAGES=(
    # Toolchain
    gcc
    gcc-c++
    make
    cmake
    git
    pkgconf-pkg-config
    # gRPC / protobuf
    grpc-devel
    protobuf-devel
    # Biblioteki projektu
    nlohmann_json-devel
    eigen3-devel
    sqlite3-devel
    libcurl-devel
    libopenssl-devel
    # util-linux libuuid (nagłówek <uuid/uuid.h>, libuuid.so)
    libuuid-devel
    spdlog-devel
    fmt-devel
    gtest
    # Kamera INDI (wymagane przez pkg_check_modules(INDI REQUIRED libindi))
    indi-devel
    # CAN / sieć
    canutils
    iproute2
)

if [ "$WITH_WEB" = true ]; then
    PACKAGES+=(nodejs24 npm24)
fi

echo "→ Instalowanie pakietów:"
printf '   %s\n' "${PACKAGES[@]}"
zypper --non-interactive install --no-recommends "${PACKAGES[@]}"

echo "→ Tworzenie katalogu logów /var/log/astro-mount..."
install -d -m 0755 /var/log/astro-mount

echo ""
echo "→ Weryfikacja narzędzi..."
MISSING=0
for tool in g++ gcc cmake make pkg-config protoc grpc_cpp_plugin; do
    if command -v "$tool" >/dev/null 2>&1; then
        printf '   [OK]   %-18s %s\n' "$tool" "$(command -v "$tool")"
    else
        printf '   [BRAK] %-18s\n' "$tool"
        MISSING=1
    fi
done

echo "→ Weryfikacja bibliotek (pkg-config)..."
for pc in libindi grpc++ protobuf nlohmann_json eigen3 sqlite3 libcurl; do
    if pkg-config --exists "$pc" 2>/dev/null; then
        printf '   [OK]   %-18s %s\n' "$pc" "$(pkg-config --modversion "$pc")"
    else
        printf '   [BRAK] %-18s\n' "$pc"
        MISSING=1
    fi
done

echo ""
if [ "$MISSING" -ne 0 ]; then
    echo "✗ Część zależności nie została znaleziona. Sprawdź powyższe pozycje." >&2
    exit 1
fi

echo "✓ System przygotowany do kompilacji."
echo ""
echo "Następne kroki:"
echo "  make build                 # konfiguracja CMake + kompilacja"
echo "  cmake --preset release     # alternatywnie: presety CMake"
echo "  cmake --build --preset release"
echo "  ./scripts/run.sh           # uruchomienie kontrolera (symulowany HAL)"
echo "  ./scripts/astro_env.sh start   # pełne środowisko (po 'make localuser')"
echo ""
if [ "$WITH_WEB" = true ]; then
    echo "Panel WWW (opcjonalnie, nowe UI):"
    echo "  cd web.2/proxy && npm install && npm start"
    echo "  # starsze UI: cd web/proxy && npm install && npm start"
    echo ""
fi
