#include <algorithm>
#include <cmath>
#include "config.h"
#include "logger/check.h"
#include "misc/clamp.h"
#include "algo/bf/bf_engine.h"
#include "algo/bf/bf_algo.h"
#include "fpga/fpga_data_conversion.h"

namespace
{
    constexpr double SPL_REFERENCE_OFFSET_DB = 93.9794; /* -20 * log10(20e-6 Pa) */

    /** @brief Worker chunks actually used by the shared engine pool. */
    int EffectiveWorkerCount(const std::shared_ptr<beamedge::ThreadPool> &pool)
    {
        const int requested = static_cast<int>(pool->Size());
        const int max_workers = static_cast<int>(beamedge::DefaultThreadPoolSize());
        return beamedge::Clamp(requested, 1, max_workers);
    }
}

beamedge::BeamFormingEngine::BeamFormingEngine()
{
    this->thread_pool = std::make_shared<beamedge::ThreadPool>(beamedge::DefaultThreadPoolSize());
    this->ResetAll();
}

void beamedge::BeamFormingEngine::SetThreadPool(std::shared_ptr<ThreadPool> pool)
{
    RUNTIME_CHECK(pool != nullptr, "bf", "Thread pool cannot be NULL");
    this->thread_pool = std::move(pool);
    this->array.SetThreadPool(this->thread_pool);
    this->fir_.SetThreadPool(this->thread_pool);
}

bool beamedge::BeamFormingEngine::ConfigFIRFromJson(const std::string &fir_config_json, uint32_t maximum_length)
{
    return this->fir_.ConfigFIRFromJsonFile(fir_config_json, maximum_length);
}

uint32_t beamedge::BeamFormingEngine::FIRLength() const
{
    return this->fir_.FIRLength();
}

uint32_t beamedge::BeamFormingEngine::FIRMinimumLength() const
{
    return this->fir_.FIRMinimumLength();
}

uint32_t beamedge::BeamFormingEngine::FIRMaximumLength() const
{
    return this->fir_.FIRMaximumLength();
}

void beamedge::BeamFormingEngine::SetFIRFrequencyRange(double lo, double hi)
{
    this->fir_.SetFrequencyRange(lo, hi);
}

void beamedge::BeamFormingEngine::GetZeroFIRCoefficients(std::vector<std::vector<double>> *dst) const
{
    this->fir_.GetZeroFIRBankCoefficient(dst, static_cast<uint32_t>(this->array.size()));
}

bool beamedge::BeamFormingEngine::SolveFIRCoefficients(double fs, std::vector<std::vector<double>> *coefficients)
{
    RUNTIME_CHECK(coefficients != nullptr, "bf", "Coefficient output cannot be NULL");
    Eigen::MatrixXcd response;
    this->GetFIRExpectedFrequencyResponse(&response, true);
    if (!this->fir_.SolveCoeffUseExpectedFrequencyResponse(response, fs))
        return false;
    this->fir_.GetFIRBankCoefficient(coefficients);
    return true;
}

double beamedge::BeamFormingEngine::MaxAbsoluteFIRCoefficient() const
{
    return this->fir_.MaxAbsoluteFIRCoefficient();
}

beamedge::BeamFormingEngine::~BeamFormingEngine()
{
    beamedge::aligned_vector<Eigen::MatrixXcd>().swap(this->mean_cov_matrix);
    beamedge::aligned_vector<Eigen::MatrixXcd>().swap(this->estimate_cov_matrix);
    beamedge::aligned_vector<Eigen::MatrixXcd>().swap(this->scan_weight_cache);
}

void beamedge::BeamFormingEngine::SetStrategy(std::unique_ptr<BeamFormingAlgo> strategy)
{
    RUNTIME_CHECK(strategy != nullptr, "bf", "Beam forming strategy cannot be NULL");
    /* Drop the previous algorithm's output so it cannot be mistaken for the new one's. */
    this->result_weight_vectors.resize(0, 0);
    this->strategy_ = std::move(strategy);
}

bool beamedge::BeamFormingEngine::BypassBeamforming() const
{
    return this->strategy_ != nullptr && this->strategy_->BypassBeamforming();
}

int beamedge::BeamFormingEngine::BypassChannelIndex() const
{
    return this->strategy_ != nullptr ? this->strategy_->BypassChannelIndex() : -1;
}

void beamedge::BeamFormingEngine::ResetAll()
{
    this->fs = 0.0;
    this->signal_points = 0;
    this->work_freq_lo = 0.0;
    this->work_freq_hi = 0.0;
    this->work_bin_lo = 0;
    this->work_bin_hi = -1;
    /* flags */
    this->is_array_config_done = false;
    this->is_signal_empty = true;
    this->is_cov_matrix_empty = true;
    this->first_snapshot = true;
    this->covariance_snap_window_size = DEFAULT_COVARIANCE_SNAP_WINDOW_SIZE;
    this->adjacent_freq_average_index = DEFAULT_ADJACENT_FREQ_AVERAGE_INDEX;
    this->scan_cache_valid = false;
    this->scan_cache_use_mvdr_dl = false;
    this->scan_cache_taper_type = DEFAULT_SCAN_TAPER_TYPE;
    this->scan_cache_taper_sidelobe_db = DEFAULT_SCAN_TAPER_SIDELOBE_DB;
    this->ResetCovarianceMatrices();
    this->UpdateParameters();
}

bool beamedge::BeamFormingEngine::ConfigArrayFromJson(const std::string &array_config_json_filename)
{
    if (this->array.LoadArrayFromJson(array_config_json_filename))
    {
        size_t array_size = this->array.size();
        this->element_predelay_time.resize(array_size);
        this->element_predelay_count.resize(array_size);
        this->is_array_config_done = true;
        /* Array geometry/taper may have changed: cached scan weights and covariance are no longer valid. */
        this->scan_cache_valid = false;
        this->ResetCovarianceMatrices();
        return true;
    }
    return false;
}

