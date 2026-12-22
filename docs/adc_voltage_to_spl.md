# ADC Output Voltage to Sound Pressure Level

[← Back to home](../README.md)

<b>English</b> &nbsp;|&nbsp; <a href="./adc_voltage_to_spl_cn.md">简体中文</a>

This document defines how ADC voltage samples are converted to dB SPL, including
the extension used by the current FFT/covariance scan pipeline.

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
- For backward compatibility with configs written before these fields existed, if either field is absent from `beam_forming_array.info`, the server uses the defaults `"-42.0"` and `"92.92"`. When present, the strings must parse as finite numbers and `op-amp-gain` must be positive.

## 2. Formula

Let `rms_voltage` be the AC RMS value of `voltage_samples`, after subtracting the sample mean. With the SPL reference pressure `20e-6 Pa`:

$$
L_p\ [\mathrm{dB\ SPL}]
=20\log_{10}\!\left(\frac{\mathrm{rms\_voltage}}{1\ \mathrm{V}}\right)
-20\log_{10}\!\left(\text{op-amp-gain}\right)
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

## 5. Extension for the Current Scan Pipeline

The scan path does not compute a time-domain RMS directly. For each block of
`N = signal_points` voltage samples, `BeamFormingElement::RunDFT()` subtracts the
block mean, applies the Hamming window `w[n]`, and computes an unnormalized
one-sided FFT `X(k)`. The engine forms the in-band covariance matrices
`R(k) = E[X(k) X(k)^H]`, and `ScanForPositionPower()` sums the beamformed power
over the in-band bins:

$$
P_{\mathrm{scan}}(s)
=\sum_{k\in\mathcal{B}} \mathbf{w}_{k,s}^{H}\mathbf{R}(k)\mathbf{w}_{k,s}
\approx \sum_{k\in\mathcal{B}} |X_s(k)|^2
$$

For the real AC-coupled, Hamming-windowed block, Parseval's relation gives:

$$
\sum_{k=0}^{N/2}|X(k)|^2
\approx \frac{N^2\overline{w^2}}{2}\,V_{\mathrm{rms}}^2
$$

where `1/2` accounts for the one-sided spectrum and
$\overline{w^2}=(1/N)\sum_n w[n]^2\approx 0.39919$ for the Hamming window used
by `GetWindow()` (the exact value is computed from the window at `N`). Substituting
`V_rms²` into the SPL formula and using the already summed scan power gives:

$$
L_p(s)\ [\mathrm{dB\ SPL}]
=10\log_{10}P_{\mathrm{scan}}(s)
-10\log_{10}\!\left(\frac{N^2\overline{w^2}}{2}\right)
-20\log_{10}\!\left(\text{op-amp-gain}\right)
-\text{sensitivity-at-1kHz-dB}
+93.9794
$$

Equivalently, with $P_{\mathrm{dB}}=10\log_{10}P_{\mathrm{scan}}$:

$$
L_p(s)=P_{\mathrm{dB}}
-20\log_{10}N
-10\log_{10}\!\left(\frac{\overline{w^2}}{2}\right)
-20\log_{10}(\text{op-amp-gain})
-\text{sensitivity-at-1kHz-dB}
+93.9794
$$

### 5.1 Implementation Notes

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

Then convert to the desired linear representation:

- Linear power / squared-pressure ratio (matches the client "linear power" mode):
  `linear_power = 10^(spl_dB / 10)`, i.e. `(p / p0)^2`.
- Linear pressure amplitude:
  `p_ratio = 10^(spl_dB / 20)`, i.e. `p / p0`, and
  `p_pa = 20e-6 * p_ratio`.

Do not apply `10^(raw / ...)` directly to the normalized values; restore `spl_dB`
using `min_power_mdb` and `max_power_mdb` first.
