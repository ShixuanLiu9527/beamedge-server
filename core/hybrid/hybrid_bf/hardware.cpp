#include "hybrid/hybrid_bf/common.h"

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

bool beamedge::HybridBeamformer::RunMicrophoneHealthCheck(const HybridBeamformerConfig &config,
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
    if (!this->config_done || this->controller == nullptr)
    {
        result->status = "error";
        result->error = "config not complete";
        if (error != nullptr)
            *error = result->error;
        return false;
    }
    const double fs = config.fs;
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
        std::lock_guard<std::mutex> fpga_lock(this->mut_fpga); /* LOCK */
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
        /* CBUF refresh depends on the full FPGA acquisition path (DMA, predelay,
         * FIR and ADC) being started, so reuse the normal start sequence and
         * suppress the no-client idle suspend until the blocks are sampled. */
        if (!this->StartBeamformerWithConfiguration(config, false))
            return fail("failed to start FPGA acquisition");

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
            SignalData signal;
            bool refreshed = false;
            bool read_ok = false;
            {
                std::lock_guard<std::mutex> fpga_lock(this->mut_fpga); /* LOCK */
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
                while (std::chrono::steady_clock::now() < deadline)
                {
                    if (this->controller->dev__circular_buffer.Refreshed())
                    {
                        refreshed = true;
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                if (refreshed)
                {
                    read_ok = beamedge::FPGA_API__CBUF__ReadCircularBuffer(this->controller.get(), &signal);
                }
            }
            if (!refreshed)
                return fail("timeout waiting for CBUF block " + std::to_string(block));
            if (!read_ok)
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

bool beamedge::HybridBeamformer::StartBeamformerWithConfiguration(const beamedge::HybridBeamformerConfig &config,
                                                                  bool suspend_if_idle)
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
    if (suspend_if_idle && !this->HasActiveConsumer())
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

