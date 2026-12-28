# 服务器更新流程

本文描述 BeamEdge 服务器运行时的完整更新流程: 服务器升级/降级, RKNN 模型上传和
阵列/FIR 配置更新. 具体帧格式与命令参数见 [通信协议](protocol_cmd_cn.md).

## 1. 概述

| 流程 | 传输方式 | 修改内容 | 生效时间 |
| :--- | :--- | :--- | :--- |
| 服务器升级/降级 | `8081` 端口 (数据) + `8080` 端口 (控制) | `server`, `version.json`, updater 文件 (`scripts/update/apply_update.sh`, `scripts/update/beamedge-update-tool`), `scripts/runtime/run_server.sh`, `scripts/runtime/beamedge_power_mode.sh`, `scripts/runtime/beamedge_fpga_standby.sh`, `xdma.ko`, `fftw3/`, `rknpu2/`, 以及部分更新的 `configs/array_config.json` (包内 `format`/`info`, 保留板端 `array` 几何) (force 模式还包括 `configs/hardware/fpga_config.json`; systemd 模式下内容变化时刷新 `/etc/systemd/system/beamedge-server.service`) | 立即生效 (服务器重启) |
| 模型更新 | `8080` 端口控制命令 + `MODEL_DATA` | 配置的 RKNN 模型文件 | 服务器重启后 |
| 阵列/FIR 配置更新 | `8080` 端口控制命令 | `configs/array_config.json`, `configs/fir_config.json` (`length`) | 服务器重启后 |

服务器升级/降级不会替换 model 或其他配置; `configs/array_config.json` 会部分更新
(替换包内 `beam_forming_array.format` 和 `info` 部分, 保留板端 `beam_forming_array.array`
阵列几何参数), 硬件配置只在 force 模式下替换.
systemd 服务单元 `/etc/systemd/system/beamedge-server.service` 由随包分发的
`scripts/setup/install_server_service.sh` 按模板
`scripts/setup/beamedge-server.service.template` 在板端生成. 在线升级时, 在
systemd 模式下如果模板渲染结果与板端现有服务单元不同, 升级流程会备份已安装服务单元,
原子替换服务单元并执行 `systemctl daemon-reload`; 内容相同则跳过. 升级流程不执行
`systemctl enable/disable`, 也不修改 `beamedge-server.service.d/` 下的 drop-in.
服务单元文件本身不在升级包内, 发布包是完整的 `beamedge/` 运行目录,
因此同一个压缩包也可用于全新部署.

涉及组件:

- 独立进程 `beamedge-updater` 和 `beamedge-updater.service` 在
  `configs/server_config.json` 中 `update-port > 0` 且 `update-token` 非空时
  占用 `8081` 端口, 与 `server` 进程和 `beamedge-server.service` 分离.
- `server/update/update_manager.*` 将升级包暂存到
  `beamedge/.update/package.tar.gz`, 并维护 `beamedge/update_state.json`.
- `beamedge/scripts/update/apply_update.sh` 负责校验, 安装, 重启和回滚
  `beamedge-updater` 与 `server`.
- `beamedge/scripts/update/beamedge-update-tool` 是脚本调用的 C++ 辅助工具, 负责
  SHA-256, JSON 读写与比较, 版本/配置校验和端口查询.

## 2. 服务器升级/降级流程

### 2.1 在 8081 端口准备

1. 客户端获取 `BeamEdge-Server-<version>-aarch64.tar.gz` 以及
   `SHA256SUMS.txt` 中对应的 SHA-256.
2. 客户端在升级端口 `8081` (默认) 发送 `CONTROL_REQUEST` `update_prepare`,
   参数 `{"token":"<update-token>"}` (可选 `force`).
3. 升级进程校验静态 token, 清除暂存文件, 将 `state: "prepared"` 写入
   `update_state.json`, 并返回 `update_port`, `current_version` 和
   `max_chunk_bytes` (1 MB). 上传期间波束形成器保持运行; 应用阶段才停止并重启
   updater 和 server. 控制端口 `8080` 不处理服务器升级命令.
