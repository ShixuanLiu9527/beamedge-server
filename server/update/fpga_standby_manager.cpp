#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <utility>
#include <sys/wait.h>
#include <unistd.h>
#include "server/update/fpga_standby_manager.h"

namespace
{
    std::string NowIso()
    {
        const std::time_t now = std::time(nullptr);
        struct tm tm_value;
        gmtime_r(&now, &tm_value);
        char buffer[32];
        std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &tm_value);
        return buffer;
    }

    std::string ShellQuote(const std::string &value)
    {
        std::string out = "'";
        for (char c : value)
        {
            if (c == '\'')
                out += "'\\''";
            else
                out += c;
        }
        out += "'";
        return out;
    }

    std::string LedPath()
    {
        const char *override_path = std::getenv("BEAMEDGE_FPGA_POWER_LED");
        if (override_path != nullptr && override_path[0] != '\0')
            return override_path;
        return "/sys/class/leds/fpga-power/brightness";
    }
}

beamedge::update::FpgaStandbyManager::FpgaStandbyManager(const std::string &root_dir,
                                                     int64_t min_interval_ms,
                                                     CommandRunner runner,
                                                     Clock clock)
    : min_interval_ms_(std::max<int64_t>(min_interval_ms, MIN_INTERVAL_MS)),
      root_dir_(root_dir),
      runner_(std::move(runner)),
      clock_(std::move(clock))
{
    while (this->root_dir_.size() > 1 && this->root_dir_.back() == '/')
        this->root_dir_.pop_back();
    if (this->root_dir_.empty())
        this->root_dir_ = ".";
    if (!this->clock_)
    {
        this->clock_ = []()
        {
            return static_cast<int64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
        };
    }
    if (!this->runner_)
    {
        this->runner_ = [this](const std::string &action, std::string *error)
        {
            return this->RunScript(action, error);
        };
    }
    this->state_ = this->ReadGpioState() == "0" ? State::STANDBY : State::RUNNING;
    this->updated_at_ = NowIso();
}

beamedge::update::FpgaStandbyManager::~FpgaStandbyManager()
{
    this->Stop();
}

bool beamedge::update::FpgaStandbyManager::Start(std::string *error)
{
    std::lock_guard<std::mutex> lock(this->mut_);
    if (this->started_)
        return true;
    if (this->stop_)
    {
        if (error != nullptr)
            *error = "fpga standby manager already stopped";
        return false;
    }
    this->started_ = true;
    this->thread_ = std::thread([this]()
                                { this->WorkerLoop(); });
    return true;
}

void beamedge::update::FpgaStandbyManager::Stop()
{
    {
        std::lock_guard<std::mutex> lock(this->mut_);
        if (!this->started_)
            return;
        this->stop_ = true;
        this->cv_.notify_all();
    }
    if (this->thread_.joinable())
        this->thread_.join();
    std::lock_guard<std::mutex> lock(this->mut_);
    this->started_ = false;
}

const char *beamedge::update::FpgaStandbyManager::StateName(State state)
{
    switch (state)
    {
    case State::RUNNING:
        return "running";
    case State::STANDBY:
        return "standby";
    case State::EXITING_STANDBY:
        return "exiting_standby";
    case State::ENTERING_STANDBY:
        return "entering_standby";
    case State::RESTARTING_FPGA:
        return "restarting_fpga";
    case State::FAILED:
        return "error";
    default:
        return "error";
    }
}

std::string beamedge::update::FpgaStandbyManager::ReadGpioState() const
{
    std::ifstream file(LedPath());
    if (!file.is_open())
        return "unknown";
    std::string value;
    file >> value;
    if (!file || value.empty())
        return "unknown";
    return value == "0" ? "0" : "1";
}

int64_t beamedge::update::FpgaStandbyManager::RemainingCooldownMsLocked(int64_t now_ms) const
{
    if (this->last_standby_ms_ < 0)
        return 0;
    const int64_t elapsed = now_ms - this->last_standby_ms_;
    if (elapsed >= this->min_interval_ms_)
        return 0;
    if (elapsed < 0)
        return this->min_interval_ms_;
    return this->min_interval_ms_ - elapsed;
}

