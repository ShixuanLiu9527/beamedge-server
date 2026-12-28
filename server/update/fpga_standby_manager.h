#ifndef BEAMEDGE_SERVER_UPDATE_FPGA_STANDBY_MANAGER_H
#define BEAMEDGE_SERVER_UPDATE_FPGA_STANDBY_MANAGER_H

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include "3rdparty/nlohmann/json.hpp"
#include "server/net/control_worker.h"

namespace beamedge
{
    namespace update
    {
        /**
         * @brief Asynchronous control of FPGA standby mode.
         *
         * Entering standby powers off the FPGA/sampling board through the
         * fpga-power LED/GPIO after stopping the server, unloading xdma and
         * removing the PCIe endpoint; exiting standby powers the board back on,
         * re-enumerates PCIe and restarts the server. The hardware sequence is
         * implemented by scripts/runtime/beamedge_fpga_standby.sh. Standby
         * entries are rate limited by a minimum interval of 60 seconds.
         */
        class FpgaStandbyManager
        {
        public:
            using CommandRunner = std::function<bool(const std::string &action, std::string *error)>;
            using Clock = std::function<int64_t()>;

            static constexpr int64_t MIN_INTERVAL_MS = 60LL * 1000LL;

            explicit FpgaStandbyManager(const std::string &root_dir,
                                      int64_t min_interval_ms = MIN_INTERVAL_MS,
                                      CommandRunner runner = nullptr,
                                      Clock clock = nullptr);
            ~FpgaStandbyManager();

            FpgaStandbyManager(const FpgaStandbyManager &) = delete;
            FpgaStandbyManager &operator=(const FpgaStandbyManager &) = delete;

            bool Start(std::string *error);
            void Stop();

            net::ControlResult Status() const;
            net::ControlResult RequestExitStandby();
            net::ControlResult RequestEnterStandby();
            net::ControlResult RequestRestartFpga();

            bool IsTransitioning() const;
            int64_t MinIntervalSec() const { return this->min_interval_ms_ / 1000; }

        private:
            enum class State
            {
                RUNNING,
                STANDBY,
                ENTERING_STANDBY,
                EXITING_STANDBY,
                RESTARTING_FPGA,
                FAILED
            };

            enum class Action
            {
                EXIT_STANDBY,
                ENTER_STANDBY,
                RESTART_FPGA
            };

            static const char *StateName(State state);
            nlohmann::json StatusParamsLocked(int64_t now_ms) const;
            net::ControlResult MakeResultLocked(bool ok,
                                                net::ControlError error,
                                                const std::string &info,
                                                int64_t now_ms) const;
            int64_t RemainingCooldownMsLocked(int64_t now_ms) const;
            bool RunScript(const std::string &action, std::string *error);
            std::string ReadGpioState() const;
            void WorkerLoop();
            void ExecuteTask(Action action);

            mutable std::mutex mut_;
            std::condition_variable cv_;
            std::deque<Action> tasks_;
            std::thread thread_;
            bool started_ = false;
            bool stop_ = false;
            State state_ = State::RUNNING;
            std::string last_error_;
            std::string updated_at_;
            int64_t last_standby_ms_ = -1;
            int64_t min_interval_ms_;
            std::string root_dir_;
            CommandRunner runner_;
            Clock clock_;
        };
    }
}

#endif
