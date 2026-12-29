#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include "config.h"
#include "logger/check.h"
#include "misc/file_processing.h"
#include "misc/string_parse.h"
#include "fpga/fpga_data_conversion.h"
#include "algo/bf/bf_array.h"
#include "algo/utils/math_utils.h"

/* --------------------------------------------------------------------------------------------------------------- */
/* ------------------------------------------- Beam Forming Element ---------------------------------------------- */
/* --------------------------------------------------------------------------------------------------------------- */

beamedge::BeamFormingElement::BeamFormingElement()
{
}

void beamedge::BeamFormingElement::UpdataTimeDelay(double target_alt, double target_az, double wave_velocity)
{
    this->time_delay = -beamedge::AltAz2PointingVector(target_alt, target_az).dot(this->position_vector) / wave_velocity;
}

bool beamedge::BeamFormingElement::RunDFT()
{
    RUNTIME_CHECK(!this->adc_channel.empty(), "bf", "Cannot do FFT in an empty element");
    const size_t N = this->element_signal_time_domain.size();
    RUNTIME_CHECK(N > 0, "bf", "Signal is empty");
    /* Cache the Hamming window once per element and FFT length. */
    if (this->window_cache.size() != N)
    {
        this->window_cache.resize(N);
        if (N == 1)
        {
            this->window_cache[0] = 1.0;
        }
        else
        {
            const double alpha0 = 25.0 / 46.0;
            const double alpha1 = 1.0 - alpha0;
            const double denom = static_cast<double>(N - 1);
            for (size_t i = 0; i < N; ++i)
                this->window_cache[i] = alpha0 - alpha1 * std::cos(2.0 * PI * static_cast<double>(i) / denom);
        }
    }
    double mean = 0.0;
    for (double sample : this->element_signal_time_domain)
        mean += sample;
    mean /= static_cast<double>(N);
    if (!this->fft_manager)
        this->fft_manager = std::make_unique<beamedge::FFTWManagerReal>();
    this->fft_manager->SetPoints(N);
    /* Fuse mean removal and windowing into the real FFT input buffer. */
    double *fft_input = this->fft_manager->InputBuffer();
    for (size_t i = 0; i < N; ++i)
        fft_input[i] = (this->element_signal_time_domain[i] - mean) * this->window_cache[i];
    /* r2c returns the spectrum directly as bins 0..N/2. */
    const std::complex<double> *fft_output = this->fft_manager->Execute();
    const uint64_t output_points = this->fft_manager->OutputPoints();
    if (this->element_signal_frequency_domain_eigen.rows() != static_cast<Eigen::Index>(output_points))
        this->element_signal_frequency_domain_eigen.resize(static_cast<Eigen::Index>(output_points), 1);
    std::memcpy(this->element_signal_frequency_domain_eigen.data(),
                fft_output,
                output_points * sizeof(std::complex<double>));
    return true;
}

bool beamedge::BeamFormingElement::empty() const
{
    return this->adc_channel.empty();
}

/* --------------------------------------------------------------------------------------------------------------- */
/* -------------------------------------------- Beam Forming Array ----------------------------------------------- */
/* --------------------------------------------------------------------------------------------------------------- */

beamedge::BeamFormingArray::BeamFormingArray()
{
    this->fs = 0.0;
    this->sampling_time = 0.0;
    this->signal_point_counts = 0;
    this->wave_velocity = DEFAULT_WAVE_VELOCITY;
    this->thread_pool = std::make_shared<beamedge::ThreadPool>(beamedge::DefaultThreadPoolSize());
}

void beamedge::BeamFormingArray::SetThreadPool(std::shared_ptr<beamedge::ThreadPool> pool)
{
    RUNTIME_CHECK(pool != nullptr, "bf", "Thread pool cannot be NULL");
    this->thread_pool = std::move(pool);
}

beamedge::BeamFormingArrayBase::~BeamFormingArrayBase()
{
    beamedge::aligned_vector<beamedge::BeamFormingElement>().swap(this->element_array);
}

