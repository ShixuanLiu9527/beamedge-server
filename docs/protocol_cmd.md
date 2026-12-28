# BeamEdge Network Communication Protocol

[← Back to home](../README.md)

<b>English</b> &nbsp;|&nbsp; <a href="./protocol_cmd_cn.md">简体中文</a>

> Protocol version: 1
> Transport: TCP, control port 8080 + updater port 8081, little-endian
> Implementation: `server/net/` (Asio 1.30.2, Standalone)
> Related: [Update Flow](update_flow.md), [ADC Voltage to SPL](adc_voltage_to_spl.md)

## 1. Transport Model

- TCP stream protocol. The default control port is `8080`; the default server update port is `8081`.
- Every frame consists of a fixed 40-byte header followed by exactly `payload_bytes` bytes of payload.
- Control port (`8080`): the client sends `CONTROL_REQUEST` frames and optional `MODEL_DATA` frames; the server sends `CONTROL_RESPONSE` frames and pushes `BF_DATA`, `SCAN_DATA` and `INFERENCE_DATA` frames.
- Only one control client is maintained at a time; an incoming connection replaces the active one.
- Control responses have transmission priority over queued data frames. A single writer serializes all output, so frames never interleave.
- Updater port (`8081`): handled by the standalone `beamedge-updater` process. It accepts update control requests (`update_prepare`, `update_cancel`, `update_status`) as `CONTROL_REQUEST`/`CONTROL_RESPONSE` frames and release package uploads as `UPDATE_*` frames. It uses the same 40-byte frame header.
- All multi-byte integer fields are little-endian. The JSON payload is UTF-8.

## 2. Frame Format

Every frame starts with this 40-byte header:

| Offset | Size | Field | Description |
| ---: | ---: | :--- | :--- |
| 0 | 4 | `magic` | bytes `"BEAM"` |
| 4 | 2 | `version` | protocol version, `1` |
| 6 | 2 | `type` | message type (section 3) |
| 8 | 4 | `flags` | reserved; senders set `0` |
| 12 | 4 | `payload_bytes` | payload length in bytes |
| 16 | 4 | `request_id` | pairs control requests and responses; `0` for data frames |
| 20 | 4 | `reserved` | reserved; senders set `0` |
| 24 | 8 | `sequence` | per-type frame sequence number; `0` for control frames; file byte offset for `UPDATE_CHUNK` |
| 32 | 8 | `timestamp_ns` | server send time in UTC Unix nanoseconds; `0` for client requests |

Decoding rules:

- Both sides read the complete 40-byte header first, then read exactly `payload_bytes` bytes. There is no tail marker or delimiter.
- `magic` must be `"BEAM"` and `version` must be `1`; otherwise the frame is invalid.
- `type` must be one of the values in section 3; unknown types are invalid.
- The protocol-level maximum payload is 8 MiB (`8388608` bytes). The control port additionally enforces `max-payload-bytes` from `configs/server_config.json` (default `8388608`).
- `request_id` in a `CONTROL_RESPONSE` equals the `request_id` of the corresponding `CONTROL_REQUEST`. Servers set `request_id` to `0` for pushed data frames.
- `sequence` starts at `1` for `BF_DATA`, `SCAN_DATA` and `INFERENCE_DATA` and increments independently for each stream. Clients detect dropped frames from gaps.

## 3. Message Types

| Value | Type | Port | Direction | Payload | Reference |
| ---: | :--- | :--- | :--- | :--- | :--- |
| `0x0001` | `CONTROL_REQUEST` | `8080`, `8081` | client → server | JSON control request (`8081`: update commands only) | section 4, 11 |
| `0x0002` | `CONTROL_RESPONSE` | `8080`, `8081` | server → client | JSON control response | section 4, 11 |
| `0x0003` | `BF_DATA` | `8080` | server → client | 32-byte data header + samples | section 5 |
| `0x0004` | `SCAN_DATA` | `8080` | server → client | 32-byte data header + scan values | section 6 |
| `0x0005` | `INFERENCE_DATA` | `8080` | server → client | 32-byte data header + Q31 tensor | section 7 |
| `0x0006` | `MODEL_DATA` | `8080` | client → server | raw model file chunk | section 12 |
| `0x0010` | `UPDATE_HELLO` | `8081` | client → server | JSON upload request | section 11 |
| `0x0011` | `UPDATE_READY` | `8081` | server → client | JSON upload response | section 11 |
| `0x0012` | `UPDATE_CHUNK` | `8081` | client → server | binary package chunk; `sequence` = file offset | section 11 |
| `0x0013` | `UPDATE_ACK` | `8081` | server → client | JSON chunk acknowledgement | section 11 |
| `0x0014` | `UPDATE_FINISH` | `8081` | client → server | JSON `{}` | section 11 |
| `0x0015` | `UPDATE_RESULT` | `8081` | server → client | JSON upload result | section 11 |

Direction and port rules:

- The control port accepts only `CONTROL_REQUEST` and `MODEL_DATA` from the client; server update commands are not handled on port 8080.
- The updater port accepts one `CONTROL_REQUEST` (update command) or an upload session starting with `UPDATE_HELLO`, followed by `UPDATE_CHUNK` and `UPDATE_FINISH`.
- `MODEL_DATA` is accepted only on the control port; `UPDATE_*` messages are used only on port 8081.

## 4. Control Protocol

### 4.1 Request and Response Envelope

Request (`CONTROL_REQUEST`):

```json
{"cmd":"start","params":{}}
```

| Field | Type | Required | Description |
| :--- | :--- | :--- | :--- |
| `cmd` | string | yes | command name |
| `params` | object | no | command parameters; defaults to `{}` when omitted |

Response (`CONTROL_RESPONSE`):

```json
{"ok":true,"cmd":"start","error":0,"info":"","params":{}}
```

| Field | Type | Description |
| :--- | :--- | :--- |
| `ok` | boolean | `true` when `error` is `0`; `false` otherwise |
| `cmd` | string | command name from the request; `"invalid"` when the request envelope is malformed |
| `error` | integer | control error code (section 4.3) |
| `info` | string | human-readable result or error detail; empty on success unless noted |
| `params` | object | command-specific result object; empty `{}` when the command returns no fields |

Envelope rules:

- The request payload must be a JSON object with a string `cmd`. Invalid JSON, a non-object payload, or a missing/non-string `cmd` returns error `1` with `"cmd":"invalid"`.
- If `params` is present and is not a JSON object, the server returns error `3` with the original `cmd`.
- The server copies the frame header `request_id` into the response header and sets `sequence` to `0`.
- Command execution is serialized on a dedicated control worker thread. `ping` is the exception: it is answered directly on the network thread.
- Control responses are sent through a priority queue ahead of pending data frames.

### 4.2 JSON Value Conventions

- Numeric parameters and numeric result fields are encoded as decimal JSON strings, for example `{"fs":"50000.0"}` and `{"length":"256"}`.
- Boolean-like flags use the strings `"0"` and `"1"`, for example `running`, `scan_enabled`, `inference_ready`.
- `array_config` and `fir_config` are nested JSON objects; their leaf numeric values follow the corresponding config file format.
- For `size` (`model_update_begin`, `UPDATE_HELLO`) and `length` (`set_fir_config`), the server also accepts an unsigned JSON integer. Strings are the canonical form for all numeric fields.
- The `channel` parameter of `change_beamformer` accepts an ADC channel name (`A1`-`A8`, `B1`-`B8`) or a 0-based index (`0`-`15`, as a string or JSON integer).
- Fields not mentioned in a command's parameter table are ignored. Optional fields omitted from a request keep their current configured value.