bool beamedge::BeamFormingEngine::ConfigDone() const
{
    return this->is_array_config_done;
}

bool beamedge::BeamFormingEngine::CalculateEnable() const
{
    return this->ConfigDone() && !this->is_signal_empty && !this->is_cov_matrix_empty;
}

int beamedge::BeamFormingEngine::ElementCount() const
{
    RUNTIME_CHECK(this->ConfigDone(), "bf", "Config not complete");
    return this->array.size();
}

void beamedge::BeamFormingEngine::InputSignal(beamedge::SignalData &&signal)
{
    RUNTIME_CHECK(this->ConfigDone(), "bf", "Config not complete");
    const double signal_fs = signal.fs;
    const int signal_points = signal.signal_points;
    this->array.InputElementSignal(std::move(signal));
    this->is_signal_empty = false;
    if (signal_points != this->signal_points || std::abs(signal_fs - this->fs) > 1e-5)
    {
        /* Frequency grid changed: the covariance matrices from the previous grid are invalid. */
        this->ResetCovarianceMatrices();
        this->is_signal_empty = false;
        this->fs = signal_fs;
        this->signal_points = signal_points;
        const Eigen::VectorXd window =
            beamedge::GetWindow(beamedge::WindowType::SIG_WINDOW__HAMMING, this->signal_points);
        this->signal_window_mean_square =
            window.squaredNorm() / static_cast<double>(this->signal_points);
        this->signal_frequency_list = beamedge::GenerateRealFrequencyList(this->signal_points, this->fs);
        this->signal_frequency_list_complex = beamedge::GenerateComplexFrequencyList(this->signal_points, this->fs);
        this->UpdatePredelayExpMatrix();                              /* update matrix here */
        this->array.GetSteeringVectorMatrix(&this->steering_vectors); /* Get steering vectors */
        this->UpdateWorkBinRange();
    }
}

void beamedge::BeamFormingEngine::SetTargetDirection(double alt, double az, double wave_velocity)
{
    RUNTIME_CHECK(this->ConfigDone(), "bf", "Config not complete");
    this->array.UpdateTimeDelay(alt, az, wave_velocity); /* Update time delay */
    if (this->fs > 0.0 && this->signal_points > 0)
        this->array.GetSteeringVectorMatrix(&this->steering_vectors); /* Get steering vectors */
}

