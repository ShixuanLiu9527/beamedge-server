#ifndef BEAMEDGE_UPDATE_TOOL_STATE_WRITER_H
#define BEAMEDGE_UPDATE_TOOL_STATE_WRITER_H

#include <string>

namespace beamedge
{
    namespace update_tool
    {
        bool WriteState(const std::string &file,
                        const std::string &state,
                        const std::string &root,
                        const std::string &target_json,
                        const std::string &message,
                        const std::string &from_version_override,
                        std::string *error);
    }
}

#endif
