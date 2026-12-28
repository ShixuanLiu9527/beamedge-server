#ifndef RATE_LIMITER_H
#define RATE_LIMITER_H

#include <chrono>

namespace beamedge
{
    /**
     * @brief Monotonic average-rate limiter based on steady_clock.
     *
     * @note Allow() returns true on the first call after construction or Reset().
     * @note Subsequent slots follow a fixed-period deadline schedule, so a caller
     * @note ticking faster than the target rate averages one Allow() per [period]
     * @note instead of rounding down to every Nth call. Missed slots are skipped
     * @note without bursting.
     * @note Not thread-safe: use one instance from one thread.
     */
    class RateLimiter
    {
    private:
        std::chrono::steady_clock::duration period_; /* target interval between allowed calls */
        std::chrono::steady_clock::time_point next_; /* earliest time of the next allowed slot */
        bool has_next_ = false;                      /* false: next Allow() passes immediately */

    public:
        template <typename Rep, typename Period>
        explicit RateLimiter(std::chrono::duration<Rep, Period> period)
            : period_(std::chrono::duration_cast<std::chrono::steady_clock::duration>(period))
        {
        }

        /**
         * @brief Try to acquire the next scheduled slot.
         *
         * @retval true: allowed now (advances the deadline schedule).
         * @retval false: too early, try again later.
         */
        bool Allow()
        {
            const auto now = std::chrono::steady_clock::now();
            if (!this->has_next_)
            {
                this->next_ = now + this->period_;
                this->has_next_ = true;
                return true;
            }
            if (now < this->next_)
                return false;
            const auto missed = (now - this->next_) / this->period_ + 1;
            this->next_ += this->period_ * missed;
            return true;
        }

        /** @brief Change the target period and make the next Allow() pass immediately. */
        template <typename Rep, typename Period>
        void SetPeriod(std::chrono::duration<Rep, Period> period)
        {
            this->period_ = std::chrono::duration_cast<std::chrono::steady_clock::duration>(period);
            this->Reset();
        }

        /** @brief Make the next Allow() pass immediately. */
        void Reset()
        {
            this->has_next_ = false;
        }
    };
}

#endif
