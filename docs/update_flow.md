# Server Update Flow

This document describes the end-to-end runtime update flows of BeamEdge server:
server upgrade/downgrade, RKNN model upload and array/FIR configuration update.
Exact frame layouts and command schemas are defined in
[Network Protocol](protocol_cmd.md).

## 1. Overview

| Flow | Transport | What changes | When effective |
| :--- | :--- | :--- | :--- |
| Server upgrade/downgrade | Port `8081` (data) + `8080` (control) | `server`, `version.json`, updater files (`scripts/update/apply_update.sh`, `scripts/update/beamedge-update-tool`), `scripts/runtime/run_server.sh`, `scripts/runtime/beamedge_power_mode.sh`, `scripts/runtime/beamedge_fpga_standby.sh`, `xdma.ko`, `fftw3/`, `rknpu2/`, and a partial `configs/array_config.json` (package `format`/`info`, preserved `array` geometry) (and `configs/hardware/fpga_config.json` in force mode; in systemd mode `/etc/systemd/system/beamedge-server.service` is refreshed when its content changes) | Immediately (server restarts) |
| Model update | Port `8080` control + `MODEL_DATA` | Configured RKNN model file | After server restart |
| Array / FIR config update | Port `8080` control | `configs/array_config.json`, `configs/fir_config.json` (`length`) | After server restart |

The server upgrade/downgrade flow never replaces the model or other configs;
during an update, the package `beam_forming_array.format` and
`beam_forming_array.info` sections replace the installed sections while the installed
`beam_forming_array.array` geometry is preserved, and the hardware config is only replaced in force mode. The systemd unit
`/etc/systemd/system/beamedge-server.service` is generated on the board by
`scripts/setup/install_server_service.sh` from the packaged template
`scripts/setup/beamedge-server.service.template`. During an online update in
systemd mode, if the rendered template differs from the installed unit, the
updater backs up the installed unit, atomically replaces it and runs
`systemctl daemon-reload`; if the content is identical it is skipped. The
update flow does not run `systemctl enable/disable` and does not modify
drop-ins under `beamedge-server.service.d/`. The unit file itself is not in
the package. The release tarball is a complete `beamedge/` runtime
tree, so the same archive can also be used for a fresh installation.

Components involved:

- The standalone `beamedge-updater` process and `beamedge-updater.service` own
  port `8081` when `update-port > 0` and `update-token` is non-empty in
  `configs/server_config.json`; they are independent from the `server` process
  and `beamedge-server.service`.
- `server/update/update_manager.*` receives the package into
  `beamedge/.update/package.tar.gz` and tracks `beamedge/update_state.json`.
- `beamedge/scripts/update/apply_update.sh` verifies, installs, restarts and
  rolls back both `beamedge-updater` and `server`.
- `beamedge/scripts/update/beamedge-update-tool` is the C++ helper used by the
  script for SHA-256, JSON parsing/writing, version/config checks and port
  lookup.

## 2. Server Upgrade / Downgrade Flow

### 2.1 Prepare on port 8081

1. The client obtains `BeamEdge-Server-<version>-aarch64.tar.gz` and the matching
   SHA-256 from `SHA256SUMS.txt`.
2. The client sends a `CONTROL_REQUEST` for `update_prepare` on the updater port
   `8081` (default) with `{"token":"<update-token>"}` (optional `force`).
3. The updater checks the static token, clears staging files, writes
   `state: "prepared"` to `update_state.json`, and replies with `update_port`,
   `current_version` and `max_chunk_bytes` (1 MB). The beamformer keeps running
   during upload; the apply step stops and restarts both services. Port `8080`
   does not handle server update commands.
4. While an upload/apply is active, update control requests and status are
   available on port `8081`; `update_cancel` is allowed except while applying.

### 2.2 Upload on port 8081

Frames on port `8081` use the same 40-byte header as the control port.

1. Connect to the update port and send `UPDATE_HELLO`:
   `{"token":"...","size":"<bytes>","sha256":"<64 hex>"}`.
2. The server validates token, size and SHA-256 format, opens the staging file
   and replies `UPDATE_READY`:
   `{"ok":true,"resume_offset":"<n>","chunk_size":"<n>"}`.
3. The client sends `UPDATE_CHUNK` frames starting at `resume_offset`.
   `header.sequence` must equal the byte offset already received; each chunk
   must not exceed the remaining package size or the frame payload limit. The
   server replies `UPDATE_ACK {"ok":true,"received":"<n>"}` after each chunk.
