#include <algorithm>
#include <chrono>
#include <cmath>
#include <Eigen/Dense>
#include "config.h"
#include "hybrid/hybrid_bf.h"
#include "algo/bf/bf_engine.h"
#include "algo/bf/bf_algo.h"
#include "algo/bf/scan_taper.h"
#include "algo/detector/fault_detector.h"
#include "algo/utils/math_utils.h"
#include "fpga/fpga_api.h"
#include "fpga/fpga_data_type.h"
#include "fpga/self_test/self_test.h"
#include "logger/check.h"
#include "logger/log_manager.h"
#include "misc/mt.h"
#include "misc/rate_limiter.h"

struct beamedge::HybridBeamformer::FpgaState
{
    std::vector<beamedge::ScatterGatherDescriptor> dma_descriptors; /* SG descriptors for AXI DMA */
    beamedge::SGDescriptorConfig sg_descriptor_config;              /* SG descriptor config */
};

struct beamedge::HybridBeamformer::FirJob
{
    Eigen::MatrixXcd response; /* Expected frequency response, M x (N/2+1), including predelay */
    double fs = 0.0;           /* Sampling frequency used to synthesize the FIR bank */
};

bool beamedge::ParsePowerMode(const std::string &name, PowerMode *mode)
{
    if (mode == nullptr)
        return false;
    if (name == "performance")
        *mode = PowerMode::PERFORMANCE;
    else if (name == "balanced")
        *mode = PowerMode::BALANCED;
    else if (name == "low_power")
        *mode = PowerMode::LOW_POWER;
    else
        return false;
    return true;
}

const char *beamedge::PowerModeName(PowerMode mode)
{
    switch (mode)
    {
    case PowerMode::PERFORMANCE:
        return "performance";
    case PowerMode::BALANCED:
        return "balanced";
    case PowerMode::LOW_POWER:
        return "low_power";
    default:
        return "performance";
    }
}

#define HYBRID_LOG(level) _LOG(this->hybrid_logger ? this->hybrid_logger : spdlog::default_logger(), level)

beamedge::HybridBeamformer::HybridBeamformer()
{
    this->config_done = false;
    this->system_run.store(false);
    this->bf_enable.store(false);
    this->hw_fs.store(0.0);
    this->fpga_state_ = std::make_unique<FpgaState>();
    this->controller = std::make_unique<beamedge::FPGAController>();
    this->fault_detector = std::make_unique<beamedge::FaultDetector>();
    {
        std::lock_guard<std::mutex> lock(this->mut_scan_opt); /* LOCK */
        this->scan_points_in_hemisphere = DEFAULT_SCANNING_POINTS_IN_HALF;
        this->scan_alt_min = DEFAULT_SCANNING_ALTITUDE_MIN;
        this->scan_wave_velocity = DEFAULT_WAVE_VELOCITY;
        this->scan_taper_type = DEFAULT_SCAN_TAPER_TYPE;
        this->scan_taper_sidelobe_db = DEFAULT_SCAN_TAPER_SIDELOBE_DB;
        this->scan_weighting = DEFAULT_SCAN_WEIGHTING;
        beamedge::FibonacciGrid(this->scan_points_in_hemisphere,
                                this->scan_alt_min,
                                &this->scan_alt,
                                &this->scan_az);
    }
    this->scan_options_initialized.store(false);
    beamedge::PowerMode default_mode = beamedge::PowerMode::PERFORMANCE;
    beamedge::ParsePowerMode(POWER_MODE_DEFAULT, &default_mode);
    this->SetPowerMode(default_mode);
    this->BindBeamformer(std::make_unique<beamedge::BF_DCRCB>()); /* default: DCRCB */
}

beamedge::HybridBeamformer::~HybridBeamformer()
{
    try
    {
        this->stop();
    }
    catch (...)
    {
    }
}

bool beamedge::HybridBeamformer::BindBeamformer(std::unique_ptr<beamedge::BeamFormingAlgo> strategy)
{
    if (strategy == nullptr)
        return false;
    RUNTIME_CHECK(!this->system_run.load(), "hybrid_bf", " Cannot bind beamformer while running.");
    std::lock_guard<std::mutex> lock(this->mut_alg); /* LOCK */
    if (!this->bf)
        this->bf = std::make_unique<beamedge::BeamFormingEngine>();
    /* Only the algorithm is swapped; array/signal/covariance stay in the persistent engine. */
    this->bf->SetStrategy(std::move(strategy));
    return true;
}

bool beamedge::HybridBeamformer::ConfigDone() const
{
    return this->config_done;
}

bool beamedge::HybridBeamformer::RunHardwareSelfTest(std::string *error)
{
    if (!this->config_done || this->controller == nullptr)
    {
        if (error != nullptr)
            *error = "config not complete";
        return false;
    }
    return beamedge::RunFPGAHardwareSelfTest(this->controller.get(), error);
}

