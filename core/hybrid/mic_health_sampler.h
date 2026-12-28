#ifndef BEAMEDGE_CORE_HYBRID_MIC_HEALTH_SAMPLER_H
#define BEAMEDGE_CORE_HYBRID_MIC_HEALTH_SAMPLER_H

#include <functional>
#include <string>
#include "hybrid/mic_health.h"

namespace beamedge
{
    class FPGAController;

    /**
     * @brief Serial CBUF sampling and mean/std computation for microphone health.
     *
     * The caller owns the FPGA mutex and supplies a hardware reset callback so
     * the sampler only performs the ADC/CBUF acquisition sequence.
     */
    class MicHealthSampler
    {
    public:
        using ResetCallback = std::function<bool()>;
        using LogCallback = std::function<void(const std::string &message)>;

        bool Sample(FPGAController *controller,
                    double fs,
                    const ResetCallback &reset_hardware,
                    const LogCallback &log_error,
                    MicHealthResult *result,
                    std::string *error);
    };
}

#endif