4. 上传/应用期间升级控制请求和状态均在 `8081` 提供; 除 `applying` 阶段外允许
   `update_cancel`.

### 2.2 在 8081 端口上传

`8081` 端口帧格式与 40 字节控制帧头相同.

1. 连接升级端口并发送 `UPDATE_HELLO`:
   `{"token":"...","size":"<bytes>","sha256":"<64 hex>"}`.
2. 服务器校验 token, 大小和 SHA-256 格式, 打开暂存文件并回复
   `UPDATE_READY`: `{"ok":true,"resume_offset":"<n>","chunk_size":"<n>"}`.
3. 客户端从 `resume_offset` 开始发送 `UPDATE_CHUNK` 帧.
   `header.sequence` 必须等于已接收字节数; 每个分块不能超过剩余包大小和帧
   payload 上限. 服务器每收到一个分块回复
   `UPDATE_ACK {"ok":true,"received":"<n>"}`.
4. 如果连接中断, 重新连接并发送相同的 `UPDATE_HELLO`; 当 `sha256` 和 `size`
   与暂存元数据一致时, `UPDATE_READY.resume_offset` 返回已保存字节数, 从断点
   继续上传.
5. 发送完最后一个字节后发送 `UPDATE_FINISH {"token":"..."}`.

### 2.3 服务端校验

收到 `UPDATE_FINISH` 后服务器进入 `verifying`, 执行:

```bash
bash ./scripts/update/apply_update.sh --verify \
  --package .update/package.tar.gz --sha256 <sha256>
```

辅助工具和脚本依次校验:

1. **SHA-256**: 接收到的 tar 包与 `UPDATE_HELLO` 中声明的值一致.
2. **压缩包安全**: 所有条目都在 `beamedge/` 下, 不含通过 `..` 逃逸的路径, 且
   包含 `beamedge/server`, `beamedge/version.json`,
   `beamedge/scripts/update/apply_update.sh`,
   `beamedge/scripts/update/beamedge-update-tool`,
   `beamedge/scripts/runtime/run_server.sh`,
   `beamedge/scripts/runtime/beamedge_power_mode.sh`,
   `beamedge/scripts/runtime/beamedge_fpga_standby.sh`,
   `beamedge/scripts/setup/beamedge-server.service.template`,
   `beamedge/xdma.ko`, 以及 `beamedge/fftw3/` 和 `beamedge/rknpu2/` 下的文件.
3. **版本信息**: `beamedge/version.json` 是合法 JSON, 包含可解析的 `version`,
   `arch == "aarch64"`, 以及 `kernel_vermagic`.
4. **平台兼容**: `arch` 与已安装版本一致; `kernel_vermagic` 与已安装值一致
   (优先取已安装 `version.json`, 缺失时从 `xdma.ko` 提取).
5. **硬件配置兼容**: 只校验 `configs/hardware/fpga_config.json`. 板端文件与
   包内文件都通过 nlohmann/json 解析后按键值语义比较, 忽略空白, 换行, 缩进
   格式和对象 key 顺序; 文件缺失, 非法或键值不一致会同时拒绝升级和降级,
   除非 `update_prepare` 带 `force` 参数. force 模式下包内配置仍会校验为合法
   JSON, 并在应用阶段安装. 其他配置文件属于软件侧配置, 不参与校验, 升级时
   也不会被替换.

校验失败时服务器写入 `state: "failed"` 和错误信息, 返回
`UPDATE_RESULT {"ok":false,...}`. 客户端可调用 `update_cancel`, 或修复后重新
`update_prepare` 再发送.

### 2.4 安装, 重启与回滚

校验通过后服务器设置 `state: "applying"`, 返回
`UPDATE_RESULT {"ok":true,"state":"applying",...}`, 然后后台启动
`apply_update.sh --apply`. 服务由 systemd 管理时, apply 脚本作为独立临时
systemd 单元启动, 避免停止 `beamedge-server.service` 和
`beamedge-updater.service` 时被一起终止; 手动模式使用 `setsid`/`nohup`.
apply 脚本停止旧的 server 和 updater. 步骤:

