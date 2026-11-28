// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Server-side AI kit & IOI progression control: enforces GC bot reinforcement rules and IOI weapon/attachment/card limits.

#pragma once

#include <SDK/SDK.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace Kyber
{
namespace AiKitControl
{
// True when the IOI (Instant Online Improvements) mod is loaded in g_modLoader.
bool IsIoiModLoaded();

// Enables enforcement and sets per-team (Team1/Team2) permission for AI reinforcements.
void SetBotReinforcements(bool team1Allowed, bool team2Allowed, bool reset = false);

// Sets per-team permission for AI bots to pick heroes from AutoPlayerHeroes (default true).
void SetBotHeroesAllowed(bool team1Allowed, bool team2Allowed);

// Sets per-team progression limits (gunTier 0..4, attachmentTier 0..3, cardRank 0..3; -1 = unrestricted) for IOI bots.
void SetTeamProgressionLimits(int team1GunTier, int team1AttTier, int team1CardRank, int team2GunTier, int team2AttTier, int team2CardRank);

// Sets fallback trooper asset paths per team (Team1/Team2) used when WSTeamData has no AutoPlayerSoldiers.
void SetTeamFallbackKits(const std::string& team1Kit, const std::string& team2Kit);

// Kit and gameplay Identifiers of the kits in a team's bot lists (as loaded) that no player list of the team holds.
std::unordered_set<uint32_t> BotOnlyKitIds(int teamId);

// Kit and gameplay Identifiers of the kits in a team's player lists (troopers, reinforcements, heroes, vehicles).
std::unordered_set<uint32_t> PlayerKitIds(int teamId);

// Replaces the tracked live remaining quota map for one team (asset path -> remaining count).
void SetTeamKitQuotas(int teamId, std::unordered_map<std::string, int> quotas);

// Applies post-spawn IOI bot ability adjustments (e.g. downgrading Officer Squad Shield when cardRank < 2).
void OnBotSpawned(ServerPlayer* player);

// Clears per-match quotas and cached team state.
void Reset();

// Hook replacement for ServerGamePlayerExtent::SetSelectedCustomizationAsset (0x146881270).
void* SetSelectedCustomizationAssetHk(ServerGamePlayerExtent* inst, DataContainer* asset);

// Hook replacement for WSServerPlayerAbilityExtent::SetAbility (0x14199F370).
bool SetAbilityHk(WSServerPlayerAbilityExtent* inst, uint32_t abilityId, bool replacePassive);
} // namespace AiKitControl
} // namespace Kyber
