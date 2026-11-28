// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Server-side AI kit & IOI progression control: enforces GC bot reinforcement rules and IOI weapon/attachment/card limits.

#define _WINSOCKAPI_
#include <Entity/NativeEntityManager.h>

#include <Base/Log.h>
#include <GcCore/IoiProgression.h>
#include <GcCore/KitIds.h>
#include <Hook/HookManager.h>
#include <Misc/AiKitControl.h>
#include <Misc/Diagnostics/TickStats.h>
#include <Misc/KitLimitationControl.h>
#include <Misc/ReflectDump.h>
#include <Misc/ReinforcementLimits.h>
#include <ModLoader/ModLoader.h>
#include <SDK/Funcs.h>
#include <SDK/SDK.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Kyber
{
namespace
{
using namespace Reflect;

constexpr int kTeamSlotCount = 3; // Index 1 = Team1, Index 2 = Team2.
constexpr int kMaxAllowedSampleLogs = 24;
constexpr int kMaxWeaponSampleLogs = 32;

// IOI officer base Blaster Turret ability identifier used when Squad Shield (Rank 2) is locked.
constexpr uint32_t kIoiOfficerBlasterTurretApId = 3592681829u;
constexpr uint32_t kIoiOfficerShieldGameplayId = 777255945u;

struct CachedAssetInfo
{
    std::string name;
    std::string lower;
    uint32_t kitId = 0;
    uint32_t gpId = 0;
    bool isVehicleType = false;
};

struct TeamKitCache
{
    const DataContainer* teamData = nullptr;
    std::vector<DataContainer*> trooperSubstitutes;
    std::unordered_set<const DataContainer*> trooperPtrs;
    std::unordered_set<std::string> trooperNames;
    std::unordered_set<const DataContainer*> specialPtrs;
    std::unordered_set<std::string> specialNames;

    void Clear()
    {
        teamData = nullptr;
        trooperSubstitutes.clear();
        trooperPtrs.clear();
        trooperNames.clear();
        specialPtrs.clear();
        specialNames.clear();
    }
};

std::recursive_mutex s_mutex;
std::atomic<bool> s_enabled{ false };
std::atomic<bool> s_teamAllowed[kTeamSlotCount]{ false, false, false };
std::atomic<bool> s_teamHeroesAllowed[kTeamSlotCount]{ true, true, true };
std::atomic<int> s_teamGunTier[kTeamSlotCount]{ -1, -1, -1 };
std::atomic<int> s_teamAttTier[kTeamSlotCount]{ -1, -1, -1 };
std::atomic<int> s_teamCardRank[kTeamSlotCount]{ -1, -1, -1 };
std::atomic<uint32_t> s_trooperPickCounter[kTeamSlotCount]{ 0, 0, 0 };
std::atomic<uint32_t> s_weaponPickCounter[kTeamSlotCount]{ 0, 0, 0 };
std::atomic<int> s_sampleLogCount{ 0 };
std::atomic<int> s_weaponSampleLogCount{ 0 };
std::atomic<int> s_ioiDetectedCache{ -1 }; // -1 = unchecked, 0 = absent, 1 = loaded

std::string s_fallbackKitPaths[kTeamSlotCount];
DataContainer* s_teamData[kTeamSlotCount]{ nullptr, nullptr, nullptr };
DataContainer* s_lastTrooperAsset[kTeamSlotCount]{ nullptr, nullptr, nullptr };
std::unordered_map<std::string, int> s_teamQuotas[kTeamSlotCount];
std::unordered_map<const DataContainer*, CachedAssetInfo> s_assetCache;
TeamKitCache s_teamKitCache[kTeamSlotCount];

// Lowercases an ASCII string for case-insensitive kit path matching.
std::string ToLower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// TypeInfo stored in an object's header, or nullptr if unreadable.
const TypeInfo* SafeObjectType(const void* object)
{
    const TypeInfo* type = nullptr;
    if (object == nullptr || !SafeRead(static_cast<const uint8_t*>(object) + sizeof(void*), &type, sizeof(type)))
    {
        return nullptr;
    }
    return ReadableType(type) ? type : nullptr;
}

// Reads Asset.Name on a DataContainer, returning empty string on failure.
std::string AssetName(const DataContainer* asset)
{
    const TypeInfo* type = SafeObjectType(asset);
    const FieldInfoData* field = type != nullptr ? FindField(type, "Name") : nullptr;
    const char* name = nullptr;
    if (field == nullptr || !SafeRead(reinterpret_cast<const uint8_t*>(asset) + field->fieldOffset, &name, sizeof(name)) || name == nullptr)
    {
        return "";
    }
    return ReadCString(name);
}

// Collects non-null DataContainer pointers from a WSTeamData kit list field (AutoPlayerSoldiers, Heroes, etc.).
void ReadKitList(const DataContainer* teamData, const char* fieldName, std::vector<DataContainer*>& outKits)
{
    if (teamData == nullptr)
    {
        return;
    }
    const TypeInfo* teamType = SafeObjectType(teamData);
    if (teamType == nullptr)
    {
        return;
    }
    DataContainer* listObj = ReadPointerField(teamData, teamType, fieldName);
    if (listObj == nullptr)
    {
        return;
    }
    const TypeInfo* listType = SafeObjectType(listObj);
    const FieldInfoData* kitsField = listType != nullptr ? FindField(listType, "Kits") : nullptr;
    if (kitsField == nullptr)
    {
        return;
    }
    const uint8_t* rawData = nullptr;
    uint32_t count = 0;
    if (!ReadArray(reinterpret_cast<const uint8_t*>(listObj) + kitsField->fieldOffset, rawData, count) || rawData == nullptr || count > 256)
    {
        return;
    }
    for (uint32_t i = 0; i < count; ++i)
    {
        DataContainer* kit = nullptr;
        if (SafeRead(rawData + i * sizeof(void*), &kit, sizeof(kit)) && kit != nullptr)
        {
            outKits.push_back(kit);
        }
    }
}

// Returns cached asset metadata (name, lowercase name, kit/gameplay Identifiers), resolving once per DataContainer*.
const CachedAssetInfo& GetAssetInfo(const DataContainer* asset)
{
    auto hit = s_assetCache.find(asset);
    if (hit != s_assetCache.end())
    {
        return hit->second;
    }
    CachedAssetInfo info;
    info.name = AssetName(asset);
    info.lower = ToLower(info.name);
    const TypeInfo* assetType = SafeObjectType(asset);
    if (assetType != nullptr)
    {
        const char* typeName = TypeName(assetType);
        info.isVehicleType = (typeName != nullptr && std::strstr(typeName, "Vehicle") != nullptr);
        ReadU32(asset, assetType, "Identifier", info.kitId);
        DataContainer* gameplay = ReadPointerField(asset, assetType, "Gameplay");
        const TypeInfo* gpType = SafeObjectType(gameplay);
        if (gameplay != nullptr && gpType != nullptr)
        {
            ReadU32(gameplay, gpType, "Identifier", info.gpId);
        }
    }
    return s_assetCache.emplace(asset, std::move(info)).first->second;
}

// Populates cached kit pointer/name sets and substitute list for one team once per WSTeamData.
const TeamKitCache& EnsureTeamKitCache(int teamId)
{
    TeamKitCache& cache = s_teamKitCache[teamId];
    const DataContainer* teamData = s_teamData[teamId];
    if (cache.teamData == teamData)
    {
        return cache;
    }
    cache.Clear();
    cache.teamData = teamData;
    if (teamData == nullptr)
    {
        return cache;
    }

    std::vector<DataContainer*> apSoldiers;
    ReadKitList(teamData, "AutoPlayerSoldiers", apSoldiers);
    std::vector<DataContainer*> soldiers;
    ReadKitList(teamData, "Soldiers", soldiers);
    cache.trooperSubstitutes = !apSoldiers.empty() ? apSoldiers : soldiers;

    auto record = [&](const std::vector<DataContainer*>& kits, std::unordered_set<const DataContainer*>& ptrs, std::unordered_set<std::string>& names) {
        for (const DataContainer* k : kits)
        {
            ptrs.insert(k);
            const std::string& lower = GetAssetInfo(k).lower;
            if (!lower.empty())
            {
                names.insert(lower);
            }
        }
    };

    record(apSoldiers, cache.trooperPtrs, cache.trooperNames);
    record(soldiers, cache.trooperPtrs, cache.trooperNames);

    static const char* const kSpecialFields[] = {
        "AutoPlayerSpecialSoldiers", "SpecialSoldiers", "AutoPlayerHeroes", "Heroes",
        "AutoPlayerVehicles", "Vehicles", "AutoPlayerHeroVehicles", "HeroVehicles",
    };
    std::vector<DataContainer*> specials;
    for (const char* field : kSpecialFields)
    {
        specials.clear();
        ReadKitList(teamData, field, specials);
        record(specials, cache.specialPtrs, cache.specialNames);
    }
    return cache;
}

// Classifies an IOI trooper AP kit into trooperClass (1=Assault, 2=Heavy, 3=Officer, 4=Specialist) and required cardRank (0..3).
void ClassifyIoiTrooperKit(const CachedAssetInfo& info, int& outClass, int& outReqCardRank)
{
    const GcCore::IoiTrooperKitClass kitClass = GcCore::ClassifyIoiTrooperKit(info.gpId, info.lower);
    outClass = kitClass.trooperClass;
    outReqCardRank = kitClass.requiredCardRank;
}

// Looks up remaining quota for this kit on one team; returns true if the kit is quota-tracked and sets cur.
bool LookupTeamQuota(int teamId, const CachedAssetInfo& info, int& cur)
{
    if (teamId >= 1 && teamId < kTeamSlotCount && !s_teamQuotas[teamId].empty())
    {
        const auto& map = s_teamQuotas[teamId];
        auto exact = map.find(info.lower);
        if (exact != map.end())
        {
            cur = exact->second;
            return true;
        }
        for (const auto& [stored, count] : map)
        {
            if (GcCore::KitPathsMatch(stored, info.name))
            {
                cur = count;
                return true;
            }
        }
    }

    if (!info.name.empty())
    {
        ReinforcementLimits::Entry entry;
        if (ReinforcementLimits::Find(info.name, entry))
        {
            cur = entry.cur;
            return true;
        }
    }

    int start = 0;
    if (info.kitId != 0 && KitLimitationControl::CountFor(info.kitId, cur, start))
    {
        return true;
    }
    if (info.gpId != 0 && KitLimitationControl::CountFor(info.gpId, cur, start))
    {
        return true;
    }

    return false;
}

// Classifies whether a customization asset is a non-trooper kit (reinforcement, hero, vehicle, or tracked GC kit).
void ClassifyAsset(int teamId, const DataContainer* asset, const CachedAssetInfo& info, bool isTrackedQuota, bool& isTrooper, bool& isNonTrooper)
{
    isTrooper = false;
    isNonTrooper = false;

    const TeamKitCache& cache = EnsureTeamKitCache(teamId);
    if (cache.specialPtrs.count(asset) != 0 || (!info.lower.empty() && cache.specialNames.count(info.lower) != 0))
    {
        isNonTrooper = true;
        return;
    }

    if (cache.trooperPtrs.count(asset) != 0 || (!info.lower.empty() && cache.trooperNames.count(info.lower) != 0))
    {
        isTrooper = true;
        return;
    }

    if (isTrackedQuota || info.isVehicleType)
    {
        isNonTrooper = true;
        return;
    }

    const std::string& lower = info.lower;
    if (lower.find("kit_special_") != std::string::npos || lower.find("kit_hero_") != std::string::npos ||
        lower.find("kit_vehicle_") != std::string::npos || lower.find("/specials/") != std::string::npos ||
        lower.find("/heroes/") != std::string::npos || lower.find("/hero/") != std::string::npos ||
        lower.find("/vehicles/") != std::string::npos)
    {
        isNonTrooper = true;
        return;
    }

    if (lower.find("assault") != std::string::npos || lower.find("heavy") != std::string::npos ||
        lower.find("officer") != std::string::npos || lower.find("specialist") != std::string::npos)
    {
        isTrooper = true;
    }
}

// Kits array of a kit list object: the reflected Kits field, else the SDK offset (lists the mod loader builds with new
// report the base DataContainer type).
FBArray<DataContainer*>* KitArray(DataContainer* list)
{
    constexpr size_t kKitListKitsOffset = 0x20;
    const TypeInfo* type = SafeObjectType(list);
    const FieldInfoData* field = type != nullptr ? FindField(type, "Kits") : nullptr;
    const size_t offset = field != nullptr ? field->fieldOffset : kKitListKitsOffset;
    return reinterpret_cast<FBArray<DataContainer*>*>(reinterpret_cast<uint8_t*>(list) + offset);
}

// Non-null entries of a kit array.
std::vector<DataContainer*> ReadKits(const FBArray<DataContainer*>* kits)
{
    std::vector<DataContainer*> out;
    const uint8_t* raw = nullptr;
    uint32_t count = 0;
    if (!ReadArray(kits, raw, count) || raw == nullptr || count > 512)
    {
        return out;
    }
    for (uint32_t i = 0; i < count; ++i)
    {
        DataContainer* kit = nullptr;
        if (SafeRead(raw + i * sizeof(void*), &kit, sizeof(kit)) && kit != nullptr)
        {
            out.push_back(kit);
        }
    }
    return out;
}

// A bot reinforcement list and the player list it may alias.
struct BotListField
{
    const char* botField;
    const char* playerField;
};

constexpr BotListField kBotReinforcementLists[] = {
    { "AutoPlayerSpecialSoldiers", "SpecialSoldiers" },
    { "AutoPlayerHeroes", "Heroes" },
    { "AutoPlayerVehicles", "Vehicles" },
    { "AutoPlayerHeroVehicles", "HeroVehicles" },
};

// Original kits of each bot list FilterBotKitLists rewrote, keyed by list object.
std::unordered_map<DataContainer*, std::vector<DataContainer*>> s_botListOriginals;

// Rewrites a team's bot lists once, when its WSTeamData is captured at level load: reinforcement, hero, and vehicle
// lists keep only kits with stock (heroes also need the team allowed to play them), and IOI trooper lists drop kits
// above the team's star card rank. The engine copies the lists for its own bot spawner soon after, so later writes
// would not reach it; mid-match limits go through KitLimitationControl::SetBotLimits instead.
// Lists shared with a player list or with the other team are left alone (filtering them would change those too).
void FilterBotKitLists(int teamId)
{
    DataContainer* teamData = s_teamData[teamId];
    const TypeInfo* teamType = SafeObjectType(teamData);
    if (!s_enabled.load(std::memory_order_acquire) || teamType == nullptr)
    {
        return;
    }
    DataContainer* otherTeam = s_teamData[teamId == 1 ? 2 : 1];
    const TypeInfo* otherType = SafeObjectType(otherTeam);
    const bool teamAllowed = s_teamAllowed[teamId].load(std::memory_order_relaxed);
    const bool heroesAllowed = s_teamHeroesAllowed[teamId].load(std::memory_order_relaxed);
    for (const BotListField& field : kBotReinforcementLists)
    {
        DataContainer* list = ReadPointerField(teamData, teamType, field.botField);
        if (list == nullptr || list == ReadPointerField(teamData, teamType, field.playerField) ||
            (otherType != nullptr && list == ReadPointerField(otherTeam, otherType, field.botField)))
        {
            continue;
        }
        FBArray<DataContainer*>* kits = KitArray(list);
        auto [entry, inserted] = s_botListOriginals.try_emplace(list);
        if (inserted)
        {
            entry->second = ReadKits(kits);
        }
        const bool isHeroField = std::strcmp(field.botField, "AutoPlayerHeroes") == 0;
        const bool fieldAllowed = teamAllowed && (!isHeroField || heroesAllowed);
        std::vector<DataContainer*> kept;
        for (DataContainer* kit : entry->second)
        {
            int cur = 0;
            if (fieldAllowed && LookupTeamQuota(teamId, GetAssetInfo(kit), cur) && cur > 0)
            {
                kept.push_back(kit);
            }
        }
        if (ReadKits(kits) == kept)
        {
            continue;
        }
        kits->cloneFromVec(kept);
        KYBER_LOG(Info, "[GCAiKit] bot list team=" << teamId << " " << field.botField << " kept=" << kept.size() << "/" << entry->second.size());
    }

    DataContainer* soldierList = ReadPointerField(teamData, teamType, "AutoPlayerSoldiers");
    if (soldierList != nullptr && soldierList != ReadPointerField(teamData, teamType, "Soldiers") &&
        (otherType == nullptr || soldierList != ReadPointerField(otherTeam, otherType, "AutoPlayerSoldiers")))
    {
        FBArray<DataContainer*>* kits = KitArray(soldierList);
        auto [entry, inserted] = s_botListOriginals.try_emplace(soldierList);
        if (inserted)
        {
            entry->second = ReadKits(kits);
        }
        const int maxCardRank = s_teamCardRank[teamId].load(std::memory_order_relaxed);
        std::vector<DataContainer*> kept;
        if (AiKitControl::IsIoiModLoaded() && maxCardRank >= 0)
        {
            for (DataContainer* kit : entry->second)
            {
                int trooperClass = 0;
                int reqCardRank = 0;
                ClassifyIoiTrooperKit(GetAssetInfo(kit), trooperClass, reqCardRank);
                if (trooperClass == 0 || reqCardRank <= maxCardRank)
                {
                    kept.push_back(kit);
                }
            }
            if (kept.empty())
            {
                kept = entry->second;
            }
        }
        else
        {
            kept = entry->second;
        }
        if (ReadKits(kits) != kept)
        {
            kits->cloneFromVec(kept);
            KYBER_LOG(Info, "[GCAiKit] bot list team=" << teamId << " AutoPlayerSoldiers kept=" << kept.size() << "/" << entry->second.size()
                                                      << " maxCardRank=" << maxCardRank);
        }
    }
}

// Writes the original kits back into every bot list taken from teamData and forgets them.
void RestoreBotKitLists(const DataContainer* teamData)
{
    const TypeInfo* teamType = SafeObjectType(teamData);
    if (teamType == nullptr)
    {
        return;
    }
    auto restoreField = [&](const char* botField) {
        DataContainer* list = ReadPointerField(teamData, teamType, botField);
        const auto entry = list != nullptr ? s_botListOriginals.find(list) : s_botListOriginals.end();
        if (entry != s_botListOriginals.end())
        {
            KitArray(list)->cloneFromVec(entry->second);
            s_botListOriginals.erase(entry);
        }
    };
    for (const BotListField& field : kBotReinforcementLists)
    {
        restoreField(field.botField);
    }
    restoreField("AutoPlayerSoldiers");
}

// The kits a bot list held when it was captured: the saved original, else the live list.
std::vector<DataContainer*> LoadedKits(DataContainer* list)
{
    const auto entry = s_botListOriginals.find(list);
    return entry != s_botListOriginals.end() ? entry->second : ReadKits(KitArray(list));
}

// Picks an allowed IOI trooper kit of the requested class (1..4) with reqCardRank <= maxCardRank.
DataContainer* PickIoiClassSubstitute(int teamId, int wantedClass, int maxCardRank, const ServerPlayer* player)
{
    if (teamId < 1 || teamId >= kTeamSlotCount)
    {
        return nullptr;
    }
    const TeamKitCache& cache = EnsureTeamKitCache(teamId);
    std::vector<DataContainer*> allowed;
    for (DataContainer* cand : cache.trooperSubstitutes)
    {
        if (cand == nullptr)
        {
            continue;
        }
        int candClass = 0;
        int candReqRank = 0;
        ClassifyIoiTrooperKit(GetAssetInfo(cand), candClass, candReqRank);
        if (candClass == wantedClass && candReqRank <= maxCardRank)
        {
            allowed.push_back(cand);
        }
    }
    if (allowed.empty())
    {
        return nullptr;
    }
    const uint32_t seed = s_trooperPickCounter[teamId].fetch_add(1, std::memory_order_relaxed) ^
                          static_cast<uint32_t>(reinterpret_cast<uintptr_t>(player) >> 4);
    return allowed[seed % allowed.size()];
}

// Selects a non-depleted base trooper kit for teamId from cached WSTeamData::AutoPlayerSoldiers (with fallbacks).
DataContainer* PickTrooperSubstitute(int teamId, const ServerPlayer* player)
{
    if (teamId < 1 || teamId >= kTeamSlotCount)
    {
        return nullptr;
    }

    const TeamKitCache& cache = EnsureTeamKitCache(teamId);
    const std::vector<DataContainer*>& candidates = cache.trooperSubstitutes;
    const bool filterCardRank = AiKitControl::IsIoiModLoaded() && s_teamCardRank[teamId].load(std::memory_order_relaxed) >= 0;
    const int maxCardRank = s_teamCardRank[teamId].load(std::memory_order_relaxed);

    if (!candidates.empty())
    {
        const uint32_t seed = s_trooperPickCounter[teamId].fetch_add(1, std::memory_order_relaxed) ^
                              static_cast<uint32_t>(reinterpret_cast<uintptr_t>(player) >> 4);
        const size_t start = seed % candidates.size();
        for (size_t offset = 0; offset < candidates.size(); ++offset)
        {
            DataContainer* pick = candidates[(start + offset) % candidates.size()];
            if (pick == nullptr)
            {
                continue;
            }
            if (filterCardRank)
            {
                int candClass = 0;
                int candReqRank = 0;
                ClassifyIoiTrooperKit(GetAssetInfo(pick), candClass, candReqRank);
                if (candClass != 0 && candReqRank > maxCardRank)
                {
                    continue;
                }
            }
            return pick;
        }
        for (size_t offset = 0; offset < candidates.size(); ++offset)
        {
            DataContainer* pick = candidates[(start + offset) % candidates.size()];
            if (pick != nullptr)
            {
                return pick;
            }
        }
    }

    if (!s_fallbackKitPaths[teamId].empty())
    {
        DataContainer* lookedUp = ResourceManagerLookupDataContainer(s_fallbackKitPaths[teamId].c_str());
        if (lookedUp != nullptr)
        {
            return lookedUp;
        }
    }

    return s_lastTrooperAsset[teamId];
}

// Resolves an IOI bot weapon ability id against teamId's gunTier and attachmentTier; returns false to block (keep Tier-0 Default).
bool ResolveBotWeaponAbility(int teamId, const ServerPlayer* player, uint32_t abilityId, uint32_t& outAbilityId)
{
    outAbilityId = abilityId;
    if (!AiKitControl::IsIoiModLoaded() || teamId < 1 || teamId >= kTeamSlotCount)
    {
        return true;
    }

    const int maxGunTier = s_teamGunTier[teamId].load(std::memory_order_relaxed);
    const int maxAttTier = s_teamAttTier[teamId].load(std::memory_order_relaxed);
    const GcCore::IoiWeaponChoice choice = GcCore::ChooseIoiBotWeapon(abilityId, maxGunTier, maxAttTier);
    switch (choice.kind)
    {
    case GcCore::IoiWeaponChoice::Kind::Keep:
        return true;
    case GcCore::IoiWeaponChoice::Kind::Replace:
        outAbilityId = choice.abilityId;
        return true;
    case GcCore::IoiWeaponChoice::Kind::Block:
        outAbilityId = 0;
        return false;
    case GcCore::IoiWeaponChoice::Kind::PickCandidate:
        break;
    }

    const uint32_t seed = s_weaponPickCounter[teamId].fetch_add(1, std::memory_order_relaxed) ^
                          static_cast<uint32_t>(reinterpret_cast<uintptr_t>(player) >> 4);
    outAbilityId = choice.candidates[seed % choice.candidates.size()];
    return outAbilityId != 0u;
}

// Empty typed wrapper target for TeamEntityData / WSTeamEntityData.
class TeamEntityDataStub : public DataContainer
{};

// Captures each loaded server team's WSTeamData pointer (including modded AutoPlayerSoldiers/Heroes lists).
class GcTeamEntity : public KyberEntity<TeamEntityDataStub>
{
public:
    GcTeamEntity(EntityManager* entityManager, NativeEntity* entity, TeamEntityDataStub* data)
        : KyberEntity<TeamEntityDataStub>(entity, data)
    {
        (void)entityManager;
        const std::string entityType = TypeName(entity != nullptr ? entity->getType() : nullptr);
        m_isClient = entityType.find("Client") != std::string::npos;
        Capture("create");
    }

    void PropertyChanged(PropertyModification* modification) override
    {
        KyberEntityBase::PropertyChanged(modification);
        Capture("prop");
    }

    void OnDestroy() override
    {
        {
            std::lock_guard<std::recursive_mutex> lock(s_mutex);
            if (!m_isClient && m_teamId >= 1 && m_teamId < kTeamSlotCount && m_teamData != nullptr && s_teamData[m_teamId] == m_teamData)
            {
                RestoreBotKitLists(m_teamData);
                s_teamData[m_teamId] = nullptr;
                s_teamKitCache[m_teamId].Clear();
                s_assetCache.clear();
            }
        }
        KyberEntityBase::OnDestroy();
    }

private:
    void Capture(const char* source)
    {
        if (m_isClient || m_data == nullptr)
        {
            return;
        }
        TickStats::ProbeScope probe(TickStats::Probe_TeamCapture);
        const TypeInfo* dataType = SafeObjectType(m_data);
        uint32_t id = 0;
        if (dataType == nullptr || !ReadU32(m_data, dataType, "Id", id) || id < 1 || id >= kTeamSlotCount)
        {
            return;
        }
        DataContainer* teamData = ReadPointerField(m_data, dataType, "Team");
        if (teamData == nullptr)
        {
            return;
        }
        std::lock_guard<std::recursive_mutex> lock(s_mutex);
        const bool changed = (m_teamId != static_cast<int>(id) || s_teamData[id] != teamData);
        m_teamId = static_cast<int>(id);
        m_teamData = teamData;
        s_teamData[id] = teamData;
        if (changed)
        {
            s_assetCache.clear();
            s_teamKitCache[id].Clear();
            const TeamKitCache& cached = EnsureTeamKitCache(static_cast<int>(id));
            KYBER_LOG(Info, "[GCAiKit] captured team=" << id << " (" << source << ") WSTeamData=" << GetAssetInfo(teamData).name
                                                       << " substitutes=" << cached.trooperSubstitutes.size()
                                                       << " troopers=" << cached.trooperPtrs.size()
                                                       << " specials=" << cached.specialPtrs.size());
            FilterBotKitLists(static_cast<int>(id));
        }
    }

    bool m_isClient = false;
    int m_teamId = 0;
    DataContainer* m_teamData = nullptr;
};

// Empty typed wrapper target for PlayerAbilityPickupEntityData.
class PlayerAbilityPickupEntityDataStub : public DataContainer
{};

// Intercepts IOI's server-side PlayerAbilityPickupEntityData::Event to enforce gunTier and attachmentTier on bots.
class GcAbilityPickupEntity : public KyberEntity<PlayerAbilityPickupEntityDataStub>
{
public:
    GcAbilityPickupEntity(EntityManager* entityManager, NativeEntity* entity, PlayerAbilityPickupEntityDataStub* data)
        : KyberEntity<PlayerAbilityPickupEntityDataStub>(entity, data)
    {
        (void)entityManager;
        const std::string entityType = TypeName(entity != nullptr ? entity->getType() : nullptr);
        m_isClient = entityType.find("Client") != std::string::npos;
    }

    void Event(EntityEvent* event) override
    {
        if (m_isClient || m_data == nullptr || event == nullptr || !s_enabled.load(std::memory_order_acquire) || !AiKitControl::IsIoiModLoaded())
        {
            KyberEntityBase::Event(event);
            return;
        }

        TypeInfo* eventType = event->getType();
        if (eventType == nullptr || !eventType->isKindOf(reinterpret_cast<TypeInfo*>(0x1445250B0)))
        {
            KyberEntityBase::Event(event);
            return;
        }

        ServerPlayer* player = static_cast<ServerPlayerEvent*>(event)->getPlayer();
        if (player == nullptr || !player->IsAIPlayer() || player->IsSpectator())
        {
            KyberEntityBase::Event(event);
            return;
        }

        const TypeInfo* dataType = SafeObjectType(m_data);
        const FieldInfoData* idField = dataType != nullptr ? FindField(dataType, "PlayerAbilityIdentifier") : nullptr;
        if (idField == nullptr)
        {
            KyberEntityBase::Event(event);
            return;
        }

        uint32_t origId = 0;
        uint8_t* fieldPtr = const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(m_data)) + idField->fieldOffset;
        if (!SafeRead(fieldPtr, &origId, sizeof(origId)) || origId == 0)
        {
            KyberEntityBase::Event(event);
            return;
        }

        uint32_t resolvedId = origId;
        const int teamId = player->m_teamId;
        const bool allowed = ResolveBotWeaponAbility(teamId, player, origId, resolvedId);
        if (!allowed || resolvedId == 0)
        {
            if (s_weaponSampleLogCount.load(std::memory_order_relaxed) < kMaxWeaponSampleLogs &&
                s_weaponSampleLogCount.fetch_add(1, std::memory_order_relaxed) < kMaxWeaponSampleLogs)
            {
                const char* botName = player->m_name != nullptr ? player->m_name : "?";
                KYBER_LOG(Info, "[GCAiKit] ioi-weapon block bot=" << botName << " team=" << teamId << " ability=" << origId
                                                                  << " (keep default)");
            }
            return;
        }

        if (resolvedId != origId)
        {
            std::lock_guard<std::recursive_mutex> lock(s_mutex);
            if (s_weaponSampleLogCount.load(std::memory_order_relaxed) < kMaxWeaponSampleLogs &&
                s_weaponSampleLogCount.fetch_add(1, std::memory_order_relaxed) < kMaxWeaponSampleLogs)
            {
                const char* botName = player->m_name != nullptr ? player->m_name : "?";
                KYBER_LOG(Info, "[GCAiKit] ioi-weapon swap bot=" << botName << " team=" << teamId << " ability=" << origId
                                                                 << " -> " << resolvedId);
            }
            *reinterpret_cast<uint32_t*>(fieldPtr) = resolvedId;
            KyberEntityBase::Event(event);
            *reinterpret_cast<uint32_t*>(fieldPtr) = origId;
            return;
        }

        KyberEntityBase::Event(event);
    }

private:
    bool m_isClient = false;
};

// Creates a GcTeamEntity wrapper for TeamEntityData / WSTeamEntityData.
KyberEntityBase* CreateGcTeamEntity(EntityManager* entityManager, NativeEntity* entity, DataContainer* data)
{
    return new GcTeamEntity(entityManager, entity, reinterpret_cast<TeamEntityDataStub*>(data));
}

// Creates a GcAbilityPickupEntity wrapper for PlayerAbilityPickupEntityData.
KyberEntityBase* CreateGcAbilityPickupEntity(EntityManager* entityManager, NativeEntity* entity, DataContainer* data)
{
    return new GcAbilityPickupEntity(entityManager, entity, reinterpret_cast<PlayerAbilityPickupEntityDataStub*>(data));
}

// Registers static entity wrappers for team kit capture and IOI weapon pickup interception.
bool RegisterTeamEntities()
{
    static EntityStaticRegistrar wsTeam("WSTeamEntityData", CreateGcTeamEntity, false);
    static EntityStaticRegistrar team("TeamEntityData", CreateGcTeamEntity, false);
    static EntityStaticRegistrar abilityPickup("PlayerAbilityPickupEntityData", CreateGcAbilityPickupEntity, false);
    return true;
}

[[maybe_unused]] const bool s_teamEntitiesRegistered = RegisterTeamEntities();
} // namespace

