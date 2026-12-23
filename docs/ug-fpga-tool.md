# *Usage of FPGA Controller Command Tool*

[← Back to home](../README.md)

<b>English</b> &nbsp;|&nbsp; <a href="./ug-fpga-tool_cn.md">简体中文</a>

`fpga_tool` reads and writes FPGA registers and memory through XDMA. Load the
XDMA driver first (`scripts/debug/mount_xdma.sh`).

Options and positional arguments can appear in any order after the command.
Use `--` to pass a filename that starts with `-`. Run `fpga_tool --help` or
`fpga_tool <command> --help` for built-in help.

## Modules

| Module | Type | Description |
| :--- | :--- | :--- |
| `adc` | device | ADC Controller |
| `dma` | device | AXI DMA |
| `cbuf` | device | Circular Buffer |
| `fir` | device | FIR Filter Bank |
| `pdly` | device | Pre-delay Unit |
| `ddr` | memory | DDR RAM |
| `fir-bram` | memory | FIR coefficient BRAM |
| `sg-bram` | memory | SG descriptor BRAM |
| `cbuf-bram` | memory | Circular buffer BRAM |

Module names are case-insensitive; `_` and `-` are interchangeable
(`sg_bram` and `sg-bram` are equivalent).

## Commands

### `list <module>`

List all registers of a device module.

```bash
fpga_tool list dma
fpga_tool list adc
```

### `read <module> <offset|register>`

Read a device register, or a 32-bit word from a memory module.

```bash
fpga_tool read adc 0x04
fpga_tool read adc ADC_SCI
fpga_tool read fir FIR_LEN
fpga_tool read ddr 0x0c
```

For device modules, the second argument can be either a numeric offset
(hexadecimal or decimal, 4-byte aligned) or a register name from the device
register table (case-insensitive, `-` and `_` interchangeable; `list <module>`
shows all names).

### `write <module> <offset|register> <value>`

Write a device register, or a 32-bit word to a memory module.

```bash
fpga_tool write adc 0x0c 0x00
fpga_tool write adc ADC_SCI 0x1F4
fpga_tool write fir FIR_LEN 0x100
fpga_tool write ddr 0x0c 0xFF
```

`value` is a 32-bit unsigned integer in hexadecimal or decimal.

### `dump <module> <file> --size <bytes> [--offset <offset>]`

Read a memory range into a file.

```bash
fpga_tool dump sg-bram r_data.bin --size 65536 --offset 0
fpga_tool dump ddr dump.bin --size 4096
```

- `--size`, `-s`: transfer size in bytes (required)
- `--offset`, `-f`: memory offset in bytes (default `0`)
- `--config`, `-c`: FPGA config JSON
  (default `./configs/hardware/fpga_config.json`)

### `load <module> <file> [--offset <offset>] [--size <bytes>]`

Write file contents into a memory module.

```bash
fpga_tool load sg-bram w_data.bin
fpga_tool load sg-bram w_data.bin --offset 0x04 --size 1024
```

- If `--size` is omitted, the whole input file size is used.
- `--offset`, `-f`: memory offset in bytes (default `0`)
- `--config`, `-c`: FPGA config JSON
  (default `./configs/hardware/fpga_config.json`)

## Common Options

| Option | Description |
| :--- | :--- |
| `-c`, `--config <file>` | FPGA config JSON (default `./configs/hardware/fpga_config.json`) |
| `-h`, `--help` | Show help |

## Short Flag Form

The `-p/-m/-f/-v/-s/-i/-o` short flag form accepts arguments in any order:

```text
-p, --op      r / w / l  (also accepts read / write / list)
-m, --module  module name
-f, --offset  register or memory offset
-v, --value   value to write
-s, --size    transfer size (or FILE_SIZE for load)
-i, --input   input file
-o, --output  output file
```

Examples:

```bash
fpga_tool -m adc -f 0x04 -p r
fpga_tool -o r_data.bin -s 65536 -m sg_bram -p r -f 0
fpga_tool -i w_data.bin -m sg_bram -p w
```

---

_Shixuan Liu 2025_
