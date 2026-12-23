# ADC Output Voltage to Sound Pressure Level

[← Back to home](../README.md)

<b>English</b> &nbsp;|&nbsp; <a href="./adc_voltage_to_spl_cn.md">简体中文</a>

This document defines how ADC voltage samples are converted to dB SPL, including
the conversion used by the FFT/covariance scan pipeline.

## 1. Parameters

```json
{
  "sensitivity-at-1kHz-dB": "-42.0",
  "op-amp-gain": "92.92"
}
```

- `sensitivity-at-1kHz-dB`: signed microphone sensitivity in dB re 1 V/Pa RMS at 1 kHz.
- `op-amp-gain`: overall linear voltage gain from the microphone output to the ADC measurement point, in V/V.
- `voltage_samples`: instantaneous ADC voltages in volts at that measurement point.
- If either field is absent from `beam_forming_array.info`, the server uses the defaults `"0.0"` and `"1.0"`. When present, the strings must parse as finite numbers and `op-amp-gain` must be positive.

## 2. Formula

Let `rms_voltage` be the AC RMS value of `voltage_samples`, after subtracting the sample mean. With the SPL reference pressure `20e-6 Pa`:

$$
L_p\ [\mathrm{dB\ SPL}]
=20\log_{10}\left(\frac{\mathrm{rms\_voltage}}{1\ \mathrm{V}}\right)
-20\log_{10}\left(\text{op-amp-gain}\right)
-\text{sensitivity-at-1kHz-dB}
+93.9794
$$

The constant is $-20\log_{10}(20\times10^{-6})$. No change of units or renaming of the two parameters is required.

## 3. Pseudocode

```text
CONSTANT spl_reference_offset_dB = 93.9794   # -20*log10(20e-6 Pa)

INPUT
    voltage_samples[0..N-1]                 # instantaneous ADC voltage, V
    "sensitivity-at-1kHz-dB"                # signed dB re 1 V/Pa RMS
    "op-amp-gain"                           # linear V/V

# Remove DC and compute the RMS value of the AC voltage
mean_voltage = sum(voltage_samples[i] for i = 0..N-1) / N
sum_squares = 0
for i = 0 to N-1:
    ac_voltage = voltage_samples[i] - mean_voltage
    sum_squares = sum_squares + ac_voltage^2
rms_voltage = sqrt(sum_squares / N)

# SPL directly in the dB domain
spl_dB = 20 * log10(rms_voltage / 1 V)
         - 20 * log10("op-amp-gain")
         - "sensitivity-at-1kHz-dB"
         + spl_reference_offset_dB

RETURN spl_dB
```

## 4. Notes

- A single instantaneous sample is not an SPL; use a block of samples and its AC RMS value.
- The result is a nominal, unweighted dB SPL estimate for an unclipped signal, using the 1 kHz sensitivity and the typical flat response. The microphone sensitivity tolerance is about ±3 dB.
- If the ADC gives signed codes instead of volts, convert the codes to volts first, then use the pseudocode above unchanged.

## 5. Scan Pipeline SPL Conversion

The scan path does not compute a time-domain RMS directly. For each block of
`N = signal_points` voltage samples on ADC channel $m$, the sample mean is
subtracted, the Hamming window $w[n]$ is applied, and an unnormalized one-sided
FFT is computed:

$$
x_{m,\mathrm{ac}}[n] = x_m[n] - \frac{1}{N}\sum_{l=0}^{N-1}x_m[l]
$$

$$
X_m(k)
=\sum_{n=0}^{N-1} w[n]\cdot x_{m,\mathrm{ac}}[n]\cdot
e^{-j2\pi kn/N},
\qquad k=0,\ldots,N/2
$$