void beamedge::BeamFormingEngine::UpdateCovarianceMatrix(bool cbf_scan_active)
{
    RUNTIME_CHECK(this->ConfigDone(), "bf", "Config not complete");
    RUNTIME_CHECK(!this->is_signal_empty, "bf", "Signal is empty.");
    this->array.GetArraySignalMatrix(&this->snap_signal_matrix_freq_domain, nullptr, true); /* Get array signal */
    int data_points = this->snap_signal_matrix_freq_domain.cols();
    if (this->estimate_cov_matrix.empty())
        this->estimate_cov_matrix.resize(data_points);
    RUNTIME_CHECK(this->estimate_cov_matrix.size() == static_cast<size_t>(data_points), "bf", "Data points in snapshot != latest");
    if (this->mean_cov_matrix.empty())
        this->mean_cov_matrix.resize(data_points);
    RUNTIME_CHECK(this->mean_cov_matrix.size() == static_cast<size_t>(data_points), "bf", "Data points in snapshot != latest");
    /* Only the work band (including the FIR bandpass transition and a small
     * window/smoothing guard) is consumed by beamforming, FIR fitting and scan.
     * Updating the remaining out-of-band bins is wasted work. */
    int work_lo = beamedge::Clamp(this->work_bin_lo, 0, data_points - 1);
    int work_hi = beamedge::Clamp(this->work_bin_hi, 0, data_points - 1);
    if (this->work_bin_hi < this->work_bin_lo || work_hi < work_lo)
    {
        work_lo = 0;
        work_hi = data_points - 1;
    }
    const int fir_length = static_cast<int>(this->fir_.FIRLength());
    const int smooth_bins =
        fir_length > 0 ? std::max(1, static_cast<int>(std::lround(static_cast<double>(this->signal_points) /
                                                                  static_cast<double>(fir_length))))
                       : 1;
    const int guard_bins = smooth_bins + 1;
    const int cov_lo = beamedge::Clamp(work_lo - guard_bins, 0, data_points - 1);
    const int cov_hi = beamedge::Clamp(work_hi + guard_bins, 0, data_points - 1);
    const int ewma_lo = beamedge::Clamp(cov_lo - 1, 0, data_points - 1);
    const int ewma_hi = beamedge::Clamp(cov_hi + 1, 0, data_points - 1);
    const int ewma_count = ewma_hi - ewma_lo + 1;
    const int cov_count = cov_hi - cov_lo + 1;
    /* Chunked parallel update. */
    /* - Phase 1: mean_cov[i] = a * x_i * x_i.H + (1 - a) * mean_cov[i], where x_i is the i-th column of the snapshot signal matrix. -*/
    /* - Each chunk keeps one preallocated M x M scratch matrix so the bin loop performs no heap allocation. - */
    int M = this->snap_signal_matrix_freq_domain.rows();
    int n_chunks = beamedge::Clamp(EffectiveWorkerCount(this->thread_pool), 1, ewma_count);
    int chunk_size = (ewma_count + n_chunks - 1) / n_chunks;
    if (static_cast<int>(this->covariance_update_scratch.size()) != n_chunks)
    {
        this->covariance_update_scratch.resize(n_chunks);
    }
    for (auto &scratch : this->covariance_update_scratch)
    {
        scratch.resize(M, M);
    }
    {
        std::vector<std::future<void>> futures;
        futures.reserve(n_chunks);
        for (int c = 0; c < n_chunks; c++)
        {
            int start = ewma_lo + c * chunk_size;
            int end = std::min(start + chunk_size, ewma_hi + 1);
            if (start >= end)
            {
                break;
            }
            futures.emplace_back(this->thread_pool->enqueue(
                [this, c, start, end]()
                {
                    Eigen::MatrixXcd &xcov = this->covariance_update_scratch[c]; /* cov matrix for each frequency band */
                    for (int i = start; i < end; i++)
                    {
                        xcov.noalias() = this->snap_signal_matrix_freq_domain.col(i) *
                                         this->snap_signal_matrix_freq_domain.col(i).adjoint();
                        if (this->first_snapshot)
                        {
                            this->mean_cov_matrix[i] = xcov;
                        }
                        else
                        {
                            /* in-place EWMA (same rounding as a * xcov + (1 - a) * mean) */
                            this->mean_cov_matrix[i] *= this->exp_weighed_moving_average_index_1;
                            this->mean_cov_matrix[i] += this->exp_weighed_moving_average_index * xcov;
                        }
                    }
                }));
        }
        beamedge::WaitForAllFutures(futures);
    }
    /* - Phase 2: estimate_cov[i] = b * mean[i - 1] + a * mean[i] + b * mean[i + 1]. -*/
    /* - All mean matrices are ready after phase 1 (barrier), so the chunks are independent again. - */
    int cov_chunks = beamedge::Clamp(EffectiveWorkerCount(this->thread_pool), 1, cov_count);
    int cov_chunk_size = (cov_count + cov_chunks - 1) / cov_chunks;
    /* - When a CBF scan plan is active, maintain its per-bin powers W(f).H * R(f) * W(f)
     *   incrementally in the same Phase 2 worker chunks:
     *   p_new(f) = (1 - a) * p_old(f) + a * smooth_f(|W(f).H * X(k)|^2).
     *   The plan and accumulator are shared with the scan thread through mut_cbf_scan. */
    std::unique_lock<std::mutex> cbf_lock(this->mut_cbf_scan, std::defer_lock);
    const CbfScanPlan *cbf_plan = nullptr;
    bool cbf_reinit = false;
    if (cbf_scan_active)
    {
        cbf_lock.lock();
        if (this->cbf_scan_plan != nullptr &&
            this->cbf_scan_plan->frequency_count > 0 &&
            this->cbf_scan_plan->direction_count > 0 &&
            static_cast<int>(this->cbf_scan_plan->weights.size()) == this->cbf_scan_plan->frequency_count &&
            this->cbf_scan_bin_power.rows() == this->cbf_scan_plan->frequency_count &&
            this->cbf_scan_bin_power.cols() == this->cbf_scan_plan->direction_count &&
            this->cbf_scan_plan->first_bin >= cov_lo &&
            this->cbf_scan_plan->first_bin + this->cbf_scan_plan->frequency_count - 1 <= cov_hi &&
            static_cast<int>(this->cbf_scan_plan->weights[0].rows()) == M &&
            static_cast<int>(this->cbf_scan_plan->weights[0].cols()) == this->cbf_scan_plan->direction_count)
        {
            cbf_plan = this->cbf_scan_plan.get();
            cbf_reinit = !this->cbf_scan_power_valid ||
                         this->cbf_scan_power_epoch != this->covariance_update_epoch ||
                         this->first_snapshot;
        }
        if (cbf_plan == nullptr)
            cbf_lock.unlock();
    }
    if (cbf_plan != nullptr && !cbf_reinit)
    {
        const int direction_count = cbf_plan->direction_count;
        if (static_cast<int>(this->cbf_projection_scratch.size()) != cov_chunks)
            this->cbf_projection_scratch.resize(cov_chunks);
        if (static_cast<int>(this->cbf_power_scratch.size()) != cov_chunks)
            this->cbf_power_scratch.resize(cov_chunks);
        for (int c = 0; c < cov_chunks; c++)
        {
            if (this->cbf_projection_scratch[c].rows() != direction_count ||
                this->cbf_projection_scratch[c].cols() != 3)
                this->cbf_projection_scratch[c].resize(direction_count, 3);
            if (this->cbf_power_scratch[c].cols() != direction_count)
                this->cbf_power_scratch[c].resize(direction_count);
        }
    }
    {
        std::vector<std::future<void>> futures;
        futures.reserve(cov_chunks);
        for (int c = 0; c < cov_chunks; c++)
        {
            int start = cov_lo + c * cov_chunk_size;
            int end = std::min(start + cov_chunk_size, cov_hi + 1);
            if (start >= end)
            {
                break;
            }
            futures.emplace_back(this->thread_pool->enqueue(
                [this, c, start, end, data_points, cbf_plan, cbf_reinit]()
                {
                    Eigen::MatrixXcd cbf_init_rw;
                    if (cbf_plan != nullptr && cbf_reinit)
                        cbf_init_rw.resize(this->snap_signal_matrix_freq_domain.rows(), cbf_plan->direction_count);
                    const int plan_first = cbf_plan != nullptr ? cbf_plan->first_bin : 0;
                    const int plan_end = cbf_plan != nullptr ? plan_first + cbf_plan->frequency_count : 0;
                    const double alpha = this->exp_weighed_moving_average_index;
                    const double alpha_1 = this->exp_weighed_moving_average_index_1;
                    const double adjacent = this->adjacent_freq_average_index;
                    const double adjacent_1 = this->adjacent_freq_average_index_1;
                    for (int i = start; i < end; i++)
                    {
                        const bool special = (i <= 1 || i == data_points - 1);
                        if (special)
                            this->estimate_cov_matrix[i] = this->mean_cov_matrix[i];
                        else
                            this->estimate_cov_matrix[i] = adjacent_1 * this->mean_cov_matrix[i - 1] +
                                                           adjacent * this->mean_cov_matrix[i] +
                                                           adjacent_1 * this->mean_cov_matrix[i + 1];
                        if (cbf_plan == nullptr || i < plan_first || i >= plan_end)
                            continue;
                        const int p = i - plan_first;
                        const Eigen::MatrixXcd &W = cbf_plan->weights[p];
                        auto power_row = this->cbf_scan_bin_power.row(p);
                        if (cbf_reinit)
                        {
                            cbf_init_rw.noalias() = this->estimate_cov_matrix[i] * W;
                            power_row = (W.array().conjugate() * cbf_init_rw.array()).colwise().sum().real().matrix();
                        }
                        else
                        {
                            Eigen::MatrixXcd &proj = this->cbf_projection_scratch[c];
                            Eigen::RowVectorXd &contrib = this->cbf_power_scratch[c];
                            if (special)
                            {
                                proj.col(0).noalias() = W.adjoint() * this->snap_signal_matrix_freq_domain.col(i);
                                contrib = proj.col(0).array().abs2().matrix().transpose();
                            }
                            else
                            {
                                /* The three adjacent snapshot columns are contiguous:
                                 * compute W(f).H * [X(f-1), X(f), X(f+1)] with one product
                                 * so the weight matrix is read once per bin. */
                                proj.noalias() = W.adjoint() *
                                                 this->snap_signal_matrix_freq_domain.middleCols(i - 1, 3);
                                contrib = (adjacent_1 * proj.col(0).array().abs2() +
                                           adjacent * proj.col(1).array().abs2() +
                                           adjacent_1 * proj.col(2).array().abs2())
                                              .matrix()
                                              .transpose();
                            }
                            power_row *= alpha_1;
                            power_row += alpha * contrib;
                        }
                    }
                }));
        }
        beamedge::WaitForAllFutures(futures);
    }
    if (!cbf_lock.owns_lock())
        cbf_lock.lock();
    ++this->covariance_update_epoch;
    if (cbf_plan != nullptr)
    {
        this->cbf_scan_power_valid = true;
        this->cbf_scan_power_epoch = this->covariance_update_epoch;
    }
    cbf_lock.unlock();
    this->is_cov_matrix_empty = false;
    this->first_snapshot = false;
    /* Cap at M to avoid overflow; M updates are also the point where covariance solves enable. */
    if (this->covariance_update_count < M)
        ++this->covariance_update_count;
}

