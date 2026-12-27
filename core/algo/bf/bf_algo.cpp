#include <algorithm>
#include <cmath>
#include <exception>
#include <thread>
#include "algo/bf/bf_algo.h"
#include "algo/bf/bf_array.h"
#include "algo/utils/math_utils.h"
#include "misc/mt.h"

namespace
{
    constexpr double DCRCB_LAMBDA_TOL = 1e-10;
    constexpr int DCRCB_LAMBDA_MAX_ITERATIONS = 64;

    /** @brief Evaluate the DCRCB loading equation and its derivative for a candidate lambda. */
    double EvaluateDcrcbLambda(const Eigen::VectorXd &inv_gamma,
                               const Eigen::VectorXd &zs2,
                               double rho,
                               double value,
                               double *derivative)
    {
        double s1 = 0.0, s2 = 0.0, s3 = 0.0;
        for (Eigen::Index m = 0; m < inv_gamma.size(); ++m)
        {
            const double p = 1.0 / (inv_gamma(m) + value);
            const double z2 = zs2(m);
            const double p2 = p * p;
            s1 += z2 * p;
            s2 += z2 * p2;
            s3 += z2 * p2 * p;
        }
        if (derivative != nullptr)
        {
            const double s1_cubed = s1 * s1 * s1;
            const double numerator = 2.0 * (s2 * s2 - s3 * s1);
            *derivative = (std::isfinite(s1_cubed) && s1_cubed != 0.0 && std::isfinite(numerator))
                              ? numerator / s1_cubed
                              : 0.0;
        }
        return s2 / (s1 * s1) - rho;
    }

    /** @brief Solve DCRCB's scalar loading equation with safeguarded Newton iterations. */
    bool SolveDcrcbLambda(const Eigen::VectorXd &inv_gamma,
                          const Eigen::VectorXd &zs2,
                          double rho,
                          double region_lo,
                          double region_hi,
                          double *result)
    {
        double left = region_lo;
        double right = region_hi;
        double f_left = EvaluateDcrcbLambda(inv_gamma, zs2, rho, left, nullptr);
        double f_right = EvaluateDcrcbLambda(inv_gamma, zs2, rho, right, nullptr);
        /* The lower endpoint can be a pole (lambda = -1 / max_eig). */
        if (!std::isfinite(f_left))
        {
            left = std::nextafter(left, right);
            f_left = EvaluateDcrcbLambda(inv_gamma, zs2, rho, left, nullptr);
        }
        if (!std::isfinite(f_right))
        {
            right = std::nextafter(right, left);
            f_right = EvaluateDcrcbLambda(inv_gamma, zs2, rho, right, nullptr);
        }
        if (!std::isfinite(f_left) || !std::isfinite(f_right))
            return false;
        if (std::abs(f_left) < DCRCB_LAMBDA_TOL)
        {
            *result = left;
            return true;
        }
        if (std::abs(f_right) < DCRCB_LAMBDA_TOL)
        {
            *result = right;
            return true;
        }
        if (f_left * f_right > 0.0)
            return false;

        double x = 0.0;
        if (!(x > left && x < right))
            x = 0.5 * (left + right);
        double derivative = 0.0;
        double fx = EvaluateDcrcbLambda(inv_gamma, zs2, rho, x, &derivative);
        if (!std::isfinite(fx))
        {
            x = 0.5 * (left + right);
            fx = EvaluateDcrcbLambda(inv_gamma, zs2, rho, x, &derivative);
            if (!std::isfinite(fx))
                return false;
        }
        for (int iteration = 0; iteration < DCRCB_LAMBDA_MAX_ITERATIONS; ++iteration)
        {
            if (std::abs(fx) < DCRCB_LAMBDA_TOL)
            {
                *result = x;
                return true;
            }
            /* Keep a sign-change bracket around the root. */
            if ((f_left > 0.0 && fx > 0.0) || (f_left < 0.0 && fx < 0.0))
            {
                left = x;
                f_left = fx;
            }
            else
            {
                right = x;
                f_right = fx;
            }
            if (std::abs(right - left) <= DCRCB_LAMBDA_TOL)
            {
                *result = 0.5 * (left + right);
                return true;
            }
            double next = 0.5 * (left + right);
            if (std::isfinite(derivative) && derivative < 0.0)
            {
                const double newton = x - fx / derivative;
                if (std::isfinite(newton) && newton > left && newton < right)
                    next = newton;
            }
            x = next;
            fx = EvaluateDcrcbLambda(inv_gamma, zs2, rho, x, &derivative);
            if (!std::isfinite(fx))
            {
                x = 0.5 * (left + right);
                fx = EvaluateDcrcbLambda(inv_gamma, zs2, rho, x, &derivative);
                if (!std::isfinite(fx))
                    return false;
            }
        }
        return false;
    }
}