double beamedge::BeamFormingArray::CalculateSteeringVectorErrorRadius(double signal_frequency) const
{
    RUNTIME_CHECK(!this->empty(), "bf", "Array is empty");
    PARAM_CHECK(this->wave_velocity > 0.0, "bf", "Wave velocity must be positive.");
    /* All elements share the same position error radius, so their error terms are identical:
     * e0 = 4 * sum_m sin^2(pi * f * tau) = 4 * M * sin^2(pi * f * tau),
     * tau = max_pos_err / c.
     */
    double timedelay_err = this->max_element_position_error / this->wave_velocity;
    double s = std::sin(PI * signal_frequency * timedelay_err);
    return 4.0 * (double)this->element_array.size() * s * s;
}

bool beamedge::BeamFormingArrayBase::LoadArrayFromJson(const std::string &filename)
{
    std::ifstream f;
    f.open(filename);
    RUNTIME_CHECK(f.is_open(), "bf", "Cannot open file: " + filename);
    nlohmann::json json_data;
    try
    {
        f >> json_data;
    }
    catch (const std::exception &e)
    {
        RUNTIME_CHECK(false, "bf", " Failed to load array data from: " + filename);
    }
    RUNTIME_CHECK(json_data.contains("beam_forming_array"), "bf", "Missing keys.");
    RUNTIME_CHECK(json_data["beam_forming_array"].contains("array"), "bf", "Missing key.");
    RUNTIME_CHECK(json_data["beam_forming_array"].contains("info"), "bf", "Missing key.");
    RUNTIME_CHECK(json_data["beam_forming_array"]["array"].is_array(), "bf", "array_data is not array.");
    auto array_data = json_data["beam_forming_array"]["array"];
    auto info = json_data["beam_forming_array"]["info"];
    int array_size = array_data.size();
    this->element_array.clear();
    this->element_array.reserve(array_size);
    for (int i = 0; i < array_size; i++)
    {
        RUNTIME_CHECK(array_data[i].contains("position-x"), "bf", "Missing key position_x");
        RUNTIME_CHECK(array_data[i].contains("position-y"), "bf", "Missing key position_y");
        RUNTIME_CHECK(array_data[i].contains("position-z"), "bf", "Missing key position_z");
        RUNTIME_CHECK(array_data[i].contains("adc-channel"), "bf", "Missing key adc_channel");
        double x = 0, y = 0, z = 0;
        std::string adc_channel;
        beamedge::BeamFormingElement one_element;
        beamedge::__JsonStringParseFLOAT<double>(&x, array_data[i], "position-x", true);
        beamedge::__JsonStringParseFLOAT<double>(&y, array_data[i], "position-y", true);
        beamedge::__JsonStringParseFLOAT<double>(&z, array_data[i], "position-z", true);
        one_element.position_vector(0, 0) = x;
        one_element.position_vector(1, 0) = y;
        one_element.position_vector(2, 0) = z;
        beamedge::__JsonParseString(&adc_channel, array_data[i], "adc-channel", true);
        one_element.adc_channel = adc_channel;
        RUNTIME_CHECK(IS_ADC_CHANNEL_NAME(adc_channel), "bf", " Invalid ADC channel name in file: " + filename);
        this->element_array.push_back(std::move(one_element));
    }
    /* Every ADC channel must be present exactly once: after sorting, element index == ADC channel index. */
    RUNTIME_CHECK(this->element_array.size() == ADC_CHANNEL_NUMBER,
                  "bf", " Array must contain exactly " + std::to_string(ADC_CHANNEL_NUMBER) + " channels.");
    std::vector<bool> channel_seen(ADC_CHANNEL_NUMBER, false);
    for (const auto &element : this->element_array)
    {
        int channel_index = beamedge::FindValueInVec(beamedge::ADC_CHANNEL_ADDR_MAP, element.adc_channel);
        RUNTIME_CHECK(channel_index >= 0, "bf", " Invalid ADC channel name in file: " + filename);
        RUNTIME_CHECK(!channel_seen[channel_index], "bf", " Duplicate ADC channel name in file: " + filename);
        channel_seen[channel_index] = true;
    }
    /* Sort into ADC channel order (A1..A8, B1..B8). */
    std::stable_sort(this->element_array.begin(),
                     this->element_array.end(),
                     [](const beamedge::BeamFormingElement &lhs, const beamedge::BeamFormingElement &rhs)
                     {
                         return beamedge::FindValueInVec(beamedge::ADC_CHANNEL_ADDR_MAP, lhs.adc_channel) <
                                beamedge::FindValueInVec(beamedge::ADC_CHANNEL_ADDR_MAP, rhs.adc_channel);
                     });
    for (size_t i = 0; i < this->element_array.size(); i++)
    {
        RUNTIME_CHECK(this->element_array[i].adc_channel == beamedge::ADC_CHANNEL_ADDR_MAP[i],
                      "bf", " Array element order mismatch after sorting.");
    }
    beamedge::__JsonStringParseFLOAT<double>(&this->max_element_position_error,
                                             info,
                                             "max-element-position-error-radius",
                                             true);
    /* SPL calibration fields were added after the original array config schema;
     * older configs omit them, so use defaults unless present. */
    this->sensitivity_at_1khz_db = DEFAULT_SENSITIVITY_AT_1KHZ_DB;
    if (info.contains("sensitivity-at-1kHz-dB"))
        beamedge::__JsonStringParseFLOAT<double>(&this->sensitivity_at_1khz_db,
                                                 info,
                                                 "sensitivity-at-1kHz-dB",
                                                 true);
    this->op_amp_gain = DEFAULT_OP_AMP_GAIN;
    if (info.contains("op-amp-gain"))
        beamedge::__JsonStringParseFLOAT<double>(&this->op_amp_gain,
                                                 info,
                                                 "op-amp-gain",
                                                 true);
    RUNTIME_CHECK(std::isfinite(this->sensitivity_at_1khz_db), "bf",
                  " Invalid sensitivity-at-1kHz-dB in file: " + filename);
    RUNTIME_CHECK(std::isfinite(this->op_amp_gain) && this->op_amp_gain > 0.0, "bf",
                  " Invalid op-amp-gain in file: " + filename);
    bool mirror = false;
    if (info.contains("mirror"))
    {
        const nlohmann::json &mirror_value = info["mirror"];
        RUNTIME_CHECK(mirror_value.is_string(), "bf", " Invalid mirror flag in file: " + filename);
        const std::string text = mirror_value.get<std::string>();
        if (text == "true")
            mirror = true;
        else if (text == "false")
            mirror = false;
        else
            RUNTIME_CHECK(false, "bf", " Invalid mirror flag in file: " + filename);
    }
    this->mirror = mirror;
    if (this->mirror)
    {
        /* Flipped ribbon cable reverses the 16-channel order: hardware channel i
         * carries the element originally assigned to 15 - i (A1<->B8, ..., A8<->B1).
         * Reversing the element slots keeps signal, steering, predelay and FIR bank
         * indices aligned to the same physical element, while element_array[i]
         * remains indexed and labelled by hardware ADC channel i. */
        std::reverse(this->element_array.begin(), this->element_array.end());
        for (size_t i = 0; i < this->element_array.size(); i++)
            this->element_array[i].adc_channel = beamedge::ADC_CHANNEL_ADDR_MAP[i];
    }
    return true;
}