### 4.3 Error Codes

| Code | Name | Meaning |
| ---: | :--- | :--- |
| `0` | `OK` | success |
| `1` | `INVALID_JSON` | malformed JSON request, missing/invalid `cmd`, or unreadable request payload |
| `2` | `UNKNOWN_COMMAND` | `cmd` is not a supported command |
| `3` | `INVALID_PARAMS` | missing/invalid parameter or failed configuration validation |
| `4` | `NOT_READY` | device/algorithm/config/model path/update manager not ready, or start/change/apply failed |
| `5` | `BUSY` | control worker queue full, model upload already active, or conflicting operation |
| `6` | `INTERNAL` | internal error such as hardware stop/redirect failure, file I/O error, or invalid config file |
| `7` | `UNAUTHORIZED` | missing or invalid update token |
| `8` | `UPDATING` | an update is already applying, or cancellation conflicts with the applying state |

### 4.4 Authentication and Update-State Rules

Update token:

- `configs/server_config.json` contains `update-token` and `update-port`.
- Commands requiring `params.token`: `update_prepare` and `update_cancel` on the updater port (`8081`), and `model_update_begin`, `model_update_end`, `model_update_abort` on the control port (`8080`).
- A missing or mismatched token returns error `7`.
- `configs/server_config.json` provides `update-token` and `update-port` to the standalone updater. The updater starts only when `update-port > 0` and `update-token` is non-empty.

Update state:

- The update state is one of `idle`, `prepared`, `receiving`, `verifying`, `applying`, `success`, `failed`, `rolled_back`.
- Update state is managed by the standalone updater service and exposed only by `update_status` on port `8081`; the control port `8080` does not gate commands on update state.
- `update_cancel` is allowed during active upload/verify states except `applying`, where it returns error `8`.

### 4.5 Command Summary

| Command | params | Description |
| :--- | :--- | :--- |
| `ack` | `{}` | protocol/server version, capabilities, inference metadata, limits |
| `ping` | `{}` | heartbeat; returns `server_time_ns` |
| `start` | `{}` | start the beamformer with the current configuration |
| `stop` | `{}` | stop the beamformer and reset hardware |
| `reset` | `{}` | stop and restart the beamformer with the current in-memory configuration |
| `restart_server` | `{}` | restart the server process to reload configuration and model files |
| `change_beamformer` | `{"beamformer":"mvdr"}` | switch algorithm: `mvdr`, `cbf`, `dcrcb`, `no_bf`; `no_bf` accepts optional `channel` to select the pass-through channel |
| `change_scan_taper` | `{"taper":"chebyshev","sidelobe_level_db":"30"}` | select CBF scan amplitude taper: `none`, `chebyshev` |
| `redirect` | `{"alt":"44.32","az":"-121.34"}` | change pointing direction |
| `validate_config` | partial algorithm parameters | validate candidate algorithm parameters without applying |
| `change_algorithm_parameters` | partial algorithm parameters | validate, apply and restart with the requested parameters |
| `read_algorithm_parameters` | `{}` | read current algorithm parameters |
| `enable_scan` | `{"points":"70","alt_min":"15.0"}` | configure and enable CBF scan frame push |
| `disable_scan` | `{}` | disable scan frame push |
| `set_power_mode` | `{"mode":"balanced"}` | select running-mode performance profile: `performance`, `balanced` or `low_power` |
| `get_status` | `{}` | running/scan/inference/power/update status |
| `get_array_config` | `{}` | return the saved `array_config.json` as `params.array_config` |
| `set_array_config` | `{"array_config":{...}}` | validate and persist `configs/array_config.json` |
| `set_fir_config` | `{"length":"128"}` | validate and persist the FIR length in `configs/fir_config.json` |
| `model_update_begin` | `{"token":"...","size":"...","sha256":"..."}` | start a model file upload |
| `model_update_end` | `{"token":"..."}` | verify and replace the model file |
| `model_update_abort` | `{"token":"..."}` | cancel the model upload and remove the temporary file |

### 4.6 Command Reference

Every command response uses the envelope from section 4.1. The tables below list the command-specific `params` for requests and responses. All numeric fields are decimal strings unless stated otherwise.

#### 4.6.1 Session and Capability Commands

##### `ping`

| Item | Description |
| :--- | :--- |
| Request `params` | none (`{}`) |
| Response `params` | `server_time_ns` (string): server UTC Unix time in nanoseconds |
| Errors | none |

Example response:

```json
{"ok":true,"cmd":"ping","error":0,"info":"","params":{"server_time_ns":"1765180800123456789"}}
```

`ping` is answered immediately on the network thread and is not queued behind `start`/`stop` or other control commands. Clients should send it periodically (for example every 2 seconds) and reconnect after several missed or late replies. The server does not initiate pings.

##### `ack`

Request `params`: none (`{}`).

Response `params`:

| Field | Type | Description |
| :--- | :--- | :--- |
| `protocol_version` | string | `"1"` |
| `server_version` | string | `version` from `./version.json`; `"unknown"` if missing or invalid |
| `capabilities` | object | `{"bf":"1","scan":"1","inference":"0" / "1"}` |
| `inference_tensor_length` | string | output tensor element count; `"0"` when inference is unavailable |
| `inference_format` | string | `"q31"` |
| `limits` | object | server limits table below |

`limits` fields:

| Field | Description |
| :--- | :--- |
| `min_fs` | minimum supported sampling frequency in Hz (`10.0`) |
| `max_fs` | maximum sampling frequency supported by the ADC controller |
| `min_frequency` | minimum beamforming band edge in Hz (`10.0`) |
| `max_frequency` | maximum beamforming band edge in Hz (`max_fs / 2`) |
| `fft_points` | circular buffer / FFT point count (`1024` in the default config) |
| `dma_buffer_points` | DMA buffer size in samples derived from `fs` (targets `DMA_TARGET_BLOCKS_PER_SECOND` completed blocks per second, configurable in `core/config.h`) |
| `dma_buffer_count` | DMA descriptor ring count derived from `fs` (targets `DMA_RING_CYCLE_TARGET_MS` ring cycle time, capped by hardware DDR and SG BRAM capacity, configurable in `core/config.h`) |
| `fir_length` | current configured FIR filter length |
| `fir_min_length` | minimum supported FIR filter length from `fir_config.json` |
| `fir_max_length` | maximum FIR filter length reported by the FPGA |
| `inference_frame_time_ms` | inference frame time in milliseconds |
| `inference_enabled` | `"0"` or `"1"` |
| `max_scan_points` | maximum `points` accepted by `enable_scan` (`10000`) |
| `min_scan_alt_deg` | minimum scan altitude in degrees (`1.0`) |
| `max_wave_velocity` | maximum wave velocity in m/s (`100000.0`) |

Errors: none normally.

##### `get_status`

Request `params`: none (`{}`).

Response `params`:

| Field | Description |
| :--- | :--- |
| `running` | `"1"` while the main beamformer path is enabled, otherwise `"0"` |
| `beamformer` | current algorithm name: `mvdr`, `cbf`, `dcrcb` or `no_bf` |
| `no_bf_channel` | selected `no_bf` ADC channel name (`A1`-`A8`, `B1`-`B8`); initially `A1` |
| `no_bf_channel_index` | selected `no_bf` channel index (`0`-`15`); initially `0` |
| `fs` | configured sampling frequency |
| `scan_points` | configured scan grid `points` |
| `scan_alt_min` | configured scan minimum altitude in degrees |
| `scan_algorithm` | always `"cbf"` |
| `scan_taper` | CBF scan amplitude taper type: `"none"` or `"chebyshev"` |
| `scan_taper_sidelobe_level_db` | Chebyshev scan taper target sidelobe attenuation in dB |
| `scan_weighting` | scan SPL frequency weighting: `"Z"` (unweighted), `"A"` or `"B"` |
| `scan_enabled` | `"1"` when scan push is enabled, otherwise `"0"`; independent from `running` |
| `power_mode` | active running-mode performance profile: `performance`, `balanced` or `low_power` |
| `power_cbuf_poll_hz` | effective CBUF/algorithm polling cap in Hz |
| `power_scan_max_hz` | effective scan update rate cap in Hz |
| `power_inference_max_hz` | effective inference trigger rate cap in Hz |
| `inference_ready` | `"1"` when inference is available, otherwise `"0"` |
| `inference_tensor_length` | output tensor element count; `"0"` when unavailable |
| `inference_format` | `"q31"` |
| `data_client` | `"1"` while a data client session is attached, otherwise `"0"` |
| `protocol_version` | `"1"` |
| `server_version` | `version` from `./version.json` |

Errors: none normally.

#### 4.6.2 Beamformer Control Commands

Algorithm parameter fields used by `validate_config` and `change_algorithm_parameters`:

| Field | Constraints | Description |
| :--- | :--- | :--- |
| `fs` | finite, `10 <= fs <= max_fs` and supported by the ADC | sampling frequency in Hz |
| `wave_velocity` | finite, `0 < wave_velocity <= 100000` | wave velocity in m/s |
| `lower_frequency` | finite, `10 <= lower_frequency < fs/2` | lower band edge in Hz |
| `upper_frequency` | finite, `10 <= upper_frequency < fs/2`, `lower_frequency < upper_frequency` | upper band edge in Hz |
| `snapshot_window_size` | finite, `>= 1.0` | covariance snapshots window size |
| `covariance_average_index` | finite, `0 <= index < 1` | covariance frequency averaging index |

Validation also checks the configured DMA buffer count/points and queue depth against hardware limits.

##### `start`

Request `params`: none (`{}`).
Response `params`: none.

Validates the current configuration and starts the main beamformer path. If acquisition is already running in scan-only mode, enables the main beamformer without stopping scan. Errors: `3` current configuration is invalid; `4` start failed.

##### `stop`

Request `params`: none (`{}`).
Response `params`: none.

Stops the main beamforming path (weight/FIR updates, `BF_DATA` and inference). If scan is disabled, also stops acquisition threads and resets hardware; if scan is enabled, acquisition and scan continue. Errors: `6` stop failed.

##### `reset`

Request `params`: none (`{}`).
Response `params`: none.

Stops and restarts the beamformer using the current in-memory configuration. It does not reload JSON configuration files or the inference model. If scan is enabled, scan resumes after the restart. Errors: `4` stop or restart failed.

##### `restart_server`

Request `params`: none (`{}`).

Response `params`:

| Field | Value |
| :--- | :--- |
| `state` | `"restarting"` |

Schedules a restart of the `beamedge-server` process and replies before the process exits. Under systemd when `beamedge-server.service` is active, the service is restarted; otherwise the current process is stopped and relaunched through `scripts/runtime/run_server.sh`. Clients should reconnect after the server is listening again. Use this command after `set_array_config`, `set_fir_config` or model upload when the response indicates `next_start` or `restart_required`. Errors: `6` failed to schedule restart.

##### `change_beamformer`

| Parameter | Type | Required | Description |
| :--- | :--- | :--- | :--- |
| `beamformer` | string | yes | `mvdr`, `cbf`, `dcrcb` or `no_bf`; `no_bf` bypasses weight solving and outputs the selected raw ADC channel through the FIR bank |
| `channel` | string or integer | no | only valid for `no_bf`: ADC channel id (`0`-`15`, `A1`=0, ..., `B8`=15) or channel name `A1`-`A8`/`B1`-`B8`; omitted defaults to `A1` (channel 0). Other algorithms with this field return error `3` |

Response `params`: for `no_bf`, returns `channel` (channel name) and `channel_index` (`"0"`-`"15"`); empty object `{}` for other algorithms.

Stops the beamformer, binds the selected algorithm, updates the reported `beamformer` name and selected `no_bf` channel, then restarts with the current configuration. The covariance matrix is retained across algorithm changes. Errors: `3` missing or invalid algorithm, invalid `channel`, or `channel` used with a non-`no_bf` algorithm; `4` stop/change/start failed.

##### `redirect`

| Parameter | Type | Required | Description |
| :--- | :--- | :--- | :--- |
| `alt` | string | yes | target altitude in degrees, `[-90, 90]` |
| `az` | string | yes | target azimuth in degrees, `[-180, 180]` |

Response `params`: none.

Updates the pointing direction and hardware predelay using the current `wave_velocity`. Errors: `3` invalid `alt`/`az`; `6` redirect failed.

##### `validate_config`

Request `params`: optional subset of the algorithm parameter fields above; omitted fields use current values.

Response `params`:

| Field | Description |
| :--- | :--- |
| `frequency_resolution_hz` | FFT bin spacing `fs / fft_points` |
| `band_bins` | number of FFT bins covered by `[lower_frequency, upper_frequency]` |
| `inference_frame_samples` | samples required for one inference frame at `fs`; `"0"` when inference is unavailable |
| `dma_buffer_points` | candidate DMA buffer size derived from the candidate `fs` |
| `fir_length` | current FIR filter length |
| `snapshot_time_seconds` | `snapshot_window_size * fft_points / fs` |
| `block_period_seconds` | `dma_buffer_points / fs` |
| `warnings` | semicolon-separated warnings: band covers fewer than 16 bins, or DMA buffer is shorter than one inference frame |

Does not change configuration or restart the beamformer. Errors: `3` invalid parameters or configuration.

##### `change_algorithm_parameters`

Request `params`: optional subset of the algorithm parameter fields above; omitted fields keep current values.

Response `params`: none.

Validates the candidate configuration, stops the beamformer, applies it and restarts. The stored configuration is updated only when the operation succeeds. Errors: `3` invalid parameters or configuration; `4` applying/restart failed.

##### `read_algorithm_parameters`

Request `params`: none (`{}`).

Response `params`:

| Field | Description |
| :--- | :--- |
| `fs` | configured sampling frequency Hz |
| `hardware_fs` | actual sampling frequency derived from the ADC SCI register, Hz; may differ slightly from `fs` (for example 79872.204 for configured `fs=80000`) |
| `wave_velocity` | wave velocity m/s |
| `lower_frequency` | lower band edge Hz |
| `upper_frequency` | upper band edge Hz |
| `snapshot_window_size` | covariance snapshots window size |
| `covariance_average_index` | covariance frequency averaging index |
| `sensitivity-at-1kHz-dB` | microphone sensitivity at 1 kHz from `array_config.json` (`info`), dB re 1 V/Pa RMS |
| `op-amp-gain` | linear microphone-to-ADC voltage gain from `array_config.json` (`info`), V/V |