bool AiKitControl::IsIoiModLoaded()
{
    const int cached = s_ioiDetectedCache.load(std::memory_order_acquire);
    if (cached >= 0)
    {
        return cached == 1;
    }
    if (g_modLoader == nullptr)
    {
        return false;
    }
    bool found = false;
    if (g_modLoader->m_handlerResources.find("f91c49fe-fc36-44dd-b67f-ee204de2c24c") != g_modLoader->m_handlerResources.end() ||
        g_modLoader->m_handlerResources.find("6b70b0a2-7998-4ccd-b1e3-a14467025cda") != g_modLoader->m_handlerResources.end())
    {
        found = true;
    }
    else
    {
        for (const auto& res : g_modLoader->m_modResources)
        {
            if (res.name == "f91c49fe-fc36-44dd-b67f-ee204de2c24c" || res.name == "6b70b0a2-7998-4ccd-b1e3-a14467025cda" ||
                ToLower(res.modName.c_str()).find("instant online improvements") != std::string::npos)
            {
                found = true;
                break;
            }
        }
    }
    s_ioiDetectedCache.store(found ? 1 : 0, std::memory_order_release);
    KYBER_LOG(Info, "[GCAiKit] IOI mod detected=" << (found ? 1 : 0));
    return found;
}

void AiKitControl::SetBotReinforcements(bool team1Allowed, bool team2Allowed, bool reset)
{
    if (reset)
    {
        std::lock_guard<std::recursive_mutex> lock(s_mutex);
        s_teamQuotas[1].clear();
        s_teamQuotas[2].clear();
        s_lastTrooperAsset[1] = nullptr;
        s_lastTrooperAsset[2] = nullptr;
        s_assetCache.clear();
        s_teamKitCache[1].Clear();
        s_teamKitCache[2].Clear();
        s_sampleLogCount.store(0, std::memory_order_relaxed);
        s_weaponSampleLogCount.store(0, std::memory_order_relaxed);
    }
    const bool wasEnabled = s_enabled.exchange(true, std::memory_order_release);
    const bool prev1 = s_teamAllowed[1].exchange(team1Allowed, std::memory_order_relaxed);
    const bool prev2 = s_teamAllowed[2].exchange(team2Allowed, std::memory_order_relaxed);
    if (!wasEnabled || reset || prev1 != team1Allowed || prev2 != team2Allowed)
    {
        KYBER_LOG(Info, "[GCAiKit] policy team1=" << (team1Allowed ? "allow" : "block") << " team2=" << (team2Allowed ? "allow" : "block")
                                                 << (reset ? " (reset)" : ""));
    }
}

