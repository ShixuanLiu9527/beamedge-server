# Power Management

This document covers running-mode performance profiles, the low-power board
service profile and FPGA/SoC standby mode. Frame format, control envelopes and
error codes are defined in [Protocol](protocol_cmd.md).

## 1. Power Concepts

| Concept | Port / interface | Effect |
| :--- | :--- | :--- |
| Running modes | `8080` control `set_power_mode` | Change worker polling, scan and inference rates. The FPGA stays powered and running. |
| Low-power service profile | `scripts/runtime/beamedge_power_mode.sh low` | Stop, disable and mask non-server services, unload WiFi/Bluetooth modules, unbind USB host controllers and disarm HDMI. Applied automatically on every server start and when entering standby. |
| Standby mode | `8081` updater commands | Power off the FPGA/sampling board, stop the server, unload `xdma`, remove the PCIe endpoint and put the SoC into a reversible low-power state. |

Running modes, the low-power service profile and standby mode are separate
mechanisms. `set_power_mode` does not stop services, unload modules or remove
FPGA power.

## 2. Running Mode Performance Profiles

`set_power_mode` on port `8080` selects the running-mode performance profile:

Request `params`: `{"mode":"performance"|"balanced"|"low_power"}`.

Response `params`: `{"mode":"<applied profile>"}`.

| Profile | CBUF/algorithm poll cap | Scan update cap | Inference trigger cap |
| :--- | ---: | ---: | ---: |
| `performance` | 100 Hz | 80 Hz | 10 Hz |
| `balanced` | 50 Hz | 30 Hz | 5 Hz |
| `low_power` | 20 Hz | 10 Hz | 1 Hz |

- The default profile is `performance`; defaults are defined in
  `core/config.h` and are reset on server restart.
- Changes take effect at runtime without restarting the server through
  `RateLimiter` deadline periods.
- DMA descriptor polling stays at 3x the DMA package update rate in every
  profile to avoid dropped frames.
- `get_status` reports `power_mode`, `power_cbuf_poll_hz`,
  `power_scan_max_hz` and `power_inference_max_hz`.
- Without a control client, acquisition/DSP workers and FPGA IPs still enter
  their idle suspended state independently of the active running profile.
- Error `3`: missing or invalid mode. Error `6`: applying the mode failed.

## 3. Low-Power Service Profile

Script: `scripts/runtime/beamedge_power_mode.sh`

```bash
sudo bash scripts/runtime/beamedge_power_mode.sh low
sudo bash scripts/runtime/beamedge_power_mode.sh developer [target...]
sudo bash scripts/runtime/beamedge_power_mode.sh status
```

`run_server.sh` invokes `low` before starting the server, so the profile is
reapplied at boot, `restart_server`, `exit_standby` and manual starts.
`enter_standby` also reapplies `low`. Developer changes are temporary and are
reverted on the next server start, standby entry or boot.

### 3.1 `low` Profile

The `low` profile stops, disables and masks services, sockets and timers that
are not required by the server, including:

- desktop/display/input helpers: `lightdm.service`, `getty@tty1.service`,
  `async.service`, `screan-sleep.service`;
- wireless and vendor helpers: `wifibt.service`, `bluetooth.service`,
  `blueman-mechanism.service`, `wpa_supplicant.service`;
- printing/discovery/file transfer: `cups.service`, `cups-browsed.service`,
  `cups.socket`, `avahi-daemon.service`, `avahi-daemon.socket`,
  `vsftpd.service`;
- system/network helpers: `ModemManager.service`, `networkd-dispatcher.service`,
  `accounts-daemon.service`, `polkit.service`, `udisks2.service`,
  `switcheroo-control.service`, `usbdevice.service`;
- maintenance and remote access: `ssh.service`, `cron.service`, `ntp.service`,
  `rsyslog.service`, `syslog.socket`, `unattended-upgrades.service`,
  `snapd` services/socket/timer, `apt-daily`/`apt-daily-upgrade`,
  `motd-news`, `man-db`, `fwupd-refresh`, `anacron`, `ua-timer` timers and
  maintenance services, `apport-forward.socket`, `acpid.socket`;