1. 再次校验升级包, 然后解压并校验包内 updater 文件
   (`beamedge/scripts/update/apply_update.sh` 和
   `beamedge/scripts/update/beamedge-update-tool`). 如果其中任一文件与板端已安装版本
   不同, 则使用包内 helper 重新执行包内 `apply_update.sh`, 使包内 updater 逻辑
   (包括 array config merge) 在本次升级立即生效. 实际执行本次升级的 updater 再持有排他锁
   (`.update/lock`), 防止并发升级.
2. 判断重启模式:
   - **systemd 模式**: `beamedge-server.service` 或 `beamedge-updater.service`
     处于活动状态, 使用 `systemctl stop/start` 和 `systemctl is-active`.
   - **手动模式**: 通过 `/run/beamedge.pid`, `/run/beamedge-updater.pid` 或匹配
     进程启停, 并使用 `run_server.sh` / `run_updater.sh` (setsid/nohup) 重启,
     日志写入 `.update/server.log` / `.update/updater.log`.
3. 从包中解压 `beamedge/server`, `beamedge/beamedge-updater`,
   `beamedge/version.json`, `beamedge/configs/array_config.json`, updater 文件,
   `scripts/runtime/run_server.sh`, `run_updater.sh`, `beamedge_power_mode.sh`, `beamedge_fpga_standby.sh`, 两个服务单元模板,
   `xdma.ko`, `fftw3/` 和 `rknpu2/`; force 模式还会解压
   `beamedge/configs/hardware/fpga_config.json`. 合并生成目标 `array_config.json`.
   备份当前二进制, 脚本, 配置, 库以及发生变化的服务单元到
   `.update/backup-<timestamp>-<from_version>.bak/`. 校验脚本语法, helper/updater
   的 `--help` 以及两个服务模板渲染结果. 当前正在执行的 apply 脚本后续操作使用备份目录中的 helper,
   避免替换 helper 影响本次事务. 解压后校验 `run_server.sh`/`run_updater.sh`/`beamedge_power_mode.sh`/`beamedge_fpga_standby.sh` 的 bash 语法和 helper
   可执行, 并校验服务单元模板能正常渲染.
4. 停止正在运行的 server 和 updater.
5. 原子替换两个二进制, `beamedge/version.json`, updater 文件和脚本,
   `scripts/runtime/run_server.sh`, `run_updater.sh`, `beamedge_power_mode.sh`, `beamedge_fpga_standby.sh`, `xdma.ko`, `fftw3/`,
   `rknpu2/` 和合并后的 `configs/array_config.json` (force 模式还包括
   `configs/hardware/fpga_config.json`; 文件先写到 `.update/` 下的临时文件再 `mv`,
   目录先完整复制到临时目录再替换).
6. systemd 模式下原子替换发生变化的 `beamedge-server.service` /
   `beamedge-updater.service`, 执行 `systemctl daemon-reload`; 安装或首次引入
   updater 时启用 `beamedge-updater.service`; 不改动 drop-in.
7. force 模式下如果未枚举到 Xilinx PCIe 设备, 启动服务器前尝试
   `echo 1 > /sys/bus/pci/rescan`.
8. 启动 updater 和 server, 最多等待 30 秒直到两个服务/PID 存活且控制端口
   (`8080`) 与升级端口 (`8081`) 都可建立 TCP 连接; 随后要求两个主 PID 在稳定
   窗口 (默认 5 秒, 可用 `BEAMEDGE_HEALTH_STABILITY_SECONDS` 调整) 内保持不变并
   持续健康, 用于捕获"先监听后崩溃"的程序.
9. 成功后写入 `state: "success"`, 删除暂存的升级包和元数据, 清理临时文件, 并在
   `.update/` 下只保留最近的两个 `.bak` 备份目录.
