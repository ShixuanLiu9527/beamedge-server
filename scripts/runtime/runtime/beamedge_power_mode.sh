#!/usr/bin/env bash
# BeamEdge board power-mode helper.
#
# Usage:
#   beamedge_power_mode.sh low
#   beamedge_power_mode.sh developer [all|lightdm|getty|bluetooth|wifi|ssh|ntp|cron|syslog|unattended|snapd|accounts|usb|misc|timers|...]
#   beamedge_power_mode.sh status
#
# low:
#   Stop, disable and mask every system service/socket/timer not required by
#   the server, block WiFi/Bluetooth radios, unload the WiFi/Bluetooth modules,
#   unbind the unused USB host controllers and unbind the unused HDMI
#   controller (serial-console board). Invoked automatically before the
#   server starts and when entering standby.
# developer:
#   Temporarily load the WiFi/Bluetooth modules, bind the USB host controllers
#   for USB-related targets, unmask and start selected optional services and
#   unblock radios. Low-power mode is restored on the next boot or server
#   start.
# status:
#   Show current unit, USB host controller and radio state.

set -u -o pipefail

SERVICES=(
    lightdm.service
    getty@tty1.service
    bluetooth.service
    blueman-mechanism.service
    wpa_supplicant.service
    wifibt.service
    rkaiq_3A.service
    async.service
    screan-sleep.service
    cups.service
    cups-browsed.service
    avahi-daemon.service
    ModemManager.service
    rpcbind.service
    nfs-blkmap.service
    triggerhappy.service
    kerneloops.service
    vsftpd.service
    ssh.service
    accounts-daemon.service
    polkit.service
    networkd-dispatcher.service
    cron.service
    ntp.service
    rsyslog.service
    unattended-upgrades.service
    snapd.service
    snapd.seeded.service
    snapd.autoimport.service
    snapd.core-fixup.service
    snapd.recovery-chooser-trigger.service
    snapd.system-shutdown.service
    snapd.apparmor.service
    udisks2.service
    switcheroo-control.service
    usbdevice.service
)

SOCKETS=(
    cups.socket
    avahi-daemon.socket
    rpcbind.socket
    triggerhappy.socket
    apport-forward.socket
    snapd.socket
    acpid.socket
    syslog.socket
)

TIMERS=(
    anacron.timer
    motd-news.timer
    man-db.timer
    fwupd-refresh.timer
    apt-daily.timer
    apt-daily-upgrade.timer
    snapd.snap-repair.timer
    ua-timer.timer
)

MAINT_SERVICES=(
    apt-daily.service
    apt-daily-upgrade.service
    motd-news.service
    man-db.service
    fwupd-refresh.service
    ua-timer.service
    snapd.snap-repair.service
)

MODULE_DIR="${BEAMEDGE_MODULE_DIR:-/usr/local/modules/rk3568}"

usage()
{
    cat <<EOF
Usage: $0 {low|developer|status} [target...]

Modes:
  low        stop, disable and mask optional services; unload WiFi/Bluetooth;
             unbind unused USB host controllers
  developer  temporarily bind USB host controllers, unmask/start selected
             services and unblock radios
  status     show current service, USB host controller and rfkill status

Developer targets (default: all):
  all, lightdm, getty, bluetooth, wifi, cups, avahi,
  modemmanager, rpcbind, nfs, triggerhappy, kerneloops, vsftpd,
  ssh, ntp, cron, syslog, unattended, snapd, accounts, usb, misc, timers
EOF
}