void AiKitControl::SetBotHeroesAllowed(bool team1Allowed, bool team2Allowed)
{
    const bool prev1 = s_teamHeroesAllowed[1].exchange(team1Allowed, std::memory_order_relaxed);
    const bool prev2 = s_teamHeroesAllowed[2].exchange(team2Allowed, std::memory_order_relaxed);
    if (prev1 != team1Allowed || prev2 != team2Allowed)
    {
        KYBER_LOG(Info, "[GCAiKit] heroes team1=" << (team1Allowed ? "allow" : "block") << " team2=" << (team2Allowed ? "allow" : "block"));
    }
}

void AiKitControl::SetTeamProgressionLimits(
    int team1GunTier, int team1AttTier, int team1CardRank, int team2GunTier, int team2AttTier, int team2CardRank)
{
    const int prevG1 = s_teamGunTier[1].exchange(team1GunTier, std::memory_order_relaxed);
    const int prevA1 = s_teamAttTier[1].exchange(team1AttTier, std::memory_order_relaxed);
    const int prevC1 = s_teamCardRank[1].exchange(team1CardRank, std::memory_order_relaxed);
    const int prevG2 = s_teamGunTier[2].exchange(team2GunTier, std::memory_order_relaxed);
    const int prevA2 = s_teamAttTier[2].exchange(team2AttTier, std::memory_order_relaxed);
    const int prevC2 = s_teamCardRank[2].exchange(team2CardRank, std::memory_order_relaxed);

    if (prevG1 != team1GunTier || prevA1 != team1AttTier || prevC1 != team1CardRank ||
        prevG2 != team2GunTier || prevA2 != team2AttTier || prevC2 != team2CardRank)
    {
        s_weaponSampleLogCount.store(0, std::memory_order_relaxed);
        KYBER_LOG(Info, "[GCAiKit] ioi-progression ioi=" << (IsIoiModLoaded() ? 1 : 0) << " t1(gun=" << team1GunTier << " att=" << team1AttTier
                                                         << " rank=" << team1CardRank << ") t2(gun=" << team2GunTier << " att=" << team2AttTier
                                                         << " rank=" << team2CardRank << ")");
    }
}

