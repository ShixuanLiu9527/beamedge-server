#ifndef BEAM_FORMING_ENGINE_H
#define BEAM_FORMING_ENGINE_H

#include <cstdint>
#include <memory>
#include <mutex>
#include "algo/bf/bf_array.h"
#include "algo/bf/fir.h"
#include "algo/bf/scan_taper.h"
#include "algo/bf/scan_weighting.h"
#include "misc/mt.h"

namespace beamedge
{
    class BeamFormingAlgo;

    /**
     * @brief Scan covariance snapshot.
     *
     * @note Captured by BeamFormingEngine::SnapshotScanCovariance() while the caller
     * @note holds its own lock (fast copy), published in ScanFrameSnapshot and
     * @note consumed by the scan thread. For CBF-only scan-only mode covariance may
     * @note be empty while frequency metadata is still populated.
     */
    struct ScanCovarianceSnapshot
    {
        aligned_vector<Eigen::MatrixXcd> covariance; /* In-band covariance matrices, size = f_count; may be empty for metadata-only snapshots */
        Eigen::VectorXd frequency_list;              /* In-band bin frequencies, size = f_count */
        double fs = 0.0;                             /* Sampling frequency at snapshot time */
        double spl_offset_db = 0.0;                  /* Offset added to 10*log10(scan power) to obtain dB SPL */
        int update_count = 0;                        /* Covariance update count at snapshot time, capped at M */
        int first_bin_index = 0;                     /* Global engine frequency-bin index of frequency_list[0] */
        uint64_t epoch = 0;                          /* Signal block epoch at snapshot time */
        uint64_t state_generation = 0;               /* Covariance reset/fitting-parameter generation */
    };

    /**
     * @brief Per-block scan spectrum snapshot.
     *
     * @note Covers the scan band bins plus one neighbor bin on each side so the
     * @note scan thread can update CBF powers without accessing the engine buffer.
     */
    struct ScanSpectrumSnapshot
    {
        Eigen::MatrixXcd spectrum;     /* M x spectrum_col_count, columns start at spectrum_first_bin */
        int first_bin_index = 0;       /* Global FFT bin index of scan band bin 0 */
        int spectrum_first_bin = 0;    /* Global FFT bin index of spectrum.col(0) */
        int frequency_count = 0;       /* Number of scan band bins */
        int fft_bin_count = 0;         /* Total one-sided FFT bin count, N / 2 + 1 */
        double fs = 0.0;               /* Sampling frequency at snapshot time */
        double alpha = 0.0;            /* Covariance EWMA coefficient */
        double alpha_1 = 0.0;          /* 1 - alpha */
        double adjacent = 0.0;         /* Frequency-smoothing center weight */
        double adjacent_1 = 0.0;       /* Frequency-smoothing side weight */
        uint64_t epoch = 0;            /* Signal block epoch */
        uint64_t state_generation = 0; /* Covariance reset/fitting-parameter generation */
    };

    /**
     * @brief Published scan frame consumed by the scan thread.
     *
     * @note Contains the covariance snapshot for MVDR / initialization and the
     * @note block spectra accumulated since the previous published frame.
     */
    struct ScanFrameSnapshot
    {
        ScanCovarianceSnapshot covariance;         /* Covariance snapshot for this frame */
        std::vector<ScanSpectrumSnapshot> spectra; /* Blocks since previous published frame, in epoch order */
    };

    /**
     * @brief Persistent wideband beam former engine.
     *
     * @note Owns the array, signal data, covariance matrices and scan state. The
     * @note algorithm itself is a replaceable BeamFormingAlgo, so
     * @note switching algorithms keeps the covariance matrix warm.
     */
    class BeamFormingEngine
    {
    private:
        std::unique_ptr<BeamFormingAlgo> strategy_; /* replaceable algorithm (owns only algorithm-specific caches) */
        std::shared_ptr<ThreadPool> thread_pool;    /* Owned fallback; replaced by SetThreadPool() */
        FIRCalculator fir_;                         /* FIR filter bank generated from the beam forming weights */
        double covariance_snap_window_size;
        double adjacent_freq_average_index;
        double adjacent_freq_average_index_1;
        double exp_weighed_moving_average_index;
        double exp_weighed_moving_average_index_1;

        struct CbfScanAccumulator
        {
            int first_bin = 0;
            int frequency_count = 0;
            int direction_count = 0;
            uint64_t weight_generation = 0;
            uint64_t state_generation = 0;
            uint64_t epoch = 0;
            bool valid = false;
            Eigen::Matrix<double, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor> bin_power;
        };

