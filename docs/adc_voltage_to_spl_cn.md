# ADC 输出电压到声压级 (SPL) 换算

[← 返回项目主页](./README_cn.md)

<a href="./adc_voltage_to_spl.md">English</a> &nbsp;|&nbsp; <b>简体中文</b>

本文定义 ADC 电压采样到 dB SPL 的换算方法, 以及 FFT/协方差扫描链路使用的换算公式.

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
- `beam_forming_array.info` 中缺少上述任一字段时, 服务器使用默认值 `"0.0"` 和 `"1.0"`; 字段存在时必须能解析为有限数值, 且 `op-amp-gain` 必须为正.

## 2. 公式

令 `rms_voltage` 为 `voltage_samples` 去除样本均值后的交流 RMS 值. 取声压参考值 `20e-6 Pa`, 则:

$$
L_p\ [\mathrm{dB\ SPL}]
=20\log_{10}\left(\frac{\mathrm{rms\_voltage}}{1\ \mathrm{V}}\right)
-20\log_{10}\left(\text{op-amp-gain}\right)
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

## 5. 扫描数据链路的 SPL 换算

扫描链路不直接计算时域 RMS. 对于 ADC 通道 $m$ 上长度为 `N = signal_points`
的电压采样块, 先去除块均值, 再乘以 Hamming 窗 $w[n]$, 然后计算未归一化的
单边 FFT:

$$
x_{m,\mathrm{ac}}[n] = x_m[n] - \frac{1}{N}\sum_{l=0}^{N-1}x_m[l]
$$

$$
X_m(k)
=\sum_{n=0}^{N-1} w[n]\cdot x_{m,\mathrm{ac}}[n]\cdot
e^{-j2\pi kn/N},
\qquad k=0,\ldots,N/2
$$

引擎把各通道组合为向量
$\mathbf{X}(k)=[X_1(k),\ldots,X_M(k)]^T$, 并估计带内协方差矩阵
$\mathbf{R}(k)=E[\mathbf{X}(k)\mathbf{X}(k)^H]$ (跨数据块 EWMA 加相邻频点
频域平滑). `ScanForPositionPower()` 再累加带内频点的波束形成功率:

$$
P_{\mathrm{scan}}(s)
=\sum_{k\in\mathcal{B}} \mathbf{w}_{k,s}^{H}\mathbf{R}(k)\mathbf{w}_{k,s}
\approx \sum_{k\in\mathcal{B}} |X_s(k)|^2
$$

对于去除均值并加 Hamming 窗的实数采样块, 由 Parseval 定理可得:

$$
\sum_{k=0}^{N/2}|X(k)|^2
\approx \frac{N^2\overline{w^2}}{2}\cdot V_{\mathrm{rms}}^2
$$

其中 `1/2` 来自单边谱, $\overline{w^2}=(1/N)\sum_n w[n]^2$, 对 `GetWindow()`
使用的 Hamming 窗在 `N = 1024` 时约为 `0.39919` (代码按 `N` 由窗函数实际计算).
将 `V_rms²` 代入 SPL 公式, 并使用已累加的扫描功率, 可得:

$$
L_p(s)\ [\mathrm{dB\ SPL}]
=10\log_{10}P_{\mathrm{scan}}(s)
-10\log_{10}\left(\frac{N^2\overline{w^2}}{2}\right)
-20\log_{10}\left(\text{op-amp-gain}\right)
-\text{sensitivity-at-1kHz-dB}
+93.9794
$$

等价地, 令 $P_{\mathrm{dB}}=10\log_{10}P_{\mathrm{scan}}$:

$$
L_p(s)=P_{\mathrm{dB}}
-20\log_{10}N
-10\log_{10}\left(\frac{\overline{w^2}}{2}\right)
-20\log_{10}(\text{op-amp-gain})
-\text{sensitivity-at-1kHz-dB}
+93.9794
$$

### 5.1 扫描功率计算方法

令 $M$ 为阵元数, $k$ 为带内 FFT 频点索引, $s$ 为候选扫描方向. 使用与代码一致的
导向相位约定 (`scan_timedelay = -(p_m . u_s) / c`), 导向矢量为:

$$
a_{m,k,s} = \exp\left(j 2\pi f_k \frac{\mathbf{p}_m\cdot\mathbf{u}_s}{c}\right),
\qquad m=1,\ldots,M
$$