The engine stacks all channels into the vector
$\mathbf{X}(k)=[X_1(k),\ldots,X_M(k)]^T$ and estimates the in-band covariance
matrices $\mathbf{R}(k)=E[\mathbf{X}(k)\mathbf{X}(k)^H]$ (EWMA over blocks plus
adjacent-bin frequency smoothing). `ScanForPositionPower()` then sums the
beamformed power over the in-band bins:

$$
P_{\mathrm{scan}}(s)
=\sum_{k\in\mathcal{B}} \mathbf{w}_{k,s}^{H}\mathbf{R}(k)\mathbf{w}_{k,s}
\approx \sum_{k\in\mathcal{B}} |X_s(k)|^2
$$

For the real AC-coupled, Hamming-windowed block, Parseval's relation gives:

$$
\sum_{k=0}^{N/2}|X(k)|^2
\approx \frac{N^2\overline{w^2}}{2}\cdot V_{\mathrm{rms}}^2
$$

where `1/2` accounts for the one-sided spectrum and
$\overline{w^2}=(1/N)\sum_n w[n]^2\approx 0.39919$ for the Hamming window used
by `GetWindow()` (the exact value is computed from the window at `N`). Substituting
`V_rms²` into the SPL formula and using the already summed scan power gives:

$$
L_p(s)\ [\mathrm{dB\ SPL}]
=10\log_{10}P_{\mathrm{scan}}(s)
-10\log_{10}\left(\frac{N^2\overline{w^2}}{2}\right)
-20\log_{10}\left(\text{op-amp-gain}\right)
-\text{sensitivity-at-1kHz-dB}
+93.9794
$$

Equivalently, with $P_{\mathrm{dB}}=10\log_{10}P_{\mathrm{scan}}$:

$$
L_p(s)=P_{\mathrm{dB}}
-20\log_{10}N
-10\log_{10}\left(\frac{\overline{w^2}}{2}\right)
-20\log_{10}(\text{op-amp-gain})
-\text{sensitivity-at-1kHz-dB}
+93.9794
$$

### 5.1 Scan Power Calculation

Let $M$ be the array element count, $k$ the in-band FFT bin index, and $s$ a
candidate scan direction. Using the same steering phase convention as the
implementation (`scan_timedelay = -(p_m . u_s) / c`), the steering vector is:

$$
a_{m,k,s} = \exp\left(j 2\pi f_k \frac{\mathbf{p}_m\cdot\mathbf{u}_s}{c}\right),
\qquad m=1,\ldots,M
$$

The covariance matrix used at bin $k$ is the frequency-smoothed estimate
$\mathbf{R}(k)$; its smoothing weights sum to one, so the summed in-band power is
preserved.

**CBF scan** (`enable_scan` with `algorithm="cbf"`):

- The spatial taper weights $\tilde{w}_{m,s}$ (uniform or Chebyshev) are
  normalized so that $\sum_{m=1}^{M}\tilde{w}_{m,s}=1$.
- The CBF weight vector is
  $\mathbf{w}_{k,s} = [\tilde{w}_{m,s}a_{m,k,s}]_m$.
- Aligning the channel spectra with the direction-$s$ steering phase and spatial
  taper gives the equivalent source spectrum for direction $s$:

$$
X_s(k)
=\mathbf{w}_{k,s}^{H}\mathbf{X}(k)
=\sum_{m=1}^{M}\tilde{w}_{m,s}\cdot a_{m,k,s}^{*}\cdot X_m(k)
$$

- The per-bin CBF power expanded with the covariance matrix is:

$$
P_k^{\mathrm{CBF}}(s)
=\mathbf{w}_{k,s}^{H}\mathbf{R}(k)\mathbf{w}_{k,s}
=\sum_{m=1}^{M}\sum_{n=1}^{M}
\tilde{w}_{m,s}\tilde{w}_{n,s}\cdot
a_{m,k,s}^{*}\cdot R_{mn}(k)\cdot a_{n,k,s}
$$

- The summed CBF scan power is:

$$
P_{\mathrm{scan}}(s)
=\sum_{k\in\mathcal{B}}P_k^{\mathrm{CBF}}(s)
$$

