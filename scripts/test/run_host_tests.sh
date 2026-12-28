#!/usr/bin/env bash
# Host-side runtime smoke tests run by Pre-checkin before cross-building.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
cd "${ROOT_DIR}"

CXX="${CXX:-g++}"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_DIR}"' EXIT

COMMON_INC=(-I"${ROOT_DIR}" -I"${ROOT_DIR}/core" -I"${ROOT_DIR}/3rdparty" -I"${ROOT_DIR}/3rdparty/eigen")

echo "[host-tests] core smoke tests"
"${CXX}" -std=c++17 -O2 -Wall -Wextra "${COMMON_INC[@]}" \
    tests/core_smoke_tests.cpp core/hybrid/mic_health.cpp -o "${TMP_DIR}/core_smoke_tests"
"${TMP_DIR}/core_smoke_tests"

echo "[host-tests] network tests"
"${CXX}" -std=c++17 -O2 -DASIO_STANDALONE \
    -I"${ROOT_DIR}" -I"${ROOT_DIR}/core" -I"${ROOT_DIR}/3rdparty" \
    -I"${ROOT_DIR}/3rdparty/asio/include" \
    server/test/net_tests.cpp server/net/*.cpp -pthread -o "${TMP_DIR}/net_tests"
"${TMP_DIR}/net_tests"

echo "[host-tests] updater compile and --help"
"${CXX}" -std=c++17 -O2 -DASIO_STANDALONE \
    -I"${ROOT_DIR}" -I"${ROOT_DIR}/core" -I"${ROOT_DIR}/3rdparty" \
    -I"${ROOT_DIR}/3rdparty/asio/include" -I"${ROOT_DIR}/3rdparty/nlohmann" \
    server/update/updater_main.cpp server/update/fpga_standby_manager.cpp \
    server/update/update_manager.cpp server/update/update_server.cpp \
    server/update/sha256.cpp server/net/frame.cpp \
    -pthread -o "${TMP_DIR}/beamedge-updater"
"${TMP_DIR}/beamedge-updater" --help >/dev/null

echo "[host-tests] FPGA standby manager tests"
"${CXX}" -std=c++17 -O2 -Wall -Wextra \
    -I"${ROOT_DIR}" -I"${ROOT_DIR}/core" -I"${ROOT_DIR}/3rdparty" \
    -I"${ROOT_DIR}/3rdparty/nlohmann" \
    tests/fpga_standby_tests.cpp server/update/fpga_standby_manager.cpp \
    -pthread -o "${TMP_DIR}/fpga_standby_tests"
"${TMP_DIR}/fpga_standby_tests"

echo "[host-tests] update-tool runtime tests"
"${CXX}" -std=c++17 -O2 \
    -I"${ROOT_DIR}" -I"${ROOT_DIR}/3rdparty" -I"${ROOT_DIR}/3rdparty/nlohmann" \
    -I"${ROOT_DIR}/tools/common" -I"${ROOT_DIR}/tools/update-tool" \
    tools/common/arg_parser.cpp tools/update-tool/*.cpp server/update/sha256.cpp \
    -o "${TMP_DIR}/beamedge-update-tool"
mkdir -p "${TMP_DIR}/root/configs"
printf '{"version":"1.3.0","arch":"aarch64"}\n' > "${TMP_DIR}/root/version.json"
printf '{"update-port":"18081","update-token":"test"}\n' > "${TMP_DIR}/root/configs/server_config.json"
test "$("${TMP_DIR}/beamedge-update-tool" get-update-port --root "${TMP_DIR}/root")" = "18081"
printf 'sample-package' > "${TMP_DIR}/sample.bin"
SHA="$(sha256sum "${TMP_DIR}/sample.bin" | awk '{print $1}')"
"${TMP_DIR}/beamedge-update-tool" verify-sha256 --file "${TMP_DIR}/sample.bin" --sha256 "${SHA}"
"${TMP_DIR}/beamedge-update-tool" write-state --file "${TMP_DIR}/root/update_state.json" \
    --state prepared --root "${TMP_DIR}/root" --message prepared
grep -q '"state": "prepared"' "${TMP_DIR}/root/update_state.json"
printf '{"beam_forming_array":{"array":[{"adc-channel":"A1"}],"format":{},"info":{}}}\n' > "${TMP_DIR}/installed.json"
printf '{"beam_forming_array":{"array":[{"adc-channel":"B2"}],"format":{"sensitivity":"x"},"info":{"mirror":"false"}}}\n' > "${TMP_DIR}/package.json"
"${TMP_DIR}/beamedge-update-tool" merge-array-config \
    --installed "${TMP_DIR}/installed.json" --package "${TMP_DIR}/package.json" \
    --output "${TMP_DIR}/merged.json"
grep -q 'A1' "${TMP_DIR}/merged.json"
grep -q 'sensitivity' "${TMP_DIR}/merged.json"

echo "[host-tests] board runtime script syntax"
bash -n scripts/runtime/runtime/run_server.sh
bash -n scripts/runtime/runtime/beamedge_power_mode.sh
bash -n scripts/runtime/runtime/beamedge_fpga_standby.sh
bash -n scripts/runtime/update/apply_update.sh
bash scripts/runtime/runtime/beamedge_power_mode.sh --help >/dev/null
bash scripts/runtime/runtime/beamedge_fpga_standby.sh --help >/dev/null
echo "[host-tests] all host tests passed"