        /** @brief True when frame continues the current CBF scan accumulator exactly. */
        bool CbfScanFrameContinues(const ScanFrameSnapshot &frame,
                                   int element_count,
                                   int direction_count) const;

        /** @brief Build a CBF scan accumulator from the covariance snapshot. */
        void InitializeCbfScanPower(const ScanCovarianceSnapshot &cov_snapshot,
                                    int element_count,
                                    int direction_count);

        /** @brief Build a CBF scan accumulator from the last block spectrum when covariance was not updated. */
        void InitializeCbfScanPowerFromSpectrum(const ScanFrameSnapshot &frame,
                                                int element_count,
                                                int direction_count);

        /** @brief Apply the frame's block spectra to the CBF scan accumulator. */
        void UpdateCbfScanPower(const ScanFrameSnapshot &frame,
                                int element_count,
                                int direction_count);

        /** @brief Select the scan band bin range [f_lo, f_hi] from the frequency grid. */
        bool SelectScanBinRange(int f_total,
                                double freq_lo,
                                double freq_hi,
                                int *f_lo,
                                int *f_hi) const;

        /** @brief SPL offset for the current array/window calibration. */
        double ScanSplOffsetDb() const;

        void UpdateParameters();

    protected:
        bool first_snapshot;
        bool is_array_config_done;
        bool is_signal_empty, is_cov_matrix_empty;
        int covariance_update_count = 0; /* Number of UpdateCovarianceMatrix() calls since reset, capped at M (element count); solving is enabled once it reaches M */
        std::mutex mut_scan;
        Eigen::MatrixXd scan_timedelay;                         /* Size: M x numScans, real time delay T{m, s} = pos{m}.dot(pv{s}) / v, controlled by mut_scan */
        aligned_vector<Eigen::MatrixXcd> scan_weight_cache;     /* MVDR-DL raw steering weights W{f}, M x numScans, controlled by mut_scan */
        aligned_vector<Eigen::MatrixXcf> scan_cbf_weight_cache; /* CBF scan weights W{f}^H, numScans x M, single precision, controlled by mut_scan */
        bool scan_cache_valid;                                  /* Scan weight cache valid flag, controlled by mut_scan */
        bool scan_cache_use_mvdr_dl;                            /* Cache key: whether scan weight cache uses raw MVDR-DL steering, controlled by mut_scan */
        ScanTaperType scan_cache_taper_type;                    /* Cache key: CBF scan taper type, controlled by mut_scan */
        double scan_cache_taper_sidelobe_db;                    /* Cache key: CBF scan taper sidelobe level, controlled by mut_scan */
        double scan_cache_fs;                                   /* Cache key: sampling frequency, controlled by mut_scan */
        double scan_cache_wave_velocity;                        /* Cache key: wave velocity, controlled by mut_scan */
        std::vector<double> scan_cache_alt;                     /* Cache key: altitude list, controlled by mut_scan */
        std::vector<double> scan_cache_az;                      /* Cache key: azimuth list, controlled by mut_scan */
        Eigen::VectorXd scan_cache_freq_list;                   /* Cache key: in-band frequency list, controlled by mut_scan */
        uint64_t scan_weight_generation = 0;                    /* Incremented when the scan weight cache is rebuilt, controlled by mut_scan */

