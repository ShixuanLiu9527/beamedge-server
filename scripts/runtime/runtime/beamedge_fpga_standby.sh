#!/bin/bash
# BeamEdge runtime FPGA standby mode helper.
#
# Standby mode powers off the FPGA/sampling board through the fpga-power
# LED/GPIO (GPIO0_A5). The server owns /dev/xdma* and must be stopped before
# the rail is cut, so this script is invoked by the always-on updater service
# (port 8081) and is also usable manually from the board shell.
#
# Usage:
#   beamedge_fpga_standby.sh enter
#   beamedge_fpga_standby.sh exit
#   beamedge_fpga_standby.sh status
#   beamedge_fpga_standby.sh --help
#
# The 60-second minimum interval between standby entries is enforced by the
# updater protocol manager, not by this low-level hardware helper.
set -u -o pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
if [ -n "${BEAMEDGE_ROOT:-}" ]; then
    BEAMEDGE_ROOT="${BEAMEDGE_ROOT}"
else
    BEAMEDGE_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
fi
cd "${BEAMEDGE_ROOT}" || exit 1

LED_PATH="${BEAMEDGE_FPGA_POWER_LED:-/sys/class/leds/fpga-power/brightness}"
PCI_DEVICES_DIR="${BEAMEDGE_PCI_DEVICES_DIR:-/sys/bus/pci/devices}"
PCI_RESCAN="${BEAMEDGE_PCI_RESCAN:-/sys/bus/pci/rescan}"
XILINX_VENDOR="${BEAMEDGE_FPGA_PCI_VENDOR:-0x10ee}"
SERVICE_NAME="${BEAMEDGE_SERVER_SERVICE:-beamedge-server.service}"
PID_FILE="/run/beamedge.pid"
SERVER_PORT="${BEAMEDGE_SERVER_PORT:-8080}"
ON_DELAY_SEC="${BEAMEDGE_FPGA_POWER_ON_DELAY_SEC:-1}"
PCI_WAIT_SEC="${BEAMEDGE_FPGA_PCI_WAIT_SEC:-20}"
START_WAIT_SEC="${BEAMEDGE_FPGA_SERVER_WAIT_SEC:-30}"
SOC_STATE_FILE="${BEAMEDGE_SOC_STATE_FILE:-/run/beamedge-soc-standby.state}"
CPU_CPUFREQ_DIR="${BEAMEDGE_CPU_CPUFREQ_DIR:-/sys/devices/system/cpu/cpufreq/policy0}"
ACTION="${1:-}"

usage()
{
    cat <<EOF
Usage: $0 enter|exit|status

Runtime FPGA standby mode control:
  enter   enter standby: stop beamedge-server, unload xdma, remove the Xilinx
          PCIe endpoint and drive the fpga-power GPIO low
  exit    exit standby: drive the fpga-power GPIO high, rescan PCIe, start
          beamedge-server (which reloads xdma) and wait for /dev/xdma0_user
          and port 8080
  status  print current GPIO, PCI endpoint, xdma and server state

Environment overrides:
  BEAMEDGE_ROOT                  runtime root directory (default: script root)
  BEAMEDGE_FPGA_POWER_LED        default /sys/class/leds/fpga-power/brightness
  BEAMEDGE_PCI_DEVICES_DIR       default /sys/bus/pci/devices
  BEAMEDGE_PCI_RESCAN            default /sys/bus/pci/rescan
  BEAMEDGE_FPGA_PCI_VENDOR       default 0x10ee
  BEAMEDGE_SERVER_SERVICE        default beamedge-server.service
  BEAMEDGE_SERVER_PORT           default 8080
  BEAMEDGE_FPGA_POWER_ON_DELAY_SEC default 1
  BEAMEDGE_FPGA_PCI_WAIT_SEC       default 20
  BEAMEDGE_FPGA_SERVER_WAIT_SEC    default 30
EOF
}

case "${ACTION}" in
    enter|exit|status) ;;
    -h|--help)
        usage
        exit 0
        ;;
    *)
        usage >&2
        exit 2
        ;;
esac

if [ "${ACTION}" != "status" ] && [ "$(id -u)" -ne 0 ]; then
    echo "[fpga-standby] ERROR: this action must be run as root" >&2
    exit 1