void AiKitControl::SetTeamFallbackKits(const std::string& team1Kit, const std::string& team2Kit)
{
    std::lock_guard<std::recursive_mutex> lock(s_mutex);
    s_fallbackKitPaths[1] = team1Kit;
    s_fallbackKitPaths[2] = team2Kit;
}

std::unordered_set<uint32_t> AiKitControl::PlayerKitIds(int teamId)
{
    std::unordered_set<uint32_t> ids;
    if (teamId < 1 || teamId >= kTeamSlotCount)
    {
        return ids;
    }
    std::lock_guard<std::recursive_mutex> lock(s_mutex);
    DataContainer* teamData = s_teamData[teamId];
    if (SafeObjectType(teamData) == nullptr)
    {
        return ids;
    }
    std::vector<DataContainer*> playerKits;
    ReadKitList(teamData, "Soldiers", playerKits);
    for (const BotListField& field : kBotReinforcementLists)
    {
        ReadKitList(teamData, field.playerField, playerKits);
    }
    for (const DataContainer* kit : playerKits)
    {
        const CachedAssetInfo& info = GetAssetInfo(kit);
        for (const uint32_t id : { info.kitId, info.gpId })
        {
            if (id != 0)
            {
                ids.insert(id);
            }
        }
    }
    return ids;
}

