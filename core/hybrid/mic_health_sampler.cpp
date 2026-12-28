#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>
#include <vector>
#include "config.h"
#include "hybrid/mic_health_sampler.h"
#include "fpga/fpga_api.h"
#include "fpga/fpga_data_conversion.h"

bool beamedge::MicHealthSampler::Sample(FPGAController *controller,
                                        double fs,
                                        const ResetCallback &reset_hardware,
                                        const LogCallback &log_error,
                                        MicHealthResult *result,
                                        std::string *error)
{
    if (result == nullptr)
    {
        if (error != nullptr)
            *error = "microphone health result is null";
        return false;
    }
    *result = MicHealthResult();
    if (error != nullptr)
        error->clear();
    if (controller == nullptr || !reset_hardware)
    {
        result->status = "error";
        result->error = "FPGA controller unavailable";
        if (error != nullptr)
            *error = result->error;
        return false;
    }
    if (!std::isfinite(fs) || fs <= 0.0)
    {
        result->status = "error";
        result->error = "invalid sampling frequency";
        if (error != nullptr)
            *error = result->error;
        return false;
    }

    bool hardware_touched = false;
    auto cleanup = [&]()
    {
        if (!hardware_touched)
            return;
        try
        {
            if (!reset_hardware())
            {
                if (log_error)
                    log_error("Microphone health check: FPGA cleanup reset failed.");
            }
        }
        catch (const std::exception &e)
        {
            if (log_error)
                log_error(std::string("Microphone health check cleanup exception: ") + e.what());
        }
        hardware_touched = false;
    };
    auto fail = [&](const std::string &message)
    {
        cleanup();
        result->valid = false;
        result->status = "error";
        result->error = message;
        result->bad_channels.clear();
        result->channels.clear();
        if (error != nullptr)
            *error = message;
        if (log_error)
            log_error("Microphone health check failed: " + message);
        return false;
    };

    try
    {
        hardware_touched = true;
        if (!reset_hardware())
            return fail("failed to reset FPGA hardware");
        if (!beamedge::FPGA_API__ADC__StartADC(controller, fs))
            return fail("failed to start ADC");

        const uint32_t cbuf_points = controller->dev__circular_buffer.SignalPoints();
        if (cbuf_points == 0)
            return fail("invalid circular buffer size");
        const double block_period_ms = 1000.0 * static_cast<double>(cbuf_points) / fs;
        const int timeout_ms = std::clamp(
            static_cast<int>(std::ceil(block_period_ms * 2.0)),
            MIC_HEALTH_BLOCK_MIN_TIMEOUT_MS,
            MIC_HEALTH_BLOCK_MAX_TIMEOUT_MS);

        std::vector<double> means(ADC_CHANNEL_NUMBER, 0.0);
        std::vector<double> m2s(ADC_CHANNEL_NUMBER, 0.0);
        std::vector<uint64_t> counts(ADC_CHANNEL_NUMBER, 0);
        for (int block = 0; block < MIC_HEALTH_CBUF_BLOCKS; ++block)
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
            bool refreshed = false;
            while (std::chrono::steady_clock::now() < deadline)
            {
                if (controller->dev__circular_buffer.Refreshed())
                {
                    refreshed = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (!refreshed)
                return fail("timeout waiting for CBUF block " + std::to_string(block));
            SignalData signal;
            if (!beamedge::FPGA_API__CBUF__ReadCircularBuffer(controller, &signal))
                return fail("failed to read CBUF block " + std::to_string(block));
            if (signal._channel_data.size() < ADC_CHANNEL_NUMBER)
                return fail("short CBUF channel data in block " + std::to_string(block));
            for (uint32_t ch = 0; ch < ADC_CHANNEL_NUMBER; ++ch)
            {
                const auto &samples = signal._channel_data[ch];
                if (samples.empty())
                    return fail("empty CBUF channel data in block " + std::to_string(block));
                for (const auto &sample : samples)
                {
                    const double value = sample.real();
                    counts[ch] += 1;
                    const double delta = value - means[ch];
                    means[ch] += delta / static_cast<double>(counts[ch]);
                    const double delta2 = value - means[ch];
                    m2s[ch] += delta * delta2;
                }
            }
        }
        cleanup();

        std::vector<MicHealthChannel> channels;
        channels.reserve(ADC_CHANNEL_NUMBER);
        for (uint32_t ch = 0; ch < ADC_CHANNEL_NUMBER; ++ch)
        {
            if (counts[ch] == 0)
                return fail("no samples for channel " + std::string(ADC_CHANNEL_ADDR_MAP[ch]));
            MicHealthChannel channel;
            channel.channel = ADC_CHANNEL_ADDR_MAP[ch];
            channel.mean = means[ch];
            channel.std_dev = std::sqrt(std::max(0.0, m2s[ch] / static_cast<double>(counts[ch])));
            channels.push_back(channel);
        }
        *result = beamedge::EvaluateMicHealth(channels);
        if (!result->valid)
        {
            if (error != nullptr)
                *error = result->error;
            if (log_error)
                log_error("Microphone health check failed: " + result->error);
            return false;
        }
        return true;
    }
    catch (const std::exception &e)
    {
        return fail(std::string("exception: ") + e.what());
    }
}
