#ifndef BEAMEDGE_SCAN_WEIGHTING_H
#define BEAMEDGE_SCAN_WEIGHTING_H

#include <string>
#include <Eigen/Dense>

namespace beamedge
{
    /** @brief Frequency weighting for scan SPL estimation. */
    enum class ScanWeighting
    {
        Z, /* flat / unweighted */
        A,
        B
    };

    constexpr ScanWeighting DEFAULT_SCAN_WEIGHTING = ScanWeighting::Z;

    /** @brief Parse protocol/name string ("Z", "A" or "B") into ScanWeighting. */
    bool ParseScanWeighting(const std::string &name, ScanWeighting *weighting);

    /** @brief Protocol/name string for a ScanWeighting. */
    const char *ScanWeightingName(ScanWeighting weighting);

    /**
     * @brief Frequency weighting response in dB at a given frequency.
     *
     * @note Z returns 0 dB (unweighted). A and B use the IEC 61672 magnitude
     * @note responses normalized to 0 dB at 1 kHz.
     */
    double ScanWeightingDb(ScanWeighting weighting, double frequency_hz);

    /**
     * @brief Build power-domain weighting factors 10^(Lw(f)/10) for FFT bins.
     */
    Eigen::VectorXd BuildScanWeightingPower(ScanWeighting weighting,
                                            const Eigen::VectorXd &frequencies);
}

#endif
