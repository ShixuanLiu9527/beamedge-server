# 功耗与待机管理

本文说明运行模式性能档位, 板端低功耗服务配置以及 FPGA/SoC 待机模式.
帧格式, 控制信封和错误码定义见 [通信协议](protocol_cmd_cn.md).

## 1. 概念区分

| 机制 | 端口/接口 | 作用 |
| :--- | :--- | :--- |
| 运行模式 | `8080` 控制命令 `set_power_mode` | 调整 worker 轮询, 扫描和推理频率. FPGA 保持供电和运行. |
| 低功耗服务配置 | `scripts/runtime/beamedge_power_mode.sh low` | 停止, 禁用并 mask 非 server 服务, 卸载 WiFi/蓝牙模块, 解绑 USB 主机控制器并关闭 HDMI. 每次 server 启动和进入待机时自动应用. |
| 待机模式 | `8081` 升级服务命令 | 关闭 FPGA/采样板电源, 停止 server, 卸载 `xdma`, 移除 PCIe endpoint, 并将 SoC 置入可逆的低功耗状态. |

运行模式, 低功耗服务配置和待机模式是相互独立的机制.
`set_power_mode` 不会停止服务, 卸载模块或切断 FPGA 电源.

## 2. 运行模式性能档位

在 `8080` 端口发送 `set_power_mode` 选择运行模式性能档位:

请求 `params`: `{"mode":"performance"|"balanced"|"low_power"}`.

响应 `params`: `{"mode":"<已生效档位>"}`.

| 档位 | CBUF/算法轮询上限 | 扫描更新上限 | 推理触发上限 |
| :--- | ---: | ---: | ---: |
| `performance` | 100 Hz | 80 Hz | 10 Hz |
| `balanced` | 50 Hz | 30 Hz | 5 Hz |
| `low_power` | 20 Hz | 10 Hz | 1 Hz |

- 默认档位为 `performance`; 默认值定义在 `core/config.h`, server 重启后恢复默认档位.
- 修改通过 `RateLimiter` 的固定周期调度在运行期生效, 不需要重启 server.
- 所有档位下 DMA descriptor 轮询保持 DMA package 更新频率的 3 倍, 避免丢帧.
- `get_status` 返回 `power_mode`, `power_cbuf_poll_hz`, `power_scan_max_hz` 和
  `power_inference_max_hz`.
- 没有控制客户端连接时, 采集/DSP worker 和 FPGA IP 仍会独立进入空闲挂起状态,
  与当前运行模式档位无关.
- 错误 `3`: 缺少或非法模式. 错误 `6`: 应用档位失败.

## 3. 低功耗服务配置

脚本: `scripts/runtime/beamedge_power_mode.sh`

```bash
sudo bash scripts/runtime/beamedge_power_mode.sh low
sudo bash scripts/runtime/beamedge_power_mode.sh developer [target...]
sudo bash scripts/runtime/beamedge_power_mode.sh status
```

`run_server.sh` 在启动 server 前会自动执行 `low`, 因此开机, `restart_server`,
`exit_standby` 和手动启动都会重新应用低功耗配置.
`enter_standby` 也会重新应用 `low`.
developer 模式的修改是临时的, 下一次 server 启动, 进入待机或重启后恢复为低功耗配置.

### 3.1 `low` 配置

`low` 会停止, 禁用并 mask 所有与 server 无关的服务, socket 和定时器, 包括:

- 桌面/显示/输入辅助服务: `lightdm.service`, `getty@tty1.service`,
  `async.service`, `screan-sleep.service`;
- 无线及厂商辅助服务: `wifibt.service`, `bluetooth.service`,
  `blueman-mechanism.service`, `wpa_supplicant.service`;
- 打印/发现/文件传输: `cups.service`, `cups-browsed.service`,
  `cups.socket`, `avahi-daemon.service`, `avahi-daemon.socket`,
  `vsftpd.service`;
- 系统/网络辅助服务: `ModemManager.service`, `networkd-dispatcher.service`,
  `accounts-daemon.service`, `polkit.service`, `udisks2.service`,
  `switcheroo-control.service`, `usbdevice.service`;
- 维护与远程访问: `ssh.service`, `cron.service`, `ntp.service`,
  `rsyslog.service`, `syslog.socket`, `unattended-upgrades.service`,
  `snapd` 服务/socket/定时器, `apt-daily`/`apt-daily-upgrade`,
  `motd-news`, `man-db`, `fwupd-refresh`, `anacron`, `ua-timer` 定时器和
  维护服务, `apport-forward.socket`, `acpid.socket`;