10. 健康检查失败 (或替换失败) 时, 普通模式恢复备份的 server/updater 二进制,
    文件和服务单元并再次执行 `systemctl daemon-reload`, 重启备份服务, 写入
    `state: "rolled_back"` (若备份版本也无法启动则为 `failed`). 从没有独立 updater
    的旧版本升级时会安装 updater; 回滚时停止并移除它, 恢复旧 server 内置升级监听.
    force 模式保留已安装文件; 如果 PCIe 仍无法枚举或健康检查失败, 写入
    `state: "success"` 和重启提示, 并在 `beamedge-server.service` 已启用时重启系统.

### 2.5 查询状态

触发升级后重新连接 `8081` 端口, 周期发送 `update_status` 控制请求 (无需 token)
直到进入终态. 返回字段包括 `state`, `from_version`, `to_version`,
`current_version`, `message` 和 `updated_at`. `ack.server_version` 与
`get_status.server_version` 表示当前运行版本.

### 2.6 状态机

| 状态 | 含义 |
| :--- | :--- |
| `idle` | 无升级进行中 |
| `prepared` | 升级已准备, 等待在 `8081` 端口上传 |
| `receiving` | 正在接收或续传升级包分块 |
| `verifying` | 正在执行 SHA-256, 压缩包, 版本和硬件配置校验 |
| `applying` | apply 脚本已启动, 正在停止/替换/重启 updater 和 server |
| `success` | 更新后的 updater 和 server 启动并通过稳定窗口健康检查 |
| `failed` | 准备, 上传或校验失败 |
| `rolled_back` | 更新后的服务器健康检查失败或替换失败, 已恢复备份版本 |

`update_state.json` 会跨重启保留, 因此重启后的 updater 也能通过 `update_status`
读到状态. 状态文件包含 `state`, `from_version`, `to_version`, `message` 和
`updated_at`.

## 3. `beamedge/version.json`

发布包在 `beamedge/` 根目录包含 `version.json`:

```json
{
    "name": "beamedge-server",
    "version": "1.0.0",
    "arch": "aarch64",
    "protocol_version": 1,
    "kernel_vermagic": "4.19.232 SMP mod_unload aarch64"
}
```

- `version` 是包版本 (由根目录 `VERSION` 文件生成), 用于 `ack` 和
  `get_status` 上报.
- `arch` 必须与已安装架构一致 (`aarch64`).
- `kernel_vermagic` 必须与已安装 `xdma.ko` / 已安装 `version.json` 一致.
- `server` 启动时读取 `./version.json`; 文件缺失时 `server_version` 为
  `unknown`.

## 4. 模型更新流程 (端口 8080)

模型更新是 `8080` 端口上的控制命令, 独立于服务器升级, 要求 `params.token`.

1. `model_update_begin`, 参数
   `{"token":"...","size":"<bytes>","sha256":"<64 hex>"}`. 大小必须非零且
   不超过 256 MiB. 服务器在 `configs/rknn_config.json` 配置的模型路径
   (`rknn-model.path`) 旁创建 `<model_path>.tmp`, 返回
   `"restart_required":"1"`.
2. 在同一连接上发送一个或多个二进制 `MODEL_DATA` 帧 (类型 `0x0006`),
   总字节数必须等于 `size`; 超出声明大小或没有活动上传时发送数据会关闭连接.
3. `model_update_end`, 参数 `{"token":"..."}`: 校验接收大小和 SHA-256, 原子
   重命名临时文件覆盖模型路径, 返回
   `{"model_path":"...","restart_required":"1"}`.
4. `model_update_abort`, 参数 `{"token":"..."}`: 取消上传并删除临时文件.

上传的模型在服务器重启后生效.

## 5. 阵列与 FIR 配置流程 (端口 8080)

这些配置文件是板端持久化数据, 作为控制命令处理, 不参与升级包替换; 修改在下次
服务器启动时生效, 不会重启正在运行的波束形成器.

### 5.1 阵列配置

- `get_array_config` 在 `params.array_config` 中返回当前保存的 JSON; 服务器
  升级进行中仍允许调用.
