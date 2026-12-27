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
L_p[\text{dB SPL}]
=20\log_{10}\left(\frac{\mathrm{rms\_voltage}}{1\text{ V}}\right)
-20\log_{10}\left(\text{op-amp-gain}\right)
-\text{sensitivity-at-1kHz-dB}
+93.9794
$$

其中常数 `93.9794 = -20*log10(20e-6)`. 不需要更改两个参数的单位或名称.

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

对于长度为 `N = signal_points` 的电压采样块, 构造长度为 `M` 的通道向量
`x[n]`, 去除块均值, 乘以 Hamming 窗 `w[n]`, 然后计算未归一化的单边 FFT:

$$
\mathbf{x}[n]=[x_1[n],\ldots,x_M[n]]^T,
\qquad
\bar{\mathbf{x}}=\frac{1}{N}\sum_{n=0}^{N-1}\mathbf{x}[n]
$$

$$
\mathbf{X}(k)
=\sum_{n=0}^{N-1}w[n]\left(\mathbf{x}[n]-\bar{\mathbf{x}}\right)
e^{-j2\pi kn/N},
\qquad k=0,\ldots,N/2
$$

引擎跨数据块和相邻频点估计带内协方差矩阵:

$$
\mathbf{R}(k)=E\left[\mathbf{X}(k)\mathbf{X}(k)^H\right]
$$

`ScanForPositionPower()` 累加带内频点的波束形成功率:

$$
P_{\mathrm{scan}}(s)
=\sum_{k\in\mathcal{B}}\mathbf{w}_{k,s}^H\mathbf{R}(k)\mathbf{w}_{k,s}
$$

对于去除均值并加 Hamming 窗的实数采样块, 由 Parseval 定理可得:

$$
\sum_{k=0}^{N/2}|X(k)|^2
\approx\frac{N^2\overline{w^2}}{2}\cdot V_{\mathrm{rms}}^2
$$

其中 `mean(w^2)` 是 `GetWindow()` 使用的 Hamming 窗均方值 (在 `N = 1024` 时
约为 `0.39919`; 代码按 `N` 由实际窗函数计算). 将 `V_rms^2` 代入 SPL 公式可得:

$$
L_p(s)[\text{dB SPL}]
=10\log_{10}P_{\mathrm{scan}}(s)
-10\log_{10}\left(\frac{N^2\overline{w^2}}{2}\right)
-20\log_{10}\left(\text{op-amp-gain}\right)
-\text{sensitivity-at-1kHz-dB}
+93.9794
$$

等价地, 令 `P_dB = 10*log10(P_scan)`:

$$
L_p(s)=P_{\mathrm{dB}}
-20\log_{10}N
-10\log_{10}\left(\frac{\overline{w^2}}{2}\right)
-20\log_{10}(\text{op-amp-gain})
-\text{sensitivity-at-1kHz-dB}
+93.9794
$$

### 5.1 扫描功率计算方法

令 `M` 为阵元数, `k` 为带内 FFT 频点索引, `s` 为候选扫描方向. 使用与代码一致的
导向相位约定 (`scan_timedelay = -(p_m . u_s) / c`):

$$
\left[\mathbf{a}_{k,s}\right]_m
=\exp\left(j2\pi f_k\frac{\mathbf{p}_m\cdot\mathbf{u}_s}{c}\right),
\qquad m=1,\ldots,M
$$

频点 `k` 使用的协方差矩阵 `R(k)` 经过频域平滑, 平滑权重之和为 1, 因此带内功率
总和保持不变.

**CBF 扫描** (`enable_scan` 时 `algorithm="cbf"`):

- 空间加权向量归一化满足权重之和为 1:

$$
\tilde{\mathbf{w}}_s=[\tilde{w}_{m,s}]_{m=1}^{M},
\qquad
\sum_{m=1}^{M}\tilde{w}_{m,s}=1
$$

- CBF 权向量为逐元素乘积:

$$
\mathbf{w}_{k,s}=\tilde{\mathbf{w}}_s\odot\mathbf{a}_{k,s}
$$

- 把各通道频谱按方向 `s` 的导向相位和空间加权对齐, 得到等价声源频谱:

$$
X_s(k)=\mathbf{w}_{k,s}^H\mathbf{X}(k)
$$

- 单频点和扫描总 CBF 功率为:

$$
P_k^{\mathrm{CBF}}(s)=\mathbf{w}_{k,s}^H\mathbf{R}(k)\mathbf{w}_{k,s}
$$

$$
P_{\mathrm{scan}}(s)=\sum_{k\in\mathcal{B}}P_k^{\mathrm{CBF}}(s)
$$

采用单快拍协方差时, `P_k^CBF(s) = |X_s(k)|^2`; 使用时间平滑协方差时,
`P_k^CBF(s) = E[|X_s(k)|^2]`. 对于来自方向 `s` 的相干平面波, 各通道频谱经导向
对齐并由归一化加权合成后, `P_k^CBF(s) ≈ |X_s(k)|^2`.

