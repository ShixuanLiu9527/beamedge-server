#include <ctime>
#include "3rdparty/nlohmann/json.hpp"
#include "file_utils.h"
#include "state_writer.h"

namespace
{
    std::string NowIso()
    {
        std::time_t now = std::time(nullptr);
        struct tm *tm_ptr = std::gmtime(&now);
        char buffer[32];
        if (tm_ptr == nullptr)
            return "";
        std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", tm_ptr);
        return buffer;
    }
}

bool beamedge::update_tool::WriteState(const std::string &file,
                                       const std::string &state,
                                       const std::string &root,
                                       const std::string &target_json,
                                       const std::string &message,
                                       const std::string &from_version_override,
                                       std::string *error)
{
    std::string from_version = from_version_override;
    std::string to_version;
    if (from_version.empty())
    {
        const std::string current_version_path = root + "/version.json";
        if (IsRegularFile(current_version_path))
        {
            nlohmann::json current_json;
            if (ReadJsonFile(current_version_path, &current_json, nullptr))
                from_version = GetStringField(current_json, "version");
        }
    }
    if (!target_json.empty() && IsRegularFile(target_json))
    {
        nlohmann::json target;
        if (ReadJsonFile(target_json, &target, nullptr))
            to_version = GetStringField(target, "version");
    }

    nlohmann::json state_json;
    state_json["state"] = state;
    state_json["from_version"] = from_version;
    state_json["to_version"] = to_version;
    state_json["message"] = Trim(message);
    state_json["updated_at"] = NowIso();

    return WriteJsonFileAtomic(file, state_json, error);
}