- 厂商显示/相机辅助服务: `rkaiq_3A.service`, `async.service`,
  `screan-sleep.service`.

其他动作:

- 停止, 禁用并 mask `rpcbind`, `nfs-blkmap`, `triggerhappy` 和 `kerneloops`;
- 使用 `rfkill` 关闭 WiFi/蓝牙射频, 并通过 NetworkManager 关闭 WiFi;
- 卸载 `8723du` 和 `rtk_btusb` 内核模块;
- 解绑未使用的 USB 主机控制器 (`ehci-platform` 下的 `fd800000.usb` 和
  `fd880000.usb`, `ohci-platform` 下的 `fd840000.usb` 和 `fd8c0000.usb`,
  `dwc3-of-simple` 下的 `usbhost` 和 `usbdrd`), 因为板子只使用以太网和
  FPGA PCIe endpoint; `rockchip-usb2phy` 保持绑定以便 `developer` 模式重新绑定
  控制器, USB 5V 稳压器仍由板级设备树保持开启;
- 解绑未使用的 HDMI 控制器 (`fe0a0000.hdmi`/`dwhdmi-rockchip`),
  因为板子只使用串口终端;
- 将 systemd 默认 target 设为 `multi-user.target`;
- 批量查询状态并使用非阻塞停止, 避免慢速维护任务阻塞 server 启动.

以下与 server 相关的服务保持不变: `beamedge-server`, `beamedge-updater`,
`beamedge-dhcp`, `NetworkManager`, `systemd-resolved`, `dbus`, systemd 核心服务,
以及串口终端 `serial-getty@ttyFIQ0`.

### 3.2 `developer` 模式

`developer` 会为 USB 相关 target 临时重新绑定 USB 主机控制器, 加载 WiFi/蓝牙模块
并恢复选定服务:

- `wifi`: 重新绑定 USB 主机控制器, 加载 `8723du`, 解除 WiFi rfkill, 启动
  `wpa_supplicant.service` 并打开 NetworkManager WiFi;
- `bluetooth`: 重新绑定 USB 主机控制器, 加载 `rtk_btusb`, 解除蓝牙 rfkill, 启动
  `bluetooth.service` 和 `blueman-mechanism.service`;
- `usb`: 重新绑定 USB 主机控制器并启动 `usbdevice.service`;
- 可用 target: `all`, `lightdm`, `getty`, `bluetooth`, `wifi`, `cups`, `avahi`,
  `modemmanager`, `rpcbind`, `nfs`, `triggerhappy`, `kerneloops`, `vsftpd`,
  `ssh`, `ntp`, `cron`, `syslog`, `unattended`, `snapd`, `accounts`, `usb`,
  `misc`, `timers`;
- 不带参数时等同于 `all`, 恢复以上全部 target.

`developer` 修改仅在当前运行期有效; 下一次 server 启动, 进入待机或重启后恢复
`low` 配置, 包括重新解绑 USB 主机控制器. `status` 输出服务单元, USB 主机控制器和
射频状态.

## 4. FPGA 与 SoC 待机模式 (端口 8081)

FPGA 电源由 GPIO0_A5 控制, 设备树将其暴露为
`/sys/class/leds/fpga-power/brightness` (`0` 关闭电源, 非零打开电源).
因为 server 持有 `/dev/xdma*` 设备, 断电前必须先停止 server, 所以待机命令由常驻的
`beamedge-updater` 在 `8081` 端口提供. 帧格式和控制请求/响应信封遵循
[通信协议](protocol_cmd_cn.md) 第 2 节和 4.1 节.

### 4.1 命令

| 命令 | params | 响应 params |
| :--- | :--- | :--- |
| `get_standby_status` | `{}` | 待机状态字段 (无需 token) |
| `enter_standby` | `{"token":"<update-token>"}` | 待机状态字段 |
| `exit_standby` | `{"token":"<update-token>"}` | 待机状态字段 |
| `restart_fpga` | `{"token":"<update-token>"}` | 待机状态字段 |

状态字段 (所有数值均为字符串):

| 字段 | 说明 |
| :--- | :--- |
| `state` | `running`, `standby`, `entering_standby`, `exiting_standby`, `restarting_fpga` 或 `error` |
| `gpio` | 当前 `fpga-power/brightness` 状态: `1` (供电/运行), `0` (待机) 或 `unknown` |
| `min_interval_sec` | 配置的两次进入待机最小间隔; 不会低于 `60` |
| `next_standby_allowed_in_sec` | 距离下次允许 `enter_standby` 或 `restart_fpga` 的秒数; 允许时为 `0` |
| `last_error` | 最近一次状态切换失败原因; 无错误时为空字符串 |
| `updated_at` | 最近一次状态切换的 UTC ISO 时间 |

