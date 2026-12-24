#include <iostream>
#include <string>
#include "arg_parser.h"
#include "cli.h"
#include "file_utils.h"
#include "package_ops.h"
#include "state_writer.h"
#include "version_info.h"

namespace
{
    void PrintTopUsage(std::ostream &out, const std::string &program)
    {
        out << "Usage:\n"
            << "  " << program << " verify-sha256 --file FILE --sha256 HASH\n"
            << "  " << program << " verify-package --root DIR --extracted DIR [--force]\n"
            << "  " << program << " merge-array-config --installed FILE --package FILE --output FILE\n"
            << "  " << program << " write-state --file FILE --state STATE --root DIR [--from-version VERSION] [--target-json FILE] --message TEXT\n"
            << "  " << program << " get-version --root DIR\n"
            << "  " << program << " get-port --root DIR\n"
            << "  " << program << " get-update-port --root DIR\n";
    }

    int PrepareParser(beamedge::cli::ArgParser &parser, int argc, char *argv[])
    {
        std::string error;
        if (!parser.Parse(argc, argv, 2, &error))
        {
            std::cerr << "ERROR: " << error << "\n";
            parser.PrintUsage(std::cerr);
            return 2;
        }
        if (parser.HelpRequested())
        {
            parser.PrintHelp(std::cout);
            return 0;
        }
        return -1;
    }

    int RunVerifySha256(int argc, char *argv[], const std::string &program)
    {
        beamedge::cli::ArgParser parser(program + " verify-sha256",
                                        "Verify the SHA-256 digest of a file.");
        parser.AddOption("file", 'f', "FILE", true, "File to hash");
        parser.AddOption("sha256", 0, "HASH", true, "Expected SHA-256 digest");
        const int prepared = PrepareParser(parser, argc, argv);
        if (prepared >= 0)
            return prepared;
        std::string error;
        if (!beamedge::update_tool::VerifySha256(parser.Get("file"), parser.Get("sha256"), &error))
        {
            std::cerr << "ERROR: " << error << "\n";
            return 1;
        }
        return 0;
    }

    int RunVerifyPackage(int argc, char *argv[], const std::string &program)
    {
        beamedge::cli::ArgParser parser(program + " verify-package",
                                        "Verify an extracted update package against the installed server.");
        parser.AddOption("root", 0, "DIR", true, "Installed beamedge root directory");
        parser.AddOption("extracted", 0, "DIR", true, "Directory containing the extracted package");
        parser.AddFlag("force", 0, "Skip hardware config equality check");
        const int prepared = PrepareParser(parser, argc, argv);
        if (prepared >= 0)
            return prepared;
        std::string error;
        std::string from_version;
        std::string to_version;
        if (!beamedge::update_tool::VerifyPackage(parser.Get("root"),
                                                  parser.Get("extracted"),
                                                  parser.Has("force"),
                                                  &error,
                                                  &from_version,
                                                  &to_version))
        {
            std::cerr << "ERROR: " << error << "\n";
            return 1;
        }
        std::cout << "package verified: " << from_version << " -> " << to_version
                  << (parser.Has("force") ? " (forced)" : "") << "\n";
        return 0;
    }

    int RunMergeArrayConfig(int argc, char *argv[], const std::string &program)
    {
        beamedge::cli::ArgParser parser(program + " merge-array-config",
                                        "Merge package array_config format/info with installed geometry array.");
        parser.AddOption("installed", 0, "FILE", false, "Installed array_config.json (optional)");
        parser.AddOption("package", 0, "FILE", true, "Package array_config.json");
        parser.AddOption("output", 0, "FILE", true, "Merged output file");
        const int prepared = PrepareParser(parser, argc, argv);
        if (prepared >= 0)
            return prepared;
        std::string error;
        if (!beamedge::update_tool::MergeArrayConfig(parser.Get("installed"),
                                                     parser.Get("package"),
                                                     parser.Get("output"),
                                                     &error))
        {
            std::cerr << "ERROR: " << error << "\n";
            return 1;
        }
        return 0;
    }

