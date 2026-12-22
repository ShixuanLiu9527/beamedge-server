#ifndef BEAMEDGE_UPDATE_TOOL_FILE_UTILS_H
#define BEAMEDGE_UPDATE_TOOL_FILE_UTILS_H

#include <string>
#include "3rdparty/nlohmann/json.hpp"

namespace beamedge
{
    namespace update_tool
    {
        std::string ToLower(std::string value);
        std::string Trim(const std::string &value);
        bool IsRegularFile(const std::string &path);
        bool ReadFile(const std::string &path, std::string *content, std::string *error = nullptr);
        bool ReadJsonFile(const std::string &path, nlohmann::json *json_data, std::string *error);
        std::string GetStringField(const nlohmann::json &json_data, const char *key);
        bool WriteJsonFileAtomic(const std::string &path, const nlohmann::json &json_data, std::string *error);
    }
}

#endif
