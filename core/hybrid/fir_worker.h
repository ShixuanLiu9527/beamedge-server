#ifndef BEAMEDGE_CORE_HYBRID_FIR_WORKER_H
#define BEAMEDGE_CORE_HYBRID_FIR_WORKER_H

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <Eigen/Dense>

namespace beamedge
{
    /**
     * @brief Latest-wins asynchronous FIR solve/upload job queue and worker loop.
     *
     * The owning HybridBeamformer creates the worker thread and supplies the
     * job processor callback; the queue coalesces pending jobs to the latest one.
     */
    class FirWorker
    {
    public:
        struct Job
        {
            Eigen::MatrixXcd response; /* Expected frequency response, M x (N/2+1), including predelay */
            double fs = 0.0;           /* Sampling frequency used to synthesize the FIR bank */
        };

        using Processor = std::function<void(const Job &job)>;

        FirWorker(std::atomic<bool> &system_run, Processor processor);
        ~FirWorker();

        FirWorker(const FirWorker &) = delete;
        FirWorker &operator=(const FirWorker &) = delete;

        /** @brief Worker loop; runs until system_run becomes false. */
        void Run();

        /** @brief Replace the pending job with the latest one and wake the worker. */
        void Push(Job job);

        /** @brief Drop any pending job. */
        void Clear();

        /** @brief Wake a blocked worker (used while stopping). */
        void Notify();

    private:
        std::atomic<bool> &system_run_;
        Processor processor_;
        std::mutex mut_;
        std::condition_variable cv_;
        std::shared_ptr<Job> pending_job_;
    };
}

#endif