4. If the connection drops, reconnect and send the same `UPDATE_HELLO`. When
   `sha256` and `size` match the staged package metadata,
   `UPDATE_READY.resume_offset` returns the bytes already stored and the upload
   continues from there.
5. After the last byte, send `UPDATE_FINISH {"token":"..."}`.

### 2.3 Verification on the server

On `UPDATE_FINISH` the server enters `verifying` and runs:

```bash
bash ./scripts/update/apply_update.sh --verify \
  --package .update/package.tar.gz --sha256 <sha256>
```

The helper and script verify all of the following:

1. **SHA-256** of the received tarball matches the value announced in
   `UPDATE_HELLO`.
2. **Archive safety**: every entry is under `beamedge/`, no entry escapes with
   `..`, and `beamedge/server`, `beamedge/version.json`,
   `beamedge/scripts/update/apply_update.sh`,
   `beamedge/scripts/update/beamedge-update-tool`,
   `beamedge/scripts/runtime/run_server.sh`,
   `beamedge/scripts/runtime/beamedge_power_mode.sh`,
   `beamedge/scripts/runtime/beamedge_fpga_standby.sh`,
   `beamedge/scripts/setup/beamedge-server.service.template`,
   `beamedge/xdma.ko`, plus files under `beamedge/fftw3/` and
   `beamedge/rknpu2/` exist.
3. **Version metadata**: `beamedge/version.json` is valid JSON with parseable
   `version`, `arch == "aarch64"`, and `kernel_vermagic`.
4. **Platform compatibility**: `arch` matches the installed version, and
   `kernel_vermagic` matches the installed value (from `version.json`, or
   extracted from `xdma.ko` when the installed metadata has none).
5. **Hardware configuration compatibility**: only
   `configs/hardware/fpga_config.json` is checked. Both the installed file and
   the file inside the package are parsed as JSON with nlohmann/json and
   compared by key/value semantics. Whitespace, newlines, indentation,
   formatting and object key order are ignored; a missing, malformed or
   value-different file rejects both upgrades and downgrades, unless
   `update_prepare` was called with `force`. In force mode the package config
   is validated as JSON and is installed during apply. Other config
   files are not checked because they are software-side configuration, and
   they are not replaced by an update.

If verification fails, the server writes `state: "failed"` with the error
message and returns `UPDATE_RESULT {"ok":false,...}`. The client can call
`update_cancel` or send a corrected package after another `update_prepare`.

### 2.4 Apply, restart and rollback

If verification passes, the server sets `state: "applying"`, returns
`UPDATE_RESULT {"ok":true,"state":"applying",...}`, and starts
`apply_update.sh --apply` detached. When the services run under systemd the
apply helper is launched as a separate transient unit so stopping
`beamedge-server.service` and `beamedge-updater.service` does not kill it;
manual starts use `setsid`/`nohup`. The apply helper:

1. Re-verifies the package, then extracts and validates the package updater
   files (`beamedge/scripts/update/apply_update.sh` and
   `beamedge/scripts/update/beamedge-update-tool`). If either differs from the
   installed copy, it re-executes the package `apply_update.sh` with the
   package helper so the current transaction uses the package updater logic
   (including the array config merge). The active updater then takes an
   exclusive lock (`.update/lock`) so concurrent updates cannot run.
2. Detects the restart mode:
   - **systemd mode**: `beamedge-server.service` is active; uses
     `systemctl stop/start` and `systemctl is-active`.
   - **manual mode**: starts/stops via `/run/beamedge.pid` or a matching
     `server --server-config` process, and restarts with
     `scripts/runtime/run_server.sh` (setsid/nohup), logging to
     `.update/server.log`.
3. Extracts `beamedge/server`, `beamedge/beamedge-updater`,
   `beamedge/version.json`, `beamedge/configs/array_config.json`, the updater
   files `beamedge/scripts/update/apply_update.sh` and
   `beamedge/scripts/update/beamedge-update-tool`,
   `beamedge/scripts/runtime/run_server.sh`, `run_updater.sh`,
   `beamedge_power_mode.sh`, `beamedge_fpga_standby.sh`,
   `beamedge/scripts/setup/beamedge-server.service.template`,
   `beamedge-updater.service.template`, `xdma.ko`, `beamedge/fftw3/` and
   `beamedge/rknpu2/` from the package and, in force mode, also
   `beamedge/configs/hardware/fpga_config.json`. It prepares the merged
   `array_config.json` and backs up the current binaries, scripts, configs,
   libraries and changed service units into `.update/backup-<timestamp>-<from_version>.bak/`.
   The extracted `run_server.sh`/`run_updater.sh`/`beamedge_power_mode.sh`/`beamedge_fpga_standby.sh` are checked with `bash -n`,
   the helper and updater binary are checked by running `--help`, and both
   service templates are checked by rendering them.