For a single-snapshot covariance $\mathbf{X}(k)\mathbf{X}(k)^H$,
$P_k^{\mathrm{CBF}}(s)=|X_s(k)|^2$; with the time-smoothed covariance used by
the server, $P_k^{\mathrm{CBF}}(s)=E[|X_s(k)|^2]$. For a coherent plane wave
arriving from direction $s$, $X_m(k)=a_{m,k,s}X_0(k)$; substituting into
$X_s(k)$ cancels the steering phases and the normalized taper gives
$\sum_m\tilde{w}_{m,s}=1$, so $X_s(k)=X_0(k)$ and
$P_k^{\mathrm{CBF}}(s)\approx|X_s(k)|^2$.

**MVDR-DL / Capon scan** (default `algorithm="mvdr_dl"`):

- Use raw steering $\mathbf{a}_{k,s}$ (no taper normalization).
- Diagonal loading caps the condition number at $10^3$:

$$
\lambda_k
=\max\left(0,\ \frac{\lambda_{\max}(\mathbf{R}(k))}{10^3}
-\lambda_{\min}(\mathbf{R}(k))\right)
$$

$$
\mathbf{R}_{\mathrm{loaded}}(k)
=\mathbf{R}(k)+\lambda_k\mathbf{I}
$$

- The per-bin Capon power is:

$$
P_k^{\mathrm{MVDR}}(s)
=\frac{1}{\mathbf{a}_{k,s}^{H}
\left(\mathbf{R}(k)+\lambda_k\mathbf{I}\right)^{-1}\mathbf{a}_{k,s}}
$$

- If the covariance has not yet accumulated $M$ updates
  (`update_count < M`), or a bin's eigensystem/denominator is invalid, that bin
  falls back to uniform CBF:

$$
P_k^{\mathrm{fallback}}(s)
=\frac{1}{M^2}\mathbf{a}_{k,s}^{H}\mathbf{R}(k)\mathbf{a}_{k,s}
$$

- The total scan power is again $P_{\mathrm{scan}}(s)=\sum_{k\in\mathcal{B}}P_k(s)$.
  At a source peak in a high-SNR plane wave, $P_k^{\mathrm{MVDR}}(s)\approx|X_s(k)|^2$;
  residual noise and diagonal loading add a small bias, especially at low SNR.
  Therefore the same Parseval-based SPL calibration applies to both CBF and
  MVDR-DL scan power.

### 5.2 Frequency Weighting

Scan SPL supports IEC 61672 frequency weighting applied per in-band FFT bin before
summing:

$$
P_{\mathrm{scan},w}(s)
=\sum_{k\in\mathcal{B}}G_w(f_k)P_k(s),
\qquad
G_w(f_k)=10^{L_w(f_k)/10}
$$

where $P_k(s)$ is the per-bin CBF or MVDR-DL scan power and $L_w(f)$ is the
weighting response in dB at bin frequency $f_k$. The same bin weights apply to
both CBF and MVDR-DL scan; the SPL calibration offset is unchanged.

- **Z weighting**: $L_Z(f)=0$ dB and $G_Z(f)=1$ for all frequencies; this is the
  unweighted (flat) response.
- **A weighting** (IEC 61672):

$$
L_A(f)
=20\log_{10}\left(
\frac{12194^2 f^4}
{(f^2+20.6^2)\sqrt{(f^2+107.7^2)(f^2+737.9^2)}(f^2+12194^2)}
\right)+2.00
$$

- **B weighting** (IEC 61672):

$$
L_B(f)
=20\log_{10}\left(
\frac{12194^2 f^3}
{(f^2+20.6^2)\sqrt{f^2+158.5^2}(f^2+12194^2)}
\right)+0.17
$$