bool beamedge::HybridBeamformer::RunMicrophoneHealthCheck(double fs, MicHealthResult *result, std::string *error)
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
    if (!this->config_done || this->controller == nullptr)
    {
        result->status = "error";
        result->error = "config not complete";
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

    std::lock_guard<std::mutex> fpga_lock(this->mut_fpga); /* LOCK */
    bool hardware_touched = false;
    auto cleanup = [&]()
    {
        if (!hardware_touched)
            return;
        try
        {
            if (!this->ResetHardwareBeamformer())
            {
                HYBRID_LOG(V_WARN) << "Microphone health check: FPGA cleanup reset failed.";
            }
        }
        catch (const std::exception &e)
        {
            HYBRID_LOG(V_WARN) << "Microphone health check cleanup exception: " << e.what();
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
        HYBRID_LOG(V_ERROR) << "Microphone health check failed: " << message;
        return false;
    };

    try
    {
        hardware_touched = true;
        if (!this->ResetHardwareBeamformer())
            return fail("failed to reset FPGA hardware");
        if (!beamedge::FPGA_API__ADC__StartADC(this->controller.get(), fs))
            return fail("failed to start ADC");

        const uint32_t cbuf_points = this->controller->dev__circular_buffer.SignalPoints();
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
                if (this->controller->dev__circular_buffer.Refreshed())
                {
                    refreshed = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (!refreshed)
                return fail("timeout waiting for CBUF block " + std::to_string(block));
            SignalData signal;
            if (!beamedge::FPGA_API__CBUF__ReadCircularBuffer(this->controller.get(), &signal))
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
            HYBRID_LOG(V_ERROR) << "Microphone health check failed: " << result->error;
            return false;
        }
        HYBRID_LOG(V_INFO) << "Microphone health check: status=" << result->status
                           << " bad_channels=" << (result->bad_channels.empty() ? "none" : result->bad_channels);
        for (const auto &channel : result->channels)
        {
            HYBRID_LOG(V_INFO) << "  " << channel.channel << " mean=" << channel.mean
                               << " std=" << channel.std_dev
                               << (channel.bad ? (" bad=" + channel.reason) : "");
        }
        return true;
    }
    catch (const std::exception &e)
    {
        return fail(std::string("exception: ") + e.what());
    }
}

void beamedge::HybridBeamformer::SetResultCallback(std::function<void(BeamformerResultMeta &&)> callback)
{
    this->result_callback_ = std::move(callback);
}

void beamedge::HybridBeamformer::SetScanCallback(std::function<void(ScanResult &&)> callback)
{
    this->scan_callback_ = std::move(callback);
}

void beamedge::HybridBeamformer::SetInferenceCallback(std::function<void(InferenceResultMeta &&)> callback)
{
    this->inference_callback_ = std::move(callback);
}

void beamedge::HybridBeamformer::SetConsumerGate(std::function<bool()> gate)
{
    this->consumer_gate_ = std::move(gate);
}

bool beamedge::HybridBeamformer::HasActiveConsumer() const
{
    return !this->consumer_gate_ || this->consumer_gate_();
}

void beamedge::HybridBeamformer::UpdateCbufPollInterval()
{
    const int cbuf_hz = std::max(1, this->power_cbuf_poll_hz.load());
    const int mode_interval_us = 1000000 / cbuf_hz;
    const int refresh_us = this->cbuf_refresh_us.load();
    const int refresh_interval_us = refresh_us > 0 ? refresh_us / 32 : 0;
    this->cbuf_cycle_us.store(std::max(mode_interval_us, refresh_interval_us));
}

bool beamedge::HybridBeamformer::SetPowerMode(PowerMode mode)
{
    int cbuf_hz = POLL_MAX_RATE_HZ;
    int scan_hz = SCAN_MAX_RATE_HZ;
    int inference_hz = INFERENCE_MAX_RATE_HZ;
    switch (mode)
    {
    case PowerMode::PERFORMANCE:
        break;
    case PowerMode::BALANCED:
        cbuf_hz = POWER_MODE_BALANCED_CBUF_POLL_HZ;
        scan_hz = POWER_MODE_BALANCED_SCAN_MAX_HZ;
        inference_hz = POWER_MODE_BALANCED_INFERENCE_MAX_HZ;
        break;
    case PowerMode::LOW_POWER:
        cbuf_hz = POWER_MODE_LOW_POWER_CBUF_POLL_HZ;
        scan_hz = POWER_MODE_LOW_POWER_SCAN_MAX_HZ;
        inference_hz = POWER_MODE_LOW_POWER_INFERENCE_MAX_HZ;
        break;
    default:
        return false;
    }
    cbuf_hz = std::max(1, std::min(cbuf_hz, POLL_MAX_RATE_HZ));
    scan_hz = std::max(1, std::min(scan_hz, SCAN_MAX_RATE_HZ));
    inference_hz = std::max(1, std::min(inference_hz, INFERENCE_MAX_RATE_HZ));
    this->power_cbuf_poll_hz.store(cbuf_hz);
    this->power_scan_max_hz.store(scan_hz);
    this->power_inference_max_hz.store(inference_hz);
    this->power_mode.store(static_cast<int>(mode));
    this->UpdateCbufPollInterval();
    return true;
}

beamedge::PowerMode beamedge::HybridBeamformer::GetPowerMode() const
{
    return static_cast<PowerMode>(this->power_mode.load());
}

void beamedge::HybridBeamformer::NotifyConsumerChanged(bool connected)
{
    if (connected)
    {
        this->ResumeFpgaFromIdle();
        this->bf_read_reset.store(true);
    }
    else
    {
        this->bf_irq.store(false);
        this->bf_read_reset.store(true);
        {
            std::lock_guard<std::mutex> lock(this->mut_fir); /* LOCK */
            this->pending_fir_job.reset();
        }
        {
            std::lock_guard<std::mutex> lock(this->mut_queue); /* LOCK */
            this->array_signals.clear();
        }
        {
            std::lock_guard<std::mutex> lock(this->mut_scan_snapshot); /* LOCK */
            this->scan_snapshot.reset();
        }
        {
            std::lock_guard<std::mutex> lock(this->mut_queue); /* LOCK */
        }
        this->algorithm_cv.notify_all();
        {
            std::lock_guard<std::mutex> lock(this->mut_power); /* LOCK */
        }
        this->power_cv.notify_all();
        {
            std::lock_guard<std::mutex> lock(this->mut_scan_wait); /* LOCK */
        }
        this->scan_cv.notify_all();
        if (this->system_run.load())
            this->SuspendFpgaForIdle();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(this->mut_queue); /* LOCK */
    }
    this->algorithm_cv.notify_all();
    {
        std::lock_guard<std::mutex> lock(this->mut_power); /* LOCK */
    }
    this->power_cv.notify_all();
    {
        std::lock_guard<std::mutex> lock(this->mut_scan_wait); /* LOCK */
    }
    this->scan_cv.notify_all();
}

double beamedge::HybridBeamformer::HardwareSamplingFrequency()
{
    return this->hw_fs.load();
}

double beamedge::HybridBeamformer::MaxSamplingFrequency() const
{
    return this->controller->dev__adc_controller.MaxSamplingFrequency();
}

uint32_t beamedge::HybridBeamformer::MaxDmaBufferCount(uint32_t buffer_points) const
{
    if (!this->controller || !this->controller->ConfigDone() || buffer_points == 0)
        return 0;
    const uint64_t buffer_bytes = static_cast<uint64_t>(buffer_points) * sizeof(uint32_t);
    const uint64_t ddr_capacity = static_cast<uint64_t>(this->controller->mem__ddr.MaxSizeBytes());
    const uint64_t sg_bram_capacity = static_cast<uint64_t>(this->controller->mem__sg_bram.MaxSizeBytes());
    const uint64_t ddr_max_count = ddr_capacity / buffer_bytes;
    const uint64_t sg_max_count = sg_bram_capacity / sizeof(beamedge::ScatterGatherDescriptor);
    return static_cast<uint32_t>(std::min(ddr_max_count, sg_max_count));
}

uint32_t beamedge::HybridBeamformer::SignalPoints() const
{
    return this->controller->dev__circular_buffer.SignalPoints();
}

uint32_t beamedge::HybridBeamformer::FIRLength() const
{
    return this->bf->FIRLength();
}

uint32_t beamedge::HybridBeamformer::FIRMinimumLength() const
{
    return this->bf->FIRMinimumLength();
}

uint32_t beamedge::HybridBeamformer::FIRMaximumLength() const
{
    return this->bf->FIRMaximumLength();
}

double beamedge::HybridBeamformer::SensitivityAt1kHzDb() const
{
    return this->bf->SensitivityAt1kHzDb();
}

double beamedge::HybridBeamformer::OpAmpGain() const
{
    return this->bf->OpAmpGain();
}

double beamedge::HybridBeamformer::InferenceFrameTimeMs() const
{
    return this->fault_detector->FrameTimeMs();
}

uint32_t beamedge::HybridBeamformer::InferenceFrameSamples(double fs) const
{
    return this->fault_detector->FrameLengthSamples(fs);
}

uint32_t beamedge::HybridBeamformer::InferenceTensorLength() const
{
    return this->inference_ready.load() ? this->fault_detector->OutputTensorLength() : 0;
}

void beamedge::HybridBeamformer::ScanSwitch(bool enable)
{
    this->scan_enable.store(enable);
    this->scan_cv.notify_all();
}

bool beamedge::HybridBeamformer::ScanSwitch() const
{
    return this->scan_enable.load();
}

bool beamedge::HybridBeamformer::SetScanEnabled(bool enable, const beamedge::HybridBeamformerConfig &config)
{
    if (enable)
    {
        this->scan_enable.store(true);
        if (!this->system_run.load())
        {
            if (!this->StartEngine(config, false))
            {
                this->scan_enable.store(false);
                return false;
            }
        }
        else
        {
            this->scan_cv.notify_all();
        }
        return true;
    }
    this->scan_enable.store(false);
    {
        std::lock_guard<std::mutex> lock(this->mut_scan_snapshot); /* LOCK */
        this->scan_snapshot.reset();
    }
    this->scan_cv.notify_all();
    if (!this->bf_enable.load() && this->system_run.load())
        return this->stop();
    return true;
}

bool beamedge::HybridBeamformer::SetBeamformerEnabled(bool enable, const beamedge::HybridBeamformerConfig &config)
{
    if (enable)
    {
        if (this->system_run.load())
        {
            this->bf_enable.store(true);
            {
                std::lock_guard<std::mutex> lock(this->mut_power); /* LOCK */
            }
            this->power_cv.notify_all();
            return true;
        }
        return this->StartEngine(config, true);
    }
    this->bf_enable.store(false);
    {
        std::lock_guard<std::mutex> lock(this->mut_power); /* LOCK */
    }
    this->power_cv.notify_all();
    if (!this->scan_enable.load() && this->system_run.load())
        return this->stop();
    return true;
}

bool beamedge::HybridBeamformer::InitHybridBeamformer(const std::string &fpga_config_json,
                                                      const std::string &bf_array_config_json,
                                                      const std::string &fir_config_json,
                                                      const std::string &log_dir)
{
    bool operate_status = true;
    bool array_config_ok = false;
    try
    {
        operate_status &= this->controller->ConfigFPGAFromJson(fpga_config_json);
        if (operate_status)
        {
            uint32_t fir_max_length = 0;
            operate_status &= this->controller->dev__fir_filter_bank.ReadSingleRegister(beamedge::FIR_Filter_Bank__Registers::FIR_MAX_LEN, &fir_max_length);
            if (operate_status)
                operate_status &= this->bf->ConfigFIRFromJson(fir_config_json, fir_max_length);
        }
        array_config_ok = this->bf->ConfigArrayFromJson(bf_array_config_json);
        operate_status &= array_config_ok;
    }
    catch (const std::exception &e)
    {
        RUNTIME_CHECK(false, "hybrid_bf", " Error occurred in initialization: " + std::string(e.what()));
    }
    this->hybrid_logger = beamedge::LogManager::getLogger("hybrid",
                                                          "log.txt",
                                                          log_dir);
    HYBRID_LOG(V_DEBUG) << "Successfully init logger: hybrid";
    /* Share one thread pool across beam forming (covariance/DCRCB), scan power, array FFT and
     * FIR IFFT.  The pool is intentionally oversubscribed to 2 x core count. */
    this->shared_thread_pool = std::make_shared<beamedge::ThreadPool>(beamedge::DefaultThreadPoolSize());
    this->bf->SetThreadPool(this->shared_thread_pool);
    this->config_done = operate_status;
    return operate_status;
}

bool beamedge::HybridBeamformer::InitInference(const std::string &model_config_json,
                                               const std::string &inference_log_dir)
{
#if ENABLE_INFERENCE
    try
    {
        this->inference_ready.store(this->fault_detector->InitDetector(model_config_json, inference_log_dir));
    }
    catch (const std::exception &e)
    {
        HYBRID_LOG(V_ERROR) << "[hybrid] inference init failed: " << e.what();
        this->inference_ready.store(false);
    }
    return this->inference_ready.load();
#else
    this->inference_ready.store(false);
    return true;
#endif
}

bool beamedge::HybridBeamformer::ScanOptions(const ScanningConfig &config, double wave_velocity)
{
    PARAM_CHECK(this->CheckScanningConfigValid(config, nullptr), "hybrid", "Invalid scan options.");
    PARAM_CHECK(std::isfinite(wave_velocity) && wave_velocity > 0.0, "hybrid", "Invalid wave velocity.");
    bool changed = false;
    bool weights_changed = false;
    {
        std::lock_guard<std::mutex> lock(this->mut_scan_opt); /* LOCK */
        if (config.points_in_hemisphere != this->scan_points_in_hemisphere ||
            config.alt_min != this->scan_alt_min ||
            wave_velocity != this->scan_wave_velocity)
        {
            this->scan_points_in_hemisphere = config.points_in_hemisphere;
            this->scan_alt_min = config.alt_min;
            beamedge::FibonacciGrid(this->scan_points_in_hemisphere,
                                    this->scan_alt_min,
                                    &this->scan_alt,
                                    &this->scan_az);
            this->scan_wave_velocity = wave_velocity;
            changed = true;
            weights_changed = true;
        }
        if (config.taper_type != this->scan_taper_type ||
            config.taper_sidelobe_db != this->scan_taper_sidelobe_db)
        {
            this->scan_taper_type = config.taper_type;
            this->scan_taper_sidelobe_db = config.taper_sidelobe_db;
            changed = true;
            weights_changed = true;
        }
        if (config.weighting != this->scan_weighting)
        {
            /* Frequency weighting multiplies per-bin powers at read time, so the
             * cached CBF scan weights/plan stay valid. */
            this->scan_weighting = config.weighting;
            changed = true;
        }
    }
    if (changed)
    {
        this->scan_options_generation.fetch_add(1);
        if (weights_changed)
            this->scan_options_changed.store(true);
        this->scan_cv.notify_all();
    }
    return true;
}

#define CHECK_AND_RETURN(VAL, STR)        \
    do                                    \
    {                                     \
        if (!VAL)                         \
        {                                 \
            if (info != nullptr)          \
                *info = std::string(STR); \
            return false;                 \
        }                                 \
    } while (0)

bool beamedge::HybridBeamformer::CheckScanningConfigValid(const ScanningConfig &config, std::string *info) const
{
    bool retval = true;
    retval &= config.points_in_hemisphere > 0 && config.points_in_hemisphere <= MAX_SCANNING_POINTS_IN_HALF;
    CHECK_AND_RETURN(retval, "points_in_hemisphere must be in [1, MAX_SCANNING_POINTS_IN_HALF]");
    retval &= std::isfinite(config.alt_min) &&
              config.alt_min >= MIN_SCANNING_ALTITUDE_DEG && config.alt_min <= 90.0;
    CHECK_AND_RETURN(retval, "alt_min must be finite, >= 1.0 deg and <= 90.0 deg");
    retval &= (config.taper_type == ScanTaperType::NONE || config.taper_type == ScanTaperType::CHEBYSHEV);
    CHECK_AND_RETURN(retval, "invalid scan taper type");
    retval &= std::isfinite(config.taper_sidelobe_db) &&
              config.taper_sidelobe_db >= MIN_SCAN_TAPER_SIDELOBE_DB &&
              config.taper_sidelobe_db <= MAX_SCAN_TAPER_SIDELOBE_DB;
    CHECK_AND_RETURN(retval, "invalid scan taper sidelobe level (valid: [10, 80] dB)");
    retval &= (config.weighting == ScanWeighting::Z ||
               config.weighting == ScanWeighting::A ||
               config.weighting == ScanWeighting::B);
    CHECK_AND_RETURN(retval, "invalid scan weighting (valid: Z, A, B)");
    return retval;
}

bool beamedge::HybridBeamformer::CheckConfigValid(const beamedge::HybridBeamformerConfig &config, std::string *info) const
{
    bool retval = true;
    /* FPGA hardware must be initialized first */
    retval &= this->controller->ConfigDone();
    CHECK_AND_RETURN(retval, "config not complete");
    /* Sampling frequency must be within the range supported by the ADC controller */
    retval &= std::isfinite(config.fs) &&
              (config.fs >= MIN_SAMPLING_FREQUENCY && config.fs <= this->controller->dev__adc_controller.MaxSamplingFrequency()) &&
              (this->controller->dev__adc_controller.GetSCIValueForSamplingFrequency(config.fs) != 0xFFFFFFFF);
    CHECK_AND_RETURN(retval, "fs out of range or not supported by the ADC (must be min_fs <= fs <= max_fs)");
    /* Bandpass frequency range must be positive and below the Nyquist frequency */
    retval &= std::isfinite(config.bf_freq__lo) &&
              (config.bf_freq__lo >= MIN_BEAMFORMER_FREQUENCY && config.bf_freq__lo < config.fs / 2.0);
    retval &= std::isfinite(config.bf_freq__hi) &&
              (config.bf_freq__hi >= MIN_BEAMFORMER_FREQUENCY && config.bf_freq__hi < config.fs / 2.0);
    retval &= (config.bf_freq__lo < config.bf_freq__hi);
    CHECK_AND_RETURN(retval, "bf_freq out of range (must be min_frequency <= lower < upper < fs/2)");
    /* Pointing direction must be within the physical hemisphere */
    retval &= std::isfinite(config.bf_target__alt) && (config.bf_target__alt >= -90.0 && config.bf_target__alt <= 90.0);
    retval &= std::isfinite(config.bf_target__az) && (config.bf_target__az >= -180.0 && config.bf_target__az <= 180.0);
    retval &= std::isfinite(config.bf_wave_velocity) &&
              (config.bf_wave_velocity > 0 && config.bf_wave_velocity <= MAX_WAVE_VELOCITY);
    CHECK_AND_RETURN(retval, "bf_target out of range (alt in [-90,90], az in [-180,180], 0 < wave_velocity <= max)");
    /* Covariance matrix fitting parameters */
    retval &= std::isfinite(config.bf_cov_snapshots_window_size) &&
              (config.bf_cov_snapshots_window_size >= MIN_COVARIANCE_SNAPSHOT_WINDOW);
    retval &= std::isfinite(config.bf_cov_freq_average_index) && (config.bf_cov_freq_average_index >= 0.0 && config.bf_cov_freq_average_index < 1.0);
    CHECK_AND_RETURN(retval, "bf_cov out of range (window_size >= 1, freq_average_index in [0,1))");
    /* DMA buffers: non-zero size, aligned, and each buffer / total size / descriptor chain must fit in hardware */
    retval &= (config.dma__buffer_count > 0 && config.dma__buffer_points > 0);
    const uint64_t buffer_bytes = static_cast<uint64_t>(config.dma__buffer_points) * sizeof(uint32_t);
    const uint64_t ddr_capacity = static_cast<uint64_t>(this->controller->mem__ddr.MaxSizeBytes());
    const uint64_t sg_bram_capacity = static_cast<uint64_t>(this->controller->mem__sg_bram.MaxSizeBytes());
    const uint64_t descriptor_bytes =
        static_cast<uint64_t>(config.dma__buffer_count) * sizeof(beamedge::ScatterGatherDescriptor);
    retval &= (buffer_bytes > 0 && buffer_bytes <= beamedge::DMA_MAX_BUFFER_LENGTH);
    retval &= (buffer_bytes > 0 && buffer_bytes <= ddr_capacity &&
               static_cast<uint64_t>(config.dma__buffer_count) <= ddr_capacity / buffer_bytes);
    retval &= (descriptor_bytes <= sg_bram_capacity);
    CHECK_AND_RETURN(retval, "dma buffer size/count invalid or exceeds DDR/SG BRAM capacity");
    /* Data queues */
    retval &= (config.queue__cbuf_queue_size > 0);
    CHECK_AND_RETURN(retval, "queue size must be > 0");
    return retval;
}

#undef CHECK_AND_RETURN

bool beamedge::HybridBeamformer::ResetHardwareBeamformer()
{
    bool retval = true;
    /* FPGA reset */
    HYBRID_LOG(V_DEBUG) << "Reset hardware beamformer [start].";
    retval &= beamedge::FPGA_API__ADC__ResetADC(this->controller.get());             /* Reset ADC controller */
    retval &= beamedge::FPGA_API__CBUF__ResetCircularBuffer(this->controller.get()); /* Reset Circular Buffer */
    retval &= beamedge::FPGA_API__PDLY__ResetPredelay(this->controller.get());       /* Reset PreDelay unit */
    retval &= beamedge::FPGA_API__FIR__ResetFIR(this->controller.get());             /* Reset FIR Filter Bank */
    retval &= beamedge::FPGA_API__DMA__ResetDMA(this->controller.get());             /* Reset AXI DMA */
    HYBRID_LOG(V_DEBUG) << "Reset hardware beamformer [done].";
    this->fpga_idle_suspended.store(false);
    this->system_run.store(false);
    return retval;
}

bool beamedge::HybridBeamformer::SuspendFpgaForIdle()
{
    std::lock_guard<std::mutex> lock(this->mut_fpga); /* LOCK */
    if (this->fpga_idle_suspended.load())
        return true;
    bool ok = true;
    try
    {
        /* Stop producers first, then filter and DMA consumers. */
        ok &= beamedge::FPGA_API__ADC__ResetADC(this->controller.get());
        ok &= beamedge::FPGA_API__CBUF__ResetCircularBuffer(this->controller.get());
        ok &= beamedge::FPGA_API__FIR__RunningControl(this->controller.get(), false);
        ok &= beamedge::FPGA_API__DMA__ResetDMA(this->controller.get());
        ok &= beamedge::FPGA_API__PDLY__ResetPredelay(this->controller.get());
    }
    catch (const std::exception &e)
    {
        HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::SuspendFpgaForIdle] " << e.what();
        ok = false;
    }
    this->fpga_idle_suspended.store(true);
    if (!ok)
    {
        HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::SuspendFpgaForIdle] FPGA idle suspend failed.";
    }
    return ok;
}

