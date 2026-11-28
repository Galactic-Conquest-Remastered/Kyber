// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Reads the data files the app installs next to Kyber.dll.

#include <Misc/ModuleDataFile.h>

#include <Windows.h>
#include <fstream>
#include <sstream>

namespace Kyber
{
namespace ModuleDataFile
{
namespace
{
// Folder holding this module, with a trailing separator; empty when unknown.
std::wstring ModuleFolder()
{
    HMODULE self = nullptr;
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&ModuleFolder), &self) ||
        GetModuleFileNameW(self, path, MAX_PATH) == 0)
    {
        return {};
    }
    const std::wstring file(path);
    return file.substr(0, file.find_last_of(L"\\/") + 1);
}
} // namespace

std::vector<std::vector<std::string>> ReadRows(const wchar_t* name)
{
    std::vector<std::vector<std::string>> rows;
    const std::wstring folder = ModuleFolder();
    if (folder.empty())
    {
        return rows;
    }
    std::ifstream in(folder + name);
    std::string line;
    while (std::getline(in, line))
    {
        std::istringstream fields(line);
        std::vector<std::string> row;
        for (std::string field; fields >> field;)
        {
            row.push_back(field);
        }
        if (!row.empty() && row[0][0] != '#')
        {
            rows.push_back(std::move(row));
        }
    }
    return rows;
}
} // namespace ModuleDataFile
} // namespace Kyber