**MVDR-DL / Capon 扫描** (默认 `algorithm="mvdr_dl"`):

- 使用原始导向矢量 `a_{k,s}`, 不做加权归一化.
- 通过对角加载将条件数限制在 `10^3`:

$$
\lambda_k
=\max\left(0,\frac{\lambda_{\max}(\mathbf{R}(k))}{10^3}
-\lambda_{\min}(\mathbf{R}(k))\right),
\qquad
\mathbf{R}_{\mathrm{loaded}}(k)=\mathbf{R}(k)+\lambda_k\mathbf{I}
$$

- 单频点 Capon 功率为:

$$
P_k^{\mathrm{MVDR}}(s)
=\frac{1}{\mathbf{a}_{k,s}^H\mathbf{R}_{\mathrm{loaded}}(k)^{-1}\mathbf{a}_{k,s}}
$$

- 如果协方差尚未累计满 `M` 次更新 (`update_count < M`), 或某个频点的特征分解/
  分母无效, 该频点回退到均匀 CBF:

$$
P_k^{\mathrm{fallback}}(s)
=\frac{1}{M^2}\mathbf{a}_{k,s}^H\mathbf{R}(k)\mathbf{a}_{k,s}
$$

- 扫描总功率为:

$$
P_{\mathrm{scan}}(s)=\sum_{k\in\mathcal{B}}P_k(s)
$$

在高信噪比平面波的声源峰值方向上, `P_k^MVDR(s) ≈ |X_s(k)|^2`; 残余噪声和对角
加载会带来少量偏置, 低信噪比时更明显. 因此基于 Parseval 的 SPL 标定公式同时
适用于 CBF 和 MVDR-DL 扫描功率.

### 5.1.1 CBF 扫描功率的高效维护

服务器在数据块到来时维护每个候选扫描方向、每个频点的 CBF 功率. 令

$$
\mathbf{W}(k)
=\left[\mathbf{w}_{k,1},\ldots,\mathbf{w}_{k,S}\right]
\in\mathbb{C}^{M\times S}
$$

为频点 `k` 上 `S` 个扫描方向的 CBF 权矩阵, `X_t(k)` 为第 `t` 个数据块的
通道频谱向量 (`M` 维复向量). 协方差指数滑动平均以及内部频点的频域平滑为:

$$
\bar{\mathbf{R}}_t(k)
=(1-\alpha)\bar{\mathbf{R}}_{t-1}(k)
+\alpha\mathbf{X}_t(k)\mathbf{X}_t(k)^H
$$

$$
\mathbf{R}_t(k)
=\beta_{-1}\bar{\mathbf{R}}_t(k-1)
+\beta_0\bar{\mathbf{R}}_t(k)
+\beta_1\bar{\mathbf{R}}_t(k+1)
$$

其中 `α = 2/(N_snap + 1)` 是协方差指数滑动平均系数, `β_0 = γ`,
`β_{-1} = β_1 = (1 - γ)/2` 是频域平滑权重; `N_snap` 为 `snapshot_window_size`,
`γ` 为 `covariance_average_index` (默认 `0.8`). 边界频点 `k <= 1` 和 Nyquist
频点 `k = N/2` 使用均值协方差 `R_bar_t(k)`, 而不是平滑后的 `R_t(k)`.

定义单频点 CBF 功率向量:

$$
\mathbf{p}_t(k)
=\operatorname{diag}\left(
\mathbf{W}(k)^H\mathbf{R}_t(k)\mathbf{W}(k)
\right)
=\left[P_{k,t}^{\mathrm{CBF}}(s)\right]_{s=1}^{S}
$$

其中 `diag(.)` 取矩阵对角元素, `|.|^2` 表示逐元素模平方. 由于协方差更新和
频域平滑对 `X_t(k) X_t(k)^H` 都是线性的, 单频点功率向量满足精确递推:

$$
\mathbf{p}_t(k)
=(1-\alpha)\mathbf{p}_{t-1}(k)
+\alpha\mathbf{g}_t(k)
$$

$$
\mathbf{g}_t(k)
=\beta_{-1}\left|\mathbf{W}(k)^H\mathbf{X}_t(k-1)\right|^{\circ 2}
+\beta_0\left|\mathbf{W}(k)^H\mathbf{X}_t(k)\right|^{\circ 2}
+\beta_1\left|\mathbf{W}(k)^H\mathbf{X}_t(k+1)\right|^{\circ 2}
$$

对于边界频点 `k <= 1` 和 Nyquist 频点, 递推退化为
`g_t(k) = |W(k)^H X_t(k)|^2`.

对每个内部频点, 当前数据块相关的投影矩阵通过一次矩阵乘法计算:

$$
\mathbf{Y}_t(k)
=\mathbf{W}(k)^H
\left[\mathbf{X}_t(k-1),\mathbf{X}_t(k),\mathbf{X}_t(k+1)\right]
\in\mathbb{C}^{S\times 3}
$$