unit_known()
{
    local state
    state="$(systemctl show -p LoadState --value "$1" 2>/dev/null || true)"
    [[ -n "${state}" && "${state}" != "not-found" ]]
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

module_loaded()
{
    [ -d "/sys/module/$1" ]
}

load_module()
{
    local name="$1" file="${MODULE_DIR}/$1.ko"
    if module_loaded "${name}"; then
        return 0
    fi
    if [ ! -f "${file}" ]; then
        echo "[power] warning: module not found: ${file}" >&2
        return 1
    fi
    if ! insmod "${file}" >/dev/null 2>&1; then
        echo "[power] warning: failed to load ${name}" >&2
        return 1
    fi
    return 0
}

unload_module()
{
    local name="$1" i
    if ! module_loaded "${name}"; then
        return 0
    fi
    for i in $(seq 1 10); do
        if rmmod "${name}" >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.1
    done
    echo "[power] warning: failed to unload ${name}" >&2
    return 1
}

wait_for_path()
{
    local path="$1" tries="${2:-40}" i
    for i in $(seq 1 "${tries}"); do
        [ -e "${path}" ] && return 0
        sleep 0.05
    done
    return 1
}

# The board uses Ethernet and the FPGA PCIe endpoint only. Unbind the USB host
# controllers in low-power mode to gate their clocks and avoid enumerating the
# on-board WiFi module. rockchip-usb2phy is intentionally left bound: its
# driver does not clean up the otg_mode sysfs group on remove, so rebinding it
# fails with a duplicate-sysfs error. Unbinding dwc3-of-simple removes its
# child dwc3 controller and root hubs automatically.
unbind_platform_device()
{
    local driver="$1" device="$2"
    local dev_path="/sys/bus/platform/devices/${device}"
    local unbind_path="/sys/bus/platform/drivers/${driver}/unbind"
    if [ ! -e "${dev_path}/driver" ]; then
        return 0
    fi
    if [ ! -w "${unbind_path}" ]; then
        echo "[power] warning: cannot unbind ${device} from ${driver}" >&2
        return 1
    fi
    if ! echo "${device}" > "${unbind_path}" 2>/dev/null; then
        echo "[power] warning: failed to unbind ${device} from ${driver}" >&2
        return 1
    fi
    return 0
}

bind_platform_device()
{
    local driver="$1" device="$2"
    local dev_path="/sys/bus/platform/devices/${device}"
    local bind_path="/sys/bus/platform/drivers/${driver}/bind"
    if [ ! -e "${dev_path}" ] || [ -e "${dev_path}/driver" ]; then
        return 0
    fi
    if [ ! -w "${bind_path}" ]; then
        echo "[power] warning: cannot bind ${device} to ${driver}" >&2
        return 1
    fi
    if ! echo "${device}" > "${bind_path}" 2>/dev/null; then
        echo "[power] warning: failed to bind ${device} to ${driver}" >&2
        return 1
    fi
    return 0
}

unbind_usb_hosts()
{
    local device
    for device in fd800000.usb fd880000.usb; do
        unbind_platform_device ehci-platform "${device}" || true
    done
    for device in fd840000.usb fd8c0000.usb; do
        unbind_platform_device ohci-platform "${device}" || true
    done
    for device in usbhost usbdrd; do
        unbind_platform_device dwc3-of-simple "${device}" || true
    done
}

bind_usb_hosts()
{
    local device
    for device in usbdrd usbhost; do
        bind_platform_device dwc3-of-simple "${device}" || true
    done
    for device in fd800000.usb fd880000.usb; do
        bind_platform_device ehci-platform "${device}" || true
    done
    for device in fd840000.usb fd8c0000.usb; do
        bind_platform_device ohci-platform "${device}" || true
    done
}

apply_low()
{
    # Query all units in one systemctl call and only touch units whose state
    # still needs changing. Batch stop/disable/mask as well: on RK3568 each
    # individual systemctl disable/mask invocation takes 0.7-2.3 s, so calling
    # them per unit on every server start made startup/wake take tens of seconds.
    local line id="" load_state="" active_state="" unit_file_state=""
    local -a stop_units=()
    local -a disable_units=()
    local -a mask_units=()
    local output default_target

    output="$( { systemctl show -p Id -p LoadState -p ActiveState -p UnitFileState \
        "${SOCKETS[@]}" "${SERVICES[@]}" "${TIMERS[@]}" "${MAINT_SERVICES[@]}" 2>/dev/null || true; printf '\n'; } )"
    while IFS= read -r line || [ -n "${line}" ]; do
        case "${line}" in
            Id=*) id="${line#Id=}" ;;
            LoadState=*) load_state="${line#LoadState=}" ;;
            ActiveState=*) active_state="${line#ActiveState=}" ;;
            UnitFileState=*) unit_file_state="${line#UnitFileState=}" ;;
            "")
                if [ -n "${id}" ] && [ "${load_state}" != "not-found" ]; then
                    case "${active_state}" in
                        active|activating|reloading)
                            stop_units+=("${id}")
                            ;;
                    esac
                    if [ "${load_state}" != "masked" ] &&
                       [ "${unit_file_state}" != "masked" ] &&
                       [ "${unit_file_state}" != "masked-runtime" ]; then
                        case "${unit_file_state}" in
                            ""|disabled|static|generated|transient|bad) ;;
                            *)
                                disable_units+=("${id}")
                                ;;
                        esac
                        mask_units+=("${id}")
                    fi
                fi
                id=""
                load_state=""
                active_state=""
                unit_file_state=""
                ;;
        esac
    done <<< "${output}"

    if [ "${#stop_units[@]}" -gt 0 ]; then
        # Do not block server startup on slow stops (for example apt/unattended
        # upgrades); queue the stops and immediately block unit activation.
        systemctl stop --no-block "${stop_units[@]}" >/dev/null 2>&1 || true
    fi
    if [ "${#disable_units[@]}" -gt 0 ]; then
        systemctl disable "${disable_units[@]}" >/dev/null 2>&1 || true
    fi
    if [ "${#mask_units[@]}" -gt 0 ]; then
        systemctl mask "${mask_units[@]}" >/dev/null 2>&1 || true
    fi
    default_target="$(systemctl get-default 2>/dev/null || true)"
    if [ "${default_target}" != "multi-user.target" ]; then
        systemctl set-default multi-user.target >/dev/null 2>&1 || true
    fi
    block_radios
    # WiFi/Bluetooth stay disabled in normal and low-power modes; only the
    # developer mode loads these modules again.
    unload_module 8723du || true
    unload_module rtk_btusb || true
    # The board has no server-related USB devices; keep the host controllers
    # unbound until developer mode explicitly requests USB, WiFi or Bluetooth.
    unbind_usb_hosts
    # The board is serial-console only; unbind the unused HDMI controller so its
    # power domain and clocks stay gated in both running and standby modes.
    if [ -e /sys/bus/platform/devices/fe0a0000.hdmi/driver ] &&
       [ -w /sys/bus/platform/drivers/dwhdmi-rockchip/unbind ]; then
        echo fe0a0000.hdmi > /sys/bus/platform/drivers/dwhdmi-rockchip/unbind 2>/dev/null || true
    fi
    echo "[power] low-power mode applied."
}