bool beamedge::HybridBeamformer::ResumeFpgaFromIdle()
{
    std::lock_guard<std::mutex> lock(this->mut_fpga); /* LOCK */
    if (!this->fpga_idle_suspended.load())
        return true;
    std::vector<beamedge::ScatterGatherDescriptor> descriptors;
    {
        std::lock_guard<std::mutex> state_lock(this->mut); /* LOCK */
        descriptors = this->fpga_state_->dma_descriptors;
    }
    bool ok = !descriptors.empty() &&
              this->predelay_count_.size() == ADC_CHANNEL_NUMBER &&
              std::isfinite(this->configured_fs_) &&
              this->configured_fs_ > 0.0;
    try
    {
        if (ok)
        {
            /* Restore configuration and consumers before restarting the ADC stream. */
            ok &= beamedge::FPGA_API__CBUF__ResetCircularBuffer(this->controller.get());
            ok &= beamedge::FPGA_API__PDLY__SetPredelay(this->controller.get(), this->predelay_count_);
            ok &= beamedge::FPGA_API__DMA__StartScatterGatherDMA_S2MM(this->controller.get(),
                                                                      descriptors,
                                                                      true,
                                                                      false);
            ok &= beamedge::FPGA_API__FIR__RunningControl(this->controller.get(), true);
            ok &= beamedge::FPGA_API__ADC__StartADC(this->controller.get(), this->configured_fs_);
        }
    }
    catch (const std::exception &e)
    {
        HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::ResumeFpgaFromIdle] " << e.what();
        ok = false;
    }
    if (!ok)
    {
        HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::ResumeFpgaFromIdle] FPGA idle resume failed.";
        return false;
    }
    this->dma_current_desc.store(0xFFFFFFFF);
    this->bf_irq.store(false);
    this->fpga_idle_suspended.store(false);
    return true;
}

