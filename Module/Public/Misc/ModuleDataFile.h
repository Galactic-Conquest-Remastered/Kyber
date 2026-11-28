// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

#pragma once

// Data files shipped next to Kyber.dll (kit ids, unlock bits), read once at first use.

#include <string>
#include <vector>

namespace Kyber
{
namespace ModuleDataFile
{
// Whitespace-separated fields of every non-empty, non-'#' line of <Kyber.dll folder>\<name>; empty when the file is missing.
std::vector<std::vector<std::string>> ReadRows(const wchar_t* name);
} // namespace ModuleDataFile
} // namespace Kyber