The last two values calibrate the dB SPL scan output; see [ADC Voltage to SPL](adc_voltage_to_spl.md) for the conversion formula.

Errors: none normally.

#### 4.6.3 Scan Control Commands

##### `change_scan_taper`

| Parameter | Type | Required | Description |
| :--- | :--- | :--- | :--- |
| `taper` | string | yes | spatial amplitude taper for CBF scan mode: `none` (uniform) or `chebyshev` |
| `sidelobe_level_db` | string | no | Chebyshev target sidelobe attenuation in dB, in `[10, 80]`; omitted keeps the current value |

Response `params`:

| Field | Description |
| :--- | :--- |
| `taper` | current taper type |
| `sidelobe_level_db` | current Chebyshev sidelobe attenuation in dB |

Sets the CBF scan amplitude taper. `chebyshev` uses a Dolph-Chebyshev window mapped by normalized element distance from the array center and normalized to sum to 1. The beamformer is not restarted; when scan is enabled, the taper applies to subsequent scan updates. Default: `chebyshev`, `30` dB. Errors: `3` invalid taper or sidelobe level; `6` scan options failed.

##### `enable_scan`

| Parameter | Type | Required | Description |
| :--- | :--- | :--- | :--- |
| `points` | string | yes | scan grid half-count, integer in `[1, 10000]` |
| `alt_min` | string | yes | minimum altitude in degrees, in `[1.0, 90.0]` |
| `algorithm` | ignored | no | ignored; scanning always uses CBF |
| `weighting` | string | no | scan SPL frequency weighting: `"Z"` (unweighted, default), `"A"` or `"B"`; omitted keeps the current value |

Response `params`: none.

Updates scan grid and frequency weighting options using the current `wave_velocity` and enables CBF `SCAN_DATA` push. Scanning always uses CBF; `algorithm` is ignored. Scan runs independently from the main beamformer: if the acquisition pipeline is stopped, it starts in scan-only mode without computing main BF weights or publishing `BF_DATA`; if the main beamformer is running, both continue. Frequency weighting is applied per in-band FFT bin to CBF scan power; `"Z"` means no frequency weighting. CBF scan mode uses the taper selected by `change_scan_taper`. Scan frames are rate-limited to the active running-mode scan rate (`performance` 60 Hz, `balanced` 30 Hz, `low_power` 10 Hz). Errors: `3` invalid parameters; `6` scan options or scan start failed.

##### `disable_scan`

Request `params`: none (`{}`).
Response `params`: none.

Disables `SCAN_DATA` push. If the main beamformer is running it continues unaffected; if the main beamformer is also stopped, acquisition threads and hardware are stopped. Errors: `6` scan stop failed.

##### `set_power_mode`

Request `params`:

| Parameter | Type | Required | Description |
| :--- | :--- | :--- | :--- |
| `mode` | string | yes | `performance`, `balanced` or `low_power` |

Response `params`:

| Field | Value | Description |
| :--- | :--- | :--- |
| `mode` | string | applied running-mode profile |

Selects the running-mode performance profile controlling CBUF/algorithm polling, scan update limit and inference trigger limit. These profiles only change worker rates while the FPGA remains powered and running; they are not standby mode (section 14). The change takes effect without restarting the server and resets to `performance` after a server restart. DMA descriptor polling remains at 3x the DMA package update rate in all profiles to avoid dropped frames. When no control client is connected, the existing idle suspension and FPGA low-power state still apply. Errors: `3` missing or invalid mode.

#### 4.6.4 Persistent Configuration Commands

##### `get_array_config`

Request `params`: none (`{}`).

Response `params`:

| Field | Type | Description |
| :--- | :--- | :--- |
| `array_config` | object | parsed contents of `configs/array_config.json` |

Allowed while a server update is active. Errors: `4` config path missing or file cannot be opened; `6` invalid JSON in the config file.

##### `set_array_config`

| Parameter | Type | Required | Description |
| :--- | :--- | :--- | :--- |
| `array_config` | object | yes | full array configuration object using the `configs/array_config.json` schema |

Response `params`:

| Field | Value | Description |
| :--- | :--- | :--- |
| `effective` | `"next_start"` | the geometry takes effect on the next server start |

The server writes a temporary file, validates the geometry with the same `BeamFormingArray` rules used at startup, then atomically renames it to `configs/array_config.json`. The running beamformer is not restarted. Errors: `3` missing/invalid array object or geometry; `4` config path missing; `6` file write/replace failure; `8` server update active.

##### `set_fir_config`

| Parameter | Type | Required | Description |
| :--- | :--- | :--- | :--- |
| `length` | string or integer | yes* | requested FIR filter length; must be a power of two |
| `fir_config` | object | no | alternative wrapper containing `length`; when present, `fir_config.length` is used |

\* `length` is required either at the top level or inside `fir_config`.

Response `params`:

| Field | Type | Description |
| :--- | :--- | :--- |
| `length` | string | accepted FIR filter length |
| `effective` | string | `"next_start"` |

The length must be a power of two within `[fir_min_length, fir_max_length]` reported by `ack.params.limits`. With the default hardware and config, valid values are `16, 32, 64, 128, 256, 512`. The server updates only `length`, preserves the other fields and atomically writes `configs/fir_config.json` without restarting the beamformer. The same power-of-two rule is enforced when the server loads `fir_config.json` at startup. Errors: `3` invalid/missing length or not a power of two/out of range; `4` config path missing or unreadable; `6` invalid config JSON or file write/replace failure; `8` server update active.

#### 4.6.5 Model Update Commands

Server update commands (`update_prepare`, `update_cancel`, `update_status`) moved to port `8081`; see section 11.3.

##### `model_update_begin`

| Parameter | Type | Required | Description |
| :--- | :--- | :--- | :--- |
| `token` | string | yes | update token |
| `size` | string or integer | yes | model file size in bytes, `1` to `268435456` (256 MiB) |
| `sha256` | string | yes | 64 hexadecimal characters (case-insensitive) |

Response `params`:

| Field | Value |
| :--- | :--- |
| `restart_required` | `"1"` |

Opens `<model_path>.tmp` next to the path configured by `rknn-model.path` in `configs/rknn_config.json`. After this command, send raw model chunks as `MODEL_DATA` frames on the same connection. Errors: `3` invalid size or SHA-256; `4` model path not configured; `5` model upload already active; `6` cannot open temp file; `7` invalid token; `8` server update active.

##### `model_update_end`

| Parameter | Type | Required | Description |
| :--- | :--- | :--- | :--- |
| `token` | string | yes | update token |

Response `params`:

| Field | Type | Description |
| :--- | :--- | :--- |
| `model_path` | string | configured target model path |
| `restart_required` | string | `"1"` |

Verifies that the received byte count equals `size` and the SHA-256 matches; on success atomically renames the temp file to the model path. On any failure the temp file is removed. The uploaded model takes effect after the server restarts. Errors: `3` size or SHA-256 mismatch; `4` no active model upload; `6` rename failed; `7` invalid token; `8` server update active.

##### `model_update_abort`

| Parameter | Type | Required | Description |
| :--- | :--- | :--- | :--- |
| `token` | string | yes | update token |

Response `params`: none.

Closes the upload file, clears upload state and removes the temporary file. It is idempotent when no upload is active. Errors: `7` invalid token; `8` server update active.

