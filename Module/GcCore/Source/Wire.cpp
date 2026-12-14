// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Parsers for the GCR1, GCS1, and GCU1 admin-chat lines.

#include <GcCore/Wire.h>

#include <cstdio>
#include <cstdlib>

namespace Kyber::GcCore
{
namespace
{
// Parses a non-negative integer of at most 9 digits; false on empty input, any non-digit, or more digits.
bool ParseCount(std::string_view text, int& out)
{
    if (text.empty() || text.size() > 9)
    {
        return false;
    }
    int value = 0;
    for (char c : text)
    {
        if (c < '0' || c > '9')
        {
            return false;
        }
        value = value * 10 + (c - '0');
    }
    out = value;
    return true;
}

// Splits "<kit>:<cur>:<start>" at the last two colons (kit names may contain colons).
bool ParseCountEntry(std::string_view entry, ReinforcementCount& out)
{
    const size_t lastColon = entry.rfind(':');
    if (lastColon == std::string_view::npos || lastColon == 0)
    {
        return false;
    }
    const size_t prevColon = entry.rfind(':', lastColon - 1);
    if (prevColon == std::string_view::npos || prevColon == 0)
    {
        return false;
    }
    int cur = 0;
    int start = 0;
    if (!ParseCount(entry.substr(prevColon + 1, lastColon - prevColon - 1), cur) || !ParseCount(entry.substr(lastColon + 1), start))
    {
        return false;
    }
    out.kit = std::string(entry.substr(0, prevColon));
    out.cur = cur;
    out.start = start;
    return true;
}

// Splits "<kit>:L" where kit has no colon of its own.
bool ParseLockMark(std::string_view entry, ReinforcementLockMark& out)
{
    const size_t colon = entry.rfind(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 2 != entry.size() || entry.rfind(':', colon - 1) != std::string_view::npos)
    {
        return false;
    }
    if (entry[colon + 1] != 'L')
    {
        return false;
    }
    out.kit = std::string(entry.substr(0, colon));
    return true;
}

// Splits "<kit>:B<bots>" at the last colon (kit names may contain colons).
bool ParseBotCount(std::string_view entry, ReinforcementBotCount& out)
{
    const size_t colon = entry.rfind(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 >= entry.size() || entry[colon + 1] != 'B')
    {
        return false;
    }
    int bots = 0;
    if (!ParseCount(entry.substr(colon + 2), bots))
    {
        return false;
    }
    out.kit = std::string(entry.substr(0, colon));
    out.bots = bots;
    return true;
}
} // namespace

std::optional<ReinforcementLine> ParseReinforcementLine(std::string_view line)
{
    if (line.size() > kReinforcementMaxLineLength || line.substr(0, kReinforcementPrefix.size()) != kReinforcementPrefix)
    {
        return std::nullopt;
    }
    ReinforcementLine parsed;
    size_t pos = kReinforcementPrefix.size();
    while (pos <= line.size())
    {
        size_t end = line.find('|', pos);
        if (end == std::string_view::npos)
        {
            end = line.size();
        }
        if (end > pos)
        {
            const std::string_view text = line.substr(pos, end - pos);
            ReinforcementCount count;
            ReinforcementLockMark mark;
            ReinforcementBotCount bots;
            if (ParseCountEntry(text, count))
            {
                parsed.counts.push_back(std::move(count));
            }
            else if (ParseLockMark(text, mark))
            {
                parsed.lockMarks.push_back(std::move(mark));
            }
            else if (ParseBotCount(text, bots))
            {
                parsed.botCounts.push_back(std::move(bots));
            }
        }
        pos = end + 1;
    }
    return parsed;
}

LineStatus ParseStarLine(const std::string& line, StarLevels& out)
{
    if (line.rfind(kStarPrefix.data(), 0, kStarPrefix.size()) != 0)
    {
        return LineStatus::NotThisFormat;
    }
    int team1 = -1;
    int team2 = -1;
    if (std::sscanf(line.c_str() + kStarPrefix.size(), "%d:%d", &team1, &team2) != 2)
    {
        return LineStatus::Malformed;
    }
    out.team1 = team1;
    out.team2 = team2;
    return LineStatus::Ok;
}

int ClampStarLevel(int level)
{
    return level < 0 ? -1 : (level > kMaxStarLevel ? kMaxStarLevel : level);
}

std::vector<uint32_t> ParseUnlockBits(const char* list)
{
    std::vector<uint32_t> bits;
    if (list == nullptr)
    {
        return bits;
    }
    const char* p = list;
    while (*p != 0)
    {
        while (*p == ',' || *p == ' ')
        {
            p++;
        }
        if (*p < '0' || *p > '9')
        {
            break;
        }
        uint32_t value = 0;
        while (*p >= '0' && *p <= '9')
        {
            value = value * 10 + static_cast<uint32_t>(*p - '0');
            p++;
        }
        bits.push_back(value);
    }
    return bits;
}

LineStatus ParseUnlockLine(const std::string& line, UnlockLine& out)
{
    if (line.rfind(kUnlockPrefix.data(), 0, kUnlockPrefix.size()) != 0)
    {
        return LineStatus::NotThisFormat;
    }
    const char* rest = line.c_str() + kUnlockPrefix.size();
    const char op = rest[0];
    const int team = rest[1] == '1' || rest[1] == '2' ? rest[1] - '0' : 0;
    const char* afterOp = rest + (team != 0 ? 2 : 1);
    if ((op != 'S' && op != 'A') || *afterOp != '|')
    {
        return LineStatus::BadOp;
    }
    char* afterGeneration = nullptr;
    const unsigned long generation = std::strtoul(afterOp + 1, &afterGeneration, 10);
    if (afterGeneration == nullptr || afterGeneration == afterOp + 1 || *afterGeneration != '|')
    {
        return LineStatus::BadGeneration;
    }
    out.replace = op == 'S';
    out.team = team;
    out.generation = static_cast<uint32_t>(generation);
    out.bits = ParseUnlockBits(afterGeneration + 1);
    return LineStatus::Ok;
}
} // namespace Kyber::GcCore
