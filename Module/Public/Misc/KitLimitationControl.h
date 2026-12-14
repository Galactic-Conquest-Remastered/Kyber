// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Read access to the GC kit-limitation bridge's tracked reinforcement counts.

#pragma once

#include <Misc/ReinforcementLimits.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace Kyber
{
namespace KitLimitationControl
{
// Base-game per-kit alive limit and battle-point price read from ServerKitLimitationEntity.
struct KitLimitInfo
{
    int32_t max = 0;
    int32_t price = 0;
    int group = -1;
    bool bot = false; // The kit is only in the team's bot lists, so its limits count bots alone.
};

// One team's live server kit limits (keyed by requested kit asset path) and per-group alive caps.
struct TeamLimits
{
    std::unordered_map<std::string, KitLimitInfo> kits;
    std::unordered_map<int, int32_t> groups;
};

// Live server kit limits per team (1, 2).
using ServerLimitsSnapshot = std::unordered_map<int, TeamLimits>;

// Current and starting count for a KitLimitation kit id (CharacterId); false when GCR1 does not track it.
bool CountFor(uint32_t kitId, int& cur, int& start);

// What the team's bots may still spawn of a kit id from their own pool; false when GCR1 sends no bot count for it.
bool BotsFor(uint32_t kitId, int& bots);

// Unlock-mode mark for a kit id; Count when GCR1 sent no "L" mark for it.
ReinforcementLimits::Mode ModeFor(uint32_t kitId);

// Records a kit id shown on this player's spawn screen. The client lock treats those kits (and kits GCR1 counts) as the
// ones this player can pick, so a lock never takes one of them with it through a shared input.
void NoteSpawnCard(uint32_t kitId);

// Returns live base-game limits for the requested kit asset paths from each team's ServerKitLimitationEntity.
ServerLimitsSnapshot SnapshotServerLimits(const std::vector<std::string>& assetPaths);

// Sets one team's bot caps: kitCaps gives each bot kit's alive max, groupCaps the alive max of the group holding that
// kit, and pricePercents the percent of its own battle-point price a bot kit costs (kits left out keep their price).
// Only rows of kits that are in the team's bot lists alone are written (groups only when every row is), so human
// limits never change. Written into the server entity's own limit copy, which the bot spawn check reads.
void SetBotLimits(
    int teamId,
    const std::unordered_map<std::string, int>& kitCaps,
    const std::unordered_map<std::string, int>& groupCaps,
    const std::unordered_map<std::string, int>& pricePercents);
} // namespace KitLimitationControl
} // namespace Kyber
