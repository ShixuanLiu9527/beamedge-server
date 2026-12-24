#!/bin/bash

# Usage:
#   sudo bash scripts/setup/install_server_service.sh [beamedge_dir] [--start]
#
# beamedge_dir defaults to the current directory when it contains server and
# xdma.ko, otherwise to ./beamedge or the beamedge root above this script.

RED='\033[1;31m'
GREEN='\033[1;32m'
YELLOW='\033[1;33m'
BLUE='\033[1;34m'
NC='\033[0m'  # No Color

SERVICE_FILE="/etc/systemd/system/beamedge-server.service"
UPDATER_SERVICE_NAME="beamedge-updater"
UPDATER_SERVICE_FILE="/etc/systemd/system/${UPDATER_SERVICE_NAME}.service"
START_NOW=0
BEAMEDGE_DIR=""

for arg in "$@"; do
    case "${arg}" in
        --start) START_NOW=1 ;;
        *) BEAMEDGE_DIR="${arg}" ;;
    esac
done

if [[ $EUID -ne 0 ]]; then
    echo -e "${RED}This script must be run as root.${NC}"
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SERVICE_TEMPLATE="${SCRIPT_DIR}/beamedge-server.service.template"
UPDATER_SERVICE_TEMPLATE="${SCRIPT_DIR}/beamedge-updater.service.template"

if [ -z "${BEAMEDGE_DIR}" ]; then
    if [ -f "./server" ] && [ -f "./xdma.ko" ]; then
        BEAMEDGE_DIR="$(pwd)"
    elif [ -f "./beamedge/server" ] && [ -f "./beamedge/xdma.ko" ]; then
        BEAMEDGE_DIR="$(pwd)/beamedge"
    elif [ -f "${SCRIPT_DIR}/../../server" ] && [ -f "${SCRIPT_DIR}/../../xdma.ko" ]; then
        BEAMEDGE_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
    else
        echo -e "${RED}Cannot find the beamedge runtime directory.${NC}"
        echo -e "${YELLOW}Usage: sudo bash ${0} /path/to/beamedge [--start]${NC}"
        exit 1
    fi
fi

BEAMEDGE_DIR="$(cd "${BEAMEDGE_DIR}" && pwd)" || {
    echo -e "${RED}Invalid beamedge directory.${NC}"
    exit 1
}

for file in server beamedge-updater xdma.ko scripts/runtime/run_server.sh scripts/runtime/run_updater.sh; do
    if [ ! -f "${BEAMEDGE_DIR}/${file}" ]; then
        echo -e "${RED}Missing ${BEAMEDGE_DIR}/${file}${NC}"
        exit 1
    fi
done
for dir in configs fftw3 rknpu2; do
    if [ ! -d "${BEAMEDGE_DIR}/${dir}" ]; then
        echo -e "${RED}Missing ${BEAMEDGE_DIR}/${dir}${NC}"
        exit 1
    fi
done
if [ ! -f "${SERVICE_TEMPLATE}" ]; then
    echo -e "${RED}Missing service unit template: ${SERVICE_TEMPLATE}${NC}"
    exit 1
fi
if [ ! -f "${UPDATER_SERVICE_TEMPLATE}" ]; then
    echo -e "${RED}Missing updater service unit template: ${UPDATER_SERVICE_TEMPLATE}${NC}"
    exit 1
fi

if ! command -v systemctl >/dev/null 2>&1; then
    echo -e "${RED}systemctl not found; cannot install a systemd service.${NC}"
    echo -e "${YELLOW}Start the server manually with: cd ${BEAMEDGE_DIR} && sudo bash scripts/runtime/run_server.sh${NC}"
    exit 1
fi

SERVICE_DIR="$(dirname "${SERVICE_FILE}")"
ESCAPED_DIR="$(printf '%s' "${BEAMEDGE_DIR}" | sed 's/[\\&|]/\\&/g')"
install_unit()
{
    local template="$1"
    local target="$2"
    local tmp
    tmp="$(mktemp "${SERVICE_DIR}/.$(basename "${target}").XXXXXX")" || return 1
    if ! sed "s|@BEAMEDGE_DIR@|${ESCAPED_DIR}|g" "${template}" > "${tmp}" ||
       ! chmod 0644 "${tmp}" ||
       ! mv -f "${tmp}" "${target}"; then
        rm -f "${tmp}"
        return 1
    fi
    return 0
}
if ! install_unit "${SERVICE_TEMPLATE}" "${SERVICE_FILE}" ||
   ! install_unit "${UPDATER_SERVICE_TEMPLATE}" "${UPDATER_SERVICE_FILE}"; then
    echo -e "${RED}Failed to install service unit files.${NC}"
    exit 1
fi

systemctl daemon-reload
systemctl enable beamedge-server.service
systemctl enable "${UPDATER_SERVICE_NAME}.service"

echo -e "${GREEN}Installed ${SERVICE_FILE}${NC}"
echo -e "${GREEN}Installed ${UPDATER_SERVICE_FILE}${NC}"
echo -e "  WorkingDirectory: ${BLUE}${BEAMEDGE_DIR}${NC}"

if [ "${START_NOW}" -eq 1 ]; then
    if systemctl restart "${UPDATER_SERVICE_NAME}.service" &&
       systemctl restart beamedge-server.service; then
        sleep 2
        if systemctl is-active --quiet beamedge-server.service &&
           systemctl is-active --quiet "${UPDATER_SERVICE_NAME}.service"; then
            echo -e "${GREEN}beamedge-server.service and beamedge-updater.service are running.${NC}"
        else
            echo -e "${RED}Service failed to start. Check: journalctl -u beamedge-server -n 50; journalctl -u beamedge-updater -n 50${NC}"
            exit 1
        fi
    else
        echo -e "${RED}Failed to start services.${NC}"
        exit 1
    fi
else
    echo -e "${YELLOW}Services enabled at boot. Start them now with:${NC}"
    echo -e "  sudo systemctl start beamedge-updater.service beamedge-server.service"
fi
