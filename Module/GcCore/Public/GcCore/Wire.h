// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Parsers for the admin-chat lines the gc-conquest plugin sends: GCR1 reinforcement counts, GCS1 star levels, GCU1 revoked unlocks.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Kyber::GcCore
{
inline constexpr std::string_view kReinforcementPrefix = "GCR1|";
inline constexpr std::string_view kStarPrefix = "GCS1|";
inline constexpr std::string_view kUnlockPrefix = "GCU1|";

// Longest GCR1 line the client accepts (the plugin sends at most 180 characters).
inline constexpr size_t kReinforcementMaxLineLength = 512;

// Highest 0-based PlayerAbilityLevel a star card can be forced to.
inline constexpr int kMaxStarLevel = 3;

// One "kit:cur:start" entry.
struct ReinforcementCount
{
    std::string kit;
    int cur = 0;
    int start = 0;
};

// One "kit:L" entry: an unlock-mode kit that has not been bought.
struct ReinforcementLockMark
{
    std::string kit;
};

// One "kit:B<n>" entry: how many of the kit the team's bots may still spawn from their own pool.
struct ReinforcementBotCount
{
    std::string kit;
    int bots = 0;
};

// Every valid entry of one GCR1 line, in line order; malformed entries are skipped.
struct ReinforcementLine
{
    std::vector<ReinforcementCount> counts;
    std::vector<ReinforcementLockMark> lockMarks;
    std::vector<ReinforcementBotCount> botCounts;
};

// Parses a GCR1 line; nullopt when the line lacks the prefix or is longer than kReinforcementMaxLineLength.
std::optional<ReinforcementLine> ParseReinforcementLine(std::string_view line);

// Outcome of parsing a line that may carry one of the prefixed formats.
enum class LineStatus
{
    NotThisFormat,
    BadOp,
    BadGeneration,
    Malformed,
    Ok,
};

// Team levels from a GCS1 line; -1 means "keep the game's own level".
struct StarLevels
{
    int team1 = -1;
    int team2 = -1;
};

// Parses "GCS1|<team1>:<team2>" (sscanf "%d:%d"); Malformed when the prefix matches but two numbers do not follow.
LineStatus ParseStarLine(const std::string& line, StarLevels& out);

// Clamps a star level to -1..kMaxStarLevel, keeping any negative value as -1.
int ClampStarLevel(int level);

// A GCU1 line: "S" starts a new revoked set for a generation, "A" appends to the current one. A team digit after the op
// ("S1", "A2") tags the set for that team; untagged sets belong to whichever team the receiving player is on.
struct UnlockLine
{
    bool replace = false;
    int team = 0;
    uint32_t generation = 0;
    std::vector<uint32_t> bits;
};

// Parses "GCU1|<op>|<gen>|<bits>" with op S, A, S1, S2, A1 or A2; BadOp or BadGeneration when the prefix matches but the
// line does not.
LineStatus ParseUnlockLine(const std::string& line, UnlockLine& out);

// Parses a comma list of decimal unlock bit indices, skipping commas and spaces and stopping at any other character.
std::vector<uint32_t> ParseUnlockBits(const char* list);
} // namespace Kyber::GcCore