fi

log()
{
    echo "[fpga-standby] $*"
}

err()
{
    echo "[fpga-standby] ERROR: $*" >&2
}

read_led()
{
    cat "${LED_PATH}" 2>/dev/null || true
}

find_fpga_bdf()
{
    local device vendor
    for device in "${PCI_DEVICES_DIR}"/*; do
        [ -d "${device}" ] || continue
        [ -r "${device}/vendor" ] || continue
        vendor="$(cat "${device}/vendor" 2>/dev/null || true)"
        if [ "${vendor}" = "${XILINX_VENDOR}" ]; then
            basename "${device}"
            return 0
        fi
    done
    return 1
}

systemd_available()
{
    command -v systemctl >/dev/null 2>&1 && systemctl cat "${SERVICE_NAME}" >/dev/null 2>&1
}

xdma_loaded()
{
    if ! command -v lsmod >/dev/null 2>&1; then
        return 1
    fi
    lsmod 2>/dev/null | awk 'NR > 1 && $1 == "xdma" { found = 1 } END { exit(found ? 0 : 1) }'
}

port_listening()
{
    local hex
    hex="$(printf '%04X' "${SERVER_PORT}")" || return 1
    if [ -r /proc/net/tcp ] &&
       awk -v suffix=":${hex}" '$2 ~ suffix "$" && $4 == "0A" { found = 1 } END { exit(found ? 0 : 1) }' /proc/net/tcp; then
        return 0
    fi
    if [ -r /proc/net/tcp6 ] &&
       awk -v suffix=":${hex}" '$2 ~ suffix "$" && $4 == "0A" { found = 1 } END { exit(found ? 0 : 1) }' /proc/net/tcp6; then
        return 0
    fi
    return 1
}

stop_server()
{
    if systemd_available; then
        systemctl stop "${SERVICE_NAME}" >/dev/null 2>&1 || true
        local _
        for _ in $(seq 1 40); do
            if ! systemctl is-active --quiet "${SERVICE_NAME}"; then
                return 0
            fi
            sleep 0.25
        done
        err "timeout stopping ${SERVICE_NAME}"
        return 1
    fi
    if [ -f "${PID_FILE}" ]; then
        local pid
        pid="$(cat "${PID_FILE}" 2>/dev/null || true)"
        if [[ "${pid}" =~ ^[0-9]+$ ]] && kill -0 "${pid}" 2>/dev/null; then
            kill -TERM "${pid}" 2>/dev/null || true
            local _
            for _ in $(seq 1 40); do
                if ! kill -0 "${pid}" 2>/dev/null; then
                    break
                fi
                sleep 0.25
            done
            if kill -0 "${pid}" 2>/dev/null; then
                kill -KILL "${pid}" 2>/dev/null || true
            fi
        fi
        rm -f "${PID_FILE}" 2>/dev/null || true
    fi
    return 0
}

unload_xdma()
{
    if ! xdma_loaded; then
        return 0
    fi
    local _
    for _ in $(seq 1 40); do
        if rmmod xdma 2>/dev/null; then
            return 0
        fi
        sleep 0.25
    done
    err "failed to unload xdma"
    return 1
}

remove_fpga_devices()
{
    local bdf count=0
    while bdf="$(find_fpga_bdf)"; do
        log "removing PCI endpoint ${bdf}"
        if ! echo 1 > "${PCI_DEVICES_DIR}/${bdf}/remove" 2>/dev/null; then
            err "failed to remove PCI endpoint ${bdf}"
            return 1
        fi
        count=$((count + 1))
        if [ "${count}" -ge 8 ]; then
            err "too many Xilinx PCI endpoints"
            return 1
        fi
        sleep 0.2
    done
    return 0
}

start_server()
{
    if systemd_available; then
        systemctl reset-failed "${SERVICE_NAME}" >/dev/null 2>&1 || true
        if ! systemctl start "${SERVICE_NAME}"; then
            err "failed to start ${SERVICE_NAME}"
            return 1
        fi
        local tries=$((START_WAIT_SEC * 10))
        local _
        for _ in $(seq 1 "${tries}"); do
            if systemctl is-active --quiet "${SERVICE_NAME}" &&
               [ -c /dev/xdma0_user ] && port_listening; then
                sleep 0.2
                if systemctl is-active --quiet "${SERVICE_NAME}" && port_listening; then
                    return 0
                fi
                return 1
            fi
            if systemctl is-failed --quiet "${SERVICE_NAME}" 2>/dev/null; then
                err "server service entered failed state"
                return 1
            fi
            sleep 0.1
        done
        err "timeout waiting for server port ${SERVER_PORT}"
        return 1
    fi
    nohup bash ./scripts/runtime/run_server.sh >/dev/null 2>&1 &
    local tries=$((START_WAIT_SEC * 2))
    local _
    for _ in $(seq 1 "${tries}"); do
        if port_listening; then
            return 0
        fi
        sleep 0.5
    done
    err "timeout waiting for server port ${SERVER_PORT}"
    return 1
}

enter_soc_low_power()
{
    local cpu_gov dmc_gov npu_gov npu_bound=0 tmp cpu online_path
    local cpu1_online="" cpu2_online="" cpu3_online=""
    if [ ! -f "${SOC_STATE_FILE}" ]; then
        cpu_gov="$(cat "${CPU_CPUFREQ_DIR}/scaling_governor" 2>/dev/null || true)"
        dmc_gov="$(cat /sys/class/devfreq/dmc/governor 2>/dev/null || true)"
        npu_gov="$(cat /sys/class/devfreq/fde40000.npu/governor 2>/dev/null || true)"
        cpu1_online="$(cat /sys/devices/system/cpu/cpu1/online 2>/dev/null || true)"
        cpu2_online="$(cat /sys/devices/system/cpu/cpu2/online 2>/dev/null || true)"
        cpu3_online="$(cat /sys/devices/system/cpu/cpu3/online 2>/dev/null || true)"
        [ -e /sys/bus/platform/devices/fde40000.npu/driver ] && npu_bound=1
        mkdir -p "$(dirname "${SOC_STATE_FILE}")" 2>/dev/null || true
        tmp="${SOC_STATE_FILE}.tmp"
        if cat > "${tmp}" <<EOF
SOC_CPU_GOV=${cpu_gov}
SOC_DMC_GOV=${dmc_gov}
SOC_NPU_GOV=${npu_gov}
SOC_NPU_BOUND=${npu_bound}
SOC_CPU1_ONLINE=${cpu1_online}
SOC_CPU2_ONLINE=${cpu2_online}
SOC_CPU3_ONLINE=${cpu3_online}
EOF
        then
            mv -f "${tmp}" "${SOC_STATE_FILE}" || rm -f "${tmp}"
        else
            rm -f "${tmp}"
        fi
        if [ ! -f "${SOC_STATE_FILE}" ]; then
            err "failed to save SoC standby state"
        fi
    fi

    if [ -w "${CPU_CPUFREQ_DIR}/scaling_governor" ]; then
        if echo powersave > "${CPU_CPUFREQ_DIR}/scaling_governor" 2>/dev/null; then
            log "CPU governor: powersave"
        else
            err "failed to set CPU governor powersave"
        fi
    fi
    if [ -w /sys/class/devfreq/dmc/governor ]; then
        echo powersave > /sys/class/devfreq/dmc/governor 2>/dev/null || true
    fi

    if [ -e /sys/bus/platform/devices/fde40000.npu/driver ] &&
       [ -w /sys/bus/platform/drivers/RKNPU/unbind ]; then
        if echo fde40000.npu > /sys/bus/platform/drivers/RKNPU/unbind 2>/dev/null; then
            log "NPU powered down (driver unbound)"
        elif [ -w /sys/class/devfreq/fde40000.npu/governor ]; then
            echo powersave > /sys/class/devfreq/fde40000.npu/governor 2>/dev/null || true
        fi
    elif [ -w /sys/class/devfreq/fde40000.npu/governor ]; then
        echo powersave > /sys/class/devfreq/fde40000.npu/governor 2>/dev/null || true
    fi

    if [ -e /sys/bus/platform/devices/fe0a0000.hdmi/driver ] &&
       [ -w /sys/bus/platform/drivers/dwhdmi-rockchip/unbind ]; then
        if echo fe0a0000.hdmi > /sys/bus/platform/drivers/dwhdmi-rockchip/unbind 2>/dev/null; then
            log "HDMI controller disabled"
        else
            err "failed to disable HDMI controller"
        fi
    fi

    # WiFi/Bluetooth are permanently disabled; only developer mode loads them.
    if [ -d /sys/module/8723du ]; then
        rmmod 8723du 2>/dev/null || err "failed to unload 8723du"
    fi
    if [ -d /sys/module/rtk_btusb ]; then
        rmmod rtk_btusb 2>/dev/null || err "failed to unload rtk_btusb"
    fi
    # Leave only CPU0 online for the always-on updater and network stack.
    for cpu in 1 2 3; do
        online_path="/sys/devices/system/cpu/cpu${cpu}/online"
        if [ -e "${online_path}" ] && [ "$(cat "${online_path}" 2>/dev/null || true)" = "1" ]; then
            if echo 0 > "${online_path}" 2>/dev/null; then
                log "CPU${cpu} offlined"
            else
                err "failed to offline CPU${cpu}"
            fi
        fi
    done
    log "SoC low-power state applied"
    return 0
}

exit_soc_low_power()
{
    if [ ! -f "${SOC_STATE_FILE}" ]; then
        return 0
    fi
    local key value cpu_gov="" dmc_gov="" npu_gov="" npu_bound=0
    local cpu1_online="" cpu2_online="" cpu3_online=""
    local cpu online_path online_value
    while IFS='=' read -r key value; do
        case "${key}" in
            SOC_CPU_GOV) cpu_gov="${value}" ;;
            SOC_DMC_GOV) dmc_gov="${value}" ;;
            SOC_NPU_GOV) npu_gov="${value}" ;;
            SOC_NPU_BOUND) npu_bound="${value}" ;;
            SOC_CPU1_ONLINE) cpu1_online="${value}" ;;
            SOC_CPU2_ONLINE) cpu2_online="${value}" ;;
            SOC_CPU3_ONLINE) cpu3_online="${value}" ;;
        esac
    done < "${SOC_STATE_FILE}"

    for cpu in 1 2 3; do
        case "${cpu}" in
            1) online_value="${cpu1_online}" ;;
            2) online_value="${cpu2_online}" ;;
            3) online_value="${cpu3_online}" ;;
        esac
        online_path="/sys/devices/system/cpu/cpu${cpu}/online"
        if [ "${online_value}" = "1" ] && [ -w "${online_path}" ] &&
           [ "$(cat "${online_path}" 2>/dev/null || true)" = "0" ]; then
            if echo 1 > "${online_path}" 2>/dev/null; then
                log "CPU${cpu} restored online"
            else
                err "failed to restore online CPU${cpu}"
            fi
        fi
    done

    if [ -n "${cpu_gov}" ] && [ -w "${CPU_CPUFREQ_DIR}/scaling_governor" ]; then
        echo "${cpu_gov}" > "${CPU_CPUFREQ_DIR}/scaling_governor" 2>/dev/null || \
            err "failed to restore CPU governor ${cpu_gov}"
    fi
    if [ -n "${dmc_gov}" ] && [ -w /sys/class/devfreq/dmc/governor ]; then
        echo "${dmc_gov}" > /sys/class/devfreq/dmc/governor 2>/dev/null || true
    fi

    if [ "${npu_bound}" = "1" ]; then
        if [ ! -e /sys/bus/platform/devices/fde40000.npu/driver ] &&
           [ -w /sys/bus/platform/drivers/RKNPU/bind ]; then
            if echo fde40000.npu > /sys/bus/platform/drivers/RKNPU/bind 2>/dev/null; then
                log "NPU restored (driver bound)"
            else
                err "failed to rebind NPU driver"
            fi
        fi
        if [ -n "${npu_gov}" ] && [ -w /sys/class/devfreq/fde40000.npu/governor ]; then
            local current_gov
            current_gov="$(cat /sys/class/devfreq/fde40000.npu/governor 2>/dev/null || true)"
            if [ "${current_gov}" != "${npu_gov}" ]; then
                echo "${npu_gov}" > /sys/class/devfreq/fde40000.npu/governor 2>/dev/null || true
            fi
        fi
    elif [ -n "${npu_gov}" ] && [ -w /sys/class/devfreq/fde40000.npu/governor ]; then
        echo "${npu_gov}" > /sys/class/devfreq/fde40000.npu/governor 2>/dev/null || true
    fi

    rm -f "${SOC_STATE_FILE}" 2>/dev/null || true
    log "SoC power state restored"
    return 0
}

enter_standby()
{
    if [ ! -w "${LED_PATH}" ]; then
        err "fpga-power GPIO is not writable: ${LED_PATH}"
        return 1
    fi
    log "stopping server and unloading xdma"
    stop_server || return 1
    unload_xdma || return 1
    remove_fpga_devices || return 1
    log "entering standby (FPGA power off)"
    if ! echo 0 > "${LED_PATH}" 2>/dev/null; then
        err "failed to write ${LED_PATH}"
        return 1
    fi
    sleep 0.2
    local value
    value="$(read_led)"
    if [ "${value}" != "0" ]; then
        err "unexpected FPGA power GPIO value: ${value}"
        return 1
    fi
    local power_mode_script="${BEAMEDGE_ROOT}/scripts/runtime/beamedge_power_mode.sh"
    if [ -f "${power_mode_script}" ]; then
        bash "${power_mode_script}" low >/dev/null 2>&1 || \
            err "failed to apply low-power service profile"
    fi
    enter_soc_low_power
    log "FPGA standby mode entered"
    return 0
}

exit_standby()
{
    if [ ! -w "${LED_PATH}" ]; then
        err "fpga-power GPIO is not writable: ${LED_PATH}"
        return 1
    fi
    exit_soc_low_power
    log "stopping server and unloading xdma for a clean PCIe re-enumeration"
    stop_server || return 1
    unload_xdma || return 1

    local max_brightness
    max_brightness="$(cat "${LED_PATH%/brightness}/max_brightness" 2>/dev/null || true)"
    if ! [[ "${max_brightness}" =~ ^[0-9]+$ ]] || [ "${max_brightness}" -le 0 ]; then
        max_brightness=255
    fi
    if ! echo "${max_brightness}" > "${LED_PATH}" 2>/dev/null; then
        err "failed to write ${LED_PATH}"
        return 1
    fi
    if [ "${ON_DELAY_SEC}" != "0" ]; then
        sleep "${ON_DELAY_SEC}"
    fi
    local value
    value="$(read_led)"
    if [ -z "${value}" ] || [ "${value}" = "0" ]; then
        err "FPGA power GPIO did not turn on"
        return 1
    fi

    remove_fpga_devices || return 1
    log "rescanning PCIe"
    if ! echo 1 > "${PCI_RESCAN}" 2>/dev/null; then
        err "failed to rescan PCIe"
        return 1
    fi
    local bdf="" tries=$((PCI_WAIT_SEC * 2))
    local _
    for _ in $(seq 1 "${tries}"); do
        if bdf="$(find_fpga_bdf)"; then
            break
        fi
        bdf=""
        sleep 0.25
        echo 1 > "${PCI_RESCAN}" 2>/dev/null || true
    done
    if [ -z "${bdf}" ]; then
        err "FPGA PCIe endpoint not found after rescan"
        return 1
    fi
    log "FPGA PCIe endpoint ready: ${bdf}"

    if ! start_server; then
        return 1
    fi
    log "FPGA standby mode exited (running)"
    return 0
}

print_status()
{
    local led bdf active xdma
    led="$(read_led)"
    [ -n "${led}" ] || led="unknown"
    bdf="$(find_fpga_bdf || true)"
    [ -n "${bdf}" ] || bdf="absent"
    if systemd_available; then
        if systemctl is-active --quiet "${SERVICE_NAME}"; then
            active="active"
        else
            active="inactive"
        fi
    else
        active="manual"
    fi
    if xdma_loaded; then
        xdma="loaded"
    else
        xdma="unloaded"
    fi
    echo "power_gpio=${led}"
    echo "pci_endpoint=${bdf}"
    echo "xdma=${xdma}"
    echo "server=${active}"
    if port_listening; then
        echo "server_port_listening=1"
    else
        echo "server_port_listening=0"
    fi
}

case "${ACTION}" in
    enter)
        enter_standby
        ;;
    exit)
        exit_standby
        ;;
    status)
        print_status
        ;;
esac