频点 $k$ 使用的协方差矩阵 $\mathbf{R}(k)$ 经过频域平滑; 平滑权重之和为 1,
因此带内功率总和保持不变.

**CBF 扫描** (`enable_scan` 时 `algorithm="cbf"`):

- 空间加权系数 $\tilde{w}_{m,s}$ (均匀或 Chebyshev) 归一化满足
  $\sum_{m=1}^{M}\tilde{w}_{m,s}=1$.
- CBF 权向量为
  $\mathbf{w}_{k,s} = [\tilde{w}_{m,s}a_{m,k,s}]_m$.
- 把各通道频谱按方向 $s$ 的导向相位和空间加权对齐, 得到该方向的等价声源频谱:

$$
X_s(k)
=\mathbf{w}_{k,s}^{H}\mathbf{X}(k)
=\sum_{m=1}^{M}\tilde{w}_{m,s}\cdot a_{m,k,s}^{*}\cdot X_m(k)
$$

- 单频点 CBF 功率用协方差矩阵展开为:

$$
P_k^{\mathrm{CBF}}(s)
=\mathbf{w}_{k,s}^{H}\mathbf{R}(k)\mathbf{w}_{k,s}
=\sum_{m=1}^{M}\sum_{n=1}^{M}
\tilde{w}_{m,s}\tilde{w}_{n,s}\cdot
a_{m,k,s}^{*}\cdot R_{mn}(k)\cdot a_{n,k,s}
$$

- 扫描总功率为:

$$
P_{\mathrm{scan}}(s)
=\sum_{k\in\mathcal{B}}P_k^{\mathrm{CBF}}(s)
$$

当协方差由单个快拍 $\mathbf{X}(k)\mathbf{X}(k)^H$ 构成时,
$P_k^{\mathrm{CBF}}(s)=|X_s(k)|^2$; 实际使用时间平滑协方差时,
$P_k^{\mathrm{CBF}}(s)=E[|X_s(k)|^2]$. 对于来自方向 $s$ 的相干平面波,
$X_m(k)=a_{m,k,s}X_0(k)$, 代入 $X_s(k)$ 后导向相位相消, 再由
$\sum_m\tilde{w}_{m,s}=1$ 得 $X_s(k)=X_0(k)$, 因此
$P_k^{\mathrm{CBF}}(s)\approx|X_s(k)|^2$.

**MVDR-DL / Capon 扫描** (默认 `algorithm="mvdr_dl"`):

- 使用原始导向矢量 $\mathbf{a}_{k,s}$ (不做加权归一化).
- 通过对角加载将条件数限制在 $10^3$:

$$
\lambda_k
=\max\left(0,\ \frac{\lambda_{\max}(\mathbf{R}(k))}{10^3}
-\lambda_{\min}(\mathbf{R}(k))\right)
$$

$$
\mathbf{R}_{\mathrm{loaded}}(k)
=\mathbf{R}(k)+\lambda_k\mathbf{I}
$$

- 单频点 Capon 功率为:

$$
P_k^{\mathrm{MVDR}}(s)
=\frac{1}{\mathbf{a}_{k,s}^{H}
\left(\mathbf{R}(k)+\lambda_k\mathbf{I}\right)^{-1}\mathbf{a}_{k,s}}
$$

- 如果协方差尚未累计满 $M$ 次更新 (`update_count < M`), 或某个频点的特征分解/
  分母无效, 该频点回退到均匀 CBF:

$$
P_k^{\mathrm{fallback}}(s)
=\frac{1}{M^2}\mathbf{a}_{k,s}^{H}\mathbf{R}(k)\mathbf{a}_{k,s}
$$

- 扫描总功率同样为 $P_{\mathrm{scan}}(s)=\sum_{k\in\mathcal{B}}P_k(s)$.
  在高信噪比平面波的声源峰值方向上, $P_k^{\mathrm{MVDR}}(s)\approx|X_s(k)|^2$;
  残余噪声和对角加载会带来少量偏置, 低信噪比时更明显. 因此基于 Parseval 的
  SPL 标定公式同时适用于 CBF 和 MVDR-DL 扫描功率.

### 5.2 频率计权

