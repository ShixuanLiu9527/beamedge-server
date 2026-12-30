#include "hybrid/hybrid_bf/common.h"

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

beamedge::MultiSignal beamedge::HybridBeamformer::AcquireSignalBuffer()
{
    std::lock_guard<std::mutex> lock(this->mut_queue); /* LOCK */
    if (this->signal_buffer_pool.empty())
        return MultiSignal();
    MultiSignal signal = std::move(this->signal_buffer_pool.back());
    this->signal_buffer_pool.pop_back();
    return signal;
}

void beamedge::HybridBeamformer::ReleaseSignalBuffer(MultiSignal &&signal)
{
    std::lock_guard<std::mutex> lock(this->mut_queue); /* LOCK */
    /* Keep a small reuse pool; extra blocks are simply released. */
    if (this->signal_buffer_pool.size() < 2)
        this->signal_buffer_pool.push_back(std::move(signal));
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
        this->signal_buffer_pool.clear();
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