## 5. BF_DATA

Payload layout: 32-byte data header followed by `sample_count` little-endian signed 32-bit Q16.16 samples.

| Offset | Size | Field | Description |
| ---: | ---: | :--- | :--- |
| 0 | 4 | `sample_rate_millihz` | sampling frequency in Hz × 1000 |
| 4 | 4 | `sample_count` | number of samples |
| 8 | 4 | `sample_format` | `1 = int32 Q16.16` |
| 12 | 20 | `reserved` | reserved, zero |
| 32 | `sample_count * 4` | `samples` | little-endian signed int32 Q16.16 samples |

- `payload_bytes` must equal `32 + sample_count * 4`.
- Sample conversion: `value = int32(raw) / 65536.0`.
- Frame header `sequence` increments for each BF frame; clients detect dropped frames from gaps.
- Frame header `request_id` is `0`; `timestamp_ns` is the server timestamp when the frame was created.
- Inference results are not carried in the BF data header; they are sent separately as `INFERENCE_DATA`.
- Frames are pushed while the main beamformer is enabled and a control client session is attached; `BF_DATA` and `INFERENCE_DATA` stop when `stop` disables the main BF path.

## 6. SCAN_DATA

Payload layout: 32-byte data header followed by `data_points` little-endian unsigned 16-bit normalized values.

| Offset | Size | Field | Description |
| ---: | ---: | :--- | :--- |
| 0 | 4 | `points_half` | scan grid half-count from `enable_scan` `points` |
| 4 | 4 | `data_points` | number of values in this frame |
| 8 | 4 | `sample_rate_millihz` | sampling frequency in Hz × 1000 |
| 12 | 4 | `alt_min_mdeg` | signed int32, minimum altitude in degrees × 1000 |
| 16 | 4 | `min_power_mdb` | signed int32, minimum SPL in dB × 1000 |
| 20 | 4 | `max_power_mdb` | signed int32, maximum SPL in dB × 1000 |
| 24 | 4 | `scan_format` | `1 = uint16 min-max normalized` |
| 28 | 4 | `reserved` | reserved, zero |
| 32 | `data_points * 2` | `values` | little-endian uint16 values in `[0, 65535]` |

- `payload_bytes` must equal `32 + data_points * 2`.
- Regenerate the same Fibonacci scan grid from `points_half` and `alt_min_mdeg`, then match the actual count with `data_points`.
- Restore dB SPL values from the normalized samples:

```text
spl_dB = min_power_mdb / 1000
       + (raw / 65535.0) * (max_power_mdb - min_power_mdb) / 1000
```

- Scan values are band-limited dB SPL using the array `sensitivity-at-1kHz-dB` and `op-amp-gain`, with the frequency weighting selected by `enable_scan` (`Z` = unweighted, `A` or `B`); see [ADC Voltage to SPL](adc_voltage_to_spl.md) for the full conversion formula and client-side conversion.
- After restoring `spl_dB`, convert to linear as needed: `linear_power = 10^(spl_dB / 10)` for linear power / squared-pressure ratio, or `p_ratio = 10^(spl_dB / 20)` (`p_pa = 20e-6 * p_ratio`) for linear pressure amplitude. Do not apply `10^(raw / ...)` directly to the normalized `raw` values.
- Frame header `sequence` increments for each scan frame.
- Frames are pushed while scan is enabled by `enable_scan` and a control client session is attached; `disable_scan` stops the push. The average push rate is limited by the active running-mode scan rate (at most `SCAN_MAX_RATE_HZ`, 60 Hz).

## 7. INFERENCE_DATA

Payload layout: 32-byte data header followed by `tensor_length` little-endian signed 32-bit Q31 elements.

| Offset | Size | Field | Description |
| ---: | ---: | :--- | :--- |
| 0 | 4 | `tensor_length` | number of tensor elements |
| 4 | 4 | `data_format` | `1 = int32 Q31` |
| 8 | 24 | `reserved` | reserved, zero |
| 32 | `tensor_length * 4` | `tensor` | little-endian int32 Q31 elements |

- `payload_bytes` must equal `32 + tensor_length * 4`.
- Decode each element as `value = int32(raw) / 2^31`.
- Before conversion the server normalizes the output tensor by `max(abs(tensor))`; the magnitude before normalization is determined by the model output.
- `tensor_length` in every inference frame equals the `inference_tensor_length` reported by `ack` and `get_status`.
- Frame header `sequence` increments for each inference frame.
- Frames are pushed when inference is available, the main beamformer is enabled, and a control client session is attached. The push rate is limited to at most `INFERENCE_MAX_RATE_HZ` (10 Hz).

## 8. Sending and Backpressure

- Single control connection with a single writer; control responses take priority over queued data frames, and complete frames are written one at a time.
- An incoming control client connection replaces the active session and closes it.
- Data queue: `data-queue-frames` (default `64` frames). When full, the oldest frame is dropped; clients detect gaps through `sequence`.
- Control response queue: `control-queue-frames` (default `16` frames). When full, the connection is closed.
- Control worker queue: 64 commands by default. When full, the request is rejected immediately with error `5` (`control queue full`).
- Control commands execute serially in submission order on the control worker thread. `ping` is answered directly on the network thread.
- Inbound control-port payloads are limited by `max-payload-bytes` (default `8388608`). A payload exceeding the limit closes the connection.
- Outbound data frames are produced only while a client session exists; the beamformer also drops result callbacks when no session is attached.
- `get_status` reports the running state, current algorithm, scan options, inference availability, session presence and update state.

## 9. Server Implementation Locations

```text
server/net/frame.h/.cpp            # frame header, BF/scan/inference data headers, OutFrame, encode/decode
server/net/control_worker.h/.cpp   # IControlService + single-threaded command execution
server/net/session.h/.cpp          # single-connection read/write, priority write queue, JSON control
server/net/frame_publisher.h/.cpp  # thread-safe bridge from DSP/scan/inference threads to Session
server/net/asio_server.h/.cpp      # single-port acceptor, io_context, lifecycle
server/server_core.h/.cpp          # algorithm/configuration/command execution, publishes BF/scan/inference frames
server/update/update_server.h/.cpp # update upload protocol server (port 8081)
server/update/update_manager.h/.cpp # update state, staging, verification/apply launcher
server/update/sha256.h/.cpp        # SHA-256 for model and update verification
tools/update-tool/                 # C++ update helper (cli, package/file/version/state modules)
tools/common/arg_parser.h/.cpp     # shared order-independent ArgParser
scripts/runtime/update/apply_update.sh # independent updater orchestration; calls beamedge-update-tool
server/test/mock_control_service.h  # mock control service
server/test/mock_server.cpp         # board-less mock server
server/test/net_tests.cpp           # frame encode/decode + loopback control/data tests
```

Asio: `3rdparty/asio`, Standalone Asio 1.30.2, Boost Software License.