/* ------------------------------------------------------------------------------ */
/* ---------------------------------- DCRCB ------------------------------------- */
/* ------------------------------------------------------------------------------ */

beamedge::BF_DCRCB::BF_DCRCB()
{
}

beamedge::BF_DCRCB::~BF_DCRCB()
{
}

void beamedge::BF_DCRCB::Prepare(int freq_num, int element_num)
{
    (void)element_num;
    this->gamma.resize(freq_num);
    this->U.resize(freq_num);
    this->U_H.resize(freq_num);
    this->zs.resize(freq_num);
    this->invR_lambdaI_inv_mul_ps.resize(freq_num);
    this->ps_hat.resize(freq_num);
    this->invR_ps_hat.resize(freq_num);
    this->w.resize(freq_num);
    /* Solver cache: one solver and normalized covariance scratch per worker chunk. */
    const size_t worker_count = DefaultThreadPoolSize();
    if (this->eig_solver_cache.size() != worker_count)
        this->eig_solver_cache.resize(worker_count);
    if (this->covariance_scratch.size() != worker_count)
        this->covariance_scratch.resize(worker_count);
}

void beamedge::BF_DCRCB::CalculateOneFrequency(int freq_idx,
                                            int chunk_id,
                                            const beamedge::BeamFormingArray &array,
                                            const Eigen::MatrixXcd &steering_vectors,
                                            const beamedge::aligned_vector<Eigen::MatrixXcd> &covariance_matrices,
                                            const Eigen::VectorXd &signal_frequency_list,
                                            Eigen::MatrixXcd *result_weight_vectors)
{
    const Eigen::VectorXcd ps = steering_vectors.col(freq_idx);
    const Eigen::MatrixXcd &R = covariance_matrices[freq_idx];
    RUNTIME_CHECK(chunk_id >= 0 && chunk_id < static_cast<int>(this->eig_solver_cache.size()),
                  "bf", " Invalid chunk id.");
    Eigen::SelfAdjointEigenSolver<Eigen::MatrixXcd> &solver = this->eig_solver_cache[chunk_id];
    Eigen::MatrixXcd &scaled_covariance = this->covariance_scratch[chunk_id];
    try
    {
        /* Read */
        double freq = signal_frequency_list(freq_idx);
        double e0 = array.CalculateSteeringVectorErrorRadius(freq);
        int M = static_cast<int>(array.size());
        double denominator = (double)M - e0 / 2.0; /* = (M - e0/2) */
        RUNTIME_CHECK(denominator > 0.0, "bf", " Invalid steering error radius.");
        double rho = (double)M / (denominator * denominator); /* M / (M - e0 / 2)^2 */
        double sqrt_M_rho = std::sqrt((double)M * rho);       /* sqrt(M * rho) */

        /* STEP 1: Eigenvalue decomposition for normalized covariance matrix R. */
        /* Reuse the per-chunk solver to avoid per-bin allocations (one solver per worker chunk, never shared by two tasks). */
        beamedge::NormalizeCovariance(R, &scaled_covariance);
        solver.compute(scaled_covariance);
        RUNTIME_CHECK(solver.info() == Eigen::Success, "bf", "Failed to solving eigenvalues");
        gamma[freq_idx] = solver.eigenvalues();
        U[freq_idx] = solver.eigenvectors();
        U_H[freq_idx] = U[freq_idx].adjoint();
        const Eigen::VectorXd &g = gamma[freq_idx];
        double min_eig = g.minCoeff();
        double max_eig = g.maxCoeff();
        zs[freq_idx] = U_H[freq_idx] * ps;

        /* STEP 2: Solve f(lambda) = rho with a scalar loop (no temporaries, no pow). */
        const Eigen::VectorXd inv_gamma = g.cwiseInverse(); /* gamma.^-1 (element wise) */
        const Eigen::VectorXd zs2 = zs[freq_idx].cwiseAbs2();
        auto func_lambda = [&inv_gamma, &zs2, rho, M](double val) -> double
        {
            double s1 = 0.0, s2 = 0.0;
            for (int m = 0; m < M; ++m)
            {
                double p = 1.0 / (inv_gamma(m) + val);
                double z2 = zs2(m);
                s1 += z2 * p;
                s2 += z2 * p * p;
            }
            return s2 / (s1 * s1) - rho;
        };
        /* - Generate range. The lower bound is a pole of f(lambda); nudge it inward. */
        beamedge::IterationConfig iter;
        iter.region_lo = -(1.0 / max_eig);                                              /* -1/max(eig) */
        iter.region_hi = ((1.0 / min_eig) - sqrt_M_rho / max_eig) / (sqrt_M_rho - 1.0); /* (1/min(eig) - sqrt(M*rho)/max(eig)) / (sqrt(M*rho) - 1) */
        iter.func = func_lambda;
        iter.region_lo = std::nextafter(iter.region_lo, iter.region_hi);
        RUNTIME_CHECK(std::isfinite(iter.region_lo) && std::isfinite(iter.region_hi) && iter.region_hi > iter.region_lo,
                      "bf", " Invalid lambda region.");
        /* - Iteration: safeguarded Newton, falling back to bisection if needed. */
        double lambda; /* result lambda */
        if (!SolveDcrcbLambda(inv_gamma, zs2, rho, iter.region_lo, iter.region_hi, &lambda))
            RUNTIME_CHECK(beamedge::BisectionIteration1D(iter, &lambda), "bf", " Lambda iteration failed.");

        /** STEP 3: Get ps_hat. */
        /* - Apply (gamma.^-1 + lambda .* I).^-1 without materializing it: (U * D * U.H) * x = U * (D .* (U.H * x)). - */
        Eigen::VectorXd inv_gamma_lambda = (inv_gamma.array() + lambda).inverse().matrix();
        Eigen::VectorXcd tmp = U_H[freq_idx] * ps;
        for (int m = 0; m < M; ++m)
            tmp(m) *= inv_gamma_lambda(m);
        invR_lambdaI_inv_mul_ps[freq_idx] = U[freq_idx] * tmp;
        double ps_hat_denominator = (ps.adjoint() * invR_lambdaI_inv_mul_ps[freq_idx])(0, 0).real();
        RUNTIME_CHECK(std::abs(ps_hat_denominator) > 0.0, "bf", " Invalid ps_hat denominator.");
        ps_hat[freq_idx] = invR_lambdaI_inv_mul_ps[freq_idx] * (denominator / ps_hat_denominator);

        /* STEP 4: Get w. R.^-1 * ps_hat = U * (gamma.^-1 .* (U.H * ps_hat)). */
        Eigen::VectorXcd tmp_w = U_H[freq_idx] * ps_hat[freq_idx];
        for (int m = 0; m < M; ++m)
            tmp_w(m) *= inv_gamma(m);
        invR_ps_hat[freq_idx] = U[freq_idx] * tmp_w;
        double w_denominator = (ps_hat[freq_idx].adjoint() * invR_ps_hat[freq_idx])(0, 0).real();
        RUNTIME_CHECK(std::abs(w_denominator) > 0.0, "bf", " Invalid weight denominator.");
        w[freq_idx] = invR_ps_hat[freq_idx] / w_denominator;
        /* Dump */
        (*result_weight_vectors).col(freq_idx) = w[freq_idx];
    }
    catch (const std::exception &)
    {
        /* DCRCB failed: fall back to MVDR with diagonal loading. */
        (*result_weight_vectors).col(freq_idx) = beamedge::MVDRWithDiagonalLoading(solver, ps, R, &scaled_covariance);
    }
}