- vendor display/camera helpers: `rkaiq_3A.service`, `async.service`,
  `screan-sleep.service`.

Additional actions:

- stops, disables and masks `rpcbind`, `nfs-blkmap`, `triggerhappy` and
  `kerneloops`;
- blocks WiFi/Bluetooth radios with `rfkill` and turns NetworkManager WiFi off;
- unloads the `8723du` and `rtk_btusb` kernel modules;
- unbinds the unused USB host controllers (`ehci-platform` for `fd800000.usb`
  and `fd880000.usb`, `ohci-platform` for `fd840000.usb` and `fd8c0000.usb`,
  and `dwc3-of-simple` for `usbhost` and `usbdrd`) because the board uses
  Ethernet and the FPGA PCIe endpoint only; `rockchip-usb2phy` stays bound so
  `developer` mode can rebind the controllers, while the USB 5V regulator
  remains enabled by the board device tree;
- unbinds the unused HDMI controller (`fe0a0000.hdmi` from `dwhdmi-rockchip`)
  because the board uses the serial console only;
- sets the default systemd target to `multi-user.target`;
- uses batch state queries and non-blocking stops so slow maintenance jobs do
  not delay server startup.

Server-related services remain untouched: `beamedge-server`,
`beamedge-updater`, `beamedge-dhcp`, `NetworkManager`, `systemd-resolved`,
`dbus`, systemd core services and the serial console (`serial-getty@ttyFIQ0`).

### 3.2 `developer` Mode

`developer` temporarily rebinds the USB host controllers for USB-related
targets, loads the WiFi/Bluetooth modules and restores selected services:

- `wifi`: rebinds the USB host controllers, loads `8723du`, unblocks WiFi,
  starts `wpa_supplicant.service` and enables NetworkManager WiFi;
- `bluetooth`: rebinds the USB host controllers, loads `rtk_btusb`, unblocks
  Bluetooth and starts `bluetooth.service`/`blueman-mechanism.service`;
- `usb`: rebinds the USB host controllers and starts `usbdevice.service`;
- targets: `all`, `lightdm`, `getty`, `bluetooth`, `wifi`, `cups`, `avahi`,
  `modemmanager`, `rpcbind`, `nfs`, `triggerhappy`, `kerneloops`, `vsftpd`,
  `ssh`, `ntp`, `cron`, `syslog`, `unattended`, `snapd`, `accounts`, `usb`,
  `misc`, `timers`;
- without arguments, `all` restores all of the above targets.

`developer` changes are temporary; the next server start, standby entry or boot
returns to the `low` profile, including unbinding the USB host controllers.
`status` prints unit, USB host controller and radio state.

## 4. FPGA and SoC Standby Mode (port 8081)

The board power rail is controlled by GPIO0_A5, exposed by the device tree as
`/sys/class/leds/fpga-power/brightness` (`0` powers off, non-zero powers on).
Because the server owns `/dev/xdma*` and must be stopped before power removal,
standby commands are served by the always-on `beamedge-updater` listener on
port `8081`. Frames and the control request/response envelope follow
[Protocol](protocol_cmd.md) sections 2 and 4.1.

### 4.1 Commands

| Command | params | Response params |
| :--- | :--- | :--- |
| `get_standby_status` | `{}` | standby status fields (no token required) |
| `enter_standby` | `{"token":"<update-token>"}` | standby status fields |
| `exit_standby` | `{"token":"<update-token>"}` | standby status fields |
| `restart_fpga` | `{"token":"<update-token>"}` | standby status fields |

Status fields (all values are strings):

| Field | Description |
| :--- | :--- |
| `state` | `running`, `standby`, `entering_standby`, `exiting_standby`, `restarting_fpga` or `error` |
| `gpio` | live `fpga-power/brightness` state: `1` (powered/running), `0` (standby) or `unknown` |
| `min_interval_sec` | configured minimum interval between standby entries; never below `60` |
| `next_standby_allowed_in_sec` | seconds until another `enter_standby` or `restart_fpga` may start; `0` when allowed |
| `last_error` | last transition failure detail, or an empty string |
| `updated_at` | UTC ISO timestamp of the last state change |

