#include <cctype>
#include <cstdio>
#include "file_utils.h"
#include "version_info.h"

bool beamedge::update_tool::ParseVersion(const std::string &value, Version *version)
{
    if (version == nullptr)
        return false;
    int major = 0, minor = 0, patch = 0;
    char extra = 0;
    if (std::sscanf(value.c_str(), "%d.%d.%d%c", &major, &minor, &patch, &extra) != 3)
        return false;
    if (major < 0 || minor < 0 || patch < 0)
        return false;
    version->major = major;
    version->minor = minor;
    version->patch = patch;
    return true;
}

std::string beamedge::update_tool::ReadVermagicFromKo(const std::string &path)
{
    std::string content;
    if (!ReadFile(path, &content))
        return "";
    const std::string needle = "vermagic=";
    size_t pos = 0;
    while ((pos = content.find(needle, pos)) != std::string::npos)
    {
        const size_t start = pos + needle.size();
        if (start < content.size() && std::isdigit(static_cast<unsigned char>(content[start])))
        {
            size_t end = start;
            while (end < content.size() &&
                   content[end] != '\0' && content[end] != '\n' && content[end] != '\r')
                end++;
            return Trim(content.substr(start, end - start));
        }
        pos = start;
    }
    return "";
}

bool beamedge::update_tool::LoadVersionInfo(const std::string &path,
                                            VersionInfo *info,
                                            bool require_all,
                                            std::string *error)
{
    nlohmann::json json_data;
    if (!ReadJsonFile(path, &json_data, error))
        return false;
    if (!json_data.is_object())
    {
        if (error)
            *error = "version.json must be an object: " + path;
        return false;
    }
    info->version = GetStringField(json_data, "version");
    info->arch = GetStringField(json_data, "arch");
    info->kernel_vermagic = GetStringField(json_data, "kernel_vermagic");

    Version parsed;
    if (!ParseVersion(info->version, &parsed))
    {
        if (error)
            *error = "invalid version in " + path + ": '" + info->version + "'";
        return false;
    }
    if (require_all && info->arch.empty())
    {
        if (error)
            *error = "missing arch in " + path;
        return false;
    }
    return true;
}
