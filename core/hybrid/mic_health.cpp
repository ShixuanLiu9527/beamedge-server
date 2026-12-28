#include <algorithm>
#include <cmath>
#include "config.h"
#include "hybrid/mic_health.h"

namespace
{
    double Median(std::vector<double> values)
    {
        if (values.empty())
            return 0.0;
        std::sort(values.begin(), values.end());
        const size_t count = values.size();
        if ((count % 2U) == 1U)
            return values[count / 2U];
        return 0.5 * (values[count / 2U - 1U] + values[count / 2U]);
    }
}

beamedge::MicHealthResult beamedge::EvaluateMicHealth(const std::vector<MicHealthChannel> &channels)
{
    MicHealthResult result;
    result.channels = channels;
    for (auto &channel : result.channels)
    {
        channel.bad = false;
        channel.reason.clear();
    }
    if (result.channels.size() < 2)
    {
        result.status = "error";
        result.error = "insufficient channels for microphone health check";
        return result;
    }

    std::vector<double> means;
    std::vector<double> stds;
    means.reserve(result.channels.size());
    stds.reserve(result.channels.size());
    for (const auto &channel : result.channels)
    {
        means.push_back(channel.mean);
        stds.push_back(channel.std_dev);
    }
    const double median_mean = Median(means);
    const double median_std = Median(stds);
    std::vector<double> deviations;
    deviations.reserve(means.size());
    for (double mean : means)
        deviations.push_back(std::fabs(mean - median_mean));
    const double mad = Median(deviations);
    const double mean_threshold = std::max(
        MIC_HEALTH_MEAN_MIN_DELTA_V,
        MIC_HEALTH_MEAN_MAD_SCALE * MIC_HEALTH_MEAN_MAD_FACTOR * mad);

    std::vector<std::string> bad_channels;
    for (auto &channel : result.channels)
    {
        std::vector<std::string> reasons;
        if (std::fabs(channel.mean - median_mean) > mean_threshold)
            reasons.push_back("mean");
        if (median_std <= MIC_HEALTH_STD_EPSILON_V)
        {
            reasons.push_back("std_zero");
        }
        else
        {
            if (channel.std_dev < MIC_HEALTH_STD_LOW_RATIO * median_std)
                reasons.push_back("std_low");
            else if (channel.std_dev > MIC_HEALTH_STD_HIGH_RATIO * median_std)
                reasons.push_back("std_high");
        }
        if (!reasons.empty())
        {
            channel.bad = true;
            for (size_t i = 0; i < reasons.size(); ++i)
            {
                if (i != 0)
                    channel.reason += ",";
                channel.reason += reasons[i];
            }
            bad_channels.push_back(channel.channel);
        }
    }
    for (size_t i = 0; i < bad_channels.size(); ++i)
    {
        if (i != 0)
            result.bad_channels += ",";
        result.bad_channels += bad_channels[i];
    }
    result.valid = true;
    result.status = bad_channels.empty() ? "ok" : "error";
    return result;
}
