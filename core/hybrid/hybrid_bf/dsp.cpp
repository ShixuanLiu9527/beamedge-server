#include "hybrid/hybrid_bf/common.h"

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

void beamedge::HybridBeamformer::thread_algorithm()
{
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
        beamedge::MultiSignal signal;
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
        }
        this->ReleaseSignalBuffer(std::move(signal));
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

