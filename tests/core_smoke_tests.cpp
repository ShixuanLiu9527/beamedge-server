#include <cmath>
#include <complex>
#include <iostream>
#include <vector>
#include <Eigen/Dense>
#include "core/misc/resize.h"
#include "core/hybrid/mic_health.h"

namespace
{
    int failures = 0;

    void Check(bool condition, const char *message)
    {
        if (!condition)
        {
            std::cerr << "FAIL: " << message << std::endl;
            ++failures;
        }
    }

    void TestResizeIfNeeded()
    {
        Eigen::MatrixXcd matrix;
        beamedge::ResizeIfNeeded(matrix, 4, 5);
        Check(matrix.rows() == 4 && matrix.cols() == 5, "MatrixXcd initial resize");
        beamedge::ResizeIfNeeded(matrix, 4, 5);
        Check(matrix.rows() == 4 && matrix.cols() == 5, "MatrixXcd same-size resize");
        beamedge::ResizeIfNeeded(matrix, 2, 3);
        Check(matrix.rows() == 2 && matrix.cols() == 3, "MatrixXcd second resize");

        Eigen::MatrixXcf float_matrix;
        beamedge::ResizeIfNeeded(float_matrix, 3, 2);
        Check(float_matrix.rows() == 3 && float_matrix.cols() == 2, "MatrixXcf resize");

        Eigen::Matrix<double, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor> row_major;
        beamedge::ResizeIfNeeded(row_major, 2, 7);
        Check(row_major.rows() == 2 && row_major.cols() == 7, "RowMajor matrix resize");

        Eigen::RowVectorXd row_vector;
        beamedge::ResizeIfNeeded(row_vector, 1, 6);
        Check(row_vector.rows() == 1 && row_vector.cols() == 6, "RowVectorXd resize");

        std::vector<int> vector;
        beamedge::ResizeIfNeeded(vector, static_cast<std::size_t>(3));
        Check(vector.size() == 3, "std::vector resize");
        beamedge::ResizeIfNeeded(vector, static_cast<std::size_t>(3));
        Check(vector.size() == 3, "std::vector same-size resize");
    }

    void TestMicHealthEvaluation()
    {
        std::vector<beamedge::MicHealthChannel> channels;
        for (uint32_t i = 0; i < 16; ++i)
        {
            beamedge::MicHealthChannel channel;
            channel.channel = "A" + std::to_string(i + 1);
            channel.mean = 0.01 * static_cast<double>(i % 3);
            channel.std_dev = 0.001;
            channels.push_back(channel);
        }
        auto result = beamedge::EvaluateMicHealth(channels);
        Check(result.valid && result.status == "ok" && result.bad_channels.empty(), "normal mic health");

        channels[2].std_dev = 0.0001;
        channels[5].std_dev = 0.01;
        channels[7].mean = 2.0;
        result = beamedge::EvaluateMicHealth(channels);
        Check(result.valid && result.status == "error", "bad mic health status");
        Check(channels[2].channel == "A3" && channels[5].channel == "A6" && channels[7].channel == "A8", "channel labels");
        Check(result.channels[2].bad && result.channels[2].reason == "std_low", "std_low detection");
        Check(result.channels[5].bad && result.channels[5].reason == "std_high", "std_high detection");
        Check(result.channels[7].bad && result.channels[7].reason == "mean", "mean detection");
        Check(!result.channels[0].bad && !result.channels[15].bad, "normal channels stay good");
    }

    void TestCbfBatchRecurrence()
    {
        const int F = 8;
        const int K = 3;
        const int B = 4;
        const double alpha = 2.0 / 31.0;
        const double alpha_1 = 1.0 - alpha;
        const double adjacent = 0.8;
        const double adjacent_1 = 0.1;
        Eigen::MatrixXd initial = Eigen::MatrixXd::Random(F, K);
        Eigen::MatrixXd sequential = initial;
        Eigen::MatrixXd batched = initial;
        std::vector<Eigen::MatrixXf> snapshots(F);
        for (int k = 0; k < F; ++k)
        {
            snapshots[k] = Eigen::MatrixXf::Random(16, F);
        }
        Eigen::MatrixXcf weights = Eigen::MatrixXcf::Random(16, K);
        std::vector<Eigen::MatrixXf> projections(B);
        for (int t = 0; t < B; ++t)
            projections[t] = Eigen::MatrixXf::Random(3, K);

        for (int t = 0; t < B; ++t)
        {
            for (int k = 2; k < F - 1; ++k)
            {
                Eigen::MatrixXcf projected = weights.adjoint() * snapshots[k].middleCols(k - 1, 3);
                Eigen::RowVectorXd g =
                    (adjacent_1 * projected.col(0).array().abs2() +
                     adjacent * projected.col(1).array().abs2() +
                     adjacent_1 * projected.col(2).array().abs2())
                        .matrix()
                        .transpose()
                        .cast<double>();
                sequential.row(k) *= alpha_1;
                sequential.row(k) += alpha * g;
            }
        }

        double suffix = 1.0;
        std::vector<double> coeff(B);
        for (int t = B - 1; t >= 0; --t)
        {
            coeff[t] = alpha * suffix;
            suffix *= alpha_1;
        }
        batched *= suffix;
        for (int t = 0; t < B; ++t)
        {
            for (int k = 2; k < F - 1; ++k)
            {
                Eigen::MatrixXcf projected = weights.adjoint() * snapshots[k].middleCols(k - 1, 3);
                Eigen::RowVectorXd g =
                    (adjacent_1 * projected.col(0).array().abs2() +
                     adjacent * projected.col(1).array().abs2() +
                     adjacent_1 * projected.col(2).array().abs2())
                        .matrix()
                        .transpose()
                        .cast<double>();
                batched.row(k) += coeff[t] * g;
            }
        }
        Check((sequential.middleRows(2, F - 3) - batched.middleRows(2, F - 3)).cwiseAbs().maxCoeff() < 1e-10,
              "CBF batched recurrence");
    }
}

int main()
{
    TestResizeIfNeeded();
    TestMicHealthEvaluation();
    TestCbfBatchRecurrence();
    if (failures == 0)
    {
        std::cout << "all core smoke tests passed." << std::endl;
        return 0;
    }
    std::cerr << failures << " test(s) failed." << std::endl;
    return 1;
}
