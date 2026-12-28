#ifndef BEAMEDGE_CORE_HYBRID_HYBRID_BF_COMMON_H
#define BEAMEDGE_CORE_HYBRID_HYBRID_BF_COMMON_H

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

#define HYBRID_LOG(level) _LOG(this->hybrid_logger ? this->hybrid_logger : spdlog::default_logger(), level)

#endif