void beamedge::BeamFormingEngine::SetCovarianceMatrixFittingParam(double snaps_window_size, double adjacent_freq_average_index)
{
    this->covariance_snap_window_size = snaps_window_size;
    this->adjacent_freq_average_index = adjacent_freq_average_index;
    this->UpdateParameters();
    /* The incremental scan recurrence depends on alpha and the frequency-smoothing weights. */
    std::lock_guard<std::mutex> lock(this->mut_cbf_scan);
    this->cbf_scan_power_valid = false;
    this->cbf_scan_power_epoch = 0;
}

void beamedge::BeamFormingEngine::SetWorkFrequencyRange(double lo, double hi)
{
    const int old_lo = this->work_bin_lo;
    const int old_hi = this->work_bin_hi;
    this->work_freq_lo = lo;
    this->work_freq_hi = hi;
    this->UpdateWorkBinRange();
    if (old_lo != this->work_bin_lo || old_hi != this->work_bin_hi)
        this->ResetCovarianceMatrices();
}

void beamedge::BeamFormingEngine::UpdateWorkBinRange()
{
    int f_total = static_cast<int>(this->signal_frequency_list.rows());
    if (f_total <= 0 || this->fs <= 0.0 || this->signal_points <= 0)
    {
        this->work_bin_lo = 0;
        this->work_bin_hi = -1;
        return;
    }
    if (this->work_freq_lo <= 0.0 && this->work_freq_hi <= 0.0)
    {
        this->work_bin_lo = 0;
        this->work_bin_hi = f_total - 1;
        return;
    }
    /* Cover the FIR bandpass transition band so no bin with non-zero gain is skipped. */
    double df = this->fs / static_cast<double>(this->signal_points);
    double pad = FIR_BANDPASS_TRANSITION_BINS * df;
    double f_lo = (this->work_freq_lo > 0.0) ? beamedge::Clamp(this->work_freq_lo - pad, 0.0, this->fs / 2.0) : 0.0;
    double f_hi = (this->work_freq_hi > 0.0) ? beamedge::Clamp(this->work_freq_hi + pad, 0.0, this->fs / 2.0)
                                             : this->fs / 2.0;
    const double *freq = this->signal_frequency_list.data();
    int lo = static_cast<int>(std::lower_bound(freq, freq + f_total, f_lo) - freq);
    int hi = static_cast<int>(std::upper_bound(freq, freq + f_total, f_hi) - freq) - 1;
    lo = beamedge::Clamp(lo, 0, f_total - 1);
    hi = beamedge::Clamp(hi, 0, f_total - 1);
    if (hi < lo)
    {
        lo = 0;
        hi = f_total - 1;
    }
    this->work_bin_lo = lo;
    this->work_bin_hi = hi;
}

void beamedge::BeamFormingEngine::UpdateParameters()
{
    this->exp_weighed_moving_average_index = 2.0 / (this->covariance_snap_window_size + 1.0); /* N = 2/a - 1 */
    this->exp_weighed_moving_average_index_1 = 1.0 - this->exp_weighed_moving_average_index;  /* 1 - a */
    this->adjacent_freq_average_index_1 = 0.5 * (1.0 - this->adjacent_freq_average_index);
}

void beamedge::BeamFormingEngine::ResetCovarianceMatrices()
{
    this->first_snapshot = true;
    this->is_signal_empty = true;
    this->is_cov_matrix_empty = true;
    this->covariance_update_count = 0;
    this->mean_cov_matrix.clear();
    this->mean_cov_matrix.shrink_to_fit();
    this->estimate_cov_matrix.clear();
    this->estimate_cov_matrix.shrink_to_fit();
    {
        std::lock_guard<std::mutex> lock(this->mut_cbf_scan);
        this->cbf_scan_plan.reset();
        this->cbf_scan_power_valid = false;
        this->cbf_scan_power_epoch = 0;
        this->cbf_scan_bin_power.resize(0, 0);
    }
}