### 4.2 Behavior

- `enter_standby`: reapplies the low-power service profile, stops
  `beamedge-server`, unloads `xdma`, removes the Xilinx PCIe endpoint from
  `/sys/bus/pci/devices`, drives the fpga-power GPIO low and puts the SoC into
  a low-power state without suspending:
  - CPU cpufreq governor `powersave` (408 MHz minimum on RK3568);
  - DMC devfreq governor `powersave` (324 MHz minimum on RK3568);
  - NPU driver unbound to power down `pd_npu`;
  - HDMI controller unbound (`pd_vo` off);
  - `8723du` and `rtk_btusb` modules unloaded and USB host controllers
    unbound; `rockchip-usb2phy` remains bound;
  - CPUs 1-3 offlined, leaving only CPU0 online for the updater and network.
- `exit_standby`: restores the saved CPU online state, CPU/DMC governors and
  NPU driver binding,
  drives the GPIO high, waits for FPGA configuration, rescans PCIe to
  re-enumerate the endpoint and assign BARs, starts `beamedge-server` (which
  reloads `xdma`) and waits for `/dev/xdma0_user` and port `8080`.
  WiFi/Bluetooth modules, USB host controllers and all other non-server
  services stay disabled until explicitly loaded/started/bound by
  `beamedge_power_mode.sh developer`; HDMI remains unbound because the board is
  serial-console only.
- `restart_fpga`: runs the `enter_standby` sequence followed by the
  `exit_standby` sequence.
- Transitions run asynchronously on the updater. A command returns immediately
  with `state` set to `entering_standby`, `exiting_standby` or
  `restarting_fpga`; clients poll `get_standby_status` until `state` becomes
  `running`, `standby` or `error`.
- `exit_standby` while already `running` and `enter_standby` while already
  `standby` return `ok:true` without starting a transition.
- While a transition is in progress, another standby command returns error `5`
  (BUSY). A missing or wrong token returns error `7` (UNAUTHORIZED). Standby
  commands are rejected with error `8` (UPDATING) while a server update is
  active, and `update_prepare` is rejected with error `5` while a standby
  transition is in progress.
- Minimum interval between standby entries (`enter_standby` or the
  standby-entry phase of `restart_fpga`) is `60` seconds. Configure with
  `standby-min-interval-sec` in `configs/server_config.json`; values below `60`
  are raised to `60`. A standby entry within the cooldown returns error `5`
  with the status fields plus `retry_after_sec`. `exit_standby` may be called
  immediately after `enter_standby`; the next `enter_standby`/`restart_fpga`
  still observes the interval measured from the previous standby entry
  completion.

### 4.3 Device and Platform Requirements

- The board must boot with FPGA power available: device-tree pinctrl for
  GPIO0_A5 with pull-down, `fpga-power` GPIO/leds node and `default-state = "on"`,
  and a successfully enumerated PCIe host.
- Standby control does not recover a boot-time `rk-pcie` host initialization
  failure; that requires a board reboot.
- Low-level board helper:
  `sudo bash scripts/runtime/beamedge_fpga_standby.sh enter|exit|status`.
  The 60-second cooldown is enforced by the updater protocol manager; the manual
  helper is a maintenance interface.

## 5. Related Files

| Path | Purpose |
| :--- | :--- |
| `scripts/runtime/runtime/beamedge_power_mode.sh` | Low-power service profile and developer restore helper |
| `scripts/runtime/runtime/beamedge_fpga_standby.sh` | FPGA/SoC standby enter/exit/status sequence helper |
| `server/update/fpga_standby_manager.*` | Async standby state machine and 60 s interval guard |
| `server/server_core.cpp` | `set_power_mode` and `get_status` running-profile fields |
| `core/config.h` | Running-mode profile defaults and polling caps |
| `configs/server_config.json` | `standby-min-interval-sec` |