nlohmann::json beamedge::update::FpgaStandbyManager::StatusParamsLocked(int64_t now_ms) const
{
    nlohmann::json params;
    params["state"] = StateName(this->state_);
    params["gpio"] = this->ReadGpioState();
    params["min_interval_sec"] = std::to_string(this->min_interval_ms_ / 1000);
    const int64_t remaining_ms = this->RemainingCooldownMsLocked(now_ms);
    params["next_standby_allowed_in_sec"] = std::to_string((remaining_ms + 999) / 1000);
    params["last_error"] = this->last_error_;
    params["updated_at"] = this->updated_at_;
    return params;
}

beamedge::net::ControlResult beamedge::update::FpgaStandbyManager::MakeResultLocked(
    bool ok,
    beamedge::net::ControlError error,
    const std::string &info,
    int64_t now_ms) const
{
    net::ControlResult result;
    result.ok = ok;
    result.error = static_cast<int>(error);
    result.info = info;
    result.params = this->StatusParamsLocked(now_ms);
    return result;
}

beamedge::net::ControlResult beamedge::update::FpgaStandbyManager::Status() const
{
    std::lock_guard<std::mutex> lock(this->mut_);
    return this->MakeResultLocked(true, net::ControlError::OK, "", this->clock_());
}

bool beamedge::update::FpgaStandbyManager::IsTransitioning() const
{
    std::lock_guard<std::mutex> lock(this->mut_);
    return this->state_ == State::EXITING_STANDBY ||
           this->state_ == State::ENTERING_STANDBY ||
           this->state_ == State::RESTARTING_FPGA;
}

beamedge::net::ControlResult beamedge::update::FpgaStandbyManager::RequestExitStandby()
{
    std::lock_guard<std::mutex> lock(this->mut_);
    const int64_t now_ms = this->clock_();
    if (this->state_ == State::EXITING_STANDBY ||
        this->state_ == State::ENTERING_STANDBY ||
        this->state_ == State::RESTARTING_FPGA)
        return this->MakeResultLocked(false, net::ControlError::BUSY,
                                      "fpga standby transition already in progress", now_ms);
    if (this->state_ == State::RUNNING)
        return this->MakeResultLocked(true, net::ControlError::OK, "", now_ms);
    this->state_ = State::EXITING_STANDBY;
    this->last_error_.clear();
    this->updated_at_ = NowIso();
    this->tasks_.push_back(Action::EXIT_STANDBY);
    this->cv_.notify_one();
    return this->MakeResultLocked(true, net::ControlError::OK, "", now_ms);
}

beamedge::net::ControlResult beamedge::update::FpgaStandbyManager::RequestEnterStandby()
{
    std::lock_guard<std::mutex> lock(this->mut_);
    const int64_t now_ms = this->clock_();
    if (this->state_ == State::EXITING_STANDBY ||
        this->state_ == State::ENTERING_STANDBY ||
        this->state_ == State::RESTARTING_FPGA)
        return this->MakeResultLocked(false, net::ControlError::BUSY,
                                      "fpga standby transition already in progress", now_ms);
    if (this->state_ == State::STANDBY)
        return this->MakeResultLocked(true, net::ControlError::OK, "", now_ms);
    const int64_t remaining_ms = this->RemainingCooldownMsLocked(now_ms);
    if (remaining_ms > 0)
    {
        net::ControlResult result = this->MakeResultLocked(
            false, net::ControlError::BUSY, "minimum standby interval not elapsed", now_ms);
        result.params["retry_after_sec"] = std::to_string((remaining_ms + 999) / 1000);
        return result;
    }
    this->state_ = State::ENTERING_STANDBY;
    this->last_error_.clear();
    this->updated_at_ = NowIso();
    this->tasks_.push_back(Action::ENTER_STANDBY);
    this->cv_.notify_one();
    return this->MakeResultLocked(true, net::ControlError::OK, "", now_ms);
}

