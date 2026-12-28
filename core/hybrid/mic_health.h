#ifndef BEAMEDGE_CORE_HYBRID_MIC_HEALTH_H
#define BEAMEDGE_CORE_HYBRID_MIC_HEALTH_H

#include <string>
#include <vector>

namespace beamedge
{
    struct MicHealthChannel
    {
        std::string channel; /* Hardware ADC channel name: A1..A8, B1..B8 */
        double mean = 0.0;   /* Mean voltage in volts */
        double std_dev = 0.0; /* Population standard deviation in volts */
        bool bad = false;
        std::string reason;  /* Comma-separated reasons: mean, std_low, std_high, std_zero */
    };

    struct MicHealthResult
    {
        bool valid = false;
        std::string status = "unknown"; /* unknown, ok or error */
        std::string bad_channels;       /* Comma-separated bad channel names */
        std::string error;              /* Check execution error text */
        std::vector<MicHealthChannel> channels;
    };

    /**
     * @brief Evaluate microphone health from per-channel mean and standard deviation.
     *
     * Uses cross-channel robust statistics only:
     * - std is flagged outside [MIC_HEALTH_STD_LOW_RATIO, MIC_HEALTH_STD_HIGH_RATIO]
     *   times the median std;
     * - mean is flagged when its deviation from the median mean exceeds both
     *   MIC_HEALTH_MEAN_MIN_DELTA_V and MIC_HEALTH_MEAN_MAD_SCALE * 1.4826 * MAD.
     */
    MicHealthResult EvaluateMicHealth(const std::vector<MicHealthChannel> &channels);
}

#endif