    int RunWriteState(int argc, char *argv[], const std::string &program)
    {
        beamedge::cli::ArgParser parser(program + " write-state",
                                        "Write update_state.json atomically.");
        parser.AddOption("file", 0, "FILE", true, "State file path");
        parser.AddOption("state", 0, "STATE", true, "Update state name");
        parser.AddOption("root", 0, "DIR", true, "Installed beamedge root directory");
        parser.AddOption("from-version", 0, "VERSION", false, "Override from_version");
        parser.AddOption("target-json", 0, "FILE", false, "Target version.json");
        parser.AddOption("message", 0, "TEXT", false, "Status message");
        const int prepared = PrepareParser(parser, argc, argv);
        if (prepared >= 0)
            return prepared;
        std::string error;
        if (!beamedge::update_tool::WriteState(parser.Get("file"),
                                               parser.Get("state"),
                                               parser.Get("root"),
                                               parser.Get("target-json"),
                                               parser.Get("message"),
                                               parser.Get("from-version"),
                                               &error))
        {
            std::cerr << "ERROR: " << error << "\n";
            return 1;
        }
        return 0;
    }

    int RunGetVersion(int argc, char *argv[], const std::string &program)
    {
        beamedge::cli::ArgParser parser(program + " get-version", "Print installed version.json version.");
        parser.AddOption("root", 0, "DIR", true, "Installed beamedge root directory");
        const int prepared = PrepareParser(parser, argc, argv);
        if (prepared >= 0)
            return prepared;
        const std::string version_path = parser.Get("root") + "/version.json";
        nlohmann::json version_json;
        std::string error;
        if (!beamedge::update_tool::ReadJsonFile(version_path, &version_json, &error))
        {
            std::cerr << "ERROR: " << error << "\n";
            return 1;
        }
        const std::string version = beamedge::update_tool::GetStringField(version_json, "version");
        if (version.empty())
        {
            std::cerr << "ERROR: missing version in " << version_path << "\n";
            return 1;
        }
        std::cout << version << "\n";
        return 0;
    }

    int RunGetPort(int argc, char *argv[], const std::string &program)
    {
        beamedge::cli::ArgParser parser(program + " get-port", "Print configured server control port.");
        parser.AddOption("root", 0, "DIR", true, "Installed beamedge root directory");
        const int prepared = PrepareParser(parser, argc, argv);
        if (prepared >= 0)
            return prepared;
        std::string port = "8080";
        const std::string config_path = parser.Get("root") + "/configs/server_config.json";
        if (beamedge::update_tool::IsRegularFile(config_path))
        {
            nlohmann::json config;
            if (beamedge::update_tool::ReadJsonFile(config_path, &config, nullptr) && config.is_object() &&
                config.contains("port"))
            {
                if (config["port"].is_string())
                    port = config["port"].get<std::string>();
                else if (config["port"].is_number_integer())
                    port = std::to_string(config["port"].get<int>());
            }
        }
        std::cout << port << "\n";
        return 0;
    }
}

int RunGetUpdatePort(int argc, char *argv[], const std::string &program)
{
    beamedge::cli::ArgParser parser(program + " get-update-port", "Print configured updater listen port.");
    parser.AddOption("root", 0, "DIR", true, "Installed beamedge root directory");
    const int prepared = PrepareParser(parser, argc, argv);
    if (prepared >= 0)
        return prepared;
    std::string port = "8081";
    const std::string config_path = parser.Get("root") + "/configs/server_config.json";
    if (beamedge::update_tool::IsRegularFile(config_path))
    {
        nlohmann::json config;
        if (beamedge::update_tool::ReadJsonFile(config_path, &config, nullptr) && config.is_object() &&
            config.contains("update-port"))
        {
            if (config["update-port"].is_string())
                port = config["update-port"].get<std::string>();
            else if (config["update-port"].is_number_integer())
                port = std::to_string(config["update-port"].get<int>());
        }
    }
    std::cout << port << "\n";
    return 0;
}

int beamedge::update_tool::RunCli(int argc, char *argv[])
{
    const std::string program = argc > 0 && argv[0] != nullptr ? argv[0] : "beamedge-update-tool";
    if (argc < 2)
    {
        PrintTopUsage(std::cerr, program);
        return 2;
    }
    const std::string command = argv[1];
    if (command == "-h" || command == "--help")
    {
        PrintTopUsage(std::cout, program);
        return 0;
    }
    if (command == "verify-sha256")
        return RunVerifySha256(argc, argv, program);
    if (command == "verify-package")
        return RunVerifyPackage(argc, argv, program);
    if (command == "merge-array-config")
        return RunMergeArrayConfig(argc, argv, program);
    if (command == "write-state")
        return RunWriteState(argc, argv, program);
    if (command == "get-version")
        return RunGetVersion(argc, argv, program);
    if (command == "get-port")
        return RunGetPort(argc, argv, program);
    if (command == "get-update-port")
        return RunGetUpdatePort(argc, argv, program);

    std::cerr << "ERROR: unknown command: " << command << "\n";
    PrintTopUsage(std::cerr, program);
    return 2;
}