beamedge::net::ControlResult beamedge::update::FpgaStandbyManager::RequestRestartFpga()
{
    std::lock_guard<std::mutex> lock(this->mut_);
    const int64_t now_ms = this->clock_();
    if (this->state_ == State::EXITING_STANDBY ||
        this->state_ == State::ENTERING_STANDBY ||
        this->state_ == State::RESTARTING_FPGA)
        return this->MakeResultLocked(false, net::ControlError::BUSY,
                                      "fpga standby transition already in progress", now_ms);
    const int64_t remaining_ms = this->RemainingCooldownMsLocked(now_ms);
    if (remaining_ms > 0)
    {
        net::ControlResult result = this->MakeResultLocked(
            false, net::ControlError::BUSY, "minimum standby interval not elapsed", now_ms);
        result.params["retry_after_sec"] = std::to_string((remaining_ms + 999) / 1000);
        return result;
    }
    this->state_ = State::RESTARTING_FPGA;
    this->last_error_.clear();
    this->updated_at_ = NowIso();
    this->tasks_.push_back(Action::RESTART_FPGA);
    this->cv_.notify_one();
    return this->MakeResultLocked(true, net::ControlError::OK, "", now_ms);
}

bool beamedge::update::FpgaStandbyManager::RunScript(const std::string &action, std::string *error)
{
    const std::string script = this->root_dir_ + "/scripts/runtime/beamedge_fpga_standby.sh";
    if (access(script.c_str(), R_OK) != 0)
    {
        if (error != nullptr)
            *error = "fpga standby script not found: " + script;
        return false;
    }
    const std::string command = "/bin/bash " + ShellQuote(script) + " " + ShellQuote(action);
    const int status = std::system(command.c_str());
    if (status == -1)
    {
        if (error != nullptr)
            *error = "failed to launch fpga standby script";
        return false;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return true;
    if (error != nullptr)
    {
        if (WIFEXITED(status))
            *error = "fpga standby script exited with status " + std::to_string(WEXITSTATUS(status));
        else
            *error = "fpga standby script terminated abnormally";
    }
    return false;
}

void beamedge::update::FpgaStandbyManager::WorkerLoop()
{
    while (true)
    {
        Action action;
        {
            std::unique_lock<std::mutex> lock(this->mut_);
            this->cv_.wait(lock, [this]()
                           { return this->stop_ || !this->tasks_.empty(); });
            if (this->stop_)
                break;
            action = this->tasks_.front();
            this->tasks_.pop_front();
        }
        this->ExecuteTask(action);
    }
}

void beamedge::update::FpgaStandbyManager::ExecuteTask(Action action)
{
    if (action == Action::EXIT_STANDBY)
    {
        std::string error;
        const bool ok = this->runner_("exit", &error);
        std::lock_guard<std::mutex> lock(this->mut_);
        if (ok)
        {
            this->state_ = State::RUNNING;
            this->last_error_.clear();
        }
        else
        {
            this->state_ = State::FAILED;
            this->last_error_ = error.empty() ? "fpga exit standby failed" : error;
        }
        this->updated_at_ = NowIso();
        return;
    }
    if (action == Action::ENTER_STANDBY)
    {
        std::string error;
        const bool ok = this->runner_("enter", &error);
        std::lock_guard<std::mutex> lock(this->mut_);
        if (ok)
        {
            this->state_ = State::STANDBY;
            this->last_error_.clear();
            this->last_standby_ms_ = this->clock_();
        }
        else
        {
            this->state_ = State::FAILED;
            this->last_error_ = error.empty() ? "fpga enter standby failed" : error;
        }
        this->updated_at_ = NowIso();
        return;
    }

    std::string error;
    const bool enter_ok = this->runner_("enter", &error);
    if (!enter_ok)
    {
        std::lock_guard<std::mutex> lock(this->mut_);
        this->state_ = State::FAILED;
        this->last_error_ = error.empty() ? "fpga enter standby failed" : error;
        this->updated_at_ = NowIso();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(this->mut_);
        this->last_standby_ms_ = this->clock_();
        this->updated_at_ = NowIso();
    }
    const bool exit_ok = this->runner_("exit", &error);
    {
        std::lock_guard<std::mutex> lock(this->mut_);
        if (exit_ok)
        {
            this->state_ = State::RUNNING;
            this->last_error_.clear();
        }
        else
        {
            this->state_ = State::FAILED;
            this->last_error_ = error.empty() ? "fpga exit standby failed" : error;
        }
        this->updated_at_ = NowIso();
    }
}
