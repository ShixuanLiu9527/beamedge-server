#include <cmath>
#include <fstream>
#include "config.h"
#include "hybrid/hybrid_bf_config.h"
#include "misc/string_parse.h"
#include "logger/check.h"

void beamedge::HybridBeamformerConfig::SetDefault()
{
    this->fs = DEFAULT_SAMPLING_FREQUENCY;
    this->bf_target__alt = DEFAULT_BF_TARGET_ALT;
    this->bf_target__az = DEFAULT_BF_TARGET_AZ;
    this->bf_wave_velocity = DEFAULT_WAVE_VELOCITY;
    this->bf_freq__lo = DEFAULT_BF_FREQ_LO;
    this->bf_freq__hi = DEFAULT_BF_FREQ_HI;
    this->bf_cov_snapshots_window_size = DEFAULT_COVARIANCE_SNAP_WINDOW_SIZE;
    this->bf_cov_freq_average_index = DEFAULT_ADJACENT_FREQ_AVERAGE_INDEX;
    this->dma__buffer_points = 0; /* Derived from fs in UpdateDmaBufferParameters() */
    this->dma__buffer_count = 0;  /* Derived from fs in UpdateDmaBufferParameters() */
    this->queue__cbuf_queue_size = DEFAULT_CBUF_QUEUE_SIZE;
    this->UpdateDmaBufferParameters();
}

void beamedge::HybridBeamformerConfig::UpdateDmaBufferParameters(uint32_t max_descriptor_count)
{
    const double fs = (std::isfinite(this->fs) && this->fs > 0.0) ? this->fs : DEFAULT_SAMPLING_FREQUENCY;
    const double raw_points = fs / static_cast<double>(DMA_TARGET_BLOCKS_PER_SECOND);
    const double alignment = static_cast<double>(DMA_BUFFER_POINTS_ALIGNMENT);
    long points = std::lround(raw_points / alignment) * DMA_BUFFER_POINTS_ALIGNMENT;
    if (points < DMA_BUFFER_POINTS_ALIGNMENT)
        points = DMA_BUFFER_POINTS_ALIGNMENT;
    this->dma__buffer_points = static_cast<uint32_t>(points);
    const double cycle_seconds = static_cast<double>(DMA_RING_CYCLE_TARGET_MS) / 1000.0;
    long count = std::lround(fs * cycle_seconds / static_cast<double>(this->dma__buffer_points));
    if (count < 2)
        count = 2;
    if (max_descriptor_count > 0 && count > static_cast<long>(max_descriptor_count))
        count = static_cast<long>(max_descriptor_count);
    if (count < 1)
        count = 1;
    this->dma__buffer_count = static_cast<uint32_t>(count);
}

bool beamedge::HybridBeamformerConfig::FromJson(const std::string &json_filename)
{
    /* All defaults live in SetDefault(); this optional file only overrides
     * fields that it explicitly contains. */
    this->SetDefault();
    this->ResetMask(false);
    if (json_filename.empty())
        return true;
    std::ifstream f(json_filename);
    if (!f.is_open())
        return true;
    if (f.peek() == std::ifstream::traits_type::eof())
        return true;
    nlohmann::json json_data;
    try
    {
        f >> json_data;
    }
    catch (const std::exception &e)
    {
        RUNTIME_CHECK(false, "hybrid", "Failed to data from: " + json_filename);
    }
    RUNTIME_CHECK(json_data.is_object(), "hybrid", "Hybrid config must be a JSON object: " + json_filename);
    const struct
    {
        const char *name;
        double *value;
        bool *mask;
    } double_fields[] = {
        {"fs", &this->fs, &this->mask.m_fs},
        {"bf_target__alt", &this->bf_target__alt, &this->mask.m_bf_target__alt},
        {"bf_target__az", &this->bf_target__az, &this->mask.m_bf_target__az},
        {"bf_wave_velocity", &this->bf_wave_velocity, &this->mask.m_bf_wave_velocity},
        {"bf_freq__lo", &this->bf_freq__lo, &this->mask.m_bf_freq__lo},
        {"bf_freq__hi", &this->bf_freq__hi, &this->mask.m_bf_freq__hi},
        {"bf_cov_snapshots_window_size", &this->bf_cov_snapshots_window_size, &this->mask.m_bf_cov_snapshots_window_size},
        {"bf_cov_freq_average_index", &this->bf_cov_freq_average_index, &this->mask.m_bf_cov_freq_average_index},
    };
    for (const auto &field : double_fields)
    {
        if (!json_data.contains(field.name))
            continue;
        beamedge::__JsonStringParseFLOAT<double>(field.value, json_data, field.name, true);
        *field.mask = true;
    }
    const struct
    {
        const char *name;
        uint32_t *value;
        bool *mask;
    } uint_fields[] = {
        {"dma__buffer_points", &this->dma__buffer_points, &this->mask.m_dma__buffer_points},
        {"dma__buffer_count", &this->dma__buffer_count, &this->mask.m_dma__buffer_count},
        {"queue__cbuf_queue_size", &this->queue__cbuf_queue_size, &this->mask.m_queue__cbuf_queue_size},
    };
    for (const auto &field : uint_fields)
    {
        if (!json_data.contains(field.name))
            continue;
        beamedge::__JsonStringParseINT<uint32_t>(field.value, json_data, field.name, true);
        *field.mask = true;
    }
    this->UpdateDmaBufferParameters();
    return true;
}

void beamedge::HybridBeamformerConfigMask::Reset(bool val)
{
    this->m_fs = val;
    this->m_bf_target__alt = val;
    this->m_bf_target__az = val;
    this->m_bf_wave_velocity = val;
    this->m_bf_freq__lo = val;
    this->m_bf_freq__hi = val;
    this->m_bf_cov_snapshots_window_size = val;
    this->m_bf_cov_freq_average_index = val;
    this->m_dma__buffer_points = val;
    this->m_dma__buffer_count = val;
    this->m_queue__cbuf_queue_size = val;
}

void beamedge::ScanningConfigMask::Reset(bool val)
{
    this->m_alt_min = val;
    this->m_points_in_hemisphere = val;
    this->m_use_mvdr_dl = val;
    this->m_taper_type = val;
    this->m_taper_sidelobe_db = val;
    this->m_weighting = val;
}
