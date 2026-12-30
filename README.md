# <img src="docs/logo_silver.svg" alt="BeamEdge logo" width="24" height="24" /> BeamEdge Board-side Server

**Integrated Acoustic Beamforming & Recognition Platform - Board-side Server**

<img src="https://img.shields.io/badge/C%2B%2B-17-00599C.svg?style=flat-square" alt="C++17" /> <img src="https://img.shields.io/badge/CMake-%E2%89%A5%203.10-064F8C.svg?style=flat-square" alt="CMake >= 3.10" /> <img src="https://img.shields.io/badge/platform-Linux%20%7C%20ARM64-lightgrey.svg?style=flat-square" alt="Platform" />

<b>English</b> &nbsp;|&nbsp; <a href="./docs/README_cn.md">简体中文</a>

BeamEdge Board-side Server is the Linux server component of the BeamEdge acoustic beamforming and recognition platform, designed for acoustic fault localization and recognition applications, running on an **RK3568 (ARM64)** SoC with an on-board **XC7A100T (Artix-7) FPGA**:

- **FPGA data path** - acquisition, pre-delay, FIR filtering and DMA over **XDMA**.
- **RK3568 processing** - spatial covariance estimation, beamforming weights and FIR coefficients, and **RKNN NPU** fault inference.
- **Network service** - a single TCP port for control messages and beamforming, scan and inference data.

<div align="center">
  <img src="./docs/server_structure.png" alt="BeamEdge board-side server architecture" width="750" />
</div>

