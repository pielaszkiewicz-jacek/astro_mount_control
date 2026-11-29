#!/usr/bin/env bash
#
# Build the standalone AstroMount ASCOM driver installer
# (AstroMountAscomSetup.exe) with the driver payload embedded.
#
# The resulting EXE is a Windows GUI application that:
#   - copies the ASCOM driver and its dependencies,
#   - unblocks files,
#   - registers the COM DLL in 32- and 64-bit views,
#   - adds the ASCOM profile entry,
#   - supports uninstall.
#
# Usage:
#   ./scripts/build_ascom_installer.sh [--clean]
#
#   --clean   remove ascom/bin, ascom/obj and the installer bin/obj first.
#             Use this after a misconfigured build to clear stale generated
#             sources (the "Duplicate ... attribute" / CS0579 compile error).

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ASCOM_DIR="$ROOT_DIR/ascom"
INSTALLER_DIR="$ASCOM_DIR/installer"
RES_DIR="$INSTALLER_DIR/Resources"
PAYLOAD_ZIP="$RES_DIR/driver_payload.zip"
DRIVER_OUT="$ASCOM_DIR/bin/Release/net48"
INSTALLER_PROJECT="$INSTALLER_DIR/AstroMountAscomSetup.csproj"
DIST_DIR="$ROOT_DIR/dist"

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
    echo "ERROR: .NET SDK not found. Install .NET SDK 8.0+." >&2
    exit 1
}

CLEAN=0
for arg in "$@"; do
    case "$arg" in
        --clean|-c) CLEAN=1 ;;
        *) echo "ERROR: unknown argument: $arg" >&2; exit 2 ;;
    esac
done

resolve_dotnet

if [[ "$CLEAN" -eq 1 ]]; then
    echo "[installer] cleaning ascom/bin ascom/obj and installer bin/obj"
    rm -rf "$ASCOM_DIR/bin" "$ASCOM_DIR/obj" \
           "$INSTALLER_DIR/bin" "$INSTALLER_DIR/obj"
fi

echo "[installer] building ASCOM driver"
"$ROOT_DIR/scripts/build_ascom.sh" --no-package

if [[ ! -f "$DRIVER_OUT/AstroMountTelescope.dll" ]]; then
    echo "ERROR: driver output not found: $DRIVER_OUT/AstroMountTelescope.dll" >&2
    exit 1
fi

mkdir -p "$RES_DIR"
STAGE_DIR="$(mktemp -d)"
cleanup() { rm -rf "$STAGE_DIR"; }
trap cleanup EXIT

# Copy the Windows driver payload, skipping Linux/macOS natives, PDB files and
# helper scripts that the installer itself replaces.
shopt -s nullglob
for source in "$DRIVER_OUT"/*; do
    base="$(basename "$source")"
    case "$base" in
        *.pdb|*.so|*.dylib|install_ascom.ps1|install_ascom.cmd|INSTALL.md)
            continue
            ;;
    esac
    cp -a "$source" "$STAGE_DIR/"
done
shopt -u nullglob

if [[ ! -f "$STAGE_DIR/AstroMountTelescope.dll" ]]; then
    echo "ERROR: no driver payload files were staged" >&2
    exit 1
fi

rm -f "$PAYLOAD_ZIP"
python3 - "$STAGE_DIR" "$PAYLOAD_ZIP" <<'PY'
import os
import sys
import zipfile

src, dst = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(dst, "w", zipfile.ZIP_DEFLATED) as archive:
    for root, _dirs, files in os.walk(src):
        for name in files:
            full = os.path.join(root, name)
            archive.write(full, os.path.relpath(full, src))
print("payload entries:", len(zipfile.ZipFile(dst).namelist()))
PY

echo "[installer] payload: $PAYLOAD_ZIP"

# Always drop the installer project's bin/obj: a stale copy of the generated
# AssemblyInfo/AssemblyAttributes files causes the CS0579 duplicate-attribute
# compile error.  The installer project is tiny, so the rebuild is cheap.
rm -rf "$INSTALLER_DIR/bin" "$INSTALLER_DIR/obj"

echo "[installer] building installer EXE"
"$DOTNET" build "$INSTALLER_PROJECT" -c Release

INSTALLER_EXE="$INSTALLER_DIR/bin/Release/net48/AstroMountAscomSetup.exe"
if [[ ! -f "$INSTALLER_EXE" ]]; then
    echo "ERROR: installer EXE not produced: $INSTALLER_EXE" >&2
    exit 1
fi

mkdir -p "$DIST_DIR"
cp "$INSTALLER_EXE" "$DIST_DIR/AstroMountAscomSetup.exe"
echo "[installer] EXE: $DIST_DIR/AstroMountAscomSetup.exe"
