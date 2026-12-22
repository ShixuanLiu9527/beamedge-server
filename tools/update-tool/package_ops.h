#ifndef BEAMEDGE_UPDATE_TOOL_PACKAGE_OPS_H
#define BEAMEDGE_UPDATE_TOOL_PACKAGE_OPS_H

#include <string>

namespace beamedge
{
    namespace update_tool
    {
        bool VerifySha256(const std::string &file, const std::string &expected_sha, std::string *error);

        bool CompareHardwareConfig(const std::string &root,
                                   const std::string &extracted,
                                   bool force,
                                   std::string *error);
        bool VerifyArrayConfig(const std::string &root, const std::string &extracted, std::string *error);
        bool MergeArrayConfig(const std::string &installed_file,
                              const std::string &package_file,
                              const std::string &output_file,
                              std::string *error);

        bool VerifyPackage(const std::string &root,
                           const std::string &extracted,
                           bool force,
                           std::string *error,
                           std::string *from_version = nullptr,
                           std::string *to_version = nullptr);
    }
}

#endif