扫描 SPL 支持 IEC 61672 频率计权, 在带内 FFT 频点求和前逐频点作用于功率:

$$
P_{\mathrm{scan},w}(s)
=\sum_{k\in\mathcal{B}}G_w(f_k)P_k(s),
\qquad
G_w(f_k)=10^{L_w(f_k)/10}
$$

其中 $P_k(s)$ 是单频点 CBF 或 MVDR-DL 扫描功率, $L_w(f)$ 是频点 $f_k$ 处的
计权响应 (dB). 同一组频点权重同时适用于 CBF 和 MVDR-DL 扫描, SPL 标定偏移不变.

- **Z 计权**: 所有频率 $L_Z(f)=0$ dB, $G_Z(f)=1$, 即不记权 (平坦响应).
- **A 计权** (IEC 61672):

$$
L_A(f)
=20\log_{10}\left(
\frac{12194^2 f^4}
{(f^2+20.6^2)\sqrt{(f^2+107.7^2)(f^2+737.9^2)}(f^2+12194^2)}
\right)+2.00
$$

- **B 计权** (IEC 61672):

$$
L_B(f)
=20\log_{10}\left(
\frac{12194^2 f^3}
{(f^2+20.6^2)\sqrt{f^2+158.5^2}(f^2+12194^2)}
\right)+0.17
$$

A 和 B 计权在 1 kHz 处均为 0 dB, 因此 1 kHz 校准器在 Z/A/B 模式下读数一致.
计权限制在配置的扫描频带 `[lower_frequency, upper_frequency]` 内, 不会引入带外能量.
客户端通过 `enable_scan` 的 `"weighting":"Z"|"A"|"B"` 选择计权方式, 通过
`get_status` 的 `scan_weighting` 查询当前计权方式.

### 5.3 实现说明

- 代码实际按协方差形式 $\mathbf{w}_{k,s}^{H}\mathbf{R}(k)\mathbf{w}_{k,s}$
  直接计算 CBF 功率, 并不会为每个扫描方向单独构造波束输出时域信号;
  上面的 $X_s(k)$ 是对应方向的等价声源频谱表示.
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

### 6.1 从 dB SPL 反 log 得到线性声压

声压参考值为 $p_0 = 20\ \mu\mathrm{Pa} = 20\times10^{-6}\ \mathrm{Pa}$.
根据声压级定义:

$$
L_p = 20\log_{10}\left(\frac{p_{\mathrm{rms}}}{p_0}\right)
$$

由服务器返回的 `spl_dB` ($L_p$) 反 log 得到的线性 RMS 声压为:

$$
p_{\mathrm{rms}}
= p_0\cdot 10^{L_p/20}
= (20\times10^{-6}\ \mathrm{Pa})\cdot 10^{L_p/20}
$$

对应的线性声压幅度比和声压平方 (功率) 比分别为:

$$
\frac{p_{\mathrm{rms}}}{p_0} = 10^{L_p/20}
$$

$$
\left(\frac{p_{\mathrm{rms}}}{p_0}\right)^2 = 10^{L_p/10}
$$

例如, $L_p = 94\ \mathrm{dB\ SPL}$ 对应
$p_{\mathrm{rms}} \approx 1.002\ \mathrm{Pa}$;
$L_p = 60\ \mathrm{dB\ SPL}$ 对应
$p_{\mathrm{rms}} \approx 0.020\ \mathrm{Pa}$.

然后按需要的线性表示转换:

- **线性声压幅度** (客户端线性显示声压时使用):
  `p_ratio = 10^(spl_dB / 20)` (相对 $p_0$), 或
  `p_pa = 20e-6 * 10^(spl_dB / 20)` (单位 Pa).
  如果客户端用线性声压色标/幅度显示, 应在这个声压域内归一化.
- **线性功率/声压平方比** (对应客户端线性功率模式):
  `linear_power = 10^(spl_dB / 10)`, 即 `(p / p0)^2`.

说明:

- 对带限扫描 SPL, `p_rms` 是配置的
  `[lower_frequency, upper_frequency]` 频带内的 RMS 声压, 不一定是全带宽值.
- 不要直接对归一化值使用 `10^(raw / ...)`; 必须先通过 `min_power_mdb` 和
  `max_power_mdb` 还原 `spl_dB`.