- `set_array_config` 接收 `params.array_config` 完整 JSON 对象, 使用与启动时
  相同的 `BeamFormingArray` 规则校验, 然后原子写入 `configs/array_config.json`
  (临时文件 + rename), 返回 `{"effective":"next_start"}`.

### 5.2 FIR 配置

`fir_config.json` 保存 `length`, `minimum-length` 和 `description`;
`length` 可由客户端配置. `ack.params.limits` 返回当前 FIR 长度和范围
(`fir_length`, `fir_min_length`, `fir_max_length`).

- `set_fir_config` 接收 `{"length":"<n>"}` (或
  `{"fir_config":{"length":"<n>"}}`). 长度必须是 2 的幂且位于
  `[minimum-length, fir_max_length]` 内; 当前硬件下合法值为
  16, 32, 64, 128, 256, 512. 服务端只修改 `length`, 保留其他字段, 并原子写入
  `configs/fir_config.json`, 返回 `length` 和 `{"effective":"next_start"}`.
  服务器启动加载文件时也执行同样的 2 的幂校验.

## 6. 安全说明

- 认证使用 `configs/server_config.json` 中的静态 token (`update-token`),
  服务器升级, 模型更新以及 `update_prepare` / `update_cancel` 共用. 发布包
  默认 token 为 `beamedge-update`, 部署前请在板端和客户端修改. token 为空时
  独立升级服务无法启动, 升级命令不可用.
- 完整性只使用 SHA-256, 不加密也不使用包签名; 客户端在 `UPDATE_HELLO` 中
  传入期望校验值 (来自 `SHA256SUMS.txt`), 服务器/升级脚本在安装前校验.
- token 缺失或错误返回错误码 `7` (`unauthorized`); 升级进行中被阻止的命令
  返回错误码 `8` (`updating`).

## 7. 相关文件

| 路径 | 作用 |
| :--- | :--- |
| `configs/server_config.json` | 控制端口 `port`, 升级端口 `update-port`, `update-token`, `standby-min-interval-sec` |
| `configs/hardware/fpga_config.json` | 升级时校验的硬件配置 |
| `configs/array_config.json` | 可通过控制指令更新的阵列几何 |
| `configs/fir_config.json` | 可通过控制指令更新的 FIR 长度 (2 的幂) |
| `configs/rknn_config.json` | 模型更新使用的模型路径 |
| `server/update/updater_main.cpp` | 独立升级进程 (`beamedge-updater`) 入口 |
| `server/update/update_manager.*` | 上传暂存, 续传与状态机 |
| `server/update/update_server.*` | `8081` 端口升级控制, 上传与 FPGA 待机协议服务 |
| `server/update/fpga_standby_manager.*` | FPGA 待机异步状态机与 60 秒进入待机间隔保护 |
| `server/update/sha256.*` | SHA-256 实现 |
| `server/server_core.cpp` | 波束形成服务器控制命令 (端口 8080) |
| `scripts/runtime/update/apply_update.sh` | server + updater 校验, 安装与回滚编排脚本 |
| `scripts/runtime/runtime/run_updater.sh` | 手动/systemd 升级服务启动脚本 |
| `scripts/runtime/runtime/beamedge_power_mode.sh` | 板端低功耗 / 开发者服务配置脚本 |
| `scripts/runtime/runtime/beamedge_fpga_standby.sh` | FPGA 待机进入/退出, PCIe 重扫与服务器重启底层脚本 |
| `tools/update-tool/` | C++ 辅助工具, 拆分为 CLI/package/file/version/state 模块 (`verify-sha256`, `verify-package`, `merge-array-config`, `write-state`, `get-version`, `get-port`, `get-update-port`); 共享 `tools/common/arg_parser.*` |
| `beamedge/version.json` | 发布包内的版本信息 |
| `beamedge/update_state.json` | 板端持久化的升级状态 |
| `docs/protocol_cmd_cn.md` | 线协议与命令参考 |
