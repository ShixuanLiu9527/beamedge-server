#include <cstdio>
#include "3rdparty/nlohmann/json.hpp"
#include "file_utils.h"
#include "package_ops.h"
#include "version_info.h"
#include "server/update/sha256.h"

namespace
{
    std::string JsonError(const std::string &error)
    {
        return error;
    }

    bool ValidatePackageArrayConfig(const nlohmann::json &json_data, std::string *error)
    {
        if (!json_data.is_object() || !json_data.contains("beam_forming_array") ||
            !json_data["beam_forming_array"].is_object())
        {
            if (error)
                *error = "package array_config.json must contain beam_forming_array object";
            return false;
        }
        const nlohmann::json &array_data = json_data["beam_forming_array"];
        if (!array_data.contains("format") || !array_data["format"].is_object() ||
            !array_data.contains("info") || !array_data["info"].is_object() ||
            !array_data.contains("array") || !array_data["array"].is_array())
        {
            if (error)
                *error = "package array_config.json must contain beam_forming_array.format, info and array";
            return false;
        }
        return true;
    }

    bool ValidateInstalledArrayGeometry(const nlohmann::json &json_data, std::string *error)
    {
        if (!json_data.is_object() || !json_data.contains("beam_forming_array") ||
            !json_data["beam_forming_array"].is_object() ||
            !json_data["beam_forming_array"].contains("array") ||
            !json_data["beam_forming_array"]["array"].is_array())
        {
            if (error)
                *error = "installed array_config.json must contain beam_forming_array.array";
            return false;
        }
        return true;
    }
}

bool beamedge::update_tool::VerifySha256(const std::string &file,
                                         const std::string &expected_sha,
                                         std::string *error)
{
    const std::string expected = ToLower(expected_sha);
    bool valid_hex = expected.size() == 64;
    if (valid_hex)
    {
        for (char c : expected)
        {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            {
                valid_hex = false;
                break;
            }
        }
    }
    if (!valid_hex)
    {
        if (error)
            *error = "invalid SHA-256: " + expected_sha;
        return false;
    }
    std::string actual;
    if (!beamedge::update::Sha256::HashFile(file, &actual))
    {
        if (error)
            *error = "cannot read file: " + file;
        return false;
    }
    if (actual != expected)
    {
        if (error)
            *error = "SHA-256 mismatch: expected " + expected + ", got " + actual;
        return false;
    }
    return true;
}

bool beamedge::update_tool::CompareHardwareConfig(const std::string &root,
                                                  const std::string &extracted,
                                                  bool force,
                                                  std::string *error)
{
    const std::string relative_path = "configs/hardware/fpga_config.json";
    const std::string installed_file = root + "/" + relative_path;
    const std::string target_file = extracted + "/beamedge/" + relative_path;
    if (!IsRegularFile(target_file))
    {
        if (error)
            *error = "package missing beamedge/" + relative_path;
        return false;
    }

    nlohmann::json target_json;
    std::string json_error;
    if (!ReadJsonFile(target_file, &target_json, &json_error))
    {
        if (error)
            *error = JsonError(json_error);
        return false;
    }
    if (force)
        return true;

    if (!IsRegularFile(installed_file))
    {
        if (error)
            *error = "installed hardware config missing: " + relative_path;
        return false;
    }
    nlohmann::json installed_json;
    if (!ReadJsonFile(installed_file, &installed_json, &json_error))
    {
        if (error)
            *error = JsonError(json_error);
        return false;
    }
    if (installed_json != target_json)
    {
        if (error)
            *error = "hardware config mismatch: " + relative_path;
        return false;
    }
    return true;
}

bool beamedge::update_tool::VerifyArrayConfig(const std::string &root,
                                              const std::string &extracted,
                                              std::string *error)
{
    const std::string package_file = extracted + "/beamedge/configs/array_config.json";
    if (!IsRegularFile(package_file))
    {
        if (error)
            *error = "package missing beamedge/configs/array_config.json";
        return false;
    }
    nlohmann::json package_json;
    std::string json_error;
    if (!ReadJsonFile(package_file, &package_json, &json_error))
    {
        if (error)
            *error = JsonError(json_error);
        return false;
    }
    if (!ValidatePackageArrayConfig(package_json, error))
        return false;

    const std::string installed_file = root + "/configs/array_config.json";
    if (IsRegularFile(installed_file))
    {
        nlohmann::json installed_json;
        if (!ReadJsonFile(installed_file, &installed_json, &json_error))
        {
            if (error)
                *error = JsonError(json_error);
            return false;
        }
        if (!ValidateInstalledArrayGeometry(installed_json, error))
            return false;
    }
    return true;
}

bool beamedge::update_tool::MergeArrayConfig(const std::string &installed_file,
                                             const std::string &package_file,
                                             const std::string &output_file,
                                             std::string *error)
{
    nlohmann::json package_json;
    std::string json_error;
    if (!ReadJsonFile(package_file, &package_json, &json_error))
    {
        if (error)
            *error = JsonError(json_error);
        return false;
    }
    if (!ValidatePackageArrayConfig(package_json, error))
        return false;

    if (!installed_file.empty() && IsRegularFile(installed_file))
    {
        nlohmann::json installed_json;
        if (!ReadJsonFile(installed_file, &installed_json, &json_error))
        {
            if (error)
                *error = JsonError(json_error);
            return false;
        }
        if (!ValidateInstalledArrayGeometry(installed_json, error))
            return false;
        package_json["beam_forming_array"]["array"] = installed_json["beam_forming_array"]["array"];
    }

    return WriteJsonFileAtomic(output_file, package_json, error);
}

bool beamedge::update_tool::VerifyPackage(const std::string &root,
                                          const std::string &extracted,
                                          bool force,
                                          std::string *error,
                                          std::string *from_version,
                                          std::string *to_version)
{
    VersionInfo target;
    std::string json_error;
    const std::string target_version_path = extracted + "/beamedge/version.json";
    if (!IsRegularFile(target_version_path))
    {
        if (error)
            *error = "package missing beamedge/version.json";
        return false;
    }
    if (!LoadVersionInfo(target_version_path, &target, true, &json_error))
    {
        if (error)
            *error = json_error;
        return false;
    }
    if (target.arch != "aarch64")
    {
        if (error)
            *error = "unsupported target arch: " + target.arch;
        return false;
    }

    VersionInfo current;
    current.version = "0.0.0";
    current.arch = "aarch64";
    const std::string current_version_path = root + "/version.json";
    if (IsRegularFile(current_version_path))
    {
        if (!LoadVersionInfo(current_version_path, &current, false, &json_error))
        {
            if (error)
                *error = json_error;
            return false;
        }
        if (current.arch.empty())
            current.arch = "aarch64";
    }
    if (current.kernel_vermagic.empty())
        current.kernel_vermagic = ReadVermagicFromKo(root + "/xdma.ko");

    if (!current.arch.empty() && target.arch != current.arch)
    {
        if (error)
            *error = "arch mismatch: installed " + current.arch + ", package " + target.arch;
        return false;
    }
    if (!current.kernel_vermagic.empty() && target.kernel_vermagic != current.kernel_vermagic)
    {
        if (error)
            *error = "kernel_vermagic mismatch: installed '" + current.kernel_vermagic +
                     "', package '" + target.kernel_vermagic + "'";
        return false;
    }

    if (!CompareHardwareConfig(root, extracted, force, error))
        return false;
    if (!VerifyArrayConfig(root, extracted, error))
        return false;

    if (from_version)
        *from_version = current.version;
    if (to_version)
        *to_version = target.version;
    return true;
}