4. Stops both the server and updater services/processes.
5. Atomically replaces both binaries, `version.json`, updater files, runtime
   scripts, `xdma.ko`, `fftw3/`, `rknpu2/` and the merged
   `configs/array_config.json` (and `configs/hardware/fpga_config.json` in
   force mode) using temporary files/directories in `.update/`.
6. In systemd mode, atomically replaces changed service units for
   `beamedge-server.service` and `beamedge-updater.service`, runs
   `systemctl daemon-reload`, and enables the updater service when installing
   or upgrading it. Identical units are skipped; drop-ins are not modified.
7. In force mode, if no Xilinx PCIe device is enumerated, tries
   `echo 1 > /sys/bus/pci/rescan` before starting the server.
8. Starts the updater and server, waits up to 30 seconds until both are
   alive and both the control port (`8080`) and update port (`8081`) accept TCP
   connections, then requires both main PIDs to stay alive and unchanged for a
   stability window (default 5 seconds, `BEAMEDGE_HEALTH_STABILITY_SECONDS`).
9. On success, writes `state: "success"`, removes the staged package and
   metadata, cleans up temporary files, and retains only the two most recent
   `.bak` backup directories under `.update/`.
10. On health-check failure (or replacement failure), normal mode restores the
    backed-up server and updater binaries, files and service units (reloading
    systemd), restarts the backed-up services, and writes `state: "rolled_back"`
    (or `failed` if they cannot be started). Upgrading from a release without
    the standalone updater installs it; rollback removes it and restores the
    old server's embedded update listener. Force mode keeps the installed files;
    if PCIe cannot be enumerated or health fails, it writes `state: "success"`
    with a reboot message and reboots when `beamedge-server.service` is enabled.

### 2.5 Query status

After the update is triggered, reconnect to port `8081` and send an
`update_status` control request (no token required) periodically until the
state is terminal.
The response fields are `state`, `from_version`, `to_version`,
`current_version`, `message` and `updated_at`. `ack.server_version` and
`get_status.server_version` report the running version, and
`get_status.update_state` reports the current update state.

### 2.6 Update states

| State | Meaning |
| :--- | :--- |
| `idle` | No update in progress |
| `prepared` | Update prepared; waiting for upload on port `8081` |
| `receiving` | Receiving or resuming package chunks |
| `verifying` | Running SHA-256, archive, version and hardware-config checks |
| `applying` | Updater launched; stopping/replacing/restarting server |
| `success` | Updated server started and passed the health check |
| `failed` | Preparation, upload or verification failed |
| `rolled_back` | Updated server failed health check or replacement; backed-up version restored |

`update_state.json` persists across restarts, so `update_status` can be read
from the restarted server. The state file records `state`,
`from_version`, `to_version`, `message` and `updated_at`.

## 3. `beamedge/version.json`

The release package contains `version.json` at the `beamedge/` root:

```json
{
    "name": "beamedge-server",
    "version": "1.0.0",
    "arch": "aarch64",
    "protocol_version": 1,
    "kernel_vermagic": "4.19.232 SMP mod_unload aarch64"
}
```

- `version` is the package version (generated from the root `VERSION` file),
  reported by `ack` and `get_status`.
- `arch` must match the installed architecture (`aarch64`).
- `kernel_vermagic` must match the installed `xdma.ko` /
  installed `version.json`.
- `server` reads `./version.json` on startup; if it is missing,
  `server_version` is `unknown`.

## 4. Model Update Flow (port 8080)

Model updates are control commands on port `8080`, independent of server
upgrades. They require `params.token` and are rejected while a server update
is active.

1. `model_update_begin` with `{"token":"...","size":"<bytes>","sha256":"<64 hex>"}`.
   Size must be non-zero and at most 256 MiB. The server creates
   `<model_path>.tmp` next to the model path configured in
   `configs/rknn_config.json` (`rknn-model.path`) and returns
   `"restart_required":"1"`.