void beamedge::BeamFormingEngine::GetWeightVectorValues(Eigen::MatrixXcd *dst) const
{
    *dst = this->result_weight_vectors;
}

void beamedge::BeamFormingEngine::GetFIRExpectedFrequencyResponse(Eigen::MatrixXcd *dst, bool consider_predelay) const
{
    RUNTIME_CHECK(dst, "bf", "Destination cannot be NULL");
    RUNTIME_CHECK(!this->is_signal_empty, "bf", "No signal input");
    if (!consider_predelay)
    {
        *dst = this->result_weight_vectors;
        return;
    }
    /* w*(fk) x exp(j*2*pi*fk*Tm); rows are already in ADC channel order. */
    *dst = this->result_weight_vectors.array().conjugate() * this->pre_delay_exp_arg.array();
    /* set 0 & nyquist to real */
    int nyquist_idx = dst->cols() - 1;
    dst->col(0).imag().setZero();
    dst->col(nyquist_idx).imag().setZero();
}

void beamedge::BeamFormingEngine::UpdatePredelayExpMatrix()
{
    uint64_t M = this->array.size();
    /* [T1, T2, ..., TM] */
    Eigen::Map<const Eigen::VectorXd> Tm_vec(this->element_predelay_time.data(), M);
    /* [ exp(j*2*pi*fk*Tm) ] */
    this->pre_delay_exp_arg = (Tm_vec * this->signal_frequency_list_complex.transpose() * 2.0 * PI).array().exp();
}

void beamedge::BeamFormingEngine::UpdateAndGetElementPredelay(double fs,
                                                              bool include_fir_group_delay,
                                                              std::vector<int> *element_predelay_count,
                                                              std::vector<double> *element_predelay_time)
{
    RUNTIME_CHECK(this->ConfigDone(), "bf", "Config not complete");
    RUNTIME_CHECK(fs > 0.0, "bf", "Invalid sampling frequency");
    RUNTIME_CHECK(element_predelay_count, "bf", "Predelay output pointer is NULL");
    uint64_t M = this->array.size();
    double Ts = 1.0 / fs;
    int min_predelay_count = INT_MAX;
    const double group_delay_count = (static_cast<double>(this->fir_.FIRLength()) - 1.0) / 2.0;
    for (uint64_t i = 0; i < M; i++)
    {
        const double time_delay_count = this->array[i].time_delay / Ts;
        this->element_predelay_count[i] = include_fir_group_delay ? -std::round(time_delay_count + group_delay_count)
                                                                  : -std::round(time_delay_count);
        min_predelay_count = std::min(this->element_predelay_count[i], min_predelay_count);
    }
    for (uint64_t i = 0; i < M; i++)
    {
        this->element_predelay_count[i] -= min_predelay_count;
        this->element_predelay_time[i] = this->element_predelay_count[i] * Ts;
    }
    *element_predelay_count = this->element_predelay_count;
    if (element_predelay_time != nullptr)
        *element_predelay_time = this->element_predelay_time;
    /* Refresh FIR predelay phases; InputSignal() only does this when fs/N change. */
    if (!this->element_predelay_time.empty() && this->signal_frequency_list_complex.size() > 0)
        this->UpdatePredelayExpMatrix();
}

bool beamedge::BeamFormingEngine::SnapshotScanCovariance(ScanCovarianceSnapshot *snapshot,
                                                         double freq_lo,
                                                         double freq_hi)
{
    RUNTIME_CHECK(snapshot, "bf", "Snapshot pointer cannot be NULL");
    RUNTIME_CHECK(this->ConfigDone(), "bf", "Config not complete");
    if (this->is_cov_matrix_empty)
    {
        return false;
    }
    int f_total = this->estimate_cov_matrix.size();
    /* Select the in-band frequency bin range [f_lo, f_hi] (closed interval).
     * Bins outside the bandpass only contain noise, so they are skipped. */
    int f_lo = 0;
    int f_hi = f_total - 1;
    if (freq_lo > 0.0 || freq_hi > 0.0)
    {
        if (freq_lo > 0.0)
        {
            f_lo = std::lower_bound(this->signal_frequency_list.data(),
                                    this->signal_frequency_list.data() + f_total,
                                    freq_lo) -
                   this->signal_frequency_list.data();
        }
        if (freq_hi > 0.0)
        {
            f_hi = std::upper_bound(this->signal_frequency_list.data(),
                                    this->signal_frequency_list.data() + f_total,
                                    freq_hi) -
                   this->signal_frequency_list.data() - 1;
        }
    }
    int f_count = f_hi - f_lo + 1;
    /* Copy the in-band covariance matrices and their frequencies.
     * NOTE: must be called while the caller guarantees that estimate_cov_matrix /
     * signal_frequency_list / fs are stable (e.g. under the caller's lock). */
    snapshot->covariance.resize(f_count);
    snapshot->frequency_list.resize(f_count);
    for (int i = 0; i < f_count; i++)
    {
        snapshot->covariance[i] = this->estimate_cov_matrix[f_lo + i];
        snapshot->frequency_list(i) = this->signal_frequency_list(f_lo + i);
    }
    snapshot->fs = this->fs;
    /* Parseval for the real Hamming-windowed N-point block, one-sided spectrum:
     * sum_{k=0..N/2} |X(k)|^2 = N^2 * mean(w^2) / 2 * V_rms^2.
     * total_power is already the summed beamformed covariance power, so add the
     * calibration/window offset after converting it to 10*log10. */
    const double n = static_cast<double>(this->signal_points);
    snapshot->spl_offset_db = SPL_REFERENCE_OFFSET_DB -
                              20.0 * std::log10(this->array.OpAmpGain()) -
                              this->array.SensitivityAt1kHzDb() -
                              10.0 * std::log10(0.5 * n * n * this->signal_window_mean_square);
    snapshot->update_count = this->covariance_update_count;
    snapshot->first_bin_index = f_lo;
    return true;
}

