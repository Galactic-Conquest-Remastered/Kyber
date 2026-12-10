// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Per-team star card levels through a hook on the game's ability-level provider.

#define _WINSOCKAPI_
#include <Entity/NativeEntityManager.h>

#include <Base/Log.h>
#include <GcCore/Wire.h>
#include <Hook/HookManager.h>
#include <Misc/AiKitControl.h>
#include <Misc/ModuleDataFile.h>
#include <Misc/ReflectDump.h>
#include <Misc/StarCardLevels.h>
#include <Persistence/UnlockMask.h>
#include <SDK/Funcs.h>
#include <SDK/SDK.h>

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace Kyber
{
namespace StarCardLevels
{
namespace
{
using namespace Reflect;

// Global ability-level provider; vtable slot 1 returns a 0-based PlayerAbilityLevel for (player, ability asset, flag).
constexpr uint64_t kLevelProviderGlobal = 0x143D9AD20;
constexpr const char* kCatalogPath = "Persistence/Catalog/Catalog";
constexpr const char* kUnlockCollectionPath = "Persistence/Unlocks/UnlockDataCollection";
constexpr uint64_t kUnlockManagerGlobal = 0x143ED4480;
TL_DECLARE_FUNC(0x1483EA700, int32_t, GcUnlocksGetBitIndex, intptr_t inst, const Guid& guid);
constexpr uint64_t kCatalogRetryMs = 2000;
constexpr int kOverrideLogBudget = 8;

using GuidKey = std::pair<uint64_t, uint64_t>;

std::atomic<int> s_team1Level{ -1 };
std::atomic<int> s_team2Level{ -1 };
std::atomic<int> s_logBudget{ 0 };
std::atomic<bool> s_hooked{ false };
std::atomic<bool> s_catalogReady{ false };
std::atomic<bool> s_unlockMapReady{ false };
std::mutex s_catalogMutex;
std::mutex s_unlockMutex;
std::set<GuidKey> s_starCardUnlocks;
std::map<GuidKey, uint32_t> s_guidToAbilityId;
std::unordered_map<uint32_t, uint32_t> s_abilityIdToBit;
// One revoked-unlock set from GCU1 lines: index 0 is untagged (this client's own side, over chat), 1 and 2 are tagged
// per team (pushed locally on a listen host, which cannot tell its own player from the server's view).
struct RevokedSet
{
    bool active = false;
    uint32_t generation = 0;
    std::unordered_set<uint32_t> bits;
};
std::atomic<int> s_activeUnlockSets{ 0 };
RevokedSet s_revokedSets[3];
uint64_t s_catalogRetryAt = 0;
uint64_t s_unlockRetryAt = 0;
bool s_loggedUnlockShape = false;

// TypeInfo stored in an object's header, or nullptr.
const TypeInfo* ObjectType(const void* object)
{
    const TypeInfo* type = nullptr;
    if (object == nullptr || !SafeRead(static_cast<const uint8_t*>(object) + sizeof(void*), &type, sizeof(type)))
    {
        return nullptr;
    }
    return ReadableType(type) ? type : nullptr;
}

// True for Catalog aliases of star cards: trooper, hero, reinforcement, and vehicle cards all start with "A_".
bool IsStarCardAlias(const char* alias)
{
    return alias != nullptr && alias[0] == 'A' && alias[1] == '_';
}

// Adds the star card unlock guids of one Catalog array field; returns how many entries it held.
uint32_t LoadCatalogArray(const uint8_t* catalog, const FieldInfoData* field, uint32_t& added)
{
    const TypeInfo* arrayType = field->fieldTypePtr;
    if (arrayType == nullptr || arrayType->typeInfoData == nullptr || arrayType->getBasicType() != kTypeCode_Array)
    {
        return 0;
    }
    const TypeInfo* element = reinterpret_cast<const ArrayTypeInfoData*>(arrayType->typeInfoData)->elementType;
    const uint8_t* data = nullptr;
    uint32_t count = 0;
    if (element == nullptr || element->typeInfoData == nullptr || !ReadArray(catalog + field->fieldOffset, data, count))
    {
        return 0;
    }
    const bool isClass = element->getBasicType() == kTypeCode_Class;
    if (!isClass && element->getBasicType() != kTypeCode_ValueType)
    {
        return 0;
    }
    const size_t stride = isClass ? sizeof(void*) : element->typeInfoData->totalSize;
    for (uint32_t i = 0; i < count; i++)
    {
        const uint8_t* entry = data + i * stride;
        if (isClass && !SafeRead(data + i * stride, &entry, sizeof(entry)))
        {
            continue;
        }
        const TypeInfo* entryType = isClass ? ObjectType(entry) : element;
        const FieldInfoData* guidField = entryType != nullptr ? FindField(entryType, "AssetGuid") : nullptr;
        const FieldInfoData* aliasField = entryType != nullptr ? FindField(entryType, "ItemDefinitionAlias") : nullptr;
        const FieldInfoData* assetIdField = entryType != nullptr ? FindField(entryType, "AssetId") : nullptr;
        if (guidField == nullptr || aliasField == nullptr)
        {
            return 0;
        }
        const char* alias = nullptr;
        GuidKey guid{};
        if (SafeRead(entry + aliasField->fieldOffset, &alias, sizeof(alias)) && IsStarCardAlias(alias) &&
            SafeRead(entry + guidField->fieldOffset, &guid, sizeof(guid)))
        {
            if (s_starCardUnlocks.insert(guid).second)
            {
                added++;
            }
            uint32_t assetId = 0;
            if (assetIdField != nullptr && SafeRead(entry + assetIdField->fieldOffset, &assetId, sizeof(assetId)) && assetId != 0)
            {
                s_guidToAbilityId.emplace(guid, assetId);
            }
        }
    }
    return count;
}

// GuidKey of a "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx" GUID in Guid memory layout; false when malformed.
bool ParseGuidText(const std::string& text, GuidKey& out)
{
    unsigned long d1 = 0;
    unsigned int d2 = 0, d3 = 0;
    unsigned int d4[8] = {};
    if (text.size() != 36 || std::sscanf(text.c_str(), "%8lx-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &d1, &d2, &d3, &d4[0], &d4[1], &d4[2], &d4[3],
                                         &d4[4], &d4[5], &d4[6], &d4[7]) != 11)
    {
        return false;
    }
    Guid guid{};
    guid.data1 = static_cast<uint32_t>(d1);
    guid.data2 = static_cast<uint16_t>(d2);
    guid.data3 = static_cast<uint16_t>(d3);
    for (int i = 0; i < 8; i++)
    {
        guid.data4[i] = static_cast<uint8_t>(d4[i]);
    }
    std::memcpy(&out, &guid, sizeof(out));
    return true;
}

// Unlock bit of each Catalog guid from gc-unlock-bits.txt next to Kyber.dll ("<guid> <bit>" per line), read once.
// The game's unlock table is not always ready (or stays empty for a whole session), so this is the fallback map.
const std::map<GuidKey, uint32_t>& ShippedUnlockBits()
{
    static const std::map<GuidKey, uint32_t> bits = []() {
        std::map<GuidKey, uint32_t> out;
        for (const std::vector<std::string>& row : ModuleDataFile::ReadRows(L"gc-unlock-bits.txt"))
        {
            GuidKey guid{};
            if (row.size() >= 2 && ParseGuidText(row[0], guid))
            {
                out.emplace(guid, static_cast<uint32_t>(std::strtoul(row[1].c_str(), nullptr, 10)));
            }
        }
        KYBER_LOG(Info, "[GCStar] shipped unlock bits=" << out.size());
        return out;
    }();
    return bits;
}

// Maps star card abilities to bits through gc-unlock-bits.txt; true when any mapped.
bool LoadShippedUnlockMap()
{
    const std::map<GuidKey, uint32_t>& bits = ShippedUnlockBits();
    for (const auto& entry : s_guidToAbilityId)
    {
        const auto it = bits.find(entry.first);
        if (entry.second != 0 && it != bits.end())
        {
            s_abilityIdToBit.emplace(entry.second, it->second);
        }
    }
    if (!s_abilityIdToBit.empty())
    {
        KYBER_LOG(Info, "[GCStar] mapped abilityIds=" << s_abilityIdToBit.size() << " from gc-unlock-bits.txt");
    }
    return !s_abilityIdToBit.empty();
}

// Logs how many runtime bits differ from gc-unlock-bits.txt (a wrong table or a mod that renumbers unlocks).
void CompareWithShippedBits()
{
    const std::map<GuidKey, uint32_t>& bits = ShippedUnlockBits();
    uint32_t same = 0, differ = 0, missing = 0;
    for (const auto& entry : s_guidToAbilityId)
    {
        const auto runtime = s_abilityIdToBit.find(entry.second);
        const auto shipped = bits.find(entry.first);
        if (runtime == s_abilityIdToBit.end())
            continue;
        if (shipped == bits.end())
            missing++;
        else if (shipped->second == runtime->second)
            same++;
        else
            differ++;
    }
    KYBER_LOG(Info, "[GCStar] gc-unlock-bits.txt vs runtime: same=" << same << " differ=" << differ << " missing=" << missing);
}

// Populates s_abilityIdToBit from the runtime unlock bit table, UnlockDataCollection.UnlockGuids, or gc-unlock-bits.txt.
bool LoadUnlockCollectionMap()
{
    s_abilityIdToBit.clear();
    intptr_t unlockInst = 0;
    if (SafeRead(reinterpret_cast<const void*>(kUnlockManagerGlobal), &unlockInst, sizeof(unlockInst)) && unlockInst != 0)
    {
        for (const auto& entry : s_guidToAbilityId)
        {
            if (entry.second == 0)
            {
                continue;
            }
            Guid guid{};
            std::memcpy(&guid, &entry.first, sizeof(guid));
            const int32_t bit = GcUnlocksGetBitIndex(unlockInst, guid);
            if (bit >= 0)
            {
                s_abilityIdToBit.emplace(entry.second, static_cast<uint32_t>(bit));
            }
        }
        if (!s_abilityIdToBit.empty())
        {
            KYBER_LOG(Info, "[GCStar] mapped abilityIds=" << s_abilityIdToBit.size() << " via unlockInst=0x" << std::hex << unlockInst);
            CompareWithShippedBits();
            return true;
        }
    }

    const DataContainer* collection = ResourceManagerLookupDataContainer(kUnlockCollectionPath);
    const TypeInfo* type = ObjectType(collection);
    const FieldInfoData* guidsField = type != nullptr ? FindField(type, "UnlockGuids") : nullptr;
    const TypeInfo* arrayType = guidsField != nullptr ? guidsField->fieldTypePtr : nullptr;
    const uint8_t* data = nullptr;
    uint32_t count = 0;
    if (arrayType != nullptr && arrayType->typeInfoData != nullptr && arrayType->getBasicType() == kTypeCode_Array)
    {
        const TypeInfo* element = reinterpret_cast<const ArrayTypeInfoData*>(arrayType->typeInfoData)->elementType;
        const uint8_t* base = reinterpret_cast<const uint8_t*>(collection);
        if (element != nullptr && element->typeInfoData != nullptr && element->typeInfoData->totalSize == sizeof(GuidKey) &&
            ReadArray(base + guidsField->fieldOffset, data, count))
        {
            for (uint32_t bit = 0; bit < count; bit++)
            {
                GuidKey guid{};
                if (!SafeRead(data + bit * sizeof(GuidKey), &guid, sizeof(guid)))
                {
                    continue;
                }
                const auto it = s_guidToAbilityId.find(guid);
                if (it != s_guidToAbilityId.end() && it->second != 0)
                {
                    s_abilityIdToBit.emplace(it->second, bit);
                }
            }
        }
    }
    if (!s_abilityIdToBit.empty())
    {
        KYBER_LOG(Info, "[GCStar] mapped abilityIds=" << s_abilityIdToBit.size() << " from UnlockGuids=" << count);
        CompareWithShippedBits();
        return true;
    }
    if (LoadShippedUnlockMap())
    {
        return true;
    }
    if (!s_loggedUnlockShape)
    {
        s_loggedUnlockShape = true;
        std::string fieldNames;
        if (type != nullptr)
        {
            for (const FieldInfoData* f : AllFields(type))
            {
                if (!fieldNames.empty())
                {
                    fieldNames += ",";
                }
                fieldNames += (f->name != nullptr ? f->name : "?");
            }
        }
        KYBER_LOG(Info, "[GCStar] unlock map pending unlockInst=0x" << std::hex << unlockInst << std::dec
                                                                   << " collection=" << (collection != nullptr ? 1 : 0) << " fields=[" << fieldNames
                                                                   << "] guidsCount=" << count);
    }
    return false;
}

// Loads star card unlock guids from every Catalog array of { AssetGuid, ItemDefinitionAlias } entries; caller holds the mutex.
bool LoadCatalog()
{
    s_starCardUnlocks.clear();
    s_guidToAbilityId.clear();
    const DataContainer* catalog = ResourceManagerLookupDataContainer(kCatalogPath);
    const TypeInfo* type = ObjectType(catalog);
    if (type == nullptr)
    {
        return false;
    }
    const uint8_t* base = reinterpret_cast<const uint8_t*>(catalog);
    for (const FieldInfoData* field : AllFields(type))
    {
        uint32_t added = 0;
        const uint32_t entries = LoadCatalogArray(base, field, added);
        if (entries > 0)
        {
            KYBER_LOG(Info, "[GCStar] catalog " << (field->name != nullptr ? field->name : "?") << " entries=" << entries << " starCardUnlocks=" << added);
        }
    }
    return !s_starCardUnlocks.empty();
}

// Loads the Catalog and unlock bit map from Poll; retries independently when the unlock table initializes later.
void EnsureCatalog()
{
    const bool catReady = s_catalogReady.load(std::memory_order_acquire);
    const bool mapReady = s_unlockMapReady.load(std::memory_order_acquire);
    if (catReady && mapReady)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(s_catalogMutex);
    const uint64_t now = GetTickCount64();
    if (!s_catalogReady.load(std::memory_order_relaxed) && now >= s_catalogRetryAt)
    {
        if (LoadCatalog())
        {
            s_catalogReady.store(true, std::memory_order_release);
        }
        else
        {
            s_catalogRetryAt = now + kCatalogRetryMs;
            KYBER_LOG(Warning, "[GCStar] catalog not resolved yet");
        }
    }
    if (s_catalogReady.load(std::memory_order_relaxed) && !s_unlockMapReady.load(std::memory_order_relaxed) && now >= s_unlockRetryAt)
    {
        if (LoadUnlockCollectionMap())
        {
            s_unlockMapReady.store(true, std::memory_order_release);
        }
        else
        {
            s_unlockRetryAt = now + kCatalogRetryMs;
        }
    }
}

// Unlock field offset for one ability type; cached per thread because this runs on the tick.
int32_t UnlockOffset(const TypeInfo* type)
{
    static thread_local const TypeInfo* cachedType = nullptr;
    static thread_local int32_t cachedOffset = -1;
    if (type == cachedType)
    {
        return cachedOffset;
    }
    const FieldInfoData* field = type != nullptr ? FindField(type, "Unlock") : nullptr;
    cachedType = type;
    cachedOffset = field != nullptr ? static_cast<int32_t>(field->fieldOffset) : -1;
    return cachedOffset;
}

// Asset Name for logs, or "?".
std::string AssetName(const DataContainer* asset)
{
    const TypeInfo* type = ObjectType(asset);
    const FieldInfoData* field = type != nullptr ? FindField(type, "Name") : nullptr;
    const char* name = nullptr;
    if (field == nullptr || !SafeRead(reinterpret_cast<const uint8_t*>(asset) + field->fieldOffset, &name, sizeof(name)))
    {
        return "?";
    }
    return ReadCString(name);
}

// True when the ability asset's Unlock is a Catalog star card, or (when IOI is loaded) an IOI SC_*_AP star card ability.
bool IsStarCard(const DataContainer* asset)
{
    const int32_t offset = UnlockOffset(asset->getType());
    if (offset >= 0)
    {
        DataContainer* unlock = *reinterpret_cast<DataContainer* const*>(reinterpret_cast<const uint8_t*>(asset) + offset);
        if (unlock != nullptr)
        {
            const Guid* guid = unlock->GetInstanceGuid();
            if (guid != nullptr)
            {
                GuidKey key{};
                std::memcpy(&key, guid, sizeof(key));
                if (s_starCardUnlocks.count(key) != 0)
                {
                    return true;
                }
            }
        }
    }
    if (AiKitControl::IsIoiModLoaded())
    {
        const std::string name = AssetName(asset);
        if (name.find("/SC_") != std::string::npos || name.rfind("SC_", 0) == 0 || name.find("/sc_") != std::string::npos ||
            name.find("StarCard_") != std::string::npos || name.find("starcard_") != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

// The ability asset's Unlock, or nullptr.
const DataContainer* AbilityUnlock(const DataContainer* asset)
{
    const int32_t offset = UnlockOffset(asset->getType());
    return offset >= 0 ? *reinterpret_cast<DataContainer* const*>(reinterpret_cast<const uint8_t*>(asset) + offset) : nullptr;
}

// Unlock bit of a star card ability's Unlock; -1 when unknown.
int32_t CardBit(const DataContainer* asset)
{
    return UnlockBit(AbilityUnlock(asset));
}

// Answers star card level queries with the querying player's team level; other queries pass through. A server query
// (flag 1) for a card the player has revoked gets no level, so none of the card's level-ranged values apply.
int32_t LevelProviderHk(void* self, void* player, DataContainer* asset, int32_t flag)
{
    static const auto trampoline = HookManager::Call(LevelProviderHk);
    constexpr int32_t kNoLevel = -1;
    const int32_t level = trampoline(self, player, asset, flag);
    if (player == nullptr || asset == nullptr || !s_catalogReady.load(std::memory_order_acquire))
    {
        return level;
    }
    const int32_t bit = flag == 1 && IsStarCard(asset) ? CardBit(asset) : -1;
    if (bit >= 0 && IsUnlockBitRevoked(static_cast<const ServerPlayer*>(player), static_cast<uint32_t>(bit)))
    {
        static std::atomic<int> s_revokedLogBudget{ 32 };
        if (s_revokedLogBudget.fetch_sub(1, std::memory_order_relaxed) > 0)
        {
            KYBER_LOG(Info, "[GCStar] " << AssetName(asset) << " revoked for server player, no level");
        }
        return kNoLevel;
    }
    // ServerPlayer (server queries) and ClientPlayer (client queries) both keep m_teamId at 0x58.
    const int32_t team = static_cast<const ServerPlayer*>(player)->m_teamId;
    const int forced = team == 1 ? s_team1Level.load(std::memory_order_relaxed) : team == 2 ? s_team2Level.load(std::memory_order_relaxed) : -1;
    if (forced < 0 || !IsStarCard(asset))
    {
        return level;
    }
    if (s_logBudget.load(std::memory_order_relaxed) > 0 && s_logBudget.fetch_sub(1, std::memory_order_relaxed) > 0)
    {
        KYBER_LOG(Info, "[GCStar] " << AssetName(asset) << " team=" << team << " flag=" << flag << " level " << level << " -> " << forced);
    }
    return forced;
}
} // namespace

void SetTeamLevels(int team1, int team2)
{
    team1 = GcCore::ClampStarLevel(team1);
    team2 = GcCore::ClampStarLevel(team2);
    const bool changed1 = s_team1Level.exchange(team1) != team1;
    const bool changed2 = s_team2Level.exchange(team2) != team2;
    if (changed1 || changed2)
    {
        s_logBudget.store(kOverrideLogBudget, std::memory_order_relaxed);
        KYBER_LOG(Info, "[GCStar] team levels 1=" << team1 << " 2=" << team2);
    }
}

bool ParseLine(const std::string& line)
{
    GcCore::StarLevels levels;
    switch (GcCore::ParseStarLine(line, levels))
    {
    case GcCore::LineStatus::NotThisFormat:
        return false;
    case GcCore::LineStatus::Ok:
        SetTeamLevels(levels.team1, levels.team2);
        return true;
    default:
        KYBER_LOG(Warning, "[GCStar] bad line " << line);
        return true;
    }
}

// Declares the client UI sync hook defined in StarCardUi.cpp.
void TickStarCardUi();

bool ParseUnlockLine(const std::string& line)
{
    GcCore::UnlockLine parsed;
    switch (GcCore::ParseUnlockLine(line, parsed))
    {
    case GcCore::LineStatus::NotThisFormat:
        return false;
    case GcCore::LineStatus::BadOp:
        KYBER_LOG(Warning, "[GCUnlockClient] bad op in " << line);
        return true;
    case GcCore::LineStatus::BadGeneration:
        KYBER_LOG(Warning, "[GCUnlockClient] bad gen in " << line);
        return true;
    default:
        break;
    }
    std::lock_guard<std::mutex> lock(s_unlockMutex);
    RevokedSet& set = s_revokedSets[parsed.team];
    if (parsed.replace)
    {
        set.generation = parsed.generation;
        set.bits.clear();
        set.bits.insert(parsed.bits.begin(), parsed.bits.end());
    }
    else if (parsed.generation != set.generation)
    {
        return true;
    }
    else
    {
        set.bits.insert(parsed.bits.begin(), parsed.bits.end());
    }
    if (!set.active)
    {
        set.active = true;
        s_activeUnlockSets.fetch_add(1, std::memory_order_release);
    }
    KYBER_LOG(Debug, "[GCUnlockClient] team=" << parsed.team << " gen=" << set.generation << (parsed.replace ? " revoked=" : " totalRevoked=")
                                             << set.bits.size());
    return true;
}

bool IsUiOverrideActive()
{
    return s_activeUnlockSets.load(std::memory_order_acquire) > 0 || s_team1Level.load(std::memory_order_relaxed) >= 0 ||
           s_team2Level.load(std::memory_order_relaxed) >= 0;
}

namespace
{
// Team id of this client's local player, or 0 when there is none yet.
int32_t LocalTeam()
{
    ClientGameContext* context = ClientGameContext::Get();
    ClientPlayerManager* pm = context != nullptr ? context->GetPlayerManager() : nullptr;
    ClientPlayer* player = pm != nullptr ? pm->GetLocalPlayer(LocalPlayerId_0) : nullptr;
    return player != nullptr ? player->m_teamId : 0;
}
} // namespace

int LocalTeamStarLevel()
{
    const int32_t team = LocalTeam();
    return team == 1 ? s_team1Level.load(std::memory_order_relaxed)
         : team == 2 ? s_team2Level.load(std::memory_order_relaxed)
                     : -1;
}

int32_t UnlockBit(const DataContainer* unlock)
{
    const Guid* guid = unlock != nullptr ? unlock->GetInstanceGuid() : nullptr;
    if (guid == nullptr)
    {
        return -1;
    }
    GuidKey key{};
    std::memcpy(&key, guid, sizeof(key));
    const std::map<GuidKey, uint32_t>& shipped = ShippedUnlockBits();
    const auto it = shipped.find(key);
    return it != shipped.end() ? static_cast<int32_t>(it->second) : UnlockBitIndex(unlock);
}

CardLock AbilityLock(uint32_t abilityId)
{
    if (abilityId == 0 || !IsUiOverrideActive())
    {
        return CardLock::Unknown;
    }
    uint32_t bit = 0;
    {
        std::lock_guard<std::mutex> lock(s_catalogMutex);
        const auto it = s_abilityIdToBit.find(abilityId);
        if (it == s_abilityIdToBit.end())
        {
            return CardLock::Unknown;
        }
        bit = it->second;
    }
    const int32_t team = LocalTeam();
    std::lock_guard<std::mutex> lock(s_unlockMutex);
    const RevokedSet& tagged = s_revokedSets[team == 1 || team == 2 ? team : 0];
    const RevokedSet& set = tagged.active ? tagged : s_revokedSets[0];
    return set.bits.count(bit) != 0 ? CardLock::Revoked : CardLock::Open;
}

void Clear()
{
    SetTeamLevels(-1, -1);
    std::lock_guard<std::mutex> lock(s_unlockMutex);
    for (RevokedSet& set : s_revokedSets)
    {
        set = RevokedSet{};
    }
    s_activeUnlockSets.store(0, std::memory_order_release);
}

uint64_t LockSignature()
{
    const int32_t team = LocalTeam();
    if ((team != 1 && team != 2) || s_activeUnlockSets.load(std::memory_order_acquire) == 0 ||
        !s_catalogReady.load(std::memory_order_acquire) || !s_unlockMapReady.load(std::memory_order_acquire))
    {
        return 0;
    }
    std::lock_guard<std::mutex> lock(s_unlockMutex);
    const RevokedSet& tagged = s_revokedSets[team];
    const RevokedSet& set = tagged.active ? tagged : s_revokedSets[0];
    // Order-independent mix of the bits (the set is unordered), plus count and team so no ready state hashes to 0.
    uint64_t sum = 0;
    uint64_t mixed = 0;
    for (uint32_t bit : set.bits)
    {
        const uint64_t h = (static_cast<uint64_t>(bit) + 1) * 0x9E3779B97F4A7C15ull;
        sum += h;
        mixed ^= h ^ (h >> 29);
    }
    return (sum ^ (mixed * 31) ^ (static_cast<uint64_t>(set.bits.size()) << 40) ^ static_cast<uint64_t>(team)) | 1;
}

ClientState Snapshot()
{
    ClientState state;
    state.localTeam = LocalTeam();
    state.team1Level = s_team1Level.load(std::memory_order_relaxed);
    state.team2Level = s_team2Level.load(std::memory_order_relaxed);
    state.catalogReady = s_catalogReady.load(std::memory_order_acquire);
    state.unlockMapReady = s_unlockMapReady.load(std::memory_order_acquire);
    std::vector<uint32_t> cardBits;
    {
        std::lock_guard<std::mutex> lock(s_catalogMutex);
        cardBits.reserve(s_abilityIdToBit.size());
        for (const auto& entry : s_abilityIdToBit)
        {
            cardBits.push_back(entry.second);
        }
    }
    {
        std::lock_guard<std::mutex> lock(s_unlockMutex);
        const int32_t team = state.localTeam;
        const RevokedSet& tagged = s_revokedSets[team == 1 || team == 2 ? team : 0];
        const RevokedSet& set = tagged.active ? tagged : s_revokedSets[0];
        state.revokedBits.assign(set.bits.begin(), set.bits.end());
        for (uint32_t bit : cardBits)
        {
            state.revokedCards += set.bits.count(bit) != 0 ? 1 : 0;
        }
    }
    std::sort(state.revokedBits.begin(), state.revokedBits.end());
    state.mappedCards = static_cast<uint32_t>(cardBits.size());
    return state;
}

void Poll()
{
    if (!s_hooked.load(std::memory_order_relaxed))
    {
        uint64_t provider = 0, vtable = 0, slot = 0;
        if (SafeRead(reinterpret_cast<const void*>(kLevelProviderGlobal), &provider, sizeof(provider)) && provider != 0 &&
            SafeRead(reinterpret_cast<const void*>(provider), &vtable, sizeof(vtable)) && vtable != 0 &&
            SafeRead(reinterpret_cast<const void*>(vtable + sizeof(void*)), &slot, sizeof(slot)) && slot != 0 && !s_hooked.exchange(true))
        {
            HookManager::CreateHook(reinterpret_cast<Hook::Address>(slot), LevelProviderHk);
            Hook::ApplyQueuedActions();
            KYBER_LOG(Info, "[GCStar] level provider hooked at 0x" << std::hex << slot);
        }
    }
    EnsureCatalog();
    TickStarCardUi();
}
} // namespace StarCardLevels
} // namespace Kyber