2. Send one or more binary `MODEL_DATA` frames (type `0x0006`) on the same
   connection. The total number of bytes must equal `size`; exceeding the
   announced size or sending data without an active upload closes the
   connection.
3. `model_update_end` with `{"token":"..."}` checks the received size and
   SHA-256, atomically renames the temp file to the model path, and returns
   `{"model_path":"...","restart_required":"1"}`.
4. `model_update_abort` with `{"token":"..."}` cancels the upload and removes
   the temporary file.

The uploaded model takes effect after the server restarts.

## 5. Array and FIR Configuration Flows (port 8080)

These config files are persistent board data and are handled as control
commands rather than part of the update package. Changes take effect on the
next server start; the running beamformer is not restarted.

### 5.1 Array configuration

- `get_array_config` returns the current saved JSON in
  `params.array_config`. It is allowed while a server update is active.
- `set_array_config` takes the full JSON object in `params.array_config`,
  validates it with the same `BeamFormingArray` rules used at startup, then
  atomically writes `configs/array_config.json` (temp file + rename). It
  returns `{"effective":"next_start"}`.

### 5.2 FIR configuration

`fir_config.json` stores `length`, `minimum-length` and `description`; `length`
is client-configurable. `ack.params.limits` reports the current FIR length and
range (`fir_length`, `fir_min_length`, `fir_max_length`).

- `set_fir_config` accepts `{"length":"<n>"}` (or
  `{"fir_config":{"length":"<n>"}}`). The length must be a power of two within
  `[minimum-length, fir_max_length]`; with the current hardware the valid values
  are 16, 32, 64, 128, 256, 512. The server updates only `length`, preserves the
  other fields, and atomically writes `configs/fir_config.json`. It returns
  `length` and `{"effective":"next_start"}`. The same power-of-two rule is
  enforced when the server loads the file at startup.

## 6. Security Notes

- Authentication is a static token from `configs/server_config.json`
  (`update-token`), shared by server updates, model updates and
  `update_prepare` / `update_cancel`. The default in the shipped config is
  `beamedge-update`; change it on the board and in the client before deployment.
  An empty token prevents the standalone updater from starting and disables update commands.
- Integrity is SHA-256 only. The package is not encrypted or signed; the
  client supplies the expected checksum from `SHA256SUMS.txt` inside
  `UPDATE_HELLO`, and the server/upgrader verifies it before installing.
- Missing or incorrect token returns error `7` (`unauthorized`); commands
  blocked by an active update return error `8` (`updating`).

## 7. Related Files

| Path | Purpose |
| :--- | :--- |
| `configs/server_config.json` | Control `port`, `update-port`, `update-token`, `standby-min-interval-sec` |
| `configs/hardware/fpga_config.json` | Hardware-linked config checked during updates |
| `configs/array_config.json` | Runtime-updatable array geometry |
| `configs/fir_config.json` | Runtime-updatable FIR filter length (power of two) |
| `configs/rknn_config.json` | Model path for model updates |
| `server/update/updater_main.cpp` | Standalone updater process (`beamedge-updater`) entry point |
| `server/update/update_manager.*` | Upload staging, resume, state machine |
| `server/update/update_server.*` | Port `8081` update control + upload + FPGA standby protocol server |
| `server/update/fpga_standby_manager.*` | Asynchronous FPGA standby state machine and 60 s standby-entry interval guard |
| `server/update/sha256.*` | SHA-256 implementation |
| `server/server_core.cpp` | Beamforming server control commands (port 8080) |
| `scripts/runtime/update/apply_update.sh` | Verification and apply/rollback orchestration for server + updater |
| `scripts/runtime/runtime/run_updater.sh` | Manual/systemd updater startup script |
| `scripts/runtime/runtime/beamedge_power_mode.sh` | Board low-power / developer service profile script |
| `scripts/runtime/runtime/beamedge_fpga_standby.sh` | Low-level FPGA standby enter/exit, PCIe rescan and server-restart helper |
| `tools/update-tool/` | C++ helper split into CLI/package/file/version/state modules (`verify-sha256`, `verify-package`, `merge-array-config`, `write-state`, `get-version`, `get-port`, `get-update-port`); shared `tools/common/arg_parser.*` |
| `beamedge/version.json` | Release metadata in the package |
| `beamedge/update_state.json` | Persistent update state on the board |
| `docs/protocol_cmd.md` | Wire protocol and command reference |