### 4.2 行为

- `enter_standby`: 重新应用低功耗服务配置, 停止 `beamedge-server`, 卸载 `xdma`,
  从 `/sys/bus/pci/devices` 移除 Xilinx PCIe endpoint, 将 fpga-power GPIO 拉低,
  并将 SoC 置入不挂起的低功耗状态:
  - CPU cpufreq governor 设为 `powersave` (RK3568 最低 408 MHz);
  - DMC devfreq governor 设为 `powersave` (RK3568 最低 324 MHz);
  - 解绑 NPU 驱动以关闭 `pd_npu` 电源域;
  - 解绑 HDMI 控制器 (`pd_vo` 关闭);
  - 卸载 `8723du` 和 `rtk_btusb` 模块并解绑 USB 主机控制器,
    `rockchip-usb2phy` 保持绑定;
  - 将 CPU1-3 离线, 只保留 CPU0 运行 updater 和网络.
- `exit_standby`: 恢复保存的 CPU 在线状态, CPU/DMC governor 和 NPU 驱动绑定,
  将 GPIO 拉高,
  等待 FPGA 配置完成, 重新扫描 PCIe 以重新枚举 endpoint 并分配 BAR, 启动
  `beamedge-server` (由其重新加载 `xdma`), 等待 `/dev/xdma0_user` 和 `8080`
  端口就绪. WiFi/蓝牙模块, USB 主机控制器和其他所有非 server 服务保持禁用, 直到
  通过 `beamedge_power_mode.sh developer` 显式加载/启动/绑定; HDMI 因板子仅使用
  串口终端而保持解绑.
- `restart_fpga`: 依次执行 `enter_standby` 和 `exit_standby` 流程.
- 状态切换在 updater 后台异步执行. 命令立即返回 `state` 为
  `entering_standby`, `exiting_standby` 或 `restarting_fpga`; 客户端轮询
  `get_standby_status` 直到 `state` 变为 `running`, `standby` 或 `error`.
- 已处于 `running` 时调用 `exit_standby`, 或已处于 `standby` 时调用
  `enter_standby`, 直接返回 `ok:true`, 不启动状态切换.
- 状态切换进行中再次发送待机命令返回错误 `5` (BUSY). token 缺失或错误返回错误
  `7` (UNAUTHORIZED). 服务器升级进行中待机命令返回错误 `8` (UPDATING),
  待机切换进行中 `update_prepare` 返回错误 `5`.
- 两次进入待机 (`enter_standby` 或 `restart_fpga` 的进入待机阶段) 的最小间隔为
  `60` 秒, 可通过 `configs/server_config.json` 的 `standby-min-interval-sec`
  配置, 小于 `60` 的值会被提升为 `60`. 冷却期内请求进入待机返回错误 `5` 并附带
  状态字段和 `retry_after_sec`. `enter_standby` 后可立即调用 `exit_standby`;
  下一次 `enter_standby`/`restart_fpga` 仍按上一次进入待机完成时间计算间隔.

### 4.3 设备与平台要求

- 板子启动时必须保证 FPGA 电源可用: 设备树需要为 GPIO0_A5 配置 pinctrl
  下拉, 提供 `fpga-power` GPIO/leds 节点并设置 `default-state = "on"`,
  同时 PCIe host 需要正常枚举.
- 待机控制不能恢复开机阶段已失败的 `rk-pcie` host 初始化; 该情况仍需重启板子.
- 板端底层脚本:
  `sudo bash scripts/runtime/beamedge_fpga_standby.sh enter|exit|status`.
  `60` 秒冷却由 updater 协议管理器强制执行; 该手动脚本仅用于维护.

## 5. 相关文件

| 路径 | 作用 |
| :--- | :--- |
| `scripts/runtime/runtime/beamedge_power_mode.sh` | 低功耗服务配置与 developer 恢复脚本 |
| `scripts/runtime/runtime/beamedge_fpga_standby.sh` | FPGA/SoC 待机进入/退出/状态底层脚本 |
| `server/update/fpga_standby_manager.*` | 待机异步状态机与 60 秒间隔保护 |
| `server/server_core.cpp` | `set_power_mode` 和 `get_status` 运行模式字段 |
| `core/config.h` | 运行模式默认档位和轮询上限 |
| `configs/server_config.json` | `standby-min-interval-sec` |