std::unordered_set<uint32_t> AiKitControl::BotOnlyKitIds(int teamId)
{
    std::unordered_set<uint32_t> ids;
    if (teamId < 1 || teamId >= kTeamSlotCount)
    {
        return ids;
    }
    std::lock_guard<std::recursive_mutex> lock(s_mutex);
    DataContainer* teamData = s_teamData[teamId];
    const TypeInfo* teamType = SafeObjectType(teamData);
    if (teamType == nullptr)
    {
        return ids;
    }
    const std::unordered_set<uint32_t> playerIds = PlayerKitIds(teamId);
    for (const BotListField& field : kBotReinforcementLists)
    {
        DataContainer* list = ReadPointerField(teamData, teamType, field.botField);
        if (list == nullptr || list == ReadPointerField(teamData, teamType, field.playerField))
        {
            continue;
        }
        for (const DataContainer* kit : LoadedKits(list))
        {
            const CachedAssetInfo& info = GetAssetInfo(kit);
            for (const uint32_t id : { info.kitId, info.gpId })
            {
                if (id != 0 && playerIds.count(id) == 0)
                {
                    ids.insert(id);
                }
            }
        }
    }
    return ids;
}

void AiKitControl::SetTeamKitQuotas(int teamId, std::unordered_map<std::string, int> quotas)
{
    if (teamId < 1 || teamId >= kTeamSlotCount)
    {
        return;
    }
    std::unordered_map<std::string, int> normalized;
    normalized.reserve(quotas.size());
    for (auto& [path, cur] : quotas)
    {
        normalized[ToLower(path)] = cur;
    }
    std::lock_guard<std::recursive_mutex> lock(s_mutex);
    s_teamQuotas[teamId] = std::move(normalized);
}

