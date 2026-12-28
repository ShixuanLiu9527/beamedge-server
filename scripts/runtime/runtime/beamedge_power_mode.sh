#!/usr/bin/env bash
# BeamEdge board power-mode helper.
#
# Usage:
#   beamedge_power_mode.sh low
#   beamedge_power_mode.sh developer [all|lightdm|getty|bluetooth|wifi|cups|avahi|modemmanager|rpcbind|nfs|triggerhappy|kerneloops|vsftpd ...]
#   beamedge_power_mode.sh status
#
# low:
#   Stop, disable and mask optional desktop/wireless/printing services and
#   block WiFi/Bluetooth radios. Invoked automatically before the server starts.
# developer:
#   Temporarily unmask and start selected optional services and unblock radios.
#   Services remain disabled for the next boot, so low-power mode is restored
#   on the next boot or server start.
# status:
#   Show current unit and radio state.

set -u -o pipefail

SERVICES=(
    lightdm.service
    getty@tty1.service
    bluetooth.service
    blueman-mechanism.service
    wpa_supplicant.service
    cups.service
    cups-browsed.service
    avahi-daemon.service
    ModemManager.service
    rpcbind.service
    nfs-blkmap.service
    triggerhappy.service
    kerneloops.service
    vsftpd.service
)

SOCKETS=(
    cups.socket
    avahi-daemon.socket
    rpcbind.socket
    triggerhappy.socket
)

MASK_UNITS=(
    bluetooth.service
    blueman-mechanism.service
    wpa_supplicant.service
    cups.service
    cups-browsed.service
    cups.socket
    avahi-daemon.service
    avahi-daemon.socket
    ModemManager.service
    rpcbind.service
    rpcbind.socket
    nfs-blkmap.service
    triggerhappy.service
    triggerhappy.socket
)

usage()
{
    cat <<EOF
Usage: $0 {low|developer|status} [target...]

Modes:
  low        stop, disable and mask optional services; block WiFi/Bluetooth radios
  developer  temporarily unmask/start selected services and unblock radios
  status     show current service and rfkill status

Developer targets (default: all):
  all, lightdm, getty, bluetooth, wifi, cups, avahi,
  modemmanager, rpcbind, nfs, triggerhappy, kerneloops, vsftpd
EOF
}

unit_known()
{
    local state
    state="$(systemctl show -p LoadState --value "$1" 2>/dev/null || true)"
    [[ -n "${state}" && "${state}" != "not-found" ]]
}

is_masked_unit()
{
    local unit="$1" masked
    for masked in "${MASK_UNITS[@]}"; do
        [[ "${unit}" == "${masked}" ]] && return 0
    done
    return 1
}

block_radios()
{
    if command -v rfkill >/dev/null 2>&1; then
        rfkill block bluetooth >/dev/null 2>&1 || true
        rfkill block wifi >/dev/null 2>&1 || true
    fi
    if command -v nmcli >/dev/null 2>&1 && systemctl is-active --quiet NetworkManager 2>/dev/null; then
        nmcli radio wifi off >/dev/null 2>&1 || true
    fi
}

apply_low()
{
    local unit
    # Stop sockets first so socket activation cannot respawn stopped services.
    for unit in "${SOCKETS[@]}" "${SERVICES[@]}"; do
        if unit_known "${unit}"; then
            systemctl stop "${unit}" >/dev/null 2>&1 || true
            systemctl disable "${unit}" >/dev/null 2>&1 || true
            if is_masked_unit "${unit}"; then
                systemctl mask "${unit}" >/dev/null 2>&1 || true
            fi
        fi
    done
    systemctl set-default multi-user.target >/dev/null 2>&1 || true
    block_radios
    echo "[power] low-power mode applied."
}

start_units()
{
    local unit
    for unit in "$@"; do
        if unit_known "${unit}"; then
            systemctl unmask "${unit}" >/dev/null 2>&1 || true
            systemctl start "${unit}" >/dev/null 2>&1 || \
                echo "[power] warning: failed to start ${unit}" >&2
        fi
    done
}

