#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include "file_utils.h"

std::string beamedge::update_tool::ToLower(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c)
                   { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string beamedge::update_tool::Trim(const std::string &value)
{
    const size_t begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        return "";
    const size_t end = value.find_last_not_of(" \t\r\n");
    return value.substr(begin, end - begin + 1);
}

bool beamedge::update_tool::IsRegularFile(const std::string &path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool beamedge::update_tool::ReadFile(const std::string &path, std::string *content, std::string *error)
{
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open())
    {
        if (error)
            *error = "cannot open " + path;
        return false;
    }
    std::ostringstream stream;
    stream << file.rdbuf();
    *content = stream.str();
    return true;
}

bool beamedge::update_tool::ReadJsonFile(const std::string &path, nlohmann::json *json_data, std::string *error)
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
    return true;
}

std::string beamedge::update_tool::GetStringField(const nlohmann::json &json_data, const char *key)
{
    if (!json_data.is_object() || !json_data.contains(key) || !json_data[key].is_string())
        return "";
    return json_data[key].get<std::string>();
}

bool beamedge::update_tool::WriteJsonFileAtomic(const std::string &path,
                                                const nlohmann::json &json_data,
                                                std::string *error)
{
    const std::string tmp = path + ".tmp";
    std::ofstream out(tmp, std::ios::trunc);
    if (!out.is_open())
    {
        if (error)
            *error = "cannot write file: " + path;
        return false;
    }
    out << json_data.dump(4) << "\n";
    out.close();
    if (!out)
    {
        std::remove(tmp.c_str());
        if (error)
            *error = "failed to write file: " + path;
        return false;
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0)
    {
        std::remove(tmp.c_str());
        if (error)
            *error = "failed to replace file: " + path;
        return false;
    }
    return true;
}