void AiKitControl::OnBotSpawned(ServerPlayer* player)
{
    if (!s_enabled.load(std::memory_order_acquire) || player == nullptr || !player->IsAIPlayer() || player->IsSpectator())
    {
        return;
    }
    const int teamId = player->m_teamId;
    if (teamId < 1 || teamId >= kTeamSlotCount)
    {
        return;
    }
    const int maxCardRank = s_teamCardRank[teamId].load(std::memory_order_relaxed);
    if (maxCardRank < 0 || maxCardRank >= 2)
    {
        return;
    }
    if (ServerGamePlayerExtent::s_registration == nullptr)
    {
        return;
    }
    ServerGamePlayerExtent* gameExtent = player->GetServerGamePlayerExtent();
    const DataContainer* activeKit = gameExtent != nullptr ? gameExtent->m_activeKit : nullptr;
    if (activeKit == nullptr)
    {
        return;
    }
    uint32_t gpId = 0;
    std::string lower;
    {
        std::lock_guard<std::recursive_mutex> lock(s_mutex);
        const CachedAssetInfo& info = GetAssetInfo(activeKit);
        gpId = info.gpId;
        lower = info.lower;
    }
    if (gpId == kIoiOfficerShieldGameplayId || (lower.find("officer") != std::string::npos && lower.find("shield") != std::string::npos))
    {
        if (WSServerPlayerAbilityExtent::s_registration != nullptr)
        {
            WSServerPlayerAbilityExtent* abilityExtent = player->GetWSServerPlayerAbilityExtent();
            if (abilityExtent != nullptr)
            {
                abilityExtent->SetAbility(kIoiOfficerBlasterTurretApId, true);
            }
        }
    }
}