        uint64_t signal_update_epoch = 0;                        /* Incremented after every UpdateSignalSpectrum(), algorithm thread only */
        uint64_t covariance_state_generation = 0;                /* Incremented on covariance reset / fitting parameter change, algorithm thread only */
        CbfScanAccumulator cbf_scan_accumulator;                 /* Incremental CBF scan power state, scan thread only */
        BeamFormingArray array;                                  /* beamforming array (also provides scan geometry) */
        Eigen::MatrixXcd snap_signal_matrix_freq_domain;         /* Size: (M) x (N / 2 + 1) */
        Eigen::MatrixXcd steering_vectors;                       /* Size: (M) x (N / 2 + 1) */
        Eigen::MatrixXcd result_weight_vectors;                  /* Size: (M) x (N / 2 + 1) */
        Eigen::VectorXd signal_frequency_list;                   /* [F0, F1, ..., FN/2] Size: (N / 2 + 1) */
        Eigen::VectorXcd signal_frequency_list_complex;          /* [jF0, jF1, ..., jFN/2] Size: (N / 2 + 1) */
        Eigen::MatrixXcd pre_delay_exp_arg;                      /* Predelay exp matrix */
        double fs;                                               /* Current sampling frequency */
        int signal_points;                                       /* Current signal points */
        double signal_window_mean_square = 1.0;                  /* Mean square of the Hamming window applied before DFT */
        double work_freq_lo = 0.0;                               /* Work band lower boundary (Hz), <= 0 means no lower bound */
        double work_freq_hi = 0.0;                               /* Work band upper boundary (Hz), <= 0 means no upper bound */
        int work_bin_lo = 0;                                     /* First in-band bin (inclusive, includes FIR transition band) */
        int work_bin_hi = -1;                                    /* Last in-band bin (inclusive, includes FIR transition band) */
        std::vector<int> element_predelay_count;                 /* Predelay count (size = M) */
        std::vector<double> element_predelay_time;               /* Predelay time = count * Ts (size = M) */
        aligned_vector<Eigen::MatrixXcd> mean_cov_matrix;        /* Size: N / 2 + 1, cov_matrix[i] is the mean cov matrix in band [i] */
        aligned_vector<Eigen::MatrixXcd> estimate_cov_matrix;    /* Size: N / 2 + 1, cov_matrix[i] is the mean cov matrix in band [i] */
        std::vector<Eigen::MatrixXcd> covariance_update_scratch; /* Size: n_chunks, one M x M scratch per worker chunk (UpdateCovarianceMatrix), algorithm thread only */
        std::vector<Eigen::MatrixXcf> scan_projection_scratch;   /* Size: n_chunks, direction_count x (3 * batch size) projection scratch (scan thread only) */
        std::vector<Eigen::MatrixXcf> scan_x_scratch;            /* Size: n_chunks, element_count x (3 * batch size) spectrum scratch (scan thread only) */

        std::vector<Eigen::RowVectorXd> scan_partial_power;                                 /* Reused per-chunk partial sums (ScanForPositionPower), scan thread only */
        Eigen::RowVectorXd scan_total_power;                                                /* Reused total power accumulator (ScanForPositionPower), scan thread only */
        std::vector<Eigen::MatrixXcd> scan_rw_scratch;                                      /* Reused R * W temp per chunk (ScanForPositionPower), scan thread only */
        std::vector<Eigen::SelfAdjointEigenSolver<Eigen::MatrixXcd>> scan_eig_solver_cache; /* One preallocated eigensolver per worker chunk (ScanForPositionPower), scan thread only */
        std::vector<Eigen::LDLT<Eigen::MatrixXcd>> scan_ldlt_cache;                         /* One preallocated LDLT solver per worker chunk (ScanForPositionPower), scan thread only */
        std::vector<Eigen::MatrixXcd> scan_loaded_scratch;                                  /* Reused R + load * I per chunk (ScanForPositionPower), scan thread only */
        std::vector<Eigen::RowVectorXd> scan_denominator_scratch;                           /* Reused W^H R^-1 W denominator per chunk (ScanForPositionPower), scan thread only */

        void UpdatePredelayExpMatrix();

        /** @brief Recompute the in-band bin range from the work band and the current frequency grid. */
        void UpdateWorkBinRange();

    public:
        BeamFormingEngine();

        ~BeamFormingEngine();

        /**
         * @brief Replace the beam forming algorithm strategy.
         *
         * @note Must not be called while beam forming tasks are running.
         * @note Array, signal and covariance state are retained across swaps.
         *
         * @param strategy new algorithm (cannot be NULL).
         */
        void SetStrategy(std::unique_ptr<BeamFormingAlgo> strategy);

        /** @brief True when the current strategy performs no beamforming (raw-channel pass-through). */
        bool BypassBeamforming() const;

        /** @brief Selected raw ADC channel index when bypassing beamforming; -1 otherwise. */
        int BypassChannelIndex() const;

        /* STEP 1: CONFIG */

        /**
         * @brief Config beam forming array from JSON file.
         *
         * @note Check ConfigDone() in advance.
         *
         * @param array_config_json_filename JSON file name.
         */
        bool ConfigArrayFromJson(const std::string &array_config_json_filename);

        /**
         * @brief Replace the internal thread pool with a shared one.
         *
         * @note All internal parallel work (covariance update, beam forming, scan power,
         * @note array FFT and FIR IFFT) uses this pool.
         * @note Must not be called while beam forming tasks are running.
         */
        void SetThreadPool(std::shared_ptr<ThreadPool> pool);

        /** @brief Configure the FIR filter bank from JSON file (maximum length from hardware register). */
        bool ConfigFIRFromJson(const std::string &fir_config_json, uint32_t maximum_length);

        /** @brief FIR filter length. */
        uint32_t FIRLength() const;

        /** @brief Minimum FIR filter length. */
        uint32_t FIRMinimumLength() const;

        /** @brief Maximum FIR filter length. */
        uint32_t FIRMaximumLength() const;

        /** @brief Set the FIR bandpass frequency range. */
        void SetFIRFrequencyRange(double lo, double hi);