void beamedge::BeamFormingArray::UpdateTimeDelay(double target_alt, double target_az, double wave_velocity)
{
    this->wave_velocity = wave_velocity;
    int array_size = this->element_array.size();
    this->time_delay_vector.resize(array_size, 1);
    for (int i = 0; i < array_size; i++)
    {
        this->element_array[i].UpdataTimeDelay(target_alt, target_az, wave_velocity);
        this->time_delay_vector(i, 0).real(this->element_array[i].time_delay);
        this->time_delay_vector(i, 0).imag(0.0);
    }
}

void beamedge::BeamFormingArray::InputElementSignal(beamedge::SignalData &&adc_data)
{
    RUNTIME_CHECK(!this->element_array.empty(), "bf", "Cannot input signal to an empty array.");
    RUNTIME_CHECK(adc_data._channel_data.size() == this->element_array.size(),
                  "bf", " Signal channel count & array element count mismatch.");

    this->fs = adc_data.fs;
    this->sampling_time = adc_data.sampling_time;
    this->signal_point_counts = adc_data.signal_points;
    for (size_t i = 0; i < this->element_array.size(); i++)
    {
        /* element i <-> ADC channel i (sorted at load), so buffers can be handed off by index. */
        adc_data._channel_data[i].swap(this->element_array[i].element_signal_time_domain);
        this->element_array[i].fs = adc_data.fs;
        this->element_array[i].sampling_time = adc_data.sampling_time;
    }
}