void AiKitControl::Reset()
{
    s_enabled.store(false, std::memory_order_release);
    s_teamAllowed[1].store(false, std::memory_order_relaxed);
    s_teamAllowed[2].store(false, std::memory_order_relaxed);
    s_teamHeroesAllowed[1].store(true, std::memory_order_relaxed);
    s_teamHeroesAllowed[2].store(true, std::memory_order_relaxed);
    s_teamGunTier[1].store(-1, std::memory_order_relaxed);
    s_teamGunTier[2].store(-1, std::memory_order_relaxed);
    s_teamAttTier[1].store(-1, std::memory_order_relaxed);
    s_teamAttTier[2].store(-1, std::memory_order_relaxed);
    s_teamCardRank[1].store(-1, std::memory_order_relaxed);
    s_teamCardRank[2].store(-1, std::memory_order_relaxed);
    std::lock_guard<std::recursive_mutex> lock(s_mutex);
    RestoreBotKitLists(s_teamData[1]);
    RestoreBotKitLists(s_teamData[2]);
    s_botListOriginals.clear();
    s_fallbackKitPaths[1].clear();
    s_fallbackKitPaths[2].clear();
    s_teamQuotas[1].clear();
    s_teamQuotas[2].clear();
    s_lastTrooperAsset[1] = nullptr;
    s_lastTrooperAsset[2] = nullptr;
    s_assetCache.clear();
    s_teamKitCache[1].Clear();
    s_teamKitCache[2].Clear();
    s_sampleLogCount.store(0, std::memory_order_relaxed);
    s_weaponSampleLogCount.store(0, std::memory_order_relaxed);
}

