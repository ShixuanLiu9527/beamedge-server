#include <cmath>
#include <utility>
#include "config.h"
#include "hybrid/scan_worker.h"
#include "algo/bf/bf_engine.h"
#include "algo/utils/math_utils.h"

beamedge::ScanWorker::ScanWorker()
{
    beamedge::FibonacciGrid(this->scan_points_in_hemisphere,
                            this->scan_alt_min,
                            &this->scan_alt,
                            &this->scan_az);
}

beamedge::ScanWorker::~ScanWorker() = default;

void beamedge::ScanWorker::SetCallback(Callback callback)
{
    this->scan_callback_ = std::move(callback);
}

void beamedge::ScanWorker::SetErrorLogger(ErrorLogger logger)
{
    this->error_logger_ = std::move(logger);
}

bool beamedge::ScanWorker::CheckConfigValid(const ScanningConfig &config, std::string *info) const
{
    const auto fail = [info](const char *message)
    {
        if (info != nullptr)
            *info = std::string(message);
        return false;
    };
    if (!(config.points_in_hemisphere > 0 && config.points_in_hemisphere <= MAX_SCANNING_POINTS_IN_HALF))
        return fail("points_in_hemisphere must be in [1, MAX_SCANNING_POINTS_IN_HALF]");
    if (!(std::isfinite(config.alt_min) &&
          config.alt_min >= MIN_SCANNING_ALTITUDE_DEG && config.alt_min <= 90.0))
        return fail("alt_min must be finite, >= 1.0 deg and <= 90.0 deg");
    if (!(config.taper_type == ScanTaperType::NONE || config.taper_type == ScanTaperType::CHEBYSHEV))
        return fail("invalid scan taper type");
    if (!(std::isfinite(config.taper_sidelobe_db) &&
          config.taper_sidelobe_db >= MIN_SCAN_TAPER_SIDELOBE_DB &&
          config.taper_sidelobe_db <= MAX_SCAN_TAPER_SIDELOBE_DB))
        return fail("invalid scan taper sidelobe level (valid: [10, 80] dB)");
    if (!(config.weighting == ScanWeighting::Z ||
          config.weighting == ScanWeighting::A ||
          config.weighting == ScanWeighting::B))
        return fail("invalid scan weighting (valid: Z, A, B)");
    return true;
}

bool beamedge::ScanWorker::SetOptions(const ScanningConfig &config, double wave_velocity)
{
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

void beamedge::ScanWorker::SetEnabled(bool enabled)
{
    this->scan_enable.store(enabled);
    this->scan_cv.notify_all();
}

bool beamedge::ScanWorker::IsEnabled() const
{
    return this->scan_enable.load();
}

void beamedge::ScanWorker::PublishSnapshot(std::shared_ptr<const ScanFrameSnapshot> snapshot)
{
    std::lock_guard<std::mutex> lock(this->mut_scan_snapshot); /* LOCK */
    if (snapshot)
    {
        this->scan_snapshot = std::move(snapshot);
        this->scan_generation.fetch_add(1);
    }
    else
    {
        this->scan_snapshot.reset();
    }
    this->scan_cv.notify_all();
}

void beamedge::ScanWorker::ClearSnapshot()
{
    std::lock_guard<std::mutex> lock(this->mut_scan_snapshot); /* LOCK */
    this->scan_snapshot.reset();
}

void beamedge::ScanWorker::Notify()
{
    this->scan_cv.notify_all();
}

void beamedge::ScanWorker::Wake()
{
    {
        std::lock_guard<std::mutex> lock(this->mut_scan_wait); /* LOCK */
    }
    this->scan_cv.notify_all();
}

void beamedge::ScanWorker::ResetAfterStop()
{
    {
        std::lock_guard<std::mutex> lock(this->mut_scan_snapshot); /* LOCK */
        this->scan_snapshot.reset();
    }
    this->scan_options_changed.store(false);
    this->scan_options_initialized.store(false);
}

void beamedge::ScanWorker::Run(BeamFormingEngine *bf,
                               std::atomic<bool> &system_run,
                               const std::atomic<bool> &bf_enable,
                               std::function<bool()> has_active_consumer)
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
    while (system_run.load())
    {
        {
            std::unique_lock<std::mutex> lock(this->mut_scan_wait); /* LOCK */
            this->scan_cv.wait(
                lock,
                [this, &system_run, &has_active_consumer, last_generation, last_options_generation, options_loaded]()
                {
                    return !system_run.load() ||
                           (this->scan_enable.load() && has_active_consumer() &&
                            (!options_loaded || this->scan_options_generation.load() != last_options_generation ||
                             !this->scan_options_initialized.load() || this->scan_generation.load() != last_generation));
                });
        }
        if (!system_run.load())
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
            calculate_status = bf->ScanForPositionPower(&_scan_result,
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
                                                        bf_enable.load(),
                                                        *scan_frame);
        }
        catch (const std::exception &e)
        {
            if (this->error_logger_)
                this->error_logger_(std::string("Error in [HybridBeamformer::thread_scan] ") + e.what());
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