start_units()
{
    local unit
    local -a known=()
    for unit in "$@"; do
        if unit_known "${unit}"; then
            known+=("${unit}")
        fi
    done
    if [ "${#known[@]}" -eq 0 ]; then
        return 0
    fi
    systemctl unmask "${known[@]}" >/dev/null 2>&1 || true
    if ! systemctl start "${known[@]}" >/dev/null 2>&1; then
        echo "[power] warning: some services failed to start: ${known[*]}" >&2
    fi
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
                lightdm|getty|bluetooth|wifi|cups|avahi|modemmanager|rpcbind|nfs|triggerhappy|kerneloops|vsftpd|ssh|ntp|cron|syslog|unattended|snapd|accounts|usb|misc|timers)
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

    # WiFi/Bluetooth modules are attached over USB and USB devices need the
    # host controllers, which low-power mode unbinds. Restore them before
    # loading modules or starting USB-related services.
    if want usb || want wifi || want bluetooth; then
        bind_usb_hosts
    fi

    if want lightdm; then
        start_units lightdm.service
    fi
    if want getty; then
        start_units getty@tty1.service
    fi
    if want bluetooth; then
        load_module rtk_btusb || true
        wait_for_path /sys/class/bluetooth/hci0 40 || true
        if command -v rfkill >/dev/null 2>&1; then
            rfkill unblock bluetooth >/dev/null 2>&1 || true
        fi
        start_units bluetooth.service blueman-mechanism.service
    fi
    if want wifi; then
        load_module 8723du || true
        wait_for_path /sys/class/net/wlan0 40 || true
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
    if want ssh; then
        start_units ssh.service
    fi
    if want ntp; then
        start_units ntp.service
    fi
    if want cron; then
        start_units cron.service
    fi
    if want syslog; then
        start_units rsyslog.service
    fi
    if want unattended; then
        start_units unattended-upgrades.service
    fi
    if want snapd; then
        start_units snapd.service snapd.socket snapd.seeded.service snapd.autoimport.service snapd.apparmor.service
    fi
    if want accounts; then
        start_units accounts-daemon.service polkit.service
    fi
    if want usb; then
        start_units usbdevice.service
    fi
    if want misc; then
        start_units networkd-dispatcher.service udisks2.service switcheroo-control.service rkaiq_3A.service async.service screan-sleep.service apport-forward.socket acpid.socket
    fi
    if want timers; then
        start_units "${TIMERS[@]}" "${MAINT_SERVICES[@]}"
    fi
    echo "[power] developer mode enabled (temporary until next boot or server start)."
    return 0
}

show_status()
{
    local unit active enabled device usb_bound=0 usb_unbound=0
    echo "[power] service status:"
    for unit in "${SOCKETS[@]}" "${SERVICES[@]}" "${TIMERS[@]}" "${MAINT_SERVICES[@]}"; do
        if unit_known "${unit}"; then
            active="$(systemctl is-active "${unit}" 2>/dev/null || true)"
            enabled="$(systemctl is-enabled "${unit}" 2>/dev/null || true)"
            printf "  %-30s active=%-10s enabled=%s\n" "${unit}" "${active:-unknown}" "${enabled:-unknown}"
        fi
    done
    for device in fd800000.usb fd880000.usb fd840000.usb fd8c0000.usb usbhost usbdrd; do
        if [ -e "/sys/bus/platform/devices/${device}" ]; then
            if [ -e "/sys/bus/platform/devices/${device}/driver" ]; then
                usb_bound=$((usb_bound + 1))
            else
                usb_unbound=$((usb_unbound + 1))
            fi
        fi
    done
    echo "[power] USB host controllers: bound=${usb_bound} unbound=${usb_unbound}"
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
