#include <csignal>
#include <cstdio>
#include <stdexcept>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <unistd.h>
#include "asio.hpp"
#include "spdlog/spdlog.h"
#include "spdlog/sinks/stdout_color_sinks.h"
#include "3rdparty/nlohmann/json.hpp"
#include "server/update/update_manager.h"
#include "server/update/update_server.h"

namespace
{
    void PrintUsage(const char *program)
    {
        std::cout << "Usage: " << program << " [--root DIR]\n"
                  << "  --root DIR   beamedge runtime directory (default: current directory)\n"
                  << "  --help       show this help\n";
    }

    bool ReadJsonFile(const std::string &path, nlohmann::json *json_data, std::string *error)
    {
        std::ifstream file(path);
        if (!file.is_open())
        {
            if (error)
                *error = "cannot open " + path;
            return false;
        }
        try
        {
            file >> *json_data;
        }
        catch (const std::exception &e)
        {
            if (error)
                *error = "invalid json " + path + ": " + e.what();
            return false;
        }
        return json_data->is_object();
    }

    bool ReadStringOrUInt(const nlohmann::json &json_data,
                          const char *key,
                          std::string *value)
    {
        if (!json_data.contains(key))
            return false;
        if (json_data[key].is_string())
        {
            *value = json_data[key].get<std::string>();
            return true;
        }
        if (json_data[key].is_number_unsigned() || json_data[key].is_number_integer())
        {
            *value = std::to_string(json_data[key].get<long long>());
            return true;
        }
        return false;
    }

    bool ReadConfig(const std::string &root,
                    uint16_t *port,
                    std::string *token,
                    std::string *version,
                    std::string *error)
    {
        nlohmann::json server_config;
        if (!ReadJsonFile(root + "/configs/server_config.json", &server_config, error))
            return false;
        std::string port_text;
        if (!ReadStringOrUInt(server_config, "update-port", &port_text))
        {
            if (error)
                *error = "missing update-port in server_config.json";
            return false;
        }
        try
        {
            const unsigned long parsed = std::stoul(port_text);
            if (parsed == 0 || parsed > 65535)
                throw std::out_of_range("port");
            *port = static_cast<uint16_t>(parsed);
        }
        catch (...)
        {
            if (error)
                *error = "invalid update-port: " + port_text;
            return false;
        }
        if (!server_config.contains("update-token") || !server_config["update-token"].is_string())
        {
            if (error)
                *error = "missing update-token in server_config.json";
            return false;
        }
        *token = server_config["update-token"].get<std::string>();
        if (token->empty())
        {
            if (error)
                *error = "empty update-token in server_config.json";
            return false;
        }
        *version = "unknown";
        nlohmann::json version_json;
        std::string version_error;
        if (ReadJsonFile(root + "/version.json", &version_json, &version_error) &&
            version_json.contains("version") && version_json["version"].is_string())
        {
            *version = version_json["version"].get<std::string>();
        }
        return true;
    }

    void WritePidFile()
    {
        const char *path = "/run/beamedge-updater.pid";
        if (access("/run", W_OK) != 0)
            return;
        std::ofstream file(path, std::ios::trunc);
        if (file.is_open())
            file << getpid() << "\n";
    }

    void RemovePidFile()
    {
        std::remove("/run/beamedge-updater.pid");
    }
}

int main(int argc, char *argv[])
{
    std::string root = ".";
    if (argc == 2 && (std::string(argv[1]) == "--help" || std::string(argv[1]) == "-h"))
    {
        PrintUsage(argv[0]);
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--root")
    {
        PrintUsage(argv[0]);
        return 2;
    }
    if (argc == 3 && std::string(argv[1]) == "--root")
        root = argv[2];
    else if (argc != 1)
    {
        PrintUsage(argv[0]);
        return 2;
    }
    while (root.size() > 1 && root.back() == '/')
        root.pop_back();

    try
    {
        uint16_t port = 0;
        std::string token;
        std::string version;
        std::string error;
        if (!ReadConfig(root, &port, &token, &version, &error))
        {
            std::cerr << "[updater] " << error << std::endl;
            return 1;
        }
        auto logger = spdlog::stdout_color_mt("updater");
        logger->set_level(spdlog::level::info);
        logger->set_pattern("[%Y-%-m-%-dT%H:%M:%S.%e%z] [%l] %v");

        auto manager = std::make_shared<beamedge::update::UpdateManager>(root, token, port, version);
        beamedge::update::UpdateServer server(port, manager, logger);
        if (!server.Start(&error))
        {
            std::cerr << "[updater] update server start failed: " << error << std::endl;
            return 1;
        }
        WritePidFile();
        std::cout << "[updater] listening on port " << port << std::endl;

        asio::io_context signal_io;
        asio::signal_set signals(signal_io, SIGINT, SIGTERM);
        signals.async_wait([&server, &signal_io](const asio::error_code &, int)
                           {
                               server.Stop();
                               signal_io.stop(); });
        signal_io.run();
        server.Stop();
        RemovePidFile();
        return 0;
    }
    catch (const std::exception &e)
    {
        RemovePidFile();
        std::cerr << "[updater] " << e.what() << std::endl;
        return 1;
    }
}