For both A and B weighting, $L_w(1000\ \mathrm{Hz})=0$ dB, so a 1 kHz calibrator
reads the same as in Z mode. The weighting is band-limited to the configured
scan band (`[lower_frequency, upper_frequency]`); it does not add out-of-band
energy. Clients select the mode with `enable_scan` `"weighting":"Z"|"A"|"B"`
and query the active mode through `get_status` (`scan_weighting`).

### 5.3 Implementation Notes

- The implementation calculates CBF power directly in covariance form
  $\mathbf{w}_{k,s}^{H}\mathbf{R}(k)\mathbf{w}_{k,s}$ and does not construct a
  separate beamformed time-domain signal per scan direction; $X_s(k)$ above is
  the equivalent source-spectrum representation for direction $s$.
- `SCAN_DATA` carries dB SPL values in the min/max-normalized payload (header
  fields `min_power_mdb` / `max_power_mdb` are mdB SPL). See
  [Network Protocol](protocol_cmd.md) for the frame layout.
- Because scan uses only the in-band covariance bins between
  `lower_frequency` and `upper_frequency`, the result is a band-limited SPL
  estimate. A source fully inside the band agrees with the block AC-RMS formula;
  out-of-band energy is not included.
- The covariance frequency-smoothing weights sum to one, so they preserve the
  summed in-band power.
- The scan output is clamped at a tiny positive floor before `log10` to avoid
  `-inf` for silent/all-zero bins.

## 6. Client Scan Data Conversion

`SCAN_DATA` payload values are min/max-normalized `uint16` values. The client first
restores dB SPL using `min_power_mdb` and `max_power_mdb`:

```text
spl_dB = min_power_mdb / 1000
       + (raw / 65535.0) * (max_power_mdb - min_power_mdb) / 1000
```

### 6.1 Reverse-log Conversion to Linear Sound Pressure

The SPL reference pressure is $p_0 = 20\ \mu\mathrm{Pa} = 20\times10^{-6}\ \mathrm{Pa}$.
By the definition of sound pressure level,

$$
L_p = 20\log_{10}\left(\frac{p_{\mathrm{rms}}}{p_0}\right)
$$

the linear RMS sound pressure recovered from the server's `spl_dB` ($L_p$) is:

$$
p_{\mathrm{rms}}
= p_0\cdot 10^{L_p/20}
= (20\times10^{-6}\ \mathrm{Pa})\cdot 10^{L_p/20}
$$

Equivalently, the relative linear pressure amplitude and the squared-pressure
(power) ratio are:

$$
\frac{p_{\mathrm{rms}}}{p_0} = 10^{L_p/20}
\qquad\text{and}\qquad
\left(\frac{p_{\mathrm{rms}}}{p_0}\right)^2 = 10^{L_p/10}
$$

For example, $L_p = 94\ \mathrm{dB\ SPL}$ gives
$p_{\mathrm{rms}} \approx 1.002\ \mathrm{Pa}$, and
$L_p = 60\ \mathrm{dB\ SPL}$ gives $p_{\mathrm{rms}} \approx 0.020\ \mathrm{Pa}$.

Then convert to the desired linear representation:

- **Linear pressure amplitude** (true amplitude-linear sound pressure for client
  linear display): use `p_ratio = 10^(spl_dB / 20)` (relative to $p_0$) or
  `p_pa = 20e-6 * 10^(spl_dB / 20)` (in Pa). Normalize a linear color scale in
  this pressure domain if displaying linear sound pressure.
- **Linear power / squared-pressure ratio** (matches the client
  "linear power" mode): use `linear_power = 10^(spl_dB / 10)`, i.e.
  `(p / p0)^2`.

Notes:

- For band-limited scan SPL, `p_rms` is the RMS pressure in the configured
  `[lower_frequency, upper_frequency]` band, not necessarily the full-band value.
- Do not apply `10^(raw / ...)` directly to the normalized values; restore
  `spl_dB` using `min_power_mdb` and `max_power_mdb` first.