## 10. Build and Integration Testing

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target beamedge_mock_server beamedge_net_tests
ctest --test-dir build -R beamedge_net_tests --output-on-failure
./build/beamedge_mock_server --bind 127.0.0.1 --port 18080 --rate 2
```

The mock server supports the core control commands and synthetic BF/scan data, does not depend on FPGA/RKNN, and can run on Windows/Linux hosts, which facilitates client integration testing.

## 11. Server Update Protocol (port 8081)

### 11.1 Port and Connection Setup

- The standalone `beamedge-updater` process listens on `0.0.0.0:<update-port>` (default `8081`, configured by `update-port` in `configs/server_config.json`), independently from the `server` process.
- The listener requires `update-port > 0` and a non-empty `update-token`.
- Update frames use the same 40-byte frame format as section 2. The maximum inbound frame payload on this port is the protocol maximum `8388608` bytes.
- One connection is processed at a time: a single `CONTROL_REQUEST` for an update or FPGA standby command, or an upload session beginning with `UPDATE_HELLO`.
- Update and FPGA standby control commands use the standard control envelope (section 4.1) on port `8081`; `CONTROL_RESPONSE` echoes the request `request_id`. Port `8080` does not handle server update or FPGA standby control commands. FPGA standby commands are documented in section 14.

### 11.2 Messages

Update control commands on port `8081` (the same listener also accepts the FPGA standby commands documented in section 14):

| Command | params | Response params |
| :--- | :--- | :--- |
| `update_prepare` | `{"token":"...","force":"0"\|"1"}` | `update_port`, `current_version`, `max_chunk_bytes` |
| `update_cancel` | `{"token":"..."}` | `state: "idle"` |
| `update_status` | `{}` | `state`, `from_version`, `to_version`, `message`, `updated_at`, `current_version` |

`update_prepare` validates the token, clears staged upload files and sets the update state to `prepared`. It does not stop the beamformer; the apply step stops and restarts both services. With `force` enabled, package verification skips only the installed-vs-package `configs/hardware/fpga_config.json` equality check; SHA-256, archive safety, version metadata, architecture and kernel vermagic checks still apply, and the package hardware config is installed during apply. Error codes follow section 4.3: `3` invalid force/params, `6` state write failure, `7` invalid token, `8` update applying.

Upload frames on port `8081`:

| Value | Message | Direction | Payload |
| ---: | :--- | :--- | :--- |
| `0x0010` | `UPDATE_HELLO` | client → server | JSON `{"token":"...","size":"<bytes>","sha256":"<64 hex>"}` |
| `0x0011` | `UPDATE_READY` | server → client | JSON `{"ok":true,"resume_offset":"<n>","chunk_size":"<n>"}` or `{"ok":false,"error":"<code>","info":"..."}` |
| `0x0012` | `UPDATE_CHUNK` | client → server | binary chunk; frame `sequence` is the absolute byte offset in the package |
| `0x0013` | `UPDATE_ACK` | server → client | JSON `{"ok":true,"received":"<n>"}` or `{"ok":false,"error":"chunk_failed","info":"..."}` |
| `0x0014` | `UPDATE_FINISH` | client → server | JSON `{}` |
| `0x0015` | `UPDATE_RESULT` | server → client | JSON `{"ok":true,"state":"applying","info":"..."}` or `{"ok":false,"state":"failed","error":"<code>","info":"..."}` |

Numeric fields inside update JSON messages are decimal strings. Unlike control responses, update error fields are symbolic strings (`error`), not numeric control error codes. `UPDATE_READY` and `UPDATE_RESULT` use `request_id` `0`; `UPDATE_ACK` echoes the `request_id` of the acknowledged `UPDATE_CHUNK` frame.

### 11.3 Upload Sequence and Error Responses

1. Send `CONTROL_REQUEST` `update_prepare` to port `8081` with the static token. Then connect (another connection) to the update port and send `UPDATE_HELLO` as the first frame.
   - `token`: required static token.
   - `size`: required package size in bytes; `1 <= size <= 67108864` (64 MiB).
   - `sha256`: required 64 hexadecimal characters; case-insensitive input is normalized to lowercase.
   - Server response on success: `UPDATE_READY` with `ok:true`, `resume_offset` and `chunk_size` (`"1048576"`, 1 MiB suggested). Frame `request_id` is `0`.
   - Server response on error: `UPDATE_READY` with `ok:false`, `error` and `info`, where `error` is `invalid_json`, `invalid_params` or `begin_upload_failed`.
2. Send one or more `UPDATE_CHUNK` frames starting at `resume_offset`.
   - Frame `sequence` must equal the total number of bytes already stored by the server.
   - The payload must be non-empty, must not exceed the remaining announced package size, and must not exceed the maximum frame payload.
   - On each accepted chunk the server replies `UPDATE_ACK` with the same `request_id`, `ok:true` and `received` set to the cumulative received byte count.
   - On error the server replies `UPDATE_ACK` with `ok:false`, `error:"chunk_failed"`, `info` detail and closes the connection. Possible `info` values include `unexpected chunk offset`, `chunk exceeds package size`, `empty chunk` and `no active upload`.
3. Resume after a dropped connection:
   - Reconnect to the update port and send the same `UPDATE_HELLO` (`token`, `size`, `sha256`).
   - When the current state is `receiving`, the staged metadata matches `sha256` and `size`, and the staged file is not larger than `size`, `UPDATE_READY.resume_offset` returns the bytes already stored and the upload continues from that offset.
   - Otherwise staging is truncated and `resume_offset` is `0`.
4. Send `UPDATE_FINISH` with payload `{}`. The token from `UPDATE_HELLO` is used for the upload session; the finish payload is otherwise ignored.
   - Failure response: `UPDATE_RESULT` with `ok:false`, `state:"failed"`, `error:"verify_failed"` and `info` detail. This includes received size mismatch and verification failure.
   - Success response: `UPDATE_RESULT` with `ok:true`, `state:"applying"` and `info` (verification output). The server then closes the update connection and launches the updater.
5. Unexpected frame handling:
   - If the first frame is neither `CONTROL_REQUEST` nor `UPDATE_HELLO`, the server sends `UPDATE_RESULT` with `ok:false`, `state:"failed"`, `error:"unexpected_frame"`, `info:"expected UPDATE_HELLO"` and closes the connection.
   - After a valid hello, a frame other than `UPDATE_CHUNK` or `UPDATE_FINISH` produces `UPDATE_RESULT` with `ok:false`, `state:"failed"`, `error:"unexpected_frame"`, `info:"expected UPDATE_CHUNK or UPDATE_FINISH"` and closes the connection.

Staging files on the board:

- `beamedge/.update/package.tar.gz`: received package.
- `beamedge/.update/package.meta`: staged `sha256 size`.
- `beamedge/update_state.json`: persistent update state.

### 11.4 Verification and Installation

On `UPDATE_FINISH` the server enters `verifying` and runs:

```bash
bash ./scripts/update/apply_update.sh --verify \
  --package .update/package.tar.gz --sha256 <sha256>