normalize_target()
{
    case "$1" in
        display) echo "lightdm" ;;
        bt) echo "bluetooth" ;;
        wpa|radio) echo "wifi" ;;
        printer) echo "cups" ;;
        mm) echo "modemmanager" ;;
        *) echo "$1" ;;
    esac
}

apply_developer()
{
    local dev_all=0 target
    local -a targets=()
    if [ $# -eq 0 ]; then
        dev_all=1
    else
        for target in "$@"; do
            target="$(normalize_target "${target}")"
            case "${target}" in
                all)
                    dev_all=1
                    ;;
                lightdm|getty|bluetooth|wifi|cups|avahi|modemmanager|rpcbind|nfs|triggerhappy|kerneloops|vsftpd)
                    targets+=("${target}")
                    ;;
                *)
                    echo "[power] unknown developer target: ${target}" >&2
                    return 2
                    ;;
            esac
        done
    fi

    want()
    {
        [ "${dev_all}" -eq 1 ] && return 0
        local t
        for t in "${targets[@]}"; do
            [[ "${t}" == "$1" ]] && return 0
        done
        return 1
    }

    if want lightdm; then
        start_units lightdm.service
    fi
    if want getty; then
        start_units getty@tty1.service
    fi
    if want bluetooth; then
        if command -v rfkill >/dev/null 2>&1; then
            rfkill unblock bluetooth >/dev/null 2>&1 || true
        fi
        start_units bluetooth.service blueman-mechanism.service
    fi
    if want wifi; then
        if command -v rfkill >/dev/null 2>&1; then
            rfkill unblock wifi >/dev/null 2>&1 || true
        fi
        start_units wpa_supplicant.service
        if command -v nmcli >/dev/null 2>&1 && systemctl is-active --quiet NetworkManager 2>/dev/null; then
            nmcli radio wifi on >/dev/null 2>&1 || true
        fi
    fi
    if want cups; then
        start_units cups.socket cups.service cups-browsed.service
    fi
    if want avahi; then
        start_units avahi-daemon.socket avahi-daemon.service
    fi
    if want modemmanager; then
        start_units ModemManager.service
    fi
    if want rpcbind; then
        start_units rpcbind.socket rpcbind.service
    fi
    if want nfs; then
        start_units nfs-blkmap.service
    fi
    if want triggerhappy; then
        start_units triggerhappy.socket triggerhappy.service
    fi
    if want kerneloops; then
        start_units kerneloops.service
    fi
    if want vsftpd; then
        start_units vsftpd.service
    fi
    echo "[power] developer mode enabled (temporary until next boot or server start)."
    return 0
}

show_status()
{
    local unit active enabled
    echo "[power] service status:"
    for unit in "${SOCKETS[@]}" "${SERVICES[@]}"; do
        if unit_known "${unit}"; then
            active="$(systemctl is-active "${unit}" 2>/dev/null || true)"
            enabled="$(systemctl is-enabled "${unit}" 2>/dev/null || true)"
            printf "  %-30s active=%-10s enabled=%s\n" "${unit}" "${active:-unknown}" "${enabled:-unknown}"
        fi
    done
    echo "[power] rfkill:"
    if command -v rfkill >/dev/null 2>&1; then
        rfkill list 2>/dev/null || true
    fi
    echo "[power] default target: $(systemctl get-default 2>/dev/null || echo unknown)"
}

if [ $# -lt 1 ]; then
    usage >&2
    exit 2
fi

MODE="$1"
shift

case "${MODE}" in
    -h|--help|help)
        usage
        exit 0
        ;;
    status)
        show_status
        exit 0
        ;;
    low|apply)
        if [[ $EUID -ne 0 ]]; then
            echo "[power] this mode must be run as root" >&2
            exit 1
        fi
        apply_low
        ;;
    developer|dev|on)
        if [[ $EUID -ne 0 ]]; then
            echo "[power] this mode must be run as root" >&2
            exit 1
        fi
        apply_developer "$@"
        ;;
    *)
        usage >&2
        exit 2
        ;;
esac
