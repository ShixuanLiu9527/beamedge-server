#include <cmath>
#include "algo/bf/scan_weighting.h"

namespace
{
    constexpr double WEIGHTING_F1 = 20.6;
    constexpr double WEIGHTING_F4 = 12194.0;

    double WeightingDbA(double f)
    {
        const double f2 = f * f;
        const double f1_2 = WEIGHTING_F1 * WEIGHTING_F1;
        const double f2_2 = 107.7 * 107.7;
        const double f3_2 = 737.9 * 737.9;
        const double f4_2 = WEIGHTING_F4 * WEIGHTING_F4;
        const double response =
            (f4_2 * f2 * f2) /
            ((f2 + f1_2) * std::sqrt((f2 + f2_2) * (f2 + f3_2)) * (f2 + f4_2));
        if (!(response > 0.0) || !std::isfinite(response))
            return -300.0;
        return 20.0 * std::log10(response) + 2.00;
    }

    double WeightingDbB(double f)
    {
        const double f2 = f * f;
        const double f1_2 = WEIGHTING_F1 * WEIGHTING_F1;
        const double f2_2 = 158.5 * 158.5;
        const double f4_2 = WEIGHTING_F4 * WEIGHTING_F4;
        const double response =
            (f4_2 * f2 * f) /
            ((f2 + f1_2) * std::sqrt(f2 + f2_2) * (f2 + f4_2));
        if (!(response > 0.0) || !std::isfinite(response))
            return -300.0;
        return 20.0 * std::log10(response) + 0.17;
    }
}

bool beamedge::ParseScanWeighting(const std::string &name, ScanWeighting *weighting)
{
    if (weighting == nullptr)
        return false;
    if (name == "Z" || name == "z")
    {
        *weighting = ScanWeighting::Z;
        return true;
    }
    if (name == "A" || name == "a")
    {
        *weighting = ScanWeighting::A;
        return true;
    }
    if (name == "B" || name == "b")
    {
        *weighting = ScanWeighting::B;
        return true;
    }
    return false;
}

const char *beamedge::ScanWeightingName(ScanWeighting weighting)
{
    switch (weighting)
    {
    case ScanWeighting::Z:
        return "Z";
    case ScanWeighting::A:
        return "A";
    case ScanWeighting::B:
        return "B";
    default:
        return "unknown";
    }
}

double beamedge::ScanWeightingDb(ScanWeighting weighting, double frequency_hz)
{
    if (weighting == ScanWeighting::Z)
        return 0.0;
    if (!(frequency_hz > 0.0) || !std::isfinite(frequency_hz))
        return -300.0;
    if (weighting == ScanWeighting::A)
        return WeightingDbA(frequency_hz);
    if (weighting == ScanWeighting::B)
        return WeightingDbB(frequency_hz);
    return 0.0;
}

Eigen::VectorXd beamedge::BuildScanWeightingPower(ScanWeighting weighting,
                                                  const Eigen::VectorXd &frequencies)
{
    if (weighting == ScanWeighting::Z)
        return Eigen::VectorXd::Ones(frequencies.size());
    Eigen::VectorXd power(frequencies.size());
    for (Eigen::Index i = 0; i < frequencies.size(); ++i)
    {
        const double db = ScanWeightingDb(weighting, frequencies(i));
        power(i) = std::pow(10.0, db / 10.0);
    }
    return power;
}