bool beamedge::BeamFormingEngine::ScanForPositionPower(std::vector<double> *res,
                                                       double *max_value,
                                                       double *min_value,
                                                       const std::vector<double> &alt,
                                                       const std::vector<double> &az,
                                                       double wave_velocity,
                                                       bool use_mvdr_dl,
                                                       ScanTaperType taper_type,
                                                       double taper_sidelobe_db,
                                                       ScanWeighting weighting,
                                                       bool need_regenerate,
                                                       bool log,
                                                       const ScanCovarianceSnapshot &snapshot)
{
    RUNTIME_CHECK(res, "bf", "Result pointer cannot be NULL");
    RUNTIME_CHECK(this->ConfigDone(), "bf", "Config not complete");
    RUNTIME_CHECK(alt.size() == az.size(), "bf", "Altitude and azimuth size mismatch");

    /* STEP 0: Prepare for data */
    int M = this->array.size();               /* Element counts */
    int k = alt.size();                       /* Scan points counts */
    int f_count = snapshot.covariance.size(); /* In-band frequency counts */
    /* M updates make the covariance full rank; fall back to CBF until then. */
    const bool use_capon = use_mvdr_dl && snapshot.update_count >= M;
    const Eigen::VectorXd weighting_power =
        beamedge::BuildScanWeightingPower(weighting, snapshot.frequency_list);
    /* Reuse per-call accumulators (single scan caller at a time). */
    Eigen::RowVectorXd &total_power = this->scan_total_power; /* Total power for each scan position */
    if (total_power.cols() != k)
        total_power = Eigen::RowVectorXd::Zero(k);
    else
        total_power.setZero();
    if (f_count > 0)
    {
        /* STEP 1: (Re)generate scan time delay & weight cache when needed.
         * Scan weight W{f, s} = exp(-j * 2 * pi * f * T{s}) depends only on (fs, scan geometry,
         * wave velocity) and is independent of the signal, so it is cached across scan cycles.
         * The cache is filled here (before tasks are enqueued) and only read inside tasks. */
        bool cache_valid = this->scan_cache_valid &&
                           this->scan_cache_use_mvdr_dl == use_mvdr_dl &&
                           this->scan_cache_taper_type == taper_type &&
                           this->scan_cache_taper_sidelobe_db == taper_sidelobe_db &&
                           this->scan_cache_fs == snapshot.fs &&
                           this->scan_cache_wave_velocity == wave_velocity &&
                           this->scan_cache_alt == alt &&
                           this->scan_cache_az == az &&
                           this->scan_cache_freq_list.size() == snapshot.frequency_list.size() &&
                           (this->scan_cache_freq_list.array() == snapshot.frequency_list.array()).all();
        if (need_regenerate || !cache_valid)
        {
            std::lock_guard<std::mutex> lock(this->mut_scan);
            Eigen::VectorXd scan_taper;
            if (!use_mvdr_dl)
            {
                std::vector<Eigen::Vector3d> positions(static_cast<size_t>(M));
                for (int m = 0; m < M; ++m)
                    positions[static_cast<size_t>(m)] = this->array[static_cast<size_t>(m)].position_vector;
                scan_taper = beamedge::BuildScanTaperWeights(positions, taper_type, taper_sidelobe_db);
                PARAM_CHECK(static_cast<int>(scan_taper.size()) == M && scan_taper.allFinite() &&
                                (scan_taper.array() >= 0.0).all() && scan_taper.sum() > 0.0,
                            "bf", " Invalid scan taper weights.");
            }
            /* GetTimeDelay() returns +p.u/c; the beamformer uses tau = -p.u/c. */
            this->scan_timedelay = -this->array.GetTimeDelay(alt, az, wave_velocity);
            this->scan_weight_cache.resize(f_count);
            Eigen::MatrixXd angles(M, k);
            for (int i = 0; i < f_count; i++)
            {
                double f = snapshot.frequency_list(i);
                angles = -2.0 * PI * f * this->scan_timedelay;
                Eigen::MatrixXcd weights(M, k);
                weights.real() = angles.array().cos().matrix();
                weights.imag() = angles.array().sin().matrix();
                if (!use_mvdr_dl)
                    weights.array().colwise() *= scan_taper.array();
                this->scan_weight_cache[i] = std::move(weights);
            }
            /* Update cache key */
            this->scan_cache_valid = true;
            this->scan_cache_use_mvdr_dl = use_mvdr_dl;
            this->scan_cache_taper_type = taper_type;
            this->scan_cache_taper_sidelobe_db = taper_sidelobe_db;
            this->scan_cache_fs = snapshot.fs;
            this->scan_cache_wave_velocity = wave_velocity;
            this->scan_cache_alt = alt;
            this->scan_cache_az = az;
            this->scan_cache_freq_list = snapshot.frequency_list;
            ++this->scan_weight_generation;
        }
        /* STEP 1b: Maintain/use incremental CBF per-bin powers maintained by the
         * covariance update workers. A new plan starts uninitialized; the scan falls
         * back to snapshot-based computation until the next covariance update fills it. */
        bool used_accumulated_power = false;
        if (use_mvdr_dl)
        {
            std::lock_guard<std::mutex> lock(this->mut_cbf_scan);
            if (this->cbf_scan_plan != nullptr || this->cbf_scan_power_valid)
            {
                this->cbf_scan_plan.reset();
                this->cbf_scan_power_valid = false;
                this->cbf_scan_power_epoch = 0;
                this->cbf_scan_bin_power.resize(0, 0);
            }
        }
        else
        {
            std::lock_guard<std::mutex> lock(this->mut_cbf_scan);
            const bool plan_valid = this->cbf_scan_plan != nullptr &&
                                    this->cbf_scan_plan->generation == this->scan_weight_generation &&
                                    this->cbf_scan_plan->first_bin == snapshot.first_bin_index &&
                                    this->cbf_scan_plan->frequency_count == f_count &&
                                    this->cbf_scan_plan->direction_count == k;
            if (!plan_valid)
            {
                auto plan = std::make_shared<CbfScanPlan>();
                plan->first_bin = snapshot.first_bin_index;
                plan->frequency_count = f_count;
                plan->direction_count = k;
                plan->generation = this->scan_weight_generation;
                plan->weights.resize(f_count);
                for (int i = 0; i < f_count; i++)
                    plan->weights[i] = this->scan_weight_cache[i];
                this->cbf_scan_plan = std::move(plan);
                this->cbf_scan_bin_power.resize(f_count, k);
                this->cbf_scan_bin_power.setZero();
                this->cbf_scan_power_valid = false;
                this->cbf_scan_power_epoch = 0;
            }
            if (k > 0 && this->cbf_scan_power_valid &&
                this->cbf_scan_power_epoch == this->covariance_update_epoch)
            {
                total_power.noalias() = weighting_power.transpose() * this->cbf_scan_bin_power;
                used_accumulated_power = true;
            }
        }
        if (!used_accumulated_power)
        {
            /* STEP 2: Chunked parallel power calculation. */
            /* - CBF:   power(f, s) = W^H R W; for CBF scan W contains the normalized taper (sum = 1),
             *          uniform W / M gives the classical W^H R W / M^2. - */
            /* - Capon: power(f, s) = 1 / (W^H R^-1 W) using raw steering, falling back to uniform CBF per bin. - */
            /* - Each chunk accumulates into a reused buffer, then a single reduction is done. - */
            const double cbf_scale = use_mvdr_dl ? 1.0 / (static_cast<double>(M) * static_cast<double>(M)) : 1.0;
            int n_chunks = std::min({EffectiveWorkerCount(this->thread_pool),
                                     SCAN_MAX_WORKER_CHUNKS,
                                     f_count});
            int chunk_size = (f_count + n_chunks - 1) / n_chunks;
            if (static_cast<int>(this->scan_partial_power.size()) != n_chunks)
                this->scan_partial_power.resize(n_chunks);
            if (static_cast<int>(this->scan_rw_scratch.size()) != n_chunks)
                this->scan_rw_scratch.resize(n_chunks);
            if (static_cast<int>(this->scan_eig_solver_cache.size()) != n_chunks)
                this->scan_eig_solver_cache.resize(n_chunks);
            if (static_cast<int>(this->scan_ldlt_cache.size()) != n_chunks)
                this->scan_ldlt_cache.resize(n_chunks);
            if (static_cast<int>(this->scan_loaded_scratch.size()) != n_chunks)
                this->scan_loaded_scratch.resize(n_chunks);
            if (static_cast<int>(this->scan_denominator_scratch.size()) != n_chunks)
                this->scan_denominator_scratch.resize(n_chunks);
            for (int c = 0; c < n_chunks; c++)
            {
                if (this->scan_partial_power[c].cols() != k)
                    this->scan_partial_power[c] = Eigen::RowVectorXd::Zero(k);
                else
                    this->scan_partial_power[c].setZero();
                if (this->scan_rw_scratch[c].rows() != M || this->scan_rw_scratch[c].cols() != k)
                    this->scan_rw_scratch[c].resize(M, k);
                if (this->scan_loaded_scratch[c].rows() != M || this->scan_loaded_scratch[c].cols() != M)
                    this->scan_loaded_scratch[c].resize(M, M);
                if (this->scan_denominator_scratch[c].cols() != k)
                    this->scan_denominator_scratch[c] = Eigen::RowVectorXd::Zero(k);
            }
            std::vector<std::future<void>> futures;
            futures.reserve(n_chunks);
            for (int c = 0; c < n_chunks; c++)
            {
                int start = c * chunk_size;
                int end = std::min((c + 1) * chunk_size, f_count);
                if (start >= end)
                {
                    break;
                }
                futures.emplace_back(this->thread_pool->enqueue(
                    [this, c, start, end, &snapshot, &weighting_power, use_capon, M, cbf_scale]()
                    {
                        Eigen::RowVectorXd &acc = this->scan_partial_power[c];
                        Eigen::MatrixXcd &RW = this->scan_rw_scratch[c];
                        Eigen::SelfAdjointEigenSolver<Eigen::MatrixXcd> &eig = this->scan_eig_solver_cache[c];
                        Eigen::LDLT<Eigen::MatrixXcd> &ldlt = this->scan_ldlt_cache[c];
                        Eigen::MatrixXcd &R_loaded = this->scan_loaded_scratch[c];
                        Eigen::RowVectorXd &denominator = this->scan_denominator_scratch[c];
                        for (int i = start; i < end; i++)
                        {
                            const Eigen::MatrixXcd &R = snapshot.covariance[i];
                            const Eigen::MatrixXcd &W = this->scan_weight_cache[i];
                            bool capon_ok = false;
                            if (use_capon)
                            {
                                /* Diagonal loading caps the condition number at 1e3. */
                                eig.compute(R);
                                if (eig.info() == Eigen::Success)
                                {
                                    const double lambda_max = eig.eigenvalues().maxCoeff();
                                    const double lambda_min = eig.eigenvalues().minCoeff();
                                    const double load = std::max(0.0, lambda_max / 1e3 - lambda_min);
                                    R_loaded = R;
                                    R_loaded.diagonal().array() += load;
                                    ldlt.compute(R_loaded);
                                    if (ldlt.info() == Eigen::Success)
                                    {
                                        RW.noalias() = ldlt.solve(W);
                                        denominator = (W.array().conjugate() * RW.array()).colwise().sum().real();
                                        if (RW.allFinite() && (denominator.array() > 0.0).all())
                                        {
                                            acc += (weighting_power(i) / denominator.array()).matrix();
                                            capon_ok = true;
                                        }
                                    }
                                }
                            }
                            if (!capon_ok)
                            {
                                RW.noalias() = R * W;
                                acc += (W.array().conjugate() * RW.array()).colwise().sum().real().matrix() *
                                       (cbf_scale * weighting_power(i));
                            }
                        }
                    }));
            }
            beamedge::WaitForAllFutures(futures);
            for (int c = 0; c < n_chunks; c++)
                total_power += this->scan_partial_power[c];
        }
    }
    /* Convert to result */
    double max_power = total_power.maxCoeff();
    double min_power = total_power.minCoeff();
    if (log)
    {
        total_power = total_power.cwiseMax(1e-30);
        total_power = total_power.array().log10() * 10.0; /* power -> dB */
        total_power.array() += snapshot.spl_offset_db;    /* dB -> dB SPL */
        max_power = total_power.maxCoeff();
        min_power = total_power.minCoeff();
    }
    beamedge::eigenRow2stdVector(total_power, res);
    if (max_value != nullptr)
        *max_value = max_power;
    if (min_value != nullptr)
        *min_value = min_power;
    return true;
}

