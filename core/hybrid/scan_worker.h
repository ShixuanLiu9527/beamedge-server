#ifndef BEAMEDGE_CORE_HYBRID_SCAN_WORKER_H
#define BEAMEDGE_CORE_HYBRID_SCAN_WORKER_H

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "hybrid/hybrid_bf_config.h"

namespace beamedge
{
    class BeamFormingEngine;
    struct ScanFrameSnapshot;

    /**
     * @brief CBF scan option storage, snapshot handoff and scan thread worker.
     *
     * Owns the scan options/snapshot synchronization and executes the scan
     * power calculation thread loop. The owning HybridBeamformer supplies the
     * BeamFormingEngine, run flags and consumer predicate to Run().
     */
    class ScanWorker
    {
    public:
        using Callback = std::function<void(ScanResult &&)>;
        using ErrorLogger = std::function<void(const std::string &)>;

        ScanWorker();
        ~ScanWorker();

        ScanWorker(const ScanWorker &) = delete;
        ScanWorker &operator=(const ScanWorker &) = delete;

        void SetCallback(Callback callback);
        void SetErrorLogger(ErrorLogger logger);

        bool CheckConfigValid(const ScanningConfig &config, std::string *info) const;
        bool SetOptions(const ScanningConfig &config, double wave_velocity);

        void SetEnabled(bool enabled);
        bool IsEnabled() const;

        void PublishSnapshot(std::shared_ptr<const ScanFrameSnapshot> snapshot);
        void ClearSnapshot();
        void Notify();
        void Wake();
        void ResetAfterStop();

        /**
         * @brief Scan worker loop; runs until system_run becomes false.
         */
        void Run(BeamFormingEngine *bf,
                 std::atomic<bool> &system_run,
                 const std::atomic<bool> &bf_enable,
                 std::function<bool()> has_active_consumer);

    private:
        std::mutex mut_scan_opt;
        std::vector<double> scan_alt;
        std::vector<double> scan_az;
        int scan_points_in_hemisphere = DEFAULT_SCANNING_POINTS_IN_HALF;
        double scan_wave_velocity = DEFAULT_WAVE_VELOCITY;
        double scan_alt_min = DEFAULT_SCANNING_ALTITUDE_MIN;
        ScanTaperType scan_taper_type = DEFAULT_SCAN_TAPER_TYPE;
        double scan_taper_sidelobe_db = DEFAULT_SCAN_TAPER_SIDELOBE_DB;
        ScanWeighting scan_weighting = DEFAULT_SCAN_WEIGHTING;
        std::atomic<uint64_t> scan_generation{0};
        std::atomic<uint64_t> scan_options_generation{0};
        std::atomic<bool> scan_options_changed{false};
        std::atomic<bool> scan_options_initialized{false};
        std::mutex mut_scan_snapshot;
        std::shared_ptr<const ScanFrameSnapshot> scan_snapshot;
        std::mutex mut_scan_wait;
        std::condition_variable scan_cv;
        std::atomic<bool> scan_enable{false};

        Callback scan_callback_;
        ErrorLogger error_logger_;
    };
}

#endif
