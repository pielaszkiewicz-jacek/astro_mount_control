#!/usr/bin/env bash
#
# Build and package the AstroMount ASCOM telescope driver.
#
# The project targets .NET Framework 4.8 (net48).  On Linux the .NET SDK can
# build it using the Microsoft.NETFramework.ReferenceAssemblies package; the
# resulting DLL is meant to be deployed and registered on Windows.
#
# Usage:
#   ./scripts/build_ascom.sh [options]
#
# Options:
#   -c, --configuration Release|Debug   Build configuration (default: Release)
#       --no-package                    Build only, do not create a ZIP
#       --clean                         Remove ascom/bin and ascom/obj first
#       --install-sdk                   Install a local .NET SDK into ~/.dotnet
#                                       when no dotnet executable is found
#   -h, --help                          Show this help
#
# Output:
#   ascom/bin/<Configuration>/net48/AstroMountTelescope.dll
#   dist/AstroMountTelescope-<Configuration>.zip   (unless --no-package)

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ASCOM_DIR="$ROOT_DIR/ascom"
PROJECT="$ASCOM_DIR/AstroMountTelescope.csproj"

CONFIGURATION="Release"
MAKE_PACKAGE=1
CLEAN=0
INSTALL_SDK=0
DOTNET=""

usage() {
    sed -n '3,28p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        -c|--configuration)
            [[ $# -ge 2 ]] || { echo "ERROR: --configuration requires a value" >&2; exit 2; }
            CONFIGURATION="$2"
            shift 2
            ;;
        --no-package)
            MAKE_PACKAGE=0
            shift
            ;;
        --clean)
            CLEAN=1
            shift
            ;;
        --install-sdk)
            INSTALL_SDK=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "ERROR: unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

case "$CONFIGURATION" in
    Release|Debug) ;;
    *)
        echo "ERROR: configuration must be Release or Debug (got '$CONFIGURATION')" >&2
        exit 2
        ;;
esac

export DOTNET_CLI_TELEMETRY_OPTOUT=1
export DOTNET_NOLOGO=1

resolve_dotnet() {
    if command -v dotnet >/dev/null 2>&1; then
        DOTNET="$(command -v dotnet)"
        return
    fi

    if [[ -x "$HOME/.dotnet/dotnet" ]]; then
        DOTNET="$HOME/.dotnet/dotnet"
        export DOTNET_ROOT="$HOME/.dotnet"
        export PATH="$HOME/.dotnet:$PATH"
        return
    fi

    if [[ "$INSTALL_SDK" -eq 1 ]]; then
        echo "[ascom] .NET SDK not found — installing local SDK 8.0 into $HOME/.dotnet"
        local installer
        installer="$(mktemp)"
        if command -v wget >/dev/null 2>&1; then
            wget -qO "$installer" https://dot.net/v1/dotnet-install.sh
        elif command -v curl >/dev/null 2>&1; then
            curl -fsSL -o "$installer" https://dot.net/v1/dotnet-install.sh
        else
            echo "ERROR: neither wget nor curl is available to download the .NET installer" >&2
            exit 1
        fi
        bash "$installer" --channel 8.0 --install-dir "$HOME/.dotnet"
        rm -f "$installer"
        DOTNET="$HOME/.dotnet/dotnet"
        export DOTNET_ROOT="$HOME/.dotnet"
        export PATH="$HOME/.dotnet:$PATH"
        return
    fi

    echo "ERROR: .NET SDK not found." >&2
    echo "       Install .NET SDK 8.0+ or rerun with --install-sdk." >&2
    exit 1
}

resolve_dotnet

if [[ ! -f "$PROJECT" ]]; then
    echo "ERROR: project not found: $PROJECT" >&2
    exit 1
fi

if [[ "$CLEAN" -eq 1 ]]; then
    echo "[ascom] cleaning ascom/bin and ascom/obj"
    rm -rf "$ASCOM_DIR/bin" "$ASCOM_DIR/obj"
fi

echo "[ascom] using: $DOTNET"
"$DOTNET" --version

echo "[ascom] building $PROJECT ($CONFIGURATION)"
"$DOTNET" build "$PROJECT" -c "$CONFIGURATION"

OUT_DIR="$ASCOM_DIR/bin/$CONFIGURATION/net48"
DLL="$OUT_DIR/AstroMountTelescope.dll"

if [[ ! -f "$DLL" ]]; then
    echo "ERROR: build finished but $DLL was not produced" >&2
    exit 1
fi

echo "[ascom] DLL: $DLL"

# Keep the PowerShell installer next to the binaries so it can be run directly
# from the build output directory (or from the extracted package).
INSTALL_SCRIPT="$ROOT_DIR/scripts/install_ascom.ps1"
INSTALL_CMD="$ROOT_DIR/scripts/install_ascom.cmd"
if [[ -f "$INSTALL_SCRIPT" ]]; then
    cp "$INSTALL_SCRIPT" "$OUT_DIR/install_ascom.ps1"
    echo "[ascom] installer: $OUT_DIR/install_ascom.ps1"
fi
if [[ -f "$INSTALL_CMD" ]]; then
    cp "$INSTALL_CMD" "$OUT_DIR/install_ascom.cmd"
    echo "[ascom] installer wrapper: $OUT_DIR/install_ascom.cmd"
fi

if [[ "$MAKE_PACKAGE" -eq 0 ]]; then
    echo "[ascom] packaging skipped (--no-package)"
    exit 0
fi

DIST_DIR="$ROOT_DIR/dist"
PACKAGE_NAME="AstroMountTelescope-${CONFIGURATION}.zip"
PACKAGE_PATH="$DIST_DIR/$PACKAGE_NAME"
INSTALL_DOC="$ROOT_DIR/docs/pl/ascom_instalacja_konfiguracja.md"

mkdir -p "$DIST_DIR"
STAGE_DIR="$(mktemp -d)"
cleanup() { rm -rf "$STAGE_DIR"; }
trap cleanup EXIT

cp -a "$OUT_DIR/." "$STAGE_DIR/"
if [[ -f "$INSTALL_DOC" ]]; then
    cp "$INSTALL_DOC" "$STAGE_DIR/INSTALL.md"
fi
if [[ -f "$INSTALL_SCRIPT" ]]; then
    cp "$INSTALL_SCRIPT" "$STAGE_DIR/install_ascom.ps1"
fi
if [[ -f "$INSTALL_CMD" ]]; then
    cp "$INSTALL_CMD" "$STAGE_DIR/install_ascom.cmd"
fi

# The package is deployed to Windows; drop Linux/macOS gRPC natives.
find "$STAGE_DIR" -maxdepth 1 -type f \( -name '*.so' -o -name '*.dylib' \) -delete

rm -f "$PACKAGE_PATH"

if command -v python3 >/dev/null 2>&1; then
    python3 - "$STAGE_DIR" "$PACKAGE_PATH" <<'PY'
import os
import sys
import zipfile

src, dst = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(dst, "w", zipfile.ZIP_DEFLATED) as archive:
    for root, _dirs, files in os.walk(src):
        for name in files:
            full = os.path.join(root, name)
            archive.write(full, os.path.relpath(full, src))
PY
elif command -v zip >/dev/null 2>&1; then
    (cd "$STAGE_DIR" && zip -qr "$PACKAGE_PATH" .)
else
    echo "ERROR: neither python3 nor zip is available to create the package" >&2
    exit 1
fi

echo "[ascom] package: $PACKAGE_PATH"