bool beamedge::HybridBeamformer::StartBeamformerWithConfiguration(const beamedge::HybridBeamformerConfig &config)
{
    PARAM_CHECK(this->ConfigDone() && this->bf != nullptr && this->bf->ConfigDone(),
                "hybrid_bf", " Config not complete.");
    std::vector<std::vector<double>> fir_coefficients;               /* Coefficient of FIR filter bank */
    std::vector<beamedge::ScatterGatherDescriptor> _dma_descriptors; /* SG descriptors for AXI DMA */
    std::vector<int> predelay_count;
    int desc_cycle_us;
    uint32_t fir_len;
    double fir_initial_scale = 0.0;
    bool retval = true;
    HYBRID_LOG(V_DEBUG) << "Start hybrid beamformer with parameters:";
    HYBRID_LOG(V_DEBUG) << "Bandpass frequency range [" + std::to_string(config.bf_freq__lo) + ", " +
                               std::to_string(config.bf_freq__hi) + "]";
    HYBRID_LOG(V_DEBUG) << "Beamformer pointing position [Alt = " + std::to_string(config.bf_target__alt) + ", Az = " +
                               std::to_string(config.bf_target__az) + "]";
    HYBRID_LOG(V_DEBUG) << "DDR buffer size = " + std::to_string(config.dma__buffer_points * sizeof(uint32_t)) + " bytes.";
    HYBRID_LOG(V_DEBUG) << "DDR buffer count = " + std::to_string(config.dma__buffer_count);
    {
        const uint32_t length_width = this->controller->dev__axi_dma.TransferLengthWidth();
        const uint64_t buffer_bytes = static_cast<uint64_t>(config.dma__buffer_points) * sizeof(uint32_t);
        RUNTIME_CHECK(length_width == 0 || length_width >= 32 || buffer_bytes < (1ULL << length_width),
                      "hybrid_bf", "DMA buffer exceeds S2MM length register width.");
    }
    /* Max queue size */
    this->cbuf_queue_size.store(config.queue__cbuf_queue_size);
    /* Step 1: Generate descriptors */
    {
        std::lock_guard<std::mutex> lock(this->mut); /* LOCK */
        this->fpga_state_->sg_descriptor_config.buffer_count = config.dma__buffer_count;
        this->fpga_state_->sg_descriptor_config.buffer_size = config.dma__buffer_points * sizeof(uint32_t);
        this->fpga_state_->sg_descriptor_config.ddr_fpga_base_addr = this->controller->mem__ddr.FPGAAddress();
        this->fpga_state_->sg_descriptor_config.sg_bram_fpga_base_addr = this->controller->mem__sg_bram.FPGAAddress();
        this->fpga_state_->sg_descriptor_config.is_cyclic_dma_mode = true;
        beamedge::CreateDMAScatterGatherDescriptorChain(&this->fpga_state_->dma_descriptors, this->fpga_state_->sg_descriptor_config);
        _dma_descriptors = this->fpga_state_->dma_descriptors;
        desc_cycle_us = static_cast<int>(1000000 * static_cast<double>(config.dma__buffer_points) / config.fs);
    }
    /* Step 2: Initialize loop cycle */
    constexpr int poll_min_interval_us = 1000000 / POLL_MAX_RATE_HZ;
    /* Poll DMA descriptors at 3x the package update rate to avoid dropped frames,
     * while still respecting POLL_MAX_RATE_HZ. */
    this->bf_cycle_us.store(std::max({1000, poll_min_interval_us, desc_cycle_us / DMA_POLL_PACKAGE_MULTIPLIER}));
    {
        /* Poll the circular buffer relative to its own refresh period, which is
         * independent of the DMA block size derived from fs, and apply the current
         * power mode's polling cap. */
        const uint32_t cbuf_points = this->controller->dev__circular_buffer.SignalPoints();
        const int cbuf_refresh_us = static_cast<int>(1000000.0 * static_cast<double>(cbuf_points) / config.fs);
        this->cbuf_refresh_us.store(cbuf_refresh_us);
        this->UpdateCbufPollInterval();
    }
    HYBRID_LOG(V_DEBUG) << "DMA interrupt cycle time = " + std::to_string(this->bf_cycle_us.load()) + " us";
    HYBRID_LOG(V_DEBUG) << "Circular buffer interrupt cycle time = " + std::to_string(this->cbuf_cycle_us.load()) + " us";
#if BEAMEDGE_DEBUG
    printf("DMA descriptor update cycle: %d us\n", desc_cycle_us);
    printf("DMA interrupt wait time: %d us\n", this->bf_cycle_us.load());
    printf("Circular buffer interrupt wait time: %d us\n", this->cbuf_cycle_us.load());
#endif
    /* Step 3: Get sampling frequency register (SCI) */
    auto SCI = this->controller->dev__adc_controller.GetSCIValueForSamplingFrequency(config.fs);
    if (SCI == 0xFFFFFFFF)
    {
        HYBRID_LOG(V_WARN) << "Invalid sampling frequency: " + std::to_string(config.fs);
        return false;
    }
    HYBRID_LOG(V_DEBUG) << "Register [SCI] of [adc controller] has value: " + beamedge::Number2HexString(SCI);
    /* Step 4: Reset and initialize algorithm obj */
    {
        std::lock_guard<std::mutex> lock(this->mut_alg); /* LOCK */
        /* - Hardware sampling frequency */
        this->hw_fs.store(this->controller->dev__adc_controller.SCI2FS(SCI));
        HYBRID_LOG(V_DEBUG) << "Hardware fs = " + std::to_string(this->hw_fs.load()) + " Hz.";
        /* - Set covariance matrix fitting parameters (covariance itself is retained across restarts) */
        this->bf->SetCovarianceMatrixFittingParam(config.bf_cov_snapshots_window_size, config.bf_cov_freq_average_index);
        /* - Set beamformer pointing position */
        this->bf->SetTargetDirection(config.bf_target__alt,
                                     config.bf_target__az,
                                     config.bf_wave_velocity);
        /* - Get predelay */
        this->bf->UpdateAndGetElementPredelay(this->hw_fs.load(),
                                              true,
                                              &predelay_count,
                                              nullptr);
        /* - Set bandpass range */
        this->bf->SetFIRFrequencyRange(config.bf_freq__lo, config.bf_freq__hi);
        this->bf->SetWorkFrequencyRange(config.bf_freq__lo, config.bf_freq__hi);
        this->bf_freq__lo = config.bf_freq__lo; /* used by scan to filter out-of-band frequency bins */
        this->bf_freq__hi = config.bf_freq__hi;
        /* - Get zero FIR coefficients */
        this->bf->GetZeroFIRCoefficients(&fir_coefficients);
        fir_len = this->bf->FIRLength();
        if (this->bf->BypassBeamforming())
        {
            const int channel_index = this->bf->BypassChannelIndex();
            PARAM_CHECK(channel_index >= 0 &&
                            static_cast<size_t>(channel_index) < fir_coefficients.size() &&
                            !fir_coefficients[channel_index].empty(),
                        "hybrid_bf", " Invalid pass-through channel.");
            fir_coefficients[channel_index][0] = 1.0;
            fir_initial_scale = 1.0;
        }
    }
    PARAM_CHECK(fir_len >= this->bf->FIRMinimumLength() && fir_len <= this->bf->FIRMaximumLength(),
                "hybrid_bf", " FIR length out of the configured range.");
#if ENABLE_INFERENCE
    /* Step 4.5: Check whether one DMA buffer can provide at least one inference frame */
    {
        std::lock_guard<std::mutex> lock(this->mut_npu); /* LOCK */
        if (this->inference_ready.load() &&
            !this->fault_detector->ValidateInputSignalLength(config.dma__buffer_points, this->hw_fs.load()))
        {
            HYBRID_LOG(V_WARN) << "DMA buffer (" << config.dma__buffer_points << " samples) is shorter than one inference frame at fs = "
                               << this->hw_fs.load() << " Hz. Fault inference will never start.";
        }
    }
#endif
    {
        std::lock_guard<std::mutex> fpga_lock(this->mut_fpga); /* LOCK */
        this->configured_fs_ = config.fs;
        this->predelay_count_ = predelay_count;
        /* Step 5: System reset FPGA */
        retval &= this->ResetHardwareBeamformer();
        /* Step 6: Config FPGA */
        /* - FPGA config step 1 - Config DMA */
        retval &= beamedge::FPGA_API__DMA__StartScatterGatherDMA_S2MM(this->controller.get(),
                                                                      _dma_descriptors,
                                                                      true,
                                                                      false); /* IOC interrupt is not used; completion is polled. */
        /* - FPGA config step 2 - Config Pre-delay Unit */
        retval &= beamedge::FPGA_API__PDLY__SetPredelay(this->controller.get(), predelay_count);
        /* - FPGA config step 3 - Enable FIR */
        retval &= beamedge::FPGA_API__FIR__RunningControl(this->controller.get(), true);
        /* - FPGA config step 4 - Load pass-through or zero FIR coefficients */
        retval &= beamedge::FPGA_API__FIR__SetLengthAndCoefficients(this->controller.get(),
                                                                    &fir_coefficients,
                                                                    fir_initial_scale,
                                                                    fir_len);
        /* - FPGA config step 5 - Start ADC */
        retval &= beamedge::FPGA_API__ADC__StartADC(this->controller.get(), config.fs);
    }
    RUNTIME_CHECK(retval, "hybrid_bf", " Cannot start beam former with config");
    if (!this->HasActiveConsumer())
        this->SuspendFpgaForIdle();
    /* Save target only after a successful start for ReDirect() rollback. */
    {
        std::lock_guard<std::mutex> lock(this->mut_alg); /* LOCK */
        this->target_alt_ = config.bf_target__alt;
        this->target_az_ = config.bf_target__az;
        this->target_wave_velocity_ = config.bf_wave_velocity;
        this->target_valid_ = true;
    }
    return retval;
}