/* ------------------------------------------------------------------------------ */
/* ------------------------------------ CBF ------------------------------------- */
/* ------------------------------------------------------------------------------ */

beamedge::BF_CBF::BF_CBF()
{
}

beamedge::BF_CBF::~BF_CBF()
{
}

void beamedge::BF_CBF::Prepare(int freq_num, int element_num)
{
    (void)freq_num;
    (void)element_num;
}

void beamedge::BF_CBF::CalculateOneFrequency(int freq_idx,
                                          int chunk_id,
                                          const beamedge::BeamFormingArray &array,
                                          const Eigen::MatrixXcd &steering_vectors,
                                          const beamedge::aligned_vector<Eigen::MatrixXcd> &covariance_matrices,
                                          const Eigen::VectorXd &signal_frequency_list,
                                          Eigen::MatrixXcd *result_weight_vectors)
{
    (void)chunk_id; /* CBF has no per-worker cache */
    (void)covariance_matrices;
    (void)signal_frequency_list;
    (*result_weight_vectors).col(freq_idx) = beamedge::CBFWeight(steering_vectors.col(freq_idx),
                                                              static_cast<int>(array.size()));
}

/* ------------------------------------------------------------------------------ */
/* ------------------------------------ MVDR ------------------------------------ */
/* ------------------------------------------------------------------------------ */

