#!/bin/bash
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BEAMEDGE_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
cd "${BEAMEDGE_ROOT}" || exit 1
RED='\033[1;31m'
GREEN='\033[1;32m'
NC='\033[0m'
UPDATER_NAME="./beamedge-updater"
if [[ $EUID -ne 0 ]]; then
    echo -e "${RED}This script must be run as root.${NC}"
    exit 1
fi
if [ ! -f "${UPDATER_NAME}" ]; then
    echo -e "${RED}updater: ${UPDATER_NAME} not found.${NC}"
    exit 1
fi
if [ ! -f "./configs/server_config.json" ]; then
    echo -e "${RED}Config file not found: ./configs/server_config.json${NC}"
    exit 1
fi
PID_FILE="/run/beamedge-updater.pid"
if [ -d /run ] && [ -w /run ]; then
    echo $$ > "${PID_FILE}"
fi
echo -e "${GREEN}--- Start Updater ---${NC}"
exec "${UPDATER_NAME}" --root "${BEAMEDGE_ROOT}"