bool beamedge::HybridBeamformer::ReDirect(double alt, double az, double wave_velocity)
{
    std::vector<int> predelay_count, old_predelay_count;
    std::lock_guard<std::mutex> lock(this->mut_alg); /* LOCK */
    const double old_alt = this->target_alt_;
    const double old_az = this->target_az_;
    const double old_wave_velocity = this->target_wave_velocity_;
    const bool old_target_valid = this->target_valid_;
    bool redirected = false;
    try
    {
        /* Update software target and hardware PDLY together under mut_alg. */
        this->bf->SetTargetDirection(alt, az, wave_velocity);
        this->bf->UpdateAndGetElementPredelay(this->hw_fs.load(),
                                              true,
                                              &predelay_count,
                                              nullptr);
        std::lock_guard<std::mutex> fpga_lock(this->mut_fpga); /* LOCK */
        if (this->fpga_idle_suspended.load())
            redirected = true;
        else
            redirected = beamedge::FPGA_API__PDLY__SetPredelay(this->controller.get(), predelay_count);
        if (redirected)
            this->predelay_count_ = predelay_count;
    }
    catch (const std::exception &e)
    {
        HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::ReDirect] " << e.what();
        redirected = false;
    }
    if (redirected)
    {
        this->target_alt_ = alt;
        this->target_az_ = az;
        this->target_wave_velocity_ = wave_velocity;
        this->target_valid_ = true;
        return true;
    }
    /* Roll back software target and hardware PDLY. */
    if (old_target_valid)
    {
        try
        {
            this->bf->SetTargetDirection(old_alt, old_az, old_wave_velocity);
            this->bf->UpdateAndGetElementPredelay(this->hw_fs.load(),
                                                  true,
                                                  &old_predelay_count,
                                                  nullptr);
            std::lock_guard<std::mutex> fpga_lock(this->mut_fpga); /* LOCK */
            if (this->fpga_idle_suspended.load())
            {
                this->predelay_count_ = old_predelay_count;
            }
            else if (!beamedge::FPGA_API__PDLY__SetPredelay(this->controller.get(), old_predelay_count))
            {
                HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::ReDirect] rollback PDLY write failed.";
            }
            else
            {
                this->predelay_count_ = old_predelay_count;
            }
        }
        catch (const std::exception &e)
        {
            HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::ReDirect] rollback failed: " << e.what();
        }
    }
    return false;
}

bool beamedge::HybridBeamformer::isRun() const
{
    return this->bf_enable.load();
}

bool beamedge::HybridBeamformer::isAcquisitionRunning() const
{
    return this->system_run.load();
}

bool beamedge::HybridBeamformer::StartEngine(const beamedge::HybridBeamformerConfig &config, bool enable_bf)
{
    if (!this->StartBeamformerWithConfiguration(config))
        return false;
    this->bf_enable.store(enable_bf);
    this->system_run.store(true);
    /* Start threads */
    this->threads.emplace_back([this]()
                               { this->thread_read_bf(); });
    this->threads.emplace_back([this]()
                               { this->thread_listen_bf(); });
    this->threads.emplace_back([this]()
                               { this->thread_algorithm(); });
    this->threads.emplace_back([this]()
                               { this->thread_fir(); });
    this->threads.emplace_back([this]()
                               { this->thread_scan(); });
    this->threads.emplace_back([this]()
                               { this->thread_inference(); });
    this->threads.emplace_back([this]()
                               { this->thread_listen_and_read_cbuf(); });
    return true;
}