随后由 `Y_t(k)` 的三列按权重求模平方和得到 `g_t(k)`.
算法线程为每个数据块计算通道 FFT 频谱, 并捕获轻量的频谱快照 (扫描频带及左右
各一个相邻频点), 按扫描输出节拍与扫描元数据一起批量发布; 扫描线程按时间顺序用
上述递推处理每个数据块, 并复用共享 worker 线程池; CBF 投影只在扫描路径中计算.

只有主波束形成器或 MVDR-DL 扫描需要时才更新协方差矩阵; 仅扫描的 CBF 模式跳过
协方差矩阵更新, 直接使用已计算的频谱进行扫描更新. 创建新的扫描权计划, 拟合参数
变化, 或数据块 epoch 不连续时, 如果存在协方差快照则由该帧协方差快照初始化
`p_t(k)`, 仅扫描 CBF 模式下则由最新数据块频谱初始化:

$$
\mathbf{p}_t(k)
=\operatorname{diag}\left(
\mathbf{W}(k)^H\mathbf{R}_t(k)\mathbf{W}(k)
\right)
$$

扫描线程读取 `p_t(k)` 并形成计权扫描输出:

$$
\mathbf{P}_{\mathrm{scan},w}
=\sum_{k\in\mathcal{B}}G_w(f_k)\mathbf{p}_t(k),
\qquad
\mathbf{P}_{\mathrm{scan},w}\in\mathbb{R}^{S}
$$

其中 `G_w(f_k)` 为频率计权功率增益. 该结果与按方向逐一求和
`G_w(f_k) w_{k,s}^H R_t(k) w_{k,s}` 相等, 同时避免在扫描线程中对每个扫描
方向重新计算协方差二次型.

### 5.2 频率计权

扫描 SPL 支持 IEC 61672 频率计权, 在带内 FFT 频点求和前逐频点作用于功率:

$$
P_{\mathrm{scan},w}(s)
=\sum_{k\in\mathcal{B}}G_w(f_k)P_k(s),
\qquad
G_w(f_k)=10^{L_w(f_k)/10}
$$

其中 `P_k(s)` 是单频点 CBF 或 MVDR-DL 扫描功率, `L_w(f_k)` 是频点处的计权响应
(dB). 同一组频点权重同时适用于 CBF 和 MVDR-DL 扫描, SPL 标定偏移不变.

- **Z 计权**: 所有频率 `L_Z(f) = 0 dB`, `G_Z(f) = 1`, 即不记权 (平坦响应).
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

A 和 B 计权在 1 kHz 处归一化为 `0 dB`, 因此 1 kHz 校准器在 Z/A/B 模式下读数一致.
计权限制在配置的扫描频带 `[lower_frequency, upper_frequency]` 内, 不会引入带外能量.
客户端通过 `enable_scan` 的 `"weighting":"Z"|"A"|"B"` 选择计权方式, 通过
`get_status` 的 `scan_weighting` 查询当前计权方式.

### 5.3 实现说明

- CBF 功率由协方差形式 `w^H R w` 定义; 扫描线程利用逐块频谱快照维护其等价的
  逐频点功率, 详见 5.1.1 节. 不会为每个扫描方向单独构造波束输出时域信号;
  上面的 `X_s(k)` 是对应方向的等价声源频谱表示.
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

声压参考值为 `p0 = 20e-6 Pa`. 根据声压级定义:

$$
L_p=20\log_{10}\left(\frac{p_{\mathrm{rms}}}{p_0}\right)
$$

由服务器返回的 `spl_dB` (`L_p`) 反 log 得到的线性 RMS 声压为:

$$
p_{\mathrm{rms}}
=p_0\cdot 10^{L_p/20}
=(20\times10^{-6}\text{ Pa})\cdot 10^{L_p/20}
$$

对应的线性声压幅度比和声压平方 (功率) 比分别为:

$$
\frac{p_{\mathrm{rms}}}{p_0}=10^{L_p/20}
$$

$$
\left(\frac{p_{\mathrm{rms}}}{p_0}\right)^2=10^{L_p/10}
$$

例如, `L_p = 94 dB SPL` 对应 `p_rms ≈ 1.002 Pa`; `L_p = 60 dB SPL` 对应
`p_rms ≈ 0.020 Pa`.

然后按需要的线性表示转换:

- **线性声压幅度** (客户端线性显示声压时使用):
  `p_ratio = 10^(spl_dB / 20)` (相对 `p0`), 或
  `p_pa = 20e-6 * 10^(spl_dB / 20)` (单位 Pa).
  如果客户端用线性声压色标/幅度显示, 应在这个声压域内归一化.
- **线性功率/声压平方比** (对应客户端线性功率模式):
  `linear_power = 10^(spl_dB / 10)`, 即 `(p / p0)^2`.

说明:

- 对带限扫描 SPL, `p_rms` 是配置的
  `[lower_frequency, upper_frequency]` 频带内的 RMS 声压, 不一定是全带宽值.
- 不要直接对归一化值使用 `10^(raw / ...)`; 必须先通过 `min_power_mdb` 和
  `max_power_mdb` 还原 `spl_dB`.