Related project: [beamedge](https://github.com/ShixuanLiu9527/beamedge.git)

## Features

- **FPGA data acquisition** - AXI-Lite register access and AXI-Stream/DDR transfers over XDMA.
- **Broadband beamforming**
  - pluggable `CBF`, `MVDR` and `DCRCB` algorithms behind a persistent `BeamFormingEngine`, plus a `no_bf` pass-through that bypasses the weight solve and outputs a selectable raw ADC channel (default `A1`/channel 0);
  - the engine owns the array, signal history, covariance matrices, scan state and FIR filter bank;
  - switching algorithms keeps the covariance matrix warm and preserves the converged estimate without restarting the snapshot count;
  - array geometry is loaded from JSON and normalized to ADC channel order (`A1`-`A8`, `B1`-`B8`).
- **FIR filter bank** - expected frequency response synthesized from the beamforming weights with FFTW3, converted to FIR coefficients and issued to the FPGA.
- **Scan mode** - CBF power-map calculation with rate-limited scan updates and normalized scan-frame publication.
- **Beamforming simulation** - an offline Python model of the covariance, weight, pre-delay/FIR and scan chain with reference figures ([bf-sim](tools/bf-sim/README.md)).
- **Fault detection and recognition** - feature extraction, RKNN NPU inference and post-processing.
- **Network service** - single TCP port with framed JSON control messages and binary data streams for beamforming results, scan maps and inference tensors; bounded queues and drop policies protect the real-time path.
- **Microphone health check** - once at startup before worker threads start, samples 5 consecutive non-overlapping CBUF blocks, computes each channel's mean and standard deviation, and reports bad channels through `get_mic_health` and `get_status`; the result is also written to `logs/mic_health.json`.
- **Running modes** - `set_power_mode` selects the running-mode performance profile `performance`, `balanced` or `low_power` to adjust active CBUF polling, scan-update and inference-trigger rates without restarting; these profiles keep the FPGA powered and running, and without a client the acquisition/DSP workers and FPGA IPs suspend automatically.
- **FPGA standby mode** - the always-on updater on port `8081` exposes `get_standby_status`, `enter_standby`, `exit_standby` and `restart_fpga` to safely power off the FPGA/sampling board through the `fpga-power` GPIO, re-enumerate PCIe, reload `xdma` and restart the server on exit; standby also caps CPU frequency, pins DMC low, powers down the NPU, disables HDMI and unloads WiFi/Bluetooth modules; CPU/DMC/NPU are restored on exit while WiFi/Bluetooth and HDMI remain disabled until explicitly enabled in developer mode. Consecutive standby entries are separated by at least 60 seconds.
- **Debugging tools** - `fpga_tool` for register/memory access, plus a host-buildable mock server and network test suite.

## Architecture

| Layer | Responsibility |
| :--- | :--- |
| FPGA (`XC7A100T`) | ADC acquisition, pre-delay, FIR filter bank, DMA buffers |
| XDMA driver | PCIe enumeration, AXI-Lite/stream access, interrupt delivery |
| BeamEdge board-side server (`RK3568`) | Signal processing, beamforming, inference, TCP service |
| Network clients | Control commands and binary telemetry consumers |

Processing pipeline:

1. **Acquisition** - the circular-buffer thread reads a fixed-size multi-channel frame from the FPGA and converts it to `MultiSignal` (16 ADC channels).
2. **Beamforming** - `BeamFormingEngine` ingests the frame, updates the spatial covariance matrix, computes per-frequency weights and snapshots the expected FIR response; a dedicated FIR worker solves coefficients asynchronously from the latest pending job.
3. **Hardware feedback** - pre-delay values and FIR coefficients are written back to the FPGA, with FIR solve/upload decoupled from weight calculation.
4. **Inference** - beamformed result frames feed the feature extractor and RKNN model; tensors are published when ready and rate-limited.
5. **Scan** - when enabled, CBF power maps are computed from spectrum snapshots and streamed at a limited rate.
6. **Networking** - control requests and binary data frames are multiplexed over a single TCP session.

When no control client is connected, acquisition and DSP workers suspend
automatically and the FPGA ADC/CBUF/predelay/FIR/DMA IPs are parked in an idle
low-power state; both resume when a client connects.

## Requirements

- **Target**: Linux on RK3568 (ARM64), kernel sources and build environment for the XDMA driver.
- **Host**: Linux x86_64 with CMake **>= 3.10** and a C++17-capable aarch64 cross toolchain.
- **Dependencies**: Asio, Eigen, FFTW3, nlohmann/json, RKNN Runtime and spdlog are vendored under `3rdparty/`; no system installation is required.
- **Hardware**: XC7A100T FPGA with the BeamEdge bitstream, XDMA-capable PCIe link and a network interface for clients.

## Build and Release

> [!NOTE]
> Local builds are intended for development and debugging. For production or
> board deployment, use the official release package.

Official releases are built automatically from `v*` tags and published on
[GitHub Releases](https://github.com/ShixuanLiu9527/beamedge-server/releases).
Local builds compile the XDMA module against the target kernel; release packages
use the prebuilt `.github/prebuilt/xdma.ko` and the same userspace build scripts.
Pre-checkin runs on demand: comment `precheckin` on the pull request or run
`./precheckin.sh`. It builds without packaging by default; add `--package` to
create the release tarball. The latest commit must pass the `Pre-checkin`
check before merging.

### Local Build

1. Set the compiler paths in [`cmake/rk3568_toolchain.cmake`](./cmake/rk3568_toolchain.cmake).
2. Set `XDMA_ARCH`, `XDMA_CROSS_COMPILE` and `XDMA_KERNEL_DIR` in [`build.sh`](./build.sh).
3. Build:

```bash
sudo bash ./build.sh --all       # XDMA driver + server + FPGA tool
sudo bash ./build.sh --xdma      # driver only
sudo bash ./build.sh --server    # server + FPGA tool only
```

Other commands: `--clean-all`, `--clean-xdma`, `--clean-server` and `--help`.

Artifacts are written to `build/` (`server`, `tools/fpga-cli/fpga_tool`, `xdma/xdma.ko`, `3rdparty/fftw3/`, `scripts/`) and to `<repo>/beamedge/`. `build.sh` only orchestrates [`scripts/build/`](./scripts/build/), [`scripts/prepare/`](./scripts/prepare/) and [`scripts/runtime/`](./scripts/runtime/). See [Build & Usage](docs/build_and_usage.md) for a complete walkthrough.

### Release Package

Pushing a `v*` tag starts [`.github/workflows/server-release.yml`](.github/workflows/server-release.yml), which verifies the tag and release notes, cross-compiles the server, stages `beamedge/` with the prebuilt XDMA module, and publishes the following files on the [GitHub Releases page](https://github.com/ShixuanLiu9527/beamedge-server/releases):

- `BeamEdge-Server-<version>-aarch64.tar.gz` - runtime package whose `beamedge/` tree matches the local build output.
- `SHA256SUMS.txt` - SHA-256 checksum of the archive.

Create and push a release tag:

```bash
bash ./release.sh v1.0.0
```

Reproduce the release package on the local VM (uses the prebuilt module and the same staging scripts):

```bash
bash ./scripts/package_release.sh
```

> [!TIP]
> Trigger Pre-checkin with `precheckin --package` to build the server and upload the release tarball as a workflow artifact.

See [Build Pipeline](docs/build_pipeline.md) for the complete script call graph, toolchain differences and compatibility checks.

## Deployment

```bash
sudo bash ./scripts/prepare/create_run_dir.sh  # generate beamedge/ runtime directory
# place the model at beamedge/model/model.rknn
cd beamedge/
sudo bash ./scripts/setup/setup_all.sh         # one-key: static IP + DHCP + boot services
# or start manually:
# sudo bash ./scripts/runtime/run_server.sh
```

`create_run_dir.sh` writes the runtime directory to `<repo>/beamedge/` (git-ignored) and packages the server, `version.json`, `xdma.ko`, FFTW/RKNN libraries, configs and `scripts/` into it. The model path is configured in `configs/rknn_config.json`. `scripts/runtime/run_server.sh` loads `xdma.ko`, sets `LD_LIBRARY_PATH`, and passes the seven configuration files to the server; it also applies the low-power service profile through `scripts/runtime/beamedge_power_mode.sh`. The `low` profile stops, disables and masks all non-server services (desktop, wireless, printing, SSH, cron, syslog, NTP, snapd, unattended/apt timers, etc.), unloads the WiFi/Bluetooth modules and disables HDMI. Developers can temporarily load the WiFi/Bluetooth modules and restore selected services with `sudo bash ./scripts/runtime/beamedge_power_mode.sh developer [target...]` and inspect state with the `status` mode. `scripts/runtime/beamedge_fpga_standby.sh enter|exit|status` provides the low-level FPGA standby/rescan/restart sequence used by the updater.

`scripts/setup/setup_all.sh` performs plug-and-play board provisioning (static IP + dnsmasq DHCP + boot services); `build/scripts/` also contains the categorized board scripts for manual use. Board scripts are grouped under `beamedge/scripts/{runtime,setup,debug,update}/`.

The runtime configuration files are:

| File | Purpose |
| :--- | :--- |
| `configs/hardware/fpga_config.json` | FPGA bus addresses, DMA and register layout |
| `server_config.json` | TCP port, payload limit, queue depths, update port, update token and standby-entry interval |
| `array_config.json` | Microphone array geometry, ADC channel assignment, ribbon mirror flag and SPL calibration |
| `fir_config.json` | FIR filter parameters (power-of-two `length` configurable via `set_fir_config`) |
| `rknn_config.json` | Inference frequency range, frame time and model path |
| `hybrid_override_config.json` (optional) | Optional board-specific overrides for hybrid beamformer defaults (defaults are built into the server) |
| `logger_config.json` | Log output directories |

## Network Protocol

The server uses a framed TCP protocol: JSON control commands and binary data streams on port `8080` (default), plus an update and FPGA standby control protocol on port `8081` (default) with SHA-256 verification. See [Protocol](docs/protocol_cmd.md) for the complete command set, error codes and payload layouts, and [Power Management](docs/power_management.md) for running modes, the low-power service profile and FPGA/SoC standby mode.

## FPGA Debug Tool

Mount the XDMA driver and use `fpga_tool` to read/write FPGA registers and memory:

```bash
sudo bash ./scripts/debug/mount_xdma.sh
```

See [FPGA Tool Usage](docs/ug-fpga-tool.md) for details.

## Documentation

- [Build and Usage Guide](docs/build_and_usage.md)
- [Build Pipeline](docs/build_pipeline.md) - local build and GitHub release flows.
- [Update Flow](docs/update_flow.md) - server update, model upload and array config flows.
- [Network Protocol](docs/protocol_cmd.md)
- [Power Management](docs/power_management.md) - running modes, low-power service profile and FPGA/SoC standby mode.
- [ADC Voltage to SPL](docs/adc_voltage_to_spl.md)
- [FPGA Tool Manual](docs/ug-fpga-tool.md)
- [Beamforming Simulation](tools/bf-sim/README.md) - Python model, formulas and result figures.

---

_Shixuan Liu 2025_
