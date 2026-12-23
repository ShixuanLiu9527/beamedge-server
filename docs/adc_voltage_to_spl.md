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
L_p[\text{dB SPL}]
=20\log_{10}\left(\frac{\mathrm{rms\_voltage}}{1\text{ V}}\right)
-20\log_{10}\left(\text{op-amp-gain}\right)
-\text{sensitivity-at-1kHz-dB}
+93.9794
$$

The constant is `-20*log10(20e-6)`. No change of units or renaming of the two parameters is required.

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

For each block of `N = signal_points` ADC voltage samples, form the channel
vector `x[n]` of length `M`, subtract the block mean, apply the Hamming window
`w[n]`, and compute an unnormalized one-sided FFT:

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

The engine estimates the in-band covariance matrices over blocks and adjacent
frequency bins:

$$
\mathbf{R}(k)=E\left[\mathbf{X}(k)\mathbf{X}(k)^H\right]
$$

`ScanForPositionPower()` sums the beamformed power over the in-band bins:

$$
P_{\mathrm{scan}}(s)
=\sum_{k\in\mathcal{B}}\mathbf{w}_{k,s}^H\mathbf{R}(k)\mathbf{w}_{k,s}
$$

For the real AC-coupled, Hamming-windowed block, Parseval's relation gives:

$$
\sum_{k=0}^{N/2}|X(k)|^2
\approx\frac{N^2\overline{w^2}}{2}\cdot V_{\mathrm{rms}}^2
$$

where `mean(w^2)` is the mean square of the Hamming window used by `GetWindow()`
(about `0.39919` at `N = 1024`; computed from the actual window at `N`).
Substituting `V_rms^2` into the SPL formula gives:

$$
L_p(s)[\text{dB SPL}]
=10\log_{10}P_{\mathrm{scan}}(s)
-10\log_{10}\left(\frac{N^2\overline{w^2}}{2}\right)
-20\log_{10}\left(\text{op-amp-gain}\right)
-\text{sensitivity-at-1kHz-dB}
+93.9794
$$

Equivalently, with `P_dB = 10*log10(P_scan)`:

$$
L_p(s)=P_{\mathrm{dB}}
-20\log_{10}N
-10\log_{10}\left(\frac{\overline{w^2}}{2}\right)
-20\log_{10}(\text{op-amp-gain})
-\text{sensitivity-at-1kHz-dB}
+93.9794
$$

### 5.1 Scan Power Calculation

Let `M` be the array element count, `k` the in-band FFT bin index, and `s` a
candidate scan direction. Using the same steering phase convention as the
implementation (`scan_timedelay = -(p_m . u_s) / c`):

$$
\left[\mathbf{a}_{k,s}\right]_m
=\exp\left(j2\pi f_k\frac{\mathbf{p}_m\cdot\mathbf{u}_s}{c}\right),
\qquad m=1,\ldots,M
$$

The covariance matrix `R(k)` used at bin `k` is frequency-smoothed with weights
summing to one, preserving the summed in-band power.

**CBF scan** (`enable_scan` with `algorithm="cbf"`):

- The spatial taper vector is normalized so that its weights sum to one:

$$
\tilde{\mathbf{w}}_s=[\tilde{w}_{m,s}]_{m=1}^{M},
\qquad
\sum_{m=1}^{M}\tilde{w}_{m,s}=1
$$

- The CBF weight vector is the element-wise product:

$$
\mathbf{w}_{k,s}=\tilde{\mathbf{w}}_s\odot\mathbf{a}_{k,s}
$$

- Aligning the channel spectra with the direction-`s` steering phase and taper
  gives the equivalent source spectrum:

$$
X_s(k)=\mathbf{w}_{k,s}^H\mathbf{X}(k)
$$

- The per-bin and summed CBF scan power are:

$$
P_k^{\mathrm{CBF}}(s)=\mathbf{w}_{k,s}^H\mathbf{R}(k)\mathbf{w}_{k,s}
$$

$$
P_{\mathrm{scan}}(s)=\sum_{k\in\mathcal{B}}P_k^{\mathrm{CBF}}(s)
$$

With a single-snapshot covariance, `P_k^CBF(s) = |X_s(k)|^2`; with the
time-smoothed covariance used by the server, `P_k^CBF(s) = E[|X_s(k)|^2]`.
For a coherent plane wave from direction `s`, the channel spectra align after
steering and the normalized taper yields `P_k^CBF(s) ≈ |X_s(k)|^2`.

**MVDR-DL / Capon scan** (default `algorithm="mvdr_dl"`):

- Use raw steering `a_{k,s}` without taper normalization.
- Diagonal loading caps the condition number at `10^3`:

$$
\lambda_k
=\max\left(0,\frac{\lambda_{\max}(\mathbf{R}(k))}{10^3}
-\lambda_{\min}(\mathbf{R}(k))\right),
\qquad
\mathbf{R}_{\mathrm{loaded}}(k)=\mathbf{R}(k)+\lambda_k\mathbf{I}
$$

- The per-bin Capon power is:

$$
P_k^{\mathrm{MVDR}}(s)
=\frac{1}{\mathbf{a}_{k,s}^H\mathbf{R}_{\mathrm{loaded}}(k)^{-1}\mathbf{a}_{k,s}}
$$

- If the covariance has not accumulated `M` updates (`update_count < M`), or a
  bin's eigensystem/denominator is invalid, that bin falls back to uniform CBF:

$$
P_k^{\mathrm{fallback}}(s)
=\frac{1}{M^2}\mathbf{a}_{k,s}^H\mathbf{R}(k)\mathbf{a}_{k,s}
$$

- The total scan power is:

$$
P_{\mathrm{scan}}(s)=\sum_{k\in\mathcal{B}}P_k(s)
$$

At a high-SNR plane-wave source peak, `P_k^MVDR(s) ≈ |X_s(k)|^2`; residual noise
and diagonal loading add a small bias, especially at low SNR. The
Parseval-based SPL calibration therefore applies to both CBF and MVDR-DL scan
power.

### 5.2 Frequency Weighting

Scan SPL supports IEC 61672 frequency weighting applied per in-band FFT bin
before summing:

$$
P_{\mathrm{scan},w}(s)
=\sum_{k\in\mathcal{B}}G_w(f_k)P_k(s),
\qquad
G_w(f_k)=10^{L_w(f_k)/10}
$$

where `P_k(s)` is the per-bin CBF or MVDR-DL scan power and `L_w(f_k)` is the
weighting response in dB. The same bin weights apply to both CBF and MVDR-DL
scan; the SPL calibration offset is unchanged.

- **Z weighting**: `L_Z(f) = 0 dB` and `G_Z(f) = 1` at all frequencies; this is
  the unweighted (flat) response.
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

A and B weighting are normalized to `0 dB` at 1 kHz, so a 1 kHz calibrator reads
the same in Z, A and B modes. Weighting is band-limited to the configured scan
band `[lower_frequency, upper_frequency]` and does not add out-of-band energy.
Clients select the mode with `enable_scan` `"weighting":"Z"|"A"|"B"` and query
the active mode through `get_status` (`scan_weighting`).

### 5.3 Implementation Notes

- CBF power is calculated directly in covariance form `w^H R w`; no separate
  beamformed time-domain signal is constructed per scan direction. `X_s(k)`
  above is the equivalent source-spectrum representation.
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

The SPL reference pressure is `p0 = 20e-6 Pa`. By the definition of sound
pressure level:

$$
L_p=20\log_{10}\left(\frac{p_{\mathrm{rms}}}{p_0}\right)
$$

the linear RMS sound pressure recovered from the server's `spl_dB` (`L_p`) is:

$$
p_{\mathrm{rms}}
=p_0\cdot 10^{L_p/20}
=(20\times10^{-6}\text{ Pa})\cdot 10^{L_p/20}
$$

Equivalently, the relative linear pressure amplitude and the squared-pressure
(power) ratio are:

$$
\frac{p_{\mathrm{rms}}}{p_0}=10^{L_p/20}
\qquad\text{and}\qquad
\left(\frac{p_{\mathrm{rms}}}{p_0}\right)^2=10^{L_p/10}
$$

For example, `L_p = 94 dB SPL` gives `p_rms ≈ 1.002 Pa`, and `L_p = 60 dB SPL`
gives `p_rms ≈ 0.020 Pa`.

Then convert to the desired linear representation:

- **Linear pressure amplitude** (true amplitude-linear sound pressure for client
  linear display): use `p_ratio = 10^(spl_dB / 20)` (relative to `p0`) or
  `p_pa = 20e-6 * 10^(spl_dB / 20)` (in Pa). Normalize a linear color scale in
  this pressure domain if displaying linear sound pressure.
- **Linear power / squared-pressure ratio** (matches the client "linear power"
  mode): use `linear_power = 10^(spl_dB / 10)`, i.e. `(p / p0)^2`.

Notes:

- For band-limited scan SPL, `p_rms` is the RMS pressure in the configured
  `[lower_frequency, upper_frequency]` band, not necessarily the full-band value.
- Do not apply `10^(raw / ...)` directly to the normalized values; restore
  `spl_dB` using `min_power_mdb` and `max_power_mdb` first.