void* AiKitControl::SetSelectedCustomizationAssetHk(ServerGamePlayerExtent* inst, DataContainer* asset)
{
    static const auto trampoline = HookManager::Call(SetSelectedCustomizationAssetHk);

    if (!s_enabled.load(std::memory_order_acquire) || inst == nullptr || ServerGamePlayerExtent::s_registration == nullptr || asset == nullptr)
    {
        return trampoline(inst, asset);
    }

    ServerPlayer* player = inst->GetPlayer();
    if (player == nullptr || !player->IsAIPlayer() || player->IsSpectator())
    {
        return trampoline(inst, asset);
    }

    const int teamId = player->m_teamId;
    if (teamId < 1 || teamId >= kTeamSlotCount)
    {
        return trampoline(inst, asset);
    }

    DataContainer* chosen = asset;
    {
        std::lock_guard<std::recursive_mutex> lock(s_mutex);
        const CachedAssetInfo info = GetAssetInfo(asset);
        int cur = 0;
        const bool isTrackedQuota = LookupTeamQuota(teamId, info, cur);
        const bool isDepleted = isTrackedQuota && cur <= 0;

        bool isTrooper = false;
        bool isNonTrooper = false;
        ClassifyAsset(teamId, asset, info, isTrackedQuota, isTrooper, isNonTrooper);

        const bool teamAllowed = s_teamAllowed[teamId].load(std::memory_order_relaxed);
        const char* blockReason = nullptr;
        DataContainer* ioiClassSub = nullptr;
        if (!teamAllowed && isNonTrooper)
        {
            blockReason = "team-disallowed";
        }
        else if (isDepleted)
        {
            blockReason = "depleted";
        }
        else if (isTrooper && !isNonTrooper && IsIoiModLoaded())
        {
            const int maxCardRank = s_teamCardRank[teamId].load(std::memory_order_relaxed);
            if (maxCardRank >= 0)
            {
                int trooperClass = 0;
                int reqCardRank = 0;
                ClassifyIoiTrooperKit(info, trooperClass, reqCardRank);
                if (trooperClass != 0 && reqCardRank > maxCardRank)
                {
                    blockReason = "ioi-card-rank";
                    ioiClassSub = PickIoiClassSubstitute(teamId, trooperClass, maxCardRank, player);
                }
            }
        }

        if (isTrooper && !isNonTrooper && blockReason == nullptr)
        {
            s_lastTrooperAsset[teamId] = asset;
        }

        if (blockReason != nullptr)
        {
            DataContainer* sub = ioiClassSub != nullptr ? ioiClassSub : PickTrooperSubstitute(teamId, player);
            const char* botName = player->m_name != nullptr ? player->m_name : "?";
            if (sub != nullptr && sub != asset)
            {
                KYBER_LOG(Info, "[GCAiKit] swap bot=" << botName << " team=" << teamId << " reason=" << blockReason << " kit=" << info.name
                                                      << " -> " << GetAssetInfo(sub).name);
                chosen = sub;
            }
            else
            {
                KYBER_LOG(Warning, "[GCAiKit] no substitute for bot=" << botName << " team=" << teamId << " reason=" << blockReason
                                                                      << " kit=" << info.name);
            }
        }
        else if (s_sampleLogCount.load(std::memory_order_relaxed) < kMaxAllowedSampleLogs &&
                 s_sampleLogCount.fetch_add(1, std::memory_order_relaxed) < kMaxAllowedSampleLogs)
        {
            const char* botName = player->m_name != nullptr ? player->m_name : "?";
            KYBER_LOG(Info, "[GCAiKit] allow bot=" << botName << " team=" << teamId << " teamAllowed=" << (teamAllowed ? 1 : 0)
                                                   << " trooper=" << (isTrooper ? 1 : 0) << " tracked=" << (isTrackedQuota ? 1 : 0)
                                                   << " cur=" << cur << " kit=" << info.name);
        }
    }

    return trampoline(inst, chosen);
}

bool AiKitControl::SetAbilityHk(WSServerPlayerAbilityExtent* inst, uint32_t abilityId, bool replacePassive)
{
    static const auto trampoline = HookManager::Call(SetAbilityHk);

    if (inst == nullptr || WSServerPlayerAbilityExtent::s_registration == nullptr)
    {
        return trampoline(inst, abilityId, replacePassive);
    }
    ServerPlayer* player = inst->GetPlayer();
    if (player == nullptr || player->IsSpectator())
    {
        return trampoline(inst, abilityId, replacePassive);
    }
    if (!player->IsAIPlayer() || !s_enabled.load(std::memory_order_acquire) || !IsIoiModLoaded())
    {
        return trampoline(inst, abilityId, replacePassive);
    }

    uint32_t resolvedId = abilityId;
    if (!ResolveBotWeaponAbility(player->m_teamId, player, abilityId, resolvedId) || resolvedId == 0)
    {
        return false;
    }

    return trampoline(inst, resolvedId, replacePassive);
}
} // namespace Kyber