        /** @brief Get a zero FIR filter bank (one bank per array element). */
        void GetZeroFIRCoefficients(std::vector<std::vector<double>> *dst) const;

        /**
         * @brief Solve FIR coefficients from the current beam forming weights.
         *
         * @param fs sampling frequency.
         * @param coefficients [output] FIR filter bank.
         *
         * @retval true: success.
         * @retval false: failed.
         */
        bool SolveFIRCoefficients(double fs, std::vector<std::vector<double>> *coefficients);

        /** @brief Maximum absolute FIR coefficient of the last solved bank. */
        double MaxAbsoluteFIRCoefficient() const;

        /* STEP 2: INPUT SIGNAL */

        /**
         * @brief Input signal.
         *
         * @note Will not update covariance matrix.
         * @note Takes ownership of the channel buffers (zero-copy).
         */
        void InputSignal(SignalData &&signal);

        /* STEP 3: UPDATE COVARIANCE MATRIX */

        /**
         * @brief Compute the channel FFT spectra of the current block without updating covariance matrices.
         *
         * @note Call after InputSignal() and before SnapshotScanSpectrum().
         */
        void UpdateSignalSpectrum();

        /**
         * @brief Update covariance matrices from the spectrum computed by UpdateSignalSpectrum().
         *
         * @note Requires UpdateSignalSpectrum() to have run for the current block.
         */
        void UpdateCovarianceMatrixFromSpectrum();

        /**
         * @brief Compute channel spectra and update covariance matrices.
         *
         * @note Equivalent to UpdateSignalSpectrum() followed by UpdateCovarianceMatrixFromSpectrum().
         */
        void UpdateCovarianceMatrix();

        /**
         * @brief Set target direction.
         *
         * @note Step 1: Update time delay.
         * @note Step 2: Update steering vector.
         */
        void SetTargetDirection(double alt,
                                double az,
                                double wave_velocity);

        /* STEP 5: DO BEAM FORMING CALCULATION */

        /**
         * @brief Do beam forming calculation.
         *
         * @note Check CalculateEnable() in advance.
         */
        void CalculateBeamforming();

        /* STEP 6: GET RESULT */

        /**
         * @brief Get weight vector list for all frequency.
         *
         * @param dst output weight vector list.
         */
        void GetWeightVectorValues(Eigen::MatrixXcd *dst) const;

        /**
         * @brief Get expected frequency response of FIR filter bank.
         *
         * @note Rows are in ADC channel order (A1..A8, B1..B8), same as the hardware FIR banks.
         *
         * @param dst output expected frequency response.
         * @param consider_predelay if consider predelay in frequency response.
         */
        void GetFIRExpectedFrequencyResponse(Eigen::MatrixXcd *dst,
                                             bool consider_predelay) const;

        /** @brief Set covariance matrix fitting parameters. */
        void SetCovarianceMatrixFittingParam(double snaps_window_size = 100.0, double adjacent_freq_average_index = 0.8);

        /**
         * @brief Set the work frequency band.
         *
         * @note Bins outside the band (plus the FIR transition band) are skipped by the beam forming
         * @note calculation because the FIR synthesis bandpass already zeroes them.
         *
         * @param lo lower boundary (Hz), <= 0 means no lower bound.
         * @param hi upper boundary (Hz), <= 0 means no upper bound.
         */
        void SetWorkFrequencyRange(double lo, double hi);

        /** @brief Reset covariance matrices. */
        void ResetCovarianceMatrices();

        /**
         * @brief Get element predelay parameters.
         *
         * @note The output predelay count will be aligned to 0.
         * @note e.g. predelay count = [13, 12, 23]
         * @note then: output predelay count = [13 - 12, 12 - 12, 23 - 12] = [1, 0, 11].
         *
         * @note FIR filter length is read from the internal FIRCalculator (ConfigFIRFromJson()).
         *
         * @param fs sampling frequency.
         * @param include_fir_group_delay true: include FIR group delay, false: exclude FIR group delay.
         * @param element_predelay_count (cannot be NULL) integer delay. (count = -round[delay{m}/Ts + (L-1)/2])
         * @param element_predelay_time (optional) integer delay time. (Tm = -round[delay{m}/Ts + (L-1)/2] * Ts)
         *
         * @note Outputs are in ADC channel order (A1..A8, B1..B8), same as the hardware predelay registers.
         */
        void UpdateAndGetElementPredelay(double fs,
                                         bool include_fir_group_delay,
                                         std::vector<int> *element_predelay_count,
                                         std::vector<double> *element_predelay_time);

