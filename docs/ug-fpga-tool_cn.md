# *FPGA 控制器命令工具使用说明*

[← 返回项目主页](./README_cn.md)

<a href="./ug-fpga-tool.md">English</a> &nbsp;|&nbsp; <b>简体中文</b>

`fpga_tool` 通过 XDMA 读写 FPGA 寄存器和内存. 使用前先加载 XDMA 驱动
(`scripts/debug/mount_xdma.sh`).

命令后的选项和位置参数可以按任意顺序排列; 文件名若以 `-` 开头可用 `--`
结束选项解析. `fpga_tool --help` 和 `fpga_tool <command> --help` 可查看内置帮助.

## 模块名

| 模块 | 类型 | 说明 |
| :--- | :--- | :--- |
| `adc` | 设备 | ADC 控制器 |
| `dma` | 设备 | AXI DMA |
| `cbuf` | 设备 | 环形缓冲 |
| `fir` | 设备 | FIR 滤波器组 |
| `pdly` | 设备 | 预延迟单元 |
| `ddr` | 内存 | DDR RAM |
| `fir-bram` | 内存 | FIR 系数 BRAM |
| `sg-bram` | 内存 | SG 描述符 BRAM |
| `cbuf-bram` | 内存 | 环形缓冲 BRAM |

模块名不区分大小写, `_` 和 `-` 等价 (`sg_bram` 和 `sg-bram` 都可以).

## 命令

### `list <module>`

列出设备模块的全部寄存器.

```bash
fpga_tool list dma
fpga_tool list adc
```

### `read <module> <offset|register>`

读取设备寄存器, 或读取内存模块的一个 32 位字.

```bash
fpga_tool read adc 0x04
fpga_tool read adc ADC_SCI
fpga_tool read fir FIR_LEN
fpga_tool read ddr 0x0c
```

设备模块的第二个参数既可以是数字偏移(十六进制或十进制, 必须 4 字节对齐),
也可以是设备寄存器表中的寄存器名(不区分大小写, `-` 和 `_` 等价; 可用
`list <module>` 查看全部名称).

### `write <module> <offset|register> <value>`

写入设备寄存器, 或向内存模块写入一个 32 位字.

```bash
fpga_tool write adc 0x0c 0x00
fpga_tool write adc ADC_SCI 0x1F4
fpga_tool write fir FIR_LEN 0x100
fpga_tool write ddr 0x0c 0xFF
```

`value` 为 32 位无符号整数, 支持十六进制或十进制.

### `dump <module> <file> --size <bytes> [--offset <offset>]`

读取一段内存数据并保存到文件.

```bash
fpga_tool dump sg-bram r_data.bin --size 65536 --offset 0
fpga_tool dump ddr dump.bin --size 4096
```

- `--size` / `-s`: 传输字节数 (必填)
- `--offset` / `-f`: 内存偏移字节数 (默认 `0`)
- `--config` / `-c`: FPGA 配置文件
  (默认 `./configs/hardware/fpga_config.json`)

### `load <module> <file> [--offset <offset>] [--size <bytes>]`

将文件内容写入内存模块.

```bash
fpga_tool load sg-bram w_data.bin
fpga_tool load sg-bram w_data.bin --offset 0x04 --size 1024
```

- 省略 `--size` 时使用整个输入文件大小
- `--offset` / `-f`: 内存偏移字节数 (默认 `0`)
- `--config` / `-c`: FPGA 配置文件
  (默认 `./configs/hardware/fpga_config.json`)

## 通用选项

| 选项 | 说明 |
| :--- | :--- |
| `-c`, `--config <file>` | FPGA 配置文件 (默认 `./configs/hardware/fpga_config.json`) |
| `-h`, `--help` | 显示帮助 |

## 短参数形式

`-p/-m/-f/-v/-s/-i/-o` 短参数形式支持任意位置的参数:

```text
-p, --op      r / w / l  (也接受 read / write / list)
-m, --module  模块名
-f, --offset  寄存器或内存偏移
-v, --value   写入值
-s, --size    传输大小 (load 时可用 FILE_SIZE)
-i, --input   输入文件
-o, --output  输出文件
```

示例:

```bash
fpga_tool -m adc -f 0x04 -p r
fpga_tool -o r_data.bin -s 65536 -m sg_bram -p r -f 0
fpga_tool -i w_data.bin -m sg_bram -p w
```

---

_Shixuan Liu 2025_
