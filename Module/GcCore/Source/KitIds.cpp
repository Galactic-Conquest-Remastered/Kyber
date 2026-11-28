// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Kit identifier normalization and matching.

#include <GcCore/KitIds.h>

#include <algorithm>
#include <cctype>
#include <cstring>

namespace Kyber::GcCore
{
namespace
{
// ASCII lowercase copy.
std::string Lower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// True when text ends with suffix.
bool EndsWith(const std::string& text, const std::string& suffix)
{
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}
} // namespace

std::string KitShortName(const std::string& kit)
{
    const size_t slash = kit.rfind('/');
    return slash == std::string::npos ? kit : kit.substr(slash + 1);
}

bool KitPathsMatch(const std::string& left, const std::string& right)
{
    if (left.empty() || right.empty())
    {
        return false;
    }
    if (Lower(left) == Lower(right))
    {
        return true;
    }
    const std::string leftName = Lower(KitShortName(left));
    const std::string rightName = Lower(KitShortName(right));
    if (leftName == rightName)
    {
        return true;
    }
    return leftName.size() >= 4 && rightName.size() >= 4 && (EndsWith(leftName, rightName) || EndsWith(rightName, leftName));
}

std::string NormalizeKitId(const std::string& text)
{
    std::string raw = text;
    const size_t slash = raw.find_last_of("/\\");
    if (slash != std::string::npos)
    {
        raw = raw.substr(slash + 1);
    }
    std::string out;
    for (unsigned char c : raw)
    {
        if (std::isalnum(c))
        {
            out += static_cast<char>(std::toupper(c));
        }
    }
    const char* prefixes[] = { "KITSPECIAL", "KITHERO", "KITVEHICLE", "KIT" };
    for (const char* prefix : prefixes)
    {
        const size_t n = std::strlen(prefix);
        if (out.compare(0, n, prefix) == 0)
        {
            out = out.substr(n);
            break;
        }
    }
    return out;
}

std::string StripFactionPrefix(const std::string& normalized)
{
    const char* prefixes[] = { "REBEL", "IMPERIAL", "EMPIRE", "CLONE", "FIRSTORDER", "RESISTENCE", "RESISTANCE", "REPUBLIC",
                               "SEPARATIST", "CIS" };
    for (const char* prefix : prefixes)
    {
        const size_t n = std::strlen(prefix);
        if (normalized.size() > n + 2 && normalized.compare(0, n, prefix) == 0)
        {
            return normalized.substr(n);
        }
    }
    return normalized;
}

bool KitIdsMatch(const std::string& left, const std::string& right)
{
    const std::string a = NormalizeKitId(left);
    const std::string b = NormalizeKitId(right);
    if (a.size() < 3 || b.size() < 3)
    {
        return false;
    }
    if (a == b)
    {
        return true;
    }
    const std::string as = StripFactionPrefix(a);
    const std::string bs = StripFactionPrefix(b);
    return as == bs || a == bs || as == b;
}

std::string CompactKitTokens(const std::string& text)
{
    return Lower(NormalizeKitId(text));
}

bool IsNoiseSettingId(const std::string& token)
{
    const std::string n = NormalizeKitId(token);
    const char* noise[] = { "TIMEOFDAY", "SQUADSPAWN", "SPAWNWAVE", "FLAGSPAWN", "GLOBALCAPTURE", "GLOBALOBJECTIVE",
                            "GLOBALBOMB", "INTERACTTIME", "DETONATETIME", "BOMBTIMER", "HACKINGINTERACT",
                            "PLANETARYMISSIONS", "MODE1", "MODE5", "MODE9", "MODEDEFEND", "SPACEBATTLE", "HEROESVERSUS",
                            "SQUADSPAWNENABLED", "SPAWNWAVEENABLED", "FLAGSPAWNENABLED" };
    for (const char* item : noise)
    {
        if (n.find(item) != std::string::npos)
        {
            return true;
        }
    }
    return n == "GLOBAL" || n == "BLAST";
}
} // namespace Kyber::GcCore