bool beamedge::HybridBeamformer::run(const beamedge::HybridBeamformerConfig &config)
{
    this->stop();
    return this->StartEngine(config, true);
}

bool beamedge::HybridBeamformer::stop()
{
    this->system_run.store(false);
    this->bf_enable.store(false);
    /* Lock each wait mutex once to close the predicate/sleep race before notify. */
    {
        std::lock_guard<std::mutex> lock(this->mut_queue); /* LOCK */
    }
    this->algorithm_cv.notify_all();
    {
        std::lock_guard<std::mutex> lock(this->mut_dma); /* LOCK */
    }
    this->bf_cv.notify_all();
    {
        std::lock_guard<std::mutex> lock(this->mut_scan_wait); /* LOCK */
    }
    this->scan_cv.notify_all();
    {
        std::lock_guard<std::mutex> lock(this->mut_inference_wait); /* LOCK */
    }
    this->inference_cv.notify_all();
    {
        std::lock_guard<std::mutex> lock(this->mut_fir); /* LOCK */
    }
    this->fir_cv.notify_all();
    {
        std::lock_guard<std::mutex> lock(this->mut_power); /* LOCK */
    }
    this->power_cv.notify_all();
    for (auto &f : this->threads)
    {
        if (f.joinable())
        {
            f.join();
        }
    }
    {
        std::lock_guard<std::mutex> lock(this->mut_scan_snapshot); /* LOCK */
        this->scan_snapshot.reset();
    }
    {
        std::lock_guard<std::mutex> lock(this->mut_queue); /* LOCK */
        this->array_signals.clear();
    }
    {
        std::lock_guard<std::mutex> lock(this->mut_inference_wait); /* LOCK */
        this->inference_pending = false;
    }
    {
        std::lock_guard<std::mutex> lock(this->mut_fir); /* LOCK */
        this->pending_fir_job.reset();
    }
    this->bf_irq.store(false);
    this->bf_read_reset.store(false);
    this->scan_options_changed.store(false);
    this->scan_options_initialized.store(false);
    this->dma_current_desc.store(0xFFFFFFFF);
    this->threads.clear();
    try
    {
        std::lock_guard<std::mutex> fpga_lock(this->mut_fpga); /* LOCK */
        return this->ResetHardwareBeamformer();
    }
    catch (const std::exception &e)
    {
        HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::stop] " << e.what();
        return false;
    }
}

/* ------------------------------------------ Thread Control ----------------------------------------- */

void beamedge::HybridBeamformer::thread_scan()
{
    beamedge::ScanResult scan_result;
    std::shared_ptr<const beamedge::ScanFrameSnapshot> scan_frame;
    std::vector<double> alt, az, _scan_result;
    double wave_velocity = 0.0, power_range = 0.0, alt_min = 0.0;
    ScanTaperType taper_type = DEFAULT_SCAN_TAPER_TYPE;
    double taper_sidelobe_db = DEFAULT_SCAN_TAPER_SIDELOBE_DB;
    ScanWeighting weighting = DEFAULT_SCAN_WEIGHTING;
    int points_in_hemisphere = 0;
    size_t points_count = 0;
    uint16_t normalized_power = 0;
    uint64_t last_generation = 0, last_options_generation = 0, options_generation = 0, snapshot_generation = 0;
    bool calculate_status = false;
    bool options_loaded = false;
    while (this->system_run.load())
    {
        {
            std::unique_lock<std::mutex> lock(this->mut_scan_wait); /* LOCK */
            this->scan_cv.wait(
                lock,
                [this, last_generation, last_options_generation, options_loaded]()
                {
                    return !this->system_run.load() ||
                           (this->scan_enable.load() && this->HasActiveConsumer() &&
                            (!options_loaded || this->scan_options_generation.load() != last_options_generation ||
                             !this->scan_options_initialized.load() || this->scan_generation.load() != last_generation));
                });
        }
        if (!this->system_run.load())
            break;
        if (!this->scan_enable.load())
            continue;
        /* Sync options */
        options_generation = this->scan_options_generation.load();
        if (!options_loaded || options_generation != last_options_generation || !this->scan_options_initialized.load())
        {
            std::lock_guard<std::mutex> lock(this->mut_scan_opt); /* LOCK */
            alt = this->scan_alt;
            az = this->scan_az;
            wave_velocity = this->scan_wave_velocity;
            taper_type = this->scan_taper_type;
            taper_sidelobe_db = this->scan_taper_sidelobe_db;
            weighting = this->scan_weighting;
            points_in_hemisphere = this->scan_points_in_hemisphere;
            alt_min = this->scan_alt_min;
            this->scan_options_initialized.store(true);
            options_loaded = true;
        }
        last_options_generation = options_generation;
        const bool regenerate = this->scan_options_changed.load();
        /* Use the scan frame snapshot captured by the algorithm thread. */
        {
            std::lock_guard<std::mutex> lock(this->mut_scan_snapshot); /* LOCK */
            if (!this->scan_snapshot)
            {
                last_generation = this->scan_generation.load();
                continue;
            }
            scan_frame = this->scan_snapshot;
            snapshot_generation = this->scan_generation.load();
        }
        /* Calculate scan power (lock-free, uses the consistent snapshot) */
        try
        {
            calculate_status = this->bf->ScanForPositionPower(&_scan_result,
                                                              &scan_result.max_power_db,
                                                              &scan_result.min_power_db,
                                                              alt,
                                                              az,
                                                              wave_velocity,
                                                              taper_type,
                                                              taper_sidelobe_db,
                                                              weighting,
                                                              regenerate,
                                                              true,
                                                              this->bf_enable.load(),
                                                              *scan_frame);
        }
        catch (const std::exception &e)
        {
            HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::thread_scan] " << e.what();
            calculate_status = false;
        }
        last_generation = snapshot_generation;
        if (!calculate_status)
            continue; /* If calculation failed, skip this loop */
        if (regenerate && this->scan_options_generation.load() == options_generation)
            this->scan_options_changed.store(false);
        points_count = _scan_result.size();
        scan_result.scan_result.resize(points_count);
        power_range = scan_result.max_power_db - scan_result.min_power_db;
        for (size_t i = 0; i < points_count; i++)
        {
            normalized_power = 0;
            if (power_range > 1e-12)
            {
                double scaled_power = (_scan_result[i] - scan_result.min_power_db) / power_range * 65535.0;
                if (scaled_power < 0.0)
                    scaled_power = 0.0;
                else if (scaled_power > 65535.0)
                    scaled_power = 65535.0;
                normalized_power = static_cast<uint16_t>(scaled_power);
            }
            scan_result.scan_result[i] = normalized_power; /* Convert to uint16_t safely */
        }
        scan_result.points_in_hemisphere = points_in_hemisphere;
        scan_result.alt_min = alt_min;
        /* Deliver to the registered consumer (none: drop the frame). */
        if (this->scan_callback_)
        {
            try
            {
                this->scan_callback_(std::move(scan_result));
            }
            catch (...)
            {
            }
        }
    }
}

void beamedge::HybridBeamformer::thread_inference()
{
    Eigen::VectorXd inference_res;
    while (this->system_run.load())
    {
        {
            std::unique_lock<std::mutex> lock(this->mut_inference_wait); /* LOCK */
            this->inference_cv.wait(lock, [this]()
                                    { return !this->system_run.load() || this->inference_pending; });
            if (!this->system_run.load())
                break;
            this->inference_pending = false;
        }
        if (!this->bf_enable.load())
            continue;
        try
        {
            {
                std::lock_guard<std::mutex> lock(this->mut_npu); /* LOCK */
                if (!this->inference_ready.load() || !this->fault_detector->CheckReady())
                    continue;
                this->fault_detector->RunInference();
                this->fault_detector->GetResult(&inference_res, nullptr, false);
            }
            if (inference_res.size() <= 0)
                continue;
            beamedge::InferenceResultMeta res_meta;
            beamedge::q31_real_to_u32(inference_res,
                                      &res_meta.tensor,
                                      inference_res.array().abs().maxCoeff());
            if (this->inference_callback_)
                this->inference_callback_(std::move(res_meta));
        }
        catch (const std::exception &e)
        {
            HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::thread_inference] " << e.what();
        }
    }
}

