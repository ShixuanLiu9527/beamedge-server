#include <utility>
#include "hybrid/fir_worker.h"

beamedge::FirWorker::FirWorker(std::atomic<bool> &system_run, Processor processor)
    : system_run_(system_run), processor_(std::move(processor))
{
}

beamedge::FirWorker::~FirWorker() = default;

void beamedge::FirWorker::Run()
{
    while (true)
    {
        Job job;
        {
            std::unique_lock<std::mutex> lock(this->mut_); /* LOCK */
            this->cv_.wait(lock, [this]()
                           { return !this->system_run_.load() || this->pending_job_ != nullptr; });
            if (!this->system_run_.load())
                break;
            job = std::move(*this->pending_job_);
            this->pending_job_.reset();
        }
        if (this->processor_)
            this->processor_(job);
    }
}

void beamedge::FirWorker::Push(Job job)
{
    {
        std::lock_guard<std::mutex> lock(this->mut_); /* LOCK */
        this->pending_job_ = std::make_shared<Job>(std::move(job));
    }
    this->cv_.notify_one();
}

void beamedge::FirWorker::Clear()
{
    std::lock_guard<std::mutex> lock(this->mut_); /* LOCK */
    this->pending_job_.reset();
}

void beamedge::FirWorker::Notify()
{
    {
        std::lock_guard<std::mutex> lock(this->mut_); /* LOCK */
    }
    this->cv_.notify_all();
}