bool beamedge::BeamFormingArrayBase::empty() const
{
    return this->element_array.empty();
}

Eigen::VectorXcd beamedge::BeamFormingArray::GetSteeringVector(double frequency) const
{
    return (-this->time_delay_vector * std::complex<double>(0, 1) * 2.0 * PI * frequency).array().exp().matrix();
}

void beamedge::BeamFormingArray::GetSteeringVectorMatrix(Eigen::MatrixXcd *matrix) const
{
    Eigen::VectorXcd _j_omega = -2.0 * PI * beamedge::GenerateComplexFrequencyList(this->signal_point_counts, this->fs); /* -j * omega */
    *matrix = (this->time_delay_vector * _j_omega.transpose()).array().exp().matrix();                                   /* exp(-jwT{i}) */
}

void beamedge::BeamFormingArray::GetArraySignalMatrix(Eigen::MatrixXcd *signal_matrix, double *fs, bool frequency_domain)
{
    uint64_t data_size = this->signal_point_counts;
    uint64_t element_size = this->element_array.size();
    RUNTIME_CHECK(data_size > 0, "bf", "Cannot get array signal matrix (no data input in advance)");
    RUNTIME_CHECK(element_size > 0, "bf", "Cannot get array signal matrix from an empty array");
    if (frequency_domain)
        signal_matrix->resize(this->element_array.size(), data_size / 2 + 1); /* M x (N/2 + 1) */
    else
        signal_matrix->resize(element_size, data_size); /* M x N */
    if (frequency_domain)
    {
        std::vector<std::future<void>> futures;
        futures.reserve(element_size);
        for (uint64_t i = 0; i < element_size; i++)
        {
            futures.emplace_back(this->thread_pool->enqueue(
                [this, i, &signal_matrix]()
                {
                    this->element_array[i].RunDFT();
                    signal_matrix->row(i) = this->element_array[i].element_signal_frequency_domain_eigen.transpose();
                }));
        }
        beamedge::WaitForAllFutures(futures);
    }
    else
    {
        for (uint64_t i = 0; i < element_size; i++)
        {
            const auto &samples = this->element_array[i].element_signal_time_domain;
            for (uint64_t j = 0; j < samples.size(); j++)
                (*signal_matrix)(i, j) = std::complex<double>(samples[j], 0.0);
        }
    }
    if (fs != nullptr)
        *fs = this->fs;
}

double beamedge::BeamFormingArray::GetMaxAbsoluteTimeDelay() const
{
    return this->time_delay_vector.array().abs().matrix().maxCoeff();
}

Eigen::MatrixXd beamedge::BeamFormingArrayBase::GetTimeDelay(const std::vector<double> &alt,
                                                             const std::vector<double> &az,
                                                             double wave_velocity) const
{
    PARAM_CHECK(!this->empty(), "bf", " Array is empty.");
    PARAM_CHECK(alt.size() == az.size(), "bf", " Size of alt and az should be the same.");

    int k = alt.size();
    int M = this->element_array.size();
    Eigen::MatrixXd res(M, k);
    Eigen::Vector3d pointing_vector;
    Eigen::MatrixXd element_position_matrix(M, 3);
    for (int i = 0; i < M; i++)
    {
        element_position_matrix.row(i) = this->element_array[i].position_vector.transpose();
    }
    for (int i = 0; i < k; i++)
    {
        pointing_vector = beamedge::AltAz2PointingVector(alt[i], az[i]);
        res.col(i) = element_position_matrix * pointing_vector / wave_velocity;
    }
    return res;
}

/* --------------------------------------------------------------------------------------------------------------- */
/* ------------------------------------------------ Tool functions ----------------------------------------------- */
/* --------------------------------------------------------------------------------------------------------------- */

bool beamedge::SaveToCSV(const Eigen::VectorXd &data, const std::string &filename)
{
    std::vector<double> _data;
    beamedge::eigenVector2stdVector<double>(data, &_data);
    return beamedge::SaveToCSV(_data, filename);
}

bool beamedge::SaveToCSV_complex(const Eigen::VectorXcd &data, const std::string &filename)
{
    std::vector<std::complex<double>> _data;
    beamedge::eigenVector2stdVector<std::complex<double>>(data, &_data);
    return beamedge::SaveToCSV_complex(_data, filename);
}