        bool ConfigDone() const;
        bool CalculateEnable() const;

        /**
         * @brief Snapshot the in-band covariance matrices and their frequencies.
         *
         * @note Must be called while the caller guarantees that estimate_cov_matrix /
         * @note signal_frequency_list / fs are stable (e.g. under the caller's lock).
         * @note The copy itself is fast, so the lock is only held for the duration of this call.
         *
         * @param snapshot output snapshot.
         * @param freq_lo lower boundary of the scanned frequency band (unit: Hz). <= 0 means no lower bound.
         * @param freq_hi upper boundary of the scanned frequency band (unit: Hz). <= 0 means no upper bound.
         * @param include_covariance true: copy covariance matrices; false: metadata only, covariance stays empty.
         *
         * @retval true: success.
         * @retval false: failed (e.g. covariance matrix not ready).
         */
        bool SnapshotScanCovariance(ScanCovarianceSnapshot *snapshot,
                                    double freq_lo,
                                    double freq_hi,
                                    bool include_covariance = true);

        /**
         * @brief Snapshot the in-band spectra of the current block for CBF scan updates.
         *
         * @note Copies the scan band bins plus one neighbor bin on each side so the
         * @note scan thread can evaluate the frequency-smoothed CBF power recurrence.
         * @note Must be called after UpdateSignalSpectrum() (or UpdateCovarianceMatrix())
         * @note and before the next InputSignal() while the signal buffer is stable.
         *
         * @param snapshot output snapshot.
         * @param freq_lo lower boundary of the scanned frequency band (unit: Hz). <= 0 means no lower bound.
         * @param freq_hi upper boundary of the scanned frequency band (unit: Hz). <= 0 means no upper bound.
         *
         * @retval true: success.
         * @retval false: failed (e.g. signal or covariance matrix not ready).
         */
        bool SnapshotScanSpectrum(ScanSpectrumSnapshot *snapshot,
                                  double freq_lo,
                                  double freq_hi);

        /**
         * @brief Compute scan power for a published scan frame.
         *
         * @note Power map = sum over in-band bins of w(f,s).H * R(f) * w(f,s), where w is the CBF scan weight.
         * @note With log=true the result is dB SPL using the array sensitivity/op-amp gain and the
         * @note one-sided Parseval/window scaling of the N-point FFT (see docs/adc_voltage_to_spl.md);
         * @note with log=false the result is uncalibrated linear power.
         * @note Scan weights only depend on (fs, scan geometry, wave velocity) and are cached; they are
         * @note NOT recomputed unless `need_regenerate` is set or the cache key (fs / alt / az / wave_velocity /
         * @note frequency list) has changed.
         * @note The caller-provided `frame` and the scan-only weight cache need no caller lock as long as
         * @note scan calls do not overlap. In CBF mode the scan thread maintains per-bin powers
         * @note incrementally from the frame's block spectra, reinitializing from the frame's
         * @note covariance snapshot when the plan, parameters, or epoch continuity change.
         *
         * @param res output scan result (dB SPL when log=true). Size: alt.size()
         * @param max_value output max value in scan result. (optional, can be NULL)
         * @param min_value output min value in scan result. (optional, can be NULL)
         * @param alt altitude list (degree).
         * @param az azimuth list (degree).
         * @param wave_velocity wave velocity (m/s).
         * @param use_mvdr_dl true: MVDR with diagonal loading; false: CBF.
         * @param taper_type CBF scan amplitude taper type (ignored by MVDR-DL).
         * @param taper_sidelobe_db Chebyshev taper target sidelobe attenuation, dB.
         * @param weighting frequency weighting applied to each bin power (Z = unweighted).
         * @param need_regenerate true: regenerate scan weights, false: do not regenerate scan weights.
         * @param log true: output dB SPL, false: output linear power.
         * @param frame published frame captured by SnapshotScanCovariance() and SnapshotScanSpectrum().
         *
         * @retval true: success.
         * @retval false: failed.
         */
        bool ScanForPositionPower(std::vector<double> *res,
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
                                  const ScanFrameSnapshot &frame);

        /** @brief Reset all. */
        void ResetAll();

        /** @brief Effective microphone sensitivity at 1 kHz from the loaded array config, dB re 1 V/Pa RMS. */
        double SensitivityAt1kHzDb() const { return this->array.SensitivityAt1kHzDb(); }

        /** @brief Effective op-amp gain from the loaded array config, V/V. */
        double OpAmpGain() const { return this->array.OpAmpGain(); }

        /** @brief Beam forming element count. */
        int ElementCount() const;

        EIGEN_MAKE_ALIGNED_OPERATOR_NEW
    };
}

#endif
