#ifndef BEAMEDGE_UPDATE_TOOL_VERSION_INFO_H
#define BEAMEDGE_UPDATE_TOOL_VERSION_INFO_H

#include <string>

namespace beamedge
{
    namespace update_tool
    {
        struct Version
        {
            int major = 0;
            int minor = 0;
            int patch = 0;
        };

        struct VersionInfo
        {
            std::string version;
            std::string arch;
            std::string kernel_vermagic;
        };

        bool ParseVersion(const std::string &value, Version *version);
        std::string ReadVermagicFromKo(const std::string &path);
        bool LoadVersionInfo(const std::string &path,
                             VersionInfo *info,
                             bool require_all,
                             std::string *error);
    }
}

#endif