void beamedge::HybridBeamformer::thread_listen_bf()
{
    uint32_t r_val;
    bool is_first_change = true;
    while (this->system_run.load())
    {
        if (!this->bf_enable.load() || !this->HasActiveConsumer())
        {
            this->bf_irq.store(false);
            this->bf_read_reset.store(true);
            {
                std::unique_lock<std::mutex> lock(this->mut_power); /* LOCK */
                this->power_cv.wait(lock, [this]()
                                    { return !this->system_run.load() ||
                                             (this->bf_enable.load() && this->HasActiveConsumer()); });
            }
            if (!this->system_run.load())
                break;
            is_first_change = true;
            continue;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(this->bf_cycle_us.load()));
        if (!this->system_run.load())
            break;
        if (!this->bf_enable.load() || !this->HasActiveConsumer())
            continue;
        try
        {
            std::lock_guard<std::mutex> fpga_lock(this->mut_fpga); /* LOCK */
            if (this->fpga_idle_suspended.load() ||
                !this->bf_enable.load() || !this->HasActiveConsumer())
                continue;
            beamedge::FPGA_API__DMA__ReadCurrentDescriptor(this->controller.get(), &r_val);
            if (r_val != this->dma_current_desc.load())
            {
                this->dma_current_desc.store(r_val);
                if (!is_first_change)
                {
#if BEAMEDGE_DEBUG
                    printf("[debug] DMA interrupt detected, current desc = 0x%X\n", r_val);
#endif
                    this->bf_irq.store(true);
                    this->bf_cv.notify_one();
                }
                else
                {
                    is_first_change = false; /* Skip the first change since it's just the initial value */
                }
            }
        }
        catch (const std::exception &e)
        {
            HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::thread_listen_bf] Error: " << e.what();
        }
    }
}

void beamedge::HybridBeamformer::thread_read_bf()
{
    std::vector<beamedge::ScatterGatherDescriptor> ref_descs;
    {
        std::lock_guard<std::mutex> lock(this->mut); /* LOCK */
        ref_descs = this->fpga_state_->dma_descriptors;
    }
#if ENABLE_INFERENCE
    int inference_rate_hz = std::max(1, this->power_inference_max_hz.load());
    beamedge::RateLimiter inference_limiter(std::chrono::microseconds(1000000 / inference_rate_hz));
#endif
#if BEAMEDGE_DEBUG
    int debug_file_group = 0;
#endif
    beamedge::AlignedBufferDMA buffer;
    std::vector<double> res_d;
    int last_read_idx = -1;
    double _hw_fs = this->hw_fs.load();
    auto process_desc = [&](const beamedge::ScatterGatherDescriptor &desc)
    {
        /* - Skip the whole frame when main BF is disabled or no consumer is attached. - */
        if (!this->bf_enable.load() || !this->HasActiveConsumer())
            return;
        try
        {
            /* - Read completed buffer from DDR - */
            {
                std::lock_guard<std::mutex> fpga_lock(this->mut_fpga); /* LOCK */
                if (this->fpga_idle_suspended.load() ||
                    !this->bf_enable.load() || !this->HasActiveConsumer())
                    return;
                if (!beamedge::FPGA_API__DDR__ReadDDR(this->controller.get(),
                                                      &buffer,
                                                      desc.BUFFER_ADDRESS,
                                                      desc.ALIGNMENT_2_BUFFER_SIZE))
                    return;
            }
            HYBRID_LOG(V_DEBUG) << "Read bf result from buffer, with FPGA address ["
                                << beamedge::Number2HexString(desc.BUFFER_ADDRESS) << "], size ["
                                << desc.ALIGNMENT_2_BUFFER_SIZE << "]";
            beamedge::BeamformerResultMeta res_meta;
            /* - Convert buffer to vector - */
            res_meta.signal = buffer.to_vector<uint32_t>();
            /* - Convert to double - */
            beamedge::q16_u32_to_real(res_meta.signal, &res_d);
#if ENABLE_INFERENCE
            /* - Feed BF data; wake inference when ready and rate-limited. - */
            if (this->inference_ready.load())
            {
                const int current_inference_rate_hz = std::max(1, this->power_inference_max_hz.load());
                if (current_inference_rate_hz != inference_rate_hz)
                {
                    inference_rate_hz = current_inference_rate_hz;
                    inference_limiter.SetPeriod(std::chrono::microseconds(1000000 / inference_rate_hz));
                }
                try
                {
                    bool ready = false;
                    {
                        std::lock_guard<std::mutex> lock(this->mut_npu); /* LOCK */
                        this->fault_detector->InputSignal(res_d, _hw_fs);
                        ready = this->fault_detector->CheckReady();
                    }
                    if (ready)
                    {
                        bool notify = false;
                        {
                            std::lock_guard<std::mutex> lock(this->mut_inference_wait); /* LOCK */
                            if (!this->inference_pending && inference_limiter.Allow())
                            {
                                this->inference_pending = true;
                                notify = true;
                            }
                        }
                        if (notify)
                            this->inference_cv.notify_one();
                    }
                }
                catch (const std::exception &e)
                {
                    HYBRID_LOG(V_WARN) << "Inference feed failed: " << e.what();
                }
            }
#endif
#if BEAMEDGE_DEBUG
            buffer.to_file(std::string(DEBUG_FILES_ROOT_DIR) + "/" +
                           std::string(DEBUG_FILES_DIR) + "-" + std::to_string(debug_file_group) + "/" +
                           std::string(FIR_RESULT_BIN_DEBUG_FILENAME));
            beamedge::SaveToCSV(res_d, std::string(DEBUG_FILES_ROOT_DIR) + "/" +
                                           std::string(DEBUG_FILES_DIR) + "-" + std::to_string(debug_file_group) + "/" +
                                           std::string(FIR_RESULT_DEBUG_FILENAME));
            debug_file_group++;
            if (debug_file_group >= DEBUG_DATA_GROUP_COUNT)
                debug_file_group = 0;
#endif
            /* - Deliver to the registered consumer (none: drop the frame). - */
            if (this->result_callback_)
                this->result_callback_(std::move(res_meta));
        }
        catch (const std::exception &e)
        {
            HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::thread_read_bf] " << e.what();
        }
    };
    while (this->system_run.load())
    {
        {
            std::unique_lock<std::mutex> lock(this->mut_dma); /* LOCK */
            this->bf_cv.wait(lock,
                             [this]()
                             { return this->bf_irq.load() || !this->system_run.load(); });
        }
        if (!this->system_run.load())
            break;
        if (!this->bf_irq.load())
            continue;
        this->bf_irq.store(false);
        if (this->bf_read_reset.exchange(false))
            last_read_idx = -1;
        /* Read DDR buffer */
        const int desc_count = static_cast<int>(ref_descs.size());
        if (desc_count <= 0)
            continue;
        /* - Search current desc pointer in desc list - */
        const uint32_t current_addr = this->dma_current_desc.load();
        int curr_idx = -1;
        for (int i = 0; i < desc_count; i++)
        {
            if (ref_descs[i].ALIGNMENT_0_CURRENT_ADDR == current_addr)
            {
                curr_idx = i;
                break;
            }
        }
        if (curr_idx < 0)
        {
            HYBRID_LOG(V_WARN) << "Warning in [HybridBeamformer::thread_read_bf] Cannot match current descriptor address to any in the reference list.";
            continue;
        }
        /* - Read all blocks from FPGA DDR - */
        /* S2MM_CURDESC advances on prefetch of the next descriptor, so curr_idx - 1 is still
         * being written; only curr_idx - 2 is guaranteed complete in cyclic mode. */
        const int completed_idx = (curr_idx + desc_count - 2) % desc_count;
        int pending = (last_read_idx < 0) ? 1 : (completed_idx - last_read_idx + desc_count) % desc_count;
        int start_idx = (last_read_idx < 0) ? completed_idx : (last_read_idx + 1) % desc_count;
        for (int i = 0; i < pending; i++)
            process_desc(ref_descs[(start_idx + i) % desc_count]);
        last_read_idx = completed_idx;
    }
}

