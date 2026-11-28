// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// IOI bot progression rules: the IOI bot weapon table, trooper kit classes, and the per-team weapon tier decision.

#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace Kyber::GcCore
{
// One of the PlayerAbilityIdentifier entries in IOI's random bot weapon-equip blueprint.
struct IoiBotWeapon
{
    uint32_t abilityId;
    int trooperClass;           // 1=Assault, 2=Heavy, 3=Officer, 4=Specialist
    int gunTier;                // 1..4
    int attTier;                // 0..3
    uint32_t unmoddedAbilityId; // 0 if no unmodded AI ability exists for this gun in AllAbilities
    uint32_t tier2AttAbilityId; // 0 if none, or abilityId with attTier=2 (for Specialist Ion/Disruptor variants)
};

// Highest gun and attachment tiers; a negative team limit means unrestricted.
inline constexpr int kIoiMaxGunTier = 4;
inline constexpr int kIoiMaxAttachmentTier = 3;

// Most weapon candidates a random downgrade picks from, including "keep the Tier-0 default".
inline constexpr size_t kIoiMaxWeaponCandidates = 16;

// Every IOI bot weapon pickup, grouped by trooper class.
std::span<const IoiBotWeapon> IoiBotWeapons();

// The weapon entry for an ability id, or nullptr when it is not an IOI bot weapon pickup.
const IoiBotWeapon* FindIoiBotWeapon(uint32_t abilityId);

// Trooper class (0 when unknown) and the star card rank its kit variant needs.
struct IoiTrooperKitClass
{
    int trooperClass = 0;
    int requiredCardRank = 0;
};

// Classifies an IOI trooper AP kit by its gameplay Identifier, else by keywords in its lowercase asset name.
IoiTrooperKitClass ClassifyIoiTrooperKit(uint32_t gameplayId, const std::string& lowerName);

// What to do with one IOI bot weapon pickup under a team's tier limits.
struct IoiWeaponChoice
{
    enum class Kind
    {
        Keep,           // Equip abilityId unchanged.
        Replace,        // Equip abilityId (a lower-attachment version of the same gun).
        Block,          // Equip nothing; the bot keeps its Tier-0 default.
        PickCandidate,  // Equip candidates[seed % size]; 0 means keep the Tier-0 default.
    };
    Kind kind = Kind::Keep;
    uint32_t abilityId = 0;
    std::vector<uint32_t> candidates;
};

// Applies a team's gun tier and attachment tier limits (negative = unrestricted) to one weapon pickup.
IoiWeaponChoice ChooseIoiBotWeapon(uint32_t abilityId, int maxGunTier, int maxAttTier);
} // namespace Kyber::GcCore
