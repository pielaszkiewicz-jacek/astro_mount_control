#!/bin/bash
#
# restart_services.sh — restart all Astro Mount systemd services
#
# Restarts the whole controller stack in dependency order:
#   CAN (optional) -> db -> weather -> gps -> power -> mount -> web -> sequencer -> indi
#
# The well-known units are restarted first in the order above; any other
# astro-*.service unit installed on the machine is restarted afterwards
# (alphabetically).  Units that are not installed are skipped, so the script
# also works on hosts that run only a subset of the services.
#
# Usage:
#   sudo ./scripts/restart_services.sh [options] [extra-unit ...]
#
# Options:
#   --with-can     restart the CAN adapter units too (canable2-slcand,
#                  ch340-slcand, can-setup) BEFORE the services — this drops
#                  can0 briefly, so only use it while the mount is idle
#   --no-indi      do not restart indiserver.service
#   --status       print the state of every unit after the restart
#   --dry-run      only print what would be restarted (no root required)
#   -h, --help     show this help
#
# Examples:
#   sudo ./scripts/restart_services.sh
#   sudo ./scripts/restart_services.sh --status
#   sudo ./scripts/restart_services.sh --with-can
#   sudo ./scripts/restart_services.sh astro-mount.service
#
# Exit code: 0 when every unit restarted successfully, 1 otherwise.
# ============================================================================

set -uo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
CYAN='\033[0;36m'
NC='\033[0m'

# Restart order (dependencies first).  Units that are not installed are skipped.
SERVICES=(
    astro-db.service
    astro-weather.service
    astro-gps.service
    astro-power.service
    astro-mount.service
    astro-web.service
    astro-sequencer.service
)

# CAN adapter stack — restarted only with --with-can (drops can0 briefly).
CAN_SERVICES=(
    canable2-slcand.service
    ch340-slcand.service
    can-setup.service
)

INDI_SERVICE="indiserver.service"

WITH_CAN=false
WITH_INDI=true
SHOW_STATUS=false
DRY_RUN=false
EXTRA_UNITS=()
FAILED=()

usage() {
    cat <<'EOF'
Usage: sudo ./scripts/restart_services.sh [options] [extra-unit ...]

Restarts the Astro Mount systemd services in dependency order:
  db -> weather -> gps -> power -> mount -> web -> sequencer -> indi
plus every other installed astro-*.service unit.

Options:
  --with-can   also restart the CAN adapter units (canable2-slcand,
               ch340-slcand, can-setup) first — drops can0, mount must be idle
  --no-indi    do not restart indiserver.service
  --status     print the state of every unit after the restart
  --dry-run    only print what would be restarted
  -h, --help   show this help

Examples:
  sudo ./scripts/restart_services.sh
  sudo ./scripts/restart_services.sh --status
  sudo ./scripts/restart_services.sh --with-can
EOF
}

# Parse arguments.
while [[ $# -gt 0 ]]; do
    case "$1" in
        --with-can) WITH_CAN=true ;;
        --no-indi)  WITH_INDI=false ;;
        --status)   SHOW_STATUS=true ;;
        --dry-run)  DRY_RUN=true ;;
        -h|--help)  usage; exit 0 ;;
        --) shift; EXTRA_UNITS+=("$@"); break ;;
        -*) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
        *)  EXTRA_UNITS+=("$1") ;;
    esac
    shift
done

if ! command -v systemctl >/dev/null 2>&1; then
    echo "${RED}systemctl not found — this script requires systemd${NC}" >&2
    exit 1
fi

if [[ "$DRY_RUN" != true && ${EUID:-$(id -u)} -ne 0 ]]; then
    echo "${RED}Run as root (sudo) to restart systemd services${NC}" >&2
    exit 1
fi

# "loaded" when the unit exists, "not-found" otherwise.
unit_load_state() {
    systemctl show -p LoadState --value "$1" 2>/dev/null || echo "not-found"
}

# All astro-*.service units installed on this machine (sorted, unique).
discover_astro_units() {
    systemctl list-unit-files 'astro-*.service' --no-legend --no-pager 2>/dev/null \
        | awk '{print $1}' | sort -u
}

# Build the ordered list of units to restart.
build_unit_list() {
    local -a all=()
    if [[ "$WITH_CAN" == true ]]; then
        all+=("${CAN_SERVICES[@]}")
    fi
    all+=("${SERVICES[@]}")
    if [[ "$WITH_INDI" == true ]]; then
        all+=("$INDI_SERVICE")
    fi

    # Any additional astro-*.service unit that is not in the list above.
    local u k known
    while IFS= read -r u; do
        [[ -z "$u" ]] && continue
        known=false
        for k in "${all[@]}"; do
            if [[ "$k" == "$u" ]]; then known=true; break; fi
        done
        [[ "$known" == false ]] && all+=("$u")
    done < <(discover_astro_units)

    if [[ ${#EXTRA_UNITS[@]} -gt 0 ]]; then
        all+=("${EXTRA_UNITS[@]}")
    fi
    printf '%s\n' "${all[@]}"
}

mapfile -t UNITS < <(build_unit_list)

echo -e "${CYAN}Restarting Astro Mount services${NC}"
if [[ "$DRY_RUN" == true ]]; then
    echo -e "${YELLOW}(dry run — nothing will be restarted)${NC}"
fi

# Restart one unit; skip units that are not installed.
restart_unit() {
    local unit="$1"
    local state
    state="$(unit_load_state "$unit")"
    if [[ "$state" != "loaded" ]]; then
        printf "  ${YELLOW}skip${NC}    %-28s (not installed)\n" "$unit"
        return 0
    fi
    printf "  restart %-28s ... " "$unit"
    if [[ "$DRY_RUN" == true ]]; then
        echo "dry-run"
        return 0
    fi
    if systemctl restart "$unit"; then
        echo -e "${GREEN}ok${NC}"
    else
        echo -e "${RED}FAILED${NC}"
        FAILED+=("$unit")
    fi
}

for unit in "${UNITS[@]}"; do
    [[ -z "$unit" ]] && continue
    restart_unit "$unit"
    # The web proxy connects to the mount controller at startup — give the
    # controller a moment to open its gRPC port before the proxy comes up.
    if [[ "$unit" == "astro-mount.service" && "$DRY_RUN" != true ]]; then
        sleep 2
    fi
done

echo ""
if [[ "$SHOW_STATUS" == true ]]; then
    echo -e "${CYAN}Service state${NC}"
    printf "  %-28s %s\n" "UNIT" "STATE"
    for unit in "${UNITS[@]}"; do
        [[ -z "$unit" ]] && continue
        [[ "$(unit_load_state "$unit")" != "loaded" ]] && continue
        st="$(systemctl is-active "$unit" 2>/dev/null || true)"
        [[ -z "$st" ]] && st="unknown"
        printf "  %-28s %s\n" "$unit" "$st"
    done
    echo ""
fi

if [[ "$DRY_RUN" == true ]]; then
    echo -e "${YELLOW}Dry run complete — nothing was restarted.${NC}"
    exit 0
fi

if [[ ${#FAILED[@]} -gt 0 ]]; then
    echo -e "${RED}Failed to restart:${NC} ${FAILED[*]}"
    exit 1
fi

echo -e "${GREEN}All services restarted.${NC}"
exit 0
