#include "hybrid/hybrid_bf/common.h"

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
        beamedge::MultiSignal multi_channel_signal = this->AcquireSignalBuffer();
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
        else
        {
            this->ReleaseSignalBuffer(std::move(multi_channel_signal));
        }
        /* Let the circular-buffer reset settle before polling for the next block. */
        std::this_thread::sleep_for(std::chrono::microseconds(this->cbuf_cycle_us.load()));
    }
}

