#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "server/update/fpga_standby_manager.h"

static int g_failures = 0;

#define CHECK(condition)                                                         \
    do                                                                           \
    {                                                                            \
        if (!(condition))                                                        \
        {                                                                        \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << " " #condition << std::endl; \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

namespace
{
    bool WaitForState(beamedge::update::FpgaStandbyManager &manager,
                      const std::string &expected,
                      int timeout_ms = 3000)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline)
        {
            const auto status = manager.Status();
            if (status.ok && status.params.value("state", "") == expected)
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return false;
    }

    int QuotedInt(const beamedge::net::ControlResult &result, const char *key)
    {
        if (!result.params.contains(key) || !result.params[key].is_string())
            return -1;
        try
        {
            return std::stoi(result.params[key].get<std::string>());
        }
        catch (...)
        {
            return -1;
        }
    }
}

int main()
{
    setenv("BEAMEDGE_FPGA_POWER_LED", "/nonexistent/beamedge-fpga-power-test/brightness", 1);

    int64_t now_ms = 1000000;
    std::mutex call_mutex;
    std::vector<std::string> calls;
    std::string fail_action;
    auto runner = [&](const std::string &action, std::string *error) -> bool
    {
        std::lock_guard<std::mutex> lock(call_mutex);
        calls.push_back(action);
        if (!fail_action.empty() && action == fail_action)
        {
            if (error != nullptr)
                *error = "simulated " + action + " failure";
            return false;
        }
        return true;
    };
    auto count_calls = [&](const std::string &action) -> int
    {
        std::lock_guard<std::mutex> lock(call_mutex);
        int count = 0;
        for (const auto &entry : calls)
        {
            if (entry == action)
                ++count;
        }
        return count;
    };

    beamedge::update::FpgaStandbyManager manager(
        "/tmp/beamedge-fpga-power-test",
        beamedge::update::FpgaStandbyManager::MIN_INTERVAL_MS,
        runner,
        [&]()
        { return now_ms; });
    std::string error;
    CHECK(manager.Start(&error));
    CHECK(manager.MinIntervalSec() == 60);

    {
        const auto status = manager.Status();
        CHECK(status.ok);
        CHECK(status.params.value("state", "") == "running");
        CHECK(status.params.value("min_interval_sec", "") == "60");
        CHECK(status.params.value("next_standby_allowed_in_sec", "") == "0");
        CHECK(status.params.value("gpio", "") == "unknown");
    }

    {
        const auto result = manager.RequestExitStandby();
        CHECK(result.ok);
        CHECK(result.params.value("state", "") == "running");
        CHECK(count_calls("exit") == 0);
    }

    {
        const auto result = manager.RequestEnterStandby();
        CHECK(result.ok);
        CHECK(result.params.value("state", "") == "entering_standby");
        CHECK(WaitForState(manager, "standby"));
        CHECK(count_calls("enter") == 1);
        const auto status = manager.Status();
        CHECK(status.params.value("next_standby_allowed_in_sec", "") == "60");
    }

    /* Exiting standby is not rate limited; only a new standby entry is. */
    {
        const auto result = manager.RequestExitStandby();
        CHECK(result.ok);
        CHECK(result.params.value("state", "") == "exiting_standby");
        CHECK(WaitForState(manager, "running"));
        CHECK(count_calls("exit") == 1);
    }

    {
        const auto result = manager.RequestEnterStandby();
        CHECK(!result.ok);
        CHECK(result.error == static_cast<int>(beamedge::net::ControlError::BUSY));
        CHECK(result.info.find("minimum standby interval") != std::string::npos);
        CHECK(QuotedInt(result, "retry_after_sec") == 60);
        CHECK(count_calls("enter") == 1);
    }

    now_ms += 30000;
    {
        const auto result = manager.RequestRestartFpga();
        CHECK(!result.ok);
        CHECK(result.error == static_cast<int>(beamedge::net::ControlError::BUSY));
        CHECK(QuotedInt(result, "retry_after_sec") == 30);
        CHECK(count_calls("enter") == 1);
        CHECK(count_calls("exit") == 1);
    }

    now_ms += 30000;
    {
        const auto result = manager.RequestRestartFpga();
        CHECK(result.ok);
        CHECK(WaitForState(manager, "running"));
        CHECK(count_calls("enter") == 2);
        CHECK(count_calls("exit") == 2);
    }

    {
        const auto result = manager.RequestRestartFpga();
        CHECK(!result.ok);
        CHECK(result.error == static_cast<int>(beamedge::net::ControlError::BUSY));
        CHECK(QuotedInt(result, "retry_after_sec") == 60);
    }

    manager.Stop();

    /* A failing exit-script leaves the manager in error with the detail reported. */
    {
        int64_t now2 = 2000000;
        std::string fail_exit = "exit";
        auto runner2 = [&](const std::string &action, std::string *error_out) -> bool
        {
            if (action == fail_exit)
            {
                if (error_out != nullptr)
                    *error_out = "simulated exit failure";
                return false;
            }
            return true;
        };
        beamedge::update::FpgaStandbyManager failing(
            "/tmp/beamedge-fpga-power-test",
            1000,
            runner2,
            [&]()
            { return now2; });
        CHECK(failing.MinIntervalSec() == 60);
        CHECK(failing.Start(&error));
        CHECK(failing.RequestEnterStandby().ok);
        CHECK(WaitForState(failing, "standby"));
        now2 += 60000;
        CHECK(failing.RequestExitStandby().ok);
        CHECK(WaitForState(failing, "error"));
        const auto status = failing.Status();
        CHECK(status.params.value("last_error", "") == "simulated exit failure");
        failing.Stop();
    }

    if (g_failures == 0)
    {
        std::cout << "all fpga standby tests passed." << std::endl;
        return 0;
    }
    std::cerr << g_failures << " test(s) failed." << std::endl;
    return 1;
}