beamedge::BF_MVDR::BF_MVDR()
{
}

beamedge::BF_MVDR::~BF_MVDR()
{
}

void beamedge::BF_MVDR::Prepare(int freq_num, int element_num)
{
    (void)freq_num;
    (void)element_num;
    /* Solver cache: one solver and normalized covariance scratch per worker chunk. */
    const size_t worker_count = DefaultThreadPoolSize();
    if (this->eig_solver_cache.size() != worker_count)
        this->eig_solver_cache.resize(worker_count);
    if (this->covariance_scratch.size() != worker_count)
        this->covariance_scratch.resize(worker_count);
}

void beamedge::BF_MVDR::CalculateOneFrequency(int freq_idx,
                                           int chunk_id,
                                           const beamedge::BeamFormingArray &array,
                                           const Eigen::MatrixXcd &steering_vectors,
                                           const beamedge::aligned_vector<Eigen::MatrixXcd> &covariance_matrices,
                                           const Eigen::VectorXd &signal_frequency_list,
                                           Eigen::MatrixXcd *result_weight_vectors)
{
    (void)array;
    (void)signal_frequency_list;
    RUNTIME_CHECK(chunk_id >= 0 && chunk_id < static_cast<int>(this->eig_solver_cache.size()),
                  "bf", " Invalid chunk id.");
    Eigen::SelfAdjointEigenSolver<Eigen::MatrixXcd> &solver = this->eig_solver_cache[chunk_id];
    Eigen::MatrixXcd &scaled_covariance = this->covariance_scratch[chunk_id];
    (*result_weight_vectors).col(freq_idx) = beamedge::MVDRWithDiagonalLoading(solver,
                                                                            steering_vectors.col(freq_idx),
                                                                            covariance_matrices[freq_idx],
                                                                            &scaled_covariance);
}