```

Verification checks:

- SHA-256 of the received tarball matches the `sha256` from `UPDATE_HELLO`.
- Every archive entry is under `beamedge/`, contains no `..` path escape, and includes `beamedge/server`, `beamedge/beamedge-updater`, `beamedge/version.json`, `beamedge/configs/array_config.json`, `beamedge/scripts/update/apply_update.sh`, `beamedge/scripts/update/beamedge-update-tool`, `beamedge/scripts/runtime/run_server.sh`, `beamedge/scripts/runtime/run_updater.sh`, `beamedge/scripts/runtime/beamedge_power_mode.sh`, `beamedge/scripts/runtime/beamedge_fpga_standby.sh`, `beamedge/scripts/setup/beamedge-server.service.template`, `beamedge/scripts/setup/beamedge-updater.service.template`, `beamedge/xdma.ko`, plus files under `beamedge/fftw3/` and `beamedge/rknpu2/`.
- `beamedge/version.json` is valid JSON with a parseable `version`, `arch` equal to `aarch64`, and `kernel_vermagic`.
- `kernel_vermagic` matches the installed value when known (installed `version.json`, or extracted from installed `xdma.ko`).
- Only `configs/hardware/fpga_config.json` is compared with the installed file. Both files are parsed as JSON and compared by key/value semantics; whitespace, newlines, indentation, formatting and object key order are ignored. The file is the only hardware-linked config; all other config files are not checked and are not replaced, except that `configs/array_config.json` is partially updated during apply: the package `beam_forming_array.format` and `beam_forming_array.info` sections are replaced while the installed `beam_forming_array.array` geometry is preserved. The package array config must contain valid `beam_forming_array.format`, `info` and `array` sections, and an installed array config (when present) must contain `beam_forming_array.array`. A missing, invalid or different `fpga_config.json` rejects both upgrades and downgrades unless `update_prepare` was called with `force`; in force mode the package config is validated as JSON and is installed during apply.

On success the updater process launches the independent apply helper (`beamedge/scripts/update/apply_update.sh --apply`) as a transient systemd unit (manual starts use `setsid`/`nohup`) so it survives stopping both `beamedge-server.service` and `beamedge-updater.service`, returns `UPDATE_RESULT {"ok":true,"state":"applying",...}`, and closes the connection. The apply helper:

- Re-verifies the package and holds `.update/lock`, including validating the new updater binary (`--help`) and both service templates.
- Uses systemd mode when either `beamedge-server.service` or `beamedge-updater.service` is active; otherwise uses manual mode with `/run/beamedge.pid` and `/run/beamedge-updater.pid` and restarts via `scripts/runtime/run_server.sh` / `scripts/runtime/run_updater.sh`.
- Backs up the current `beamedge/server`, `beamedge/beamedge-updater`, `beamedge/version.json`, `configs/array_config.json`, updater files (`scripts/update/apply_update.sh`, `scripts/update/beamedge-update-tool`), runtime scripts (`run_server.sh`, `run_updater.sh`, `beamedge_power_mode.sh`, `beamedge_fpga_standby.sh`), `xdma.ko`, `fftw3/`, `rknpu2/`, and changed service units (and `configs/hardware/fpga_config.json` in force mode) into `.update/backup-<timestamp>-<from_version>.bak/`.
- Stops server and updater, atomically replaces both binaries, scripts, runtime files, configs and service units, runs `systemctl daemon-reload`, enables the updater service, then starts updater and server.
- Waits up to 30 seconds for both services/PIDs alive and both control and update ports accepting TCP connections, then requires both main PIDs to remain unchanged and healthy for a stability window (default 5 seconds, `BEAMEDGE_HEALTH_STABILITY_SECONDS`). This catches binaries that start and listen before crashing.
- In force mode, if the Xilinx PCIe device is not enumerated, attempts `/sys/bus/pci/rescan` before starting the server. If PCIe cannot be enumerated or the health check fails, records the forced update as applied and reboots when `beamedge-server.service` is enabled; the updated services start after reboot.
- Rolls back to the backed-up files, updater binary and both service units (reloading systemd) and restarts the backed-up services if replacement or health check fails in normal mode. Upgrading from a release without the updater service installs it; rollback stops/removes it and restores the old combined server update listener.
- Writes the final state to `beamedge/update_state.json`.

Full upgrade/downgrade flow and rollback details: [Update Flow](update_flow.md).

### 11.5 Update Status and States

`update_status` on port `8081` returns the state fields listed in section 11.2. The state values are:

| State | Meaning |
| :--- | :--- |
| `idle` | no update in progress |
| `prepared` | update prepared; waiting for upload on port `8081` |
| `receiving` | receiving or resuming package chunks |
| `verifying` | running SHA-256, archive, version and hardware-config checks |
| `applying` | updater launched; stopping/replacing/restarting server |
| `success` | updated server started and passed the health check |
| `failed` | preparation, upload or verification failed |
| `rolled_back` | updated server failed health check or replacement; backed-up version restored |

The state file records `state`, `from_version`, `to_version`, `message` and `updated_at`; it persists across server restarts.

### 11.6 `beamedge/version.json`

```json
{
    "name": "beamedge-server",
    "version": "1.0.0",
    "arch": "aarch64",
    "protocol_version": 1,
    "kernel_vermagic": "4.19.232 SMP mod_unload aarch64"
}
```

| Field | Description |
| :--- | :--- |
| `name` | package name, `beamedge-server` |
| `version` | release version reported by `ack` and `get_status` |
| `arch` | target architecture, must be `aarch64` |
| `protocol_version` | network protocol version, `1` |
| `kernel_vermagic` | kernel vermagic of the packaged `xdma.ko` |

`version` is the release version string and is reported in `ack.server_version` and `get_status.server_version`. Upgrade and downgrade compatibility is determined by `arch`, `kernel_vermagic` and `configs/hardware/fpga_config.json`.

### 11.7 Authentication and Integrity

- Authentication uses the static token `update-token` in `configs/server_config.json`. The shipped config uses `beamedge-update`; change it on the board and in the client before deployment.
- An empty token disables the update listener and update commands.
- Integrity uses SHA-256 only. Packages are not encrypted or signed; the client supplies the expected SHA-256 from the release `SHA256SUMS.txt`.
- Package size limit is 64 MiB; suggested upload chunk size is 1 MiB.

## 12. Model Update (port 8080)

Model updates use control commands and binary `MODEL_DATA` frames on the control port, independently of server updates. All model commands require `params.token`; they are rejected with error `8` while a server update is active.

### 12.1 Flow

1. Send `model_update_begin` with `{"token":"...","size":"<bytes>","sha256":"<64 hex>"}`.
   - `size` must be `1..268435456` bytes (256 MiB).
   - `sha256` is 64 hexadecimal characters (case-insensitive).
   - The server opens `<model_path>.tmp` next to the model path configured by `rknn-model.path` in `configs/rknn_config.json`, truncating the temp file if present.
   - Response `params`: `{"restart_required":"1"}`.
2. Send one or more `MODEL_DATA` frames (`0x0006`) with raw file chunks as payload.
   - Use the same connection.
   - Total payload bytes must equal `size`; each frame payload is also limited by the control port `max-payload-bytes`.
   - `MODEL_DATA` frames produce no control response. If data arrives without an active upload, exceeds the announced size, or cannot be written, the server closes the connection.
   - `model_update_begin`/`end`/`abort` are control commands and may be sent on the same connection between chunks when needed.
3. Send `model_update_end` with `{"token":"..."}`.
   - The server verifies the received byte count equals `size` and the SHA-256 matches.
   - On success it atomically renames the temp file to the model path and returns `{"model_path":"...","restart_required":"1"}`.
   - On mismatch or failure the temp file is removed and error `3` (size/SHA mismatch) or `6` (rename failure) is returned.
4. `model_update_abort` with `{"token":"..."}` closes the upload, removes the temp file and returns `ok:true` with empty `params`.

### 12.2 `MODEL_DATA` Frame

| Field | Value |
| :--- | :--- |
| Frame type | `0x0006` |
| Port | control port (`8080`) |
| Direction | client → server |
| Payload | raw model file bytes |
| `request_id` / `sequence` | not used for model data; send `0` |

The uploaded model takes effect after the server restarts (`restart_required` is `"1"`).

## 13. Array and FIR Configuration Commands

`configs/array_config.json` and `configs/fir_config.json` are persisted on the board and do not participate in server update compatibility checks (only `configs/hardware/fpga_config.json` is checked). During a server update, `configs/array_config.json` is partially replaced: the package `beam_forming_array.format` and `info` sections are installed while the installed `beam_forming_array.array` geometry is preserved. Other runtime changes are written to disk atomically and take effect on the next server start.

### 13.1 Array Configuration

- `get_array_config` returns the current saved file content in `params.array_config` (same JSON schema as `configs/array_config.json`). It is allowed while a server update is active.
- `set_array_config` accepts `params.array_config` with the full JSON object, validates the array geometry with the same `BeamFormingArray` rules used at startup, and atomically writes `configs/array_config.json`. The running beamformer is not restarted; the result contains `"effective":"next_start"`. See `configs/array_config.json` for the `beam_forming_array` schema.
- `beam_forming_array.info` accepts string fields `sensitivity-at-1kHz-dB` (signed dB re 1 V/Pa RMS at 1 kHz) and `op-amp-gain` (linear V/V, must be positive); they calibrate the dB SPL scan output (see [ADC Voltage to SPL](adc_voltage_to_spl.md)) and are reported by `read_algorithm_parameters`. Missing fields fall back to `"0.0"` and `"1.0"`; present values must be finite and the gain positive.
- `beam_forming_array.info.mirror` accepts `"true"` or `"false"` (default `"false"`). When `"true"`, the 16 ADC channels are mirrored (`A1`<->`B8`, `A2`<->`B7`, ..., `A8`<->`B1`) to compensate for a flipped ribbon cable. Array element positions, steering vectors, predelay and FIR coefficients use the mirrored mapping without changing each element's `adc-channel` entry in the config file; `no_bf` raw channel selection remains in hardware ADC channel order.

### 13.2 FIR Configuration

- `configs/fir_config.json` contains `length`, `minimum-length` and `description`. Only `length` is configurable.
- The maximum length is provided by the hardware and reported in `ack.params.limits.fir_max_length`; the minimum is `fir_min_length`. `set_fir_config` accepts `{"length":"<n>"}` (or `{"fir_config":{"length":"<n>"}}`).
- `length` must be a power of two within `[fir_min_length, fir_max_length]`; with the default hardware the valid values are `16, 32, 64, 128, 256, 512`. The same validation is enforced when the server loads `fir_config.json` at startup.
- On success the server updates only `length`, preserves the other fields, atomically writes `configs/fir_config.json`, does not restart the beamformer, and returns `length` plus `"effective":"next_start"`.
- Invalid values return error `3`.

## 14. FPGA Standby Mode (port 8081)

Standby mode is distinct from the running modes selected by `set_power_mode` on port `8080`: `performance`, `balanced` and `low_power` only change running-worker performance and keep the FPGA powered and running. Standby mode powers off the FPGA/sampling board.

The FPGA power rail is controlled by GPIO0_A5, exposed by the device tree as `/sys/class/leds/fpga-power/brightness` (`0` powers off; a non-zero brightness powers on). Because `beamedge-server` owns `/dev/xdma*` and must be stopped before power is removed, standby control is served by the always-on `beamedge-updater` listener on port `8081` instead of the control port `8080`. Frames and the control request/response envelope are the same as sections 2 and 4.1.

### 14.1 Commands

| Command | params | Response params |
| :--- | :--- | :--- |
| `get_standby_status` | `{}` | status fields below (no token required) |
| `enter_standby` | `{"token":"<update-token>"}` | status fields below |
| `exit_standby` | `{"token":"<update-token>"}` | status fields below |
| `restart_fpga` | `{"token":"<update-token>"}` | status fields below |

Status fields (all values are decimal/string JSON values, following section 4.2):

| Field | Description |
| :--- | :--- |
| `state` | `running`, `standby`, `entering_standby`, `exiting_standby`, `restarting_fpga` or `error` |
| `gpio` | live `fpga-power/brightness` state: `1` (powered/running), `0` (standby) or `unknown` |
| `min_interval_sec` | configured minimum interval between standby entries; never below `60` |
| `next_standby_allowed_in_sec` | seconds until another `enter_standby` or `restart_fpga` may start; `0` when allowed |
| `last_error` | last transition failure detail, or an empty string |
| `updated_at` | UTC ISO timestamp of the last state change |

### 14.2 Behavior

- `enter_standby` is a controlled sequence: stop `beamedge-server`, unload `xdma`, remove the Xilinx PCIe endpoint from `/sys/bus/pci/devices`, then drive the fpga-power GPIO low. It also reapplies the low-power service profile (non-server services stopped/disabled/masked, WiFi/Bluetooth modules unloaded, HDMI disabled) and puts the SoC into a low-power state without suspending: CPU cpufreq governor is set to `powersave` (minimum frequency), the DMC devfreq governor is set to `powersave`, the NPU driver is unbound to power down its power domain, the HDMI controller is unbound, and the WiFi/Bluetooth USB modules are unloaded. The updater process keeps listening on port `8081`.
- `exit_standby` restores the saved CPU/DMC governors and NPU driver binding, drives the GPIO high, waits for FPGA power-up/configuration, rescans PCIe to re-enumerate the endpoint and assign BARs, starts `beamedge-server` (which reloads `xdma`), and waits for `/dev/xdma0_user` and port `8080` to be ready. The WiFi/Bluetooth modules and all other non-server services stay disabled (only `beamedge_power_mode.sh developer ...` loads modules/restores services) and the HDMI controller remains unbound because the board uses the serial console only.
- `restart_fpga` runs the `enter_standby` sequence followed by the `exit_standby` sequence.
- Transitions run asynchronously on the updater. A command returns immediately with `state` set to `entering_standby`, `exiting_standby` or `restarting_fpga`; clients poll `get_standby_status` until `state` becomes `running`, `standby` or `error`.
- `exit_standby` while already `running` and `enter_standby` while already `standby` return `ok:true` without starting a transition.
- While a transition is in progress, another standby command returns error `5` (BUSY). A missing or wrong token returns error `7` (UNAUTHORIZED). Standby commands are rejected with error `8` (UPDATING) while a server update is active, and `update_prepare` is rejected with error `5` while a standby transition is in progress.
- The minimum interval between standby entries (`enter_standby` or the standby-entry phase of `restart_fpga`) is `60` seconds and can be configured with `standby-min-interval-sec` in `configs/server_config.json`; configured values below `60` are raised to `60`. A standby entry within the cooldown returns error `5` with the status fields plus `retry_after_sec`. `exit_standby` may be called immediately after `enter_standby` to return to running mode; the next `enter_standby`/`restart_fpga` still observes the interval measured from the previous standby entry completion.
- Runtime standby control requires the board to have booted with FPGA power available (device-tree `fpga-power` default on and the PCIe host enumerated). It does not recover a boot-time `rk-pcie` host initialization failure; that still requires a board reboot.
- The low-level sequence is also available on the board shell as `sudo bash scripts/runtime/beamedge_fpga_standby.sh enter|exit|status`; the 60-second cooldown is enforced by the updater protocol manager.

---

_Shixuan Liu 2025_