void beamedge::HybridBeamformer::thread_listen_and_read_cbuf()
{
    while (this->system_run.load())
    {
        if (!this->HasActiveConsumer())
        {
            std::unique_lock<std::mutex> lock(this->mut_power); /* LOCK */
            this->power_cv.wait(lock, [this]()
                                { return !this->system_run.load() || this->HasActiveConsumer(); });
            if (!this->system_run.load())
                break;
            continue;
        }
        /* - Check refreshed - */
        uint32_t r_val = 0;
        bool allowed = false;
        try
        {
            std::lock_guard<std::mutex> fpga_lock(this->mut_fpga); /* LOCK */
            if (!this->fpga_idle_suspended.load() && this->HasActiveConsumer())
            {
                allowed = true;
                this->controller->dev__circular_buffer.ReadSingleRegisterBIT(beamedge::Circular_Buffer__Registers::CBUF_RS, 1, &r_val);
#if BEAMEDGE_DEBUG
                printf("[debug] circular buffer CBUF_RS[1] = %d\n", r_val);
#endif
            }
        }
        catch (const std::exception &e)
        {
            HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::thread_listen_and_read_cbuf] " << e.what();
        }
        if (!allowed || r_val != 0x01)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(this->cbuf_cycle_us.load()));
            continue;
        }
        /* - Read circular buffer - */
        beamedge::SignalData multi_channel_signal; /* signal data (from circular buffer) */
        bool read_attempted = false;
        bool read_ok = false;
        try
        {
            std::lock_guard<std::mutex> fpga_lock(this->mut_fpga); /* LOCK */
            if (!this->fpga_idle_suspended.load() && this->HasActiveConsumer())
            {
                read_attempted = true;
                read_ok = beamedge::FPGA_API__CBUF__ReadCircularBuffer(this->controller.get(), &multi_channel_signal);
            }
        }
        catch (const std::exception &e)
        {
            HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::thread_listen_and_read_cbuf]" << e.what();
            read_ok = false;
        }
        if (read_attempted && !read_ok)
        {
            HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::thread_listen_and_read_cbuf] Cannot read circular buffer.";
        }
        if (read_attempted && read_ok && this->HasActiveConsumer())
        {
            {
                std::lock_guard<std::mutex> lock(this->mut_queue); /* LOCK */
                this->array_signals.push_back(std::move(multi_channel_signal));
                /* - Pop the oldest data to avoid overflow - */
                if (this->array_signals.size() > this->cbuf_queue_size.load())
                    this->array_signals.pop_front();
            }
            this->algorithm_cv.notify_all();
        }
        /* Let the circular-buffer reset settle before polling for the next block. */
        std::this_thread::sleep_for(std::chrono::microseconds(this->cbuf_cycle_us.load()));
    }
}

void beamedge::HybridBeamformer::thread_algorithm()
{
    beamedge::SignalData signal;
    const bool bypass_beamforming = this->bf != nullptr && this->bf->BypassBeamforming();
    /* Scan snapshot throttle: first capture happens immediately, then the current power mode's cadence. */
    int scan_rate_hz = std::max(1, this->power_scan_max_hz.load());
    beamedge::RateLimiter scan_snapshot_limiter(std::chrono::microseconds(1000000 / scan_rate_hz));
    std::vector<beamedge::ScanSpectrumSnapshot> pending_scan_spectra;
#if BEAMEDGE_DEBUG
    int debug_file_group = 0;
#endif
    while (this->system_run.load())
    {
        /* Wait for queued data; keep only the newest block if acquisition has run ahead. */
        {
            std::unique_lock<std::mutex> lock(this->mut_queue); /* LOCK */
            this->algorithm_cv.wait(lock, [this]()
                                    { return !this->system_run.load() ||
                                             (!this->array_signals.empty() && this->HasActiveConsumer()); });
            if (!this->system_run.load())
                break;
            if (!this->HasActiveConsumer())
            {
                this->array_signals.clear();
                continue;
            }
            signal = std::move(this->array_signals.back());
            this->array_signals.clear();
        }
        /* Do algorithm calculation */
        try
        {
#if BEAMEDGE_DEBUG
            signal.ToCSV(std::string(DEBUG_FILES_ROOT_DIR) + "/" +
                         std::string(DEBUG_FILES_DIR) + "-" + std::to_string(debug_file_group) + "/" +
                         std::string(CIRCULAR_BUFFER_DEBUG_FILENAME));
#endif
            std::lock_guard<std::mutex> lock(this->mut_alg); /* LOCK */
            /* Step 1: Push data to Beam forming algorithm (channel buffers are moved in) */
            this->bf->InputSignal(std::move(signal));
            const bool scan_active = this->scan_enable.load() && this->HasActiveConsumer();
            const bool bf_active = this->bf_enable.load();
            /* Scan CBF and no_bf pass-through can use spectra without covariance; adaptive BF needs covariance. */
            const bool need_covariance = bf_active && !bypass_beamforming;
            /* Step 2: Compute channel spectra (FFT) and, when needed, update covariance matrices. */
            this->bf->UpdateSignalSpectrum();
            if (need_covariance)
                this->bf->UpdateCovarianceMatrixFromSpectrum();
            /* - Snapshot the per-block spectrum and publish scan frames at the active power mode cadence. - */
            const int current_scan_rate_hz = std::max(1, this->power_scan_max_hz.load());
            if (current_scan_rate_hz != scan_rate_hz)
            {
                scan_rate_hz = current_scan_rate_hz;
                scan_snapshot_limiter.SetPeriod(std::chrono::microseconds(1000000 / scan_rate_hz));
            }
            if (scan_active)
            {
                beamedge::ScanSpectrumSnapshot spectrum_snapshot;
                if (this->bf->SnapshotScanSpectrum(&spectrum_snapshot, this->bf_freq__lo, this->bf_freq__hi))
                    pending_scan_spectra.push_back(std::move(spectrum_snapshot));
                if (scan_snapshot_limiter.Allow())
                {
                    auto frame = std::make_shared<beamedge::ScanFrameSnapshot>();
                    std::lock_guard<std::mutex> snapshot_lock(this->mut_scan_snapshot); /* LOCK */
                    if (!pending_scan_spectra.empty() &&
                        this->bf->SnapshotScanCovariance(&frame->covariance,
                                                         this->bf_freq__lo,
                                                         this->bf_freq__hi,
                                                         need_covariance))
                    {
                        frame->spectra = std::move(pending_scan_spectra);
                        pending_scan_spectra.clear();
                        this->scan_snapshot = std::move(frame);
                        this->scan_generation.fetch_add(1);
                    }
                    else
                    {
                        this->scan_snapshot.reset();
                    }
                    this->scan_cv.notify_all();
                }
            }
            else
            {
                pending_scan_spectra.clear();
                scan_snapshot_limiter.Reset(); /* Scan off: next enable captures immediately. */
            }
            if (!bypass_beamforming && this->bf_enable.load())
            {
                /* - Check calculate enabled */
                RUNTIME_CHECK(this->bf->CalculateEnable(), "hybrid_bf", " Beam forming algorithm cannot calculate.");
                /* Step 3: Calculate beamforming */
                this->bf->CalculateBeamforming();
                /* Step 4: Snapshot the expected response; FIR solving and upload run asynchronously. */
                auto job = std::make_shared<FirJob>();
                this->bf->GetFIRExpectedFrequencyResponse(&job->response, true);
                job->fs = this->hw_fs.load();
                {
                    std::lock_guard<std::mutex> lock(this->mut_fir); /* LOCK */
                    this->pending_fir_job = std::move(job);
                }
                this->fir_cv.notify_one();
            }
        }
        catch (const std::exception &e)
        {
            HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::thread_algorithm] " << e.what();
            continue;
        }
    }
}

void beamedge::HybridBeamformer::thread_fir()
{
    std::vector<std::vector<double>> fir_coefficients; /* Coefficient of FIR filter bank, [channel][point] */
#if BEAMEDGE_DEBUG
    int debug_file_group = 0;
#endif
    while (true)
    {
        std::shared_ptr<FirJob> job;
        {
            std::unique_lock<std::mutex> lock(this->mut_fir); /* LOCK */
            this->fir_cv.wait(lock, [this]()
                              { return !this->system_run.load() || this->pending_fir_job != nullptr; });
            if (!this->system_run.load())
                break;
            job = std::move(this->pending_fir_job);
        }
        if (!this->bf_enable.load() || !this->HasActiveConsumer())
            continue;
        try
        {
            RUNTIME_CHECK(this->bf->SolveFIRCoefficientsFromResponse(job->response, job->fs, &fir_coefficients),
                          "hybrid_bf", " FIR coefficient solve failed.");
            const double max_abs = this->bf->MaxAbsoluteFIRCoefficient();
            if (!this->system_run.load() || !this->bf_enable.load() || !this->HasActiveConsumer())
                continue;
#if BEAMEDGE_DEBUG
            printf("[debug] max FIR coefficient = %.8f\n", max_abs);
            debug_file_group++;
            if (debug_file_group >= DEBUG_DATA_GROUP_COUNT)
                debug_file_group = 0;
#endif
            {
                std::lock_guard<std::mutex> fpga_lock(this->mut_fpga); /* LOCK */
                if (!this->system_run.load() || !this->bf_enable.load() ||
                    !this->HasActiveConsumer() || this->fpga_idle_suspended.load())
                    continue;
                auto status = beamedge::FPGA_API__FIR__SetCoefficients(this->controller.get(),
                                                                       &fir_coefficients,
                                                                       max_abs);
                RUNTIME_CHECK(status, "hybrid_bf", " FPGA operation failed.");
            }
        }
        catch (const std::exception &e)
        {
            HYBRID_LOG(V_ERROR) << "Error in [HybridBeamformer::thread_fir] " << e.what();
        }
    }
}
