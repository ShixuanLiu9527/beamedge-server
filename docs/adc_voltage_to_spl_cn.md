# ADC 输出电压到声压级 (SPL) 换算

[← 返回项目主页](./README_cn.md)

<a href="./adc_voltage_to_spl.md">English</a> &nbsp;|&nbsp; <b>简体中文</b>

本文定义 ADC 电压采样到 dB SPL 的换算方法, 以及当前 FFT/协方差扫描链路使用的扩展公式.

## 1. 参数

```json
{
  "sensitivity-at-1kHz-dB": "-42.0",
  "op-amp-gain": "92.92"
}
```

- `sensitivity-at-1kHz-dB`: 麦克风在 1 kHz 处的有符号灵敏度, 单位 dB re 1 V/Pa RMS.
- `op-amp-gain`: 从麦克风输出到 ADC 测量点的整体线性电压增益, 单位 V/V.
- `voltage_samples`: ADC 测量点处的瞬时电压采样值, 单位 V.
- 为兼容旧版本配置, `beam_forming_array.info` 中缺少上述任一字段时, 服务器使用默认值 `"-42.0"` 和 `"92.92"`; 字段存在时必须能解析为有限数值, 且 `op-amp-gain` 必须为正.

## 2. 公式

令 `rms_voltage` 为 `voltage_samples` 去除样本均值后的交流 RMS 值. 取声压参考值 `20e-6 Pa`, 则:

$$
L_p\ [\mathrm{dB\ SPL}]
=20\log_{10}\!\left(\frac{\mathrm{rms\_voltage}}{1\ \mathrm{V}}\right)
-20\log_{10}\!\left(\text{op-amp-gain}\right)
-\text{sensitivity-at-1kHz-dB}
+93.9794
$$

其中常数 $93.9794=-20\log_{10}(20\times10^{-6})$. 不需要更改两个参数的单位或名称.

## 3. 伪代码

```text
CONSTANT spl_reference_offset_dB = 93.9794   # -20*log10(20e-6 Pa)

INPUT
    voltage_samples[0..N-1]                 # 瞬时 ADC 电压, V
    "sensitivity-at-1kHz-dB"                # 有符号, dB re 1 V/Pa RMS
    "op-amp-gain"                           # 线性, V/V

# 去除直流并计算交流电压 RMS
mean_voltage = sum(voltage_samples[i] for i = 0..N-1) / N
sum_squares = 0
for i = 0 to N-1:
    ac_voltage = voltage_samples[i] - mean_voltage
    sum_squares = sum_squares + ac_voltage^2
rms_voltage = sqrt(sum_squares / N)

# 直接换算到 dB 域的 SPL
spl_dB = 20 * log10(rms_voltage / 1 V)
         - 20 * log10("op-amp-gain")
         - "sensitivity-at-1kHz-dB"
         + spl_reference_offset_dB

RETURN spl_dB
```

## 4. 说明

- 单个瞬时采样不能表示 SPL; 必须使用一段采样及其交流 RMS 值.
- 结果是在未削顶, 使用 1 kHz 灵敏度和典型平坦频响条件下的标称, 未计权 dB SPL 估计. 麦克风灵敏度容差约为 ±3 dB.
- 如果 ADC 输出有符号码值而不是电压, 先转换为电压, 再直接套用上述伪代码.

## 5. 对当前扫描数据链路的扩展

扫描链路不直接计算时域 RMS. 对于长度为 `N = signal_points` 的电压采样块,
`BeamFormingElement::RunDFT()` 会先去除块均值, 再乘以 Hamming 窗 `w[n]`, 然后计算
未归一化的单边 FFT `X(k)`. 引擎构造带内协方差矩阵 `R(k) = E[X(k) X(k)^H]`,
并由 `ScanForPositionPower()` 累加带内频点的波束形成功率:

$$
P_{\mathrm{scan}}(s)
=\sum_{k\in\mathcal{B}} \mathbf{w}_{k,s}^{H}\mathbf{R}(k)\mathbf{w}_{k,s}
\approx \sum_{k\in\mathcal{B}} |X_s(k)|^2
$$

对于去除均值并加 Hamming 窗的实数采样块, 由 Parseval 定理可得:

$$
\sum_{k=0}^{N/2}|X(k)|^2
\approx \frac{N^2\overline{w^2}}{2}\,V_{\mathrm{rms}}^2
$$

其中 `1/2` 来自单边谱, $\overline{w^2}=(1/N)\sum_n w[n]^2$, 对 `GetWindow()`
使用的 Hamming 窗在 `N = 1024` 时约为 `0.39919` (代码中按当前 `N` 由窗函数实际计算).
将 `V_rms²` 代入 SPL 公式, 并使用已累加的扫描功率, 可得:

$$
L_p(s)\ [\mathrm{dB\ SPL}]
=10\log_{10}P_{\mathrm{scan}}(s)
-10\log_{10}\!\left(\frac{N^2\overline{w^2}}{2}\right)
-20\log_{10}\!\left(\text{op-amp-gain}\right)
-\text{sensitivity-at-1kHz-dB}
+93.9794
$$

等价地, 令 $P_{\mathrm{dB}}=10\log_{10}P_{\mathrm{scan}}$:

$$
L_p(s)=P_{\mathrm{dB}}
-20\log_{10}N
-10\log_{10}\!\left(\frac{\overline{w^2}}{2}\right)
-20\log_{10}(\text{op-amp-gain})
-\text{sensitivity-at-1kHz-dB}
+93.9794
$$

### 5.1 实现说明

- `SCAN_DATA` 的最小/最大值归一化载荷携带 dB SPL 数值 (数据头
  `min_power_mdb` / `max_power_mdb` 为 mdB SPL), 报文布局见
  [网络协议](protocol_cmd_cn.md).
- 由于扫描只使用 `lower_frequency` 到 `upper_frequency` 之间的带内协方差频点,
  结果是带限 SPL 估计. 完全位于带内的信号与采样块交流 RMS 公式一致; 带外能量不计入.
- 协方差频域平滑权重之和为 1, 因此不会改变带内总功率.
- 扫描输出在取 `log10` 前会钳位到很小的正下限, 避免静音或全零频点产生 `-inf`.

## 6. 客户端扫描数据转换

`SCAN_DATA` 载荷值是经过最小/最大值归一化的 `uint16` 数值. 客户端先使用
`min_power_mdb` 和 `max_power_mdb` 还原 dB SPL:

```text
spl_dB = min_power_mdb / 1000
       + (raw / 65535.0) * (max_power_mdb - min_power_mdb) / 1000
```

然后按需要的线性表示转换:

- 线性功率/声压平方比 (对应客户端现有线性功率模式):
  `linear_power = 10^(spl_dB / 10)`, 即 `(p / p0)^2`.
- 线性声压幅度:
  `p_ratio = 10^(spl_dB / 20)`, 即 `p / p0`, 以及
  `p_pa = 20e-6 * p_ratio`.

不要直接对归一化值使用 `10^(raw / ...)`; 必须先通过 `min_power_mdb` 和
`max_power_mdb` 还原 `spl_dB`.