void beamedge::BeamFormingEngine::CalculateBeamforming()
{
    RUNTIME_CHECK(this->CalculateEnable(), "bf", "Cannot calculate beam forming at that time");
    RUNTIME_CHECK(this->strategy_ != nullptr, "bf", "Beam forming strategy not set");
    int num_freqs = this->estimate_cov_matrix.size(); /* = N / 2 + 1 */
    if (num_freqs <= 0)
        return;
    int M = this->array.size();
    this->result_weight_vectors.resize(M, num_freqs);
    this->strategy_->Prepare(num_freqs, M);
    /* - for DC response */
    this->result_weight_vectors.col(0).setZero();
    /* - for Nyquist frequency */
    this->result_weight_vectors.col(num_freqs - 1) =
        CBFWeight(this->steering_vectors.col(num_freqs - 1), M);
    this->result_weight_vectors.col(num_freqs - 1).imag().setZero();
    if (num_freqs <= 2)
        return;
    /* Only compute the work band (plus the FIR transition band); everything else is zeroed. */
    int bin_lo = beamedge::Clamp(this->work_bin_lo, 1, num_freqs - 1);
    int bin_hi = beamedge::Clamp(this->work_bin_hi, 0, num_freqs - 2);
    if (bin_hi < bin_lo)
    {
        bin_lo = 1;
        bin_hi = num_freqs - 2;
    }
    for (int i = 1; i < num_freqs - 1; ++i)
    {
        if (i < bin_lo || i > bin_hi)
            this->result_weight_vectors.col(i).setZero();
    }
    const int bin_count = bin_hi - bin_lo + 1;
    if (bin_count <= 0)
        return;
    /* A sum of K rank-one snapshots has rank <= K. Until the covariance has been
     * updated at least M times (M = element count) it is rank-deficient, so keep
     * CBF weights and do not attempt a covariance-based solve (DCRCB/MVDR). */
    if (this->covariance_update_count < M)
    {
        for (int i = bin_lo; i <= bin_hi; ++i)
            this->result_weight_vectors.col(i) = CBFWeight(this->steering_vectors.col(i), M);
        return;
    }
    /* Chunk iteration (never spawn more chunks than bins, and never divide by zero). */
    int chunk_number = std::min(EffectiveWorkerCount(this->thread_pool), bin_count);
    int chunk_size = (bin_count + chunk_number - 1) / chunk_number;
    std::vector<std::future<void>> futures;
    futures.reserve(chunk_number);
    for (int chunk_idx = 0; chunk_idx < chunk_number; chunk_idx++)
    {
        int start_idx = bin_lo + chunk_idx * chunk_size;
        int end_idx = std::min(start_idx + chunk_size, bin_hi + 1);
        if (start_idx >= end_idx)
            break;
        futures.emplace_back(this->thread_pool->enqueue(
            [this, start_idx, end_idx, M, chunk_idx]()
            {
                for (int global_idx = start_idx; global_idx < end_idx; global_idx++)
                {
                    try
                    {
                        this->strategy_->CalculateOneFrequency(global_idx,
                                                               chunk_idx,
                                                               this->array,
                                                               this->steering_vectors,
                                                               this->estimate_cov_matrix,
                                                               this->signal_frequency_list,
                                                               &this->result_weight_vectors);
                    }
                    catch (...)
                    {
                        /* Fall back to CBF weights at this frequency. */
                        this->result_weight_vectors.col(global_idx) =
                            CBFWeight(this->steering_vectors.col(global_idx), M);
                    }
                }
            }));
    }
    beamedge::WaitForAllFutures(futures);
    /* Smooth the complex weights over N/L DFT bins inside the work band. */
    const int fir_length = static_cast<int>(this->fir_.FIRLength());
    const int smooth_bins = fir_length > 0 ? std::max(1, static_cast<int>(std::lround(static_cast<double>(this->signal_points) /
                                                                                      static_cast<double>(fir_length))))
                                           : 1;
    if (smooth_bins > 1)
    {
        Eigen::MatrixXcd smoothed = this->result_weight_vectors;
        Eigen::VectorXcd sum(M);
        const int half = smooth_bins / 2;
        for (int i = bin_lo; i <= bin_hi; ++i)
        {
            sum.setZero();
            for (int j = 0; j < smooth_bins; ++j)
            {
                const int index = beamedge::Clamp(i + j - half, bin_lo, bin_hi);
                sum += this->result_weight_vectors.col(index);
            }
            smoothed.col(i) = sum / static_cast<double>(smooth_bins);
        }
        this->result_weight_vectors = std::move(smoothed);
    }
}
