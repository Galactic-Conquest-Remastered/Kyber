// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Native kit-limitation bridge: maps GCR1 kits to kit Identifiers and locks depleted kits through the game's KitLimitation entities.

#define _WINSOCKAPI_
#include <Entity/NativeEntityManager.h>

#include <Base/Log.h>
#include <Core/DebugHooks.h>
#include <Core/Program.h>
#include <Misc/Diagnostics/TickStats.h>
#include <Misc/AiKitControl.h>
#include <Misc/KitLimitationControl.h>
#include <Misc/ModuleDataFile.h>
#include <Misc/ReflectDump.h>
#include <Misc/ReinforcementLimits.h>
#include <Misc/ReinforcementText.h>
#include <Misc/UnlockCatalog.h>
#include <SDK/Funcs.h>

#include <Windows.h>
#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Kyber
{
namespace
{
using namespace Reflect;

// Leaf SEH read for live CacheData pointers without invoking VirtualQuery every slot.
template<typename T>
bool TryReadPod(const void* address, T& out)
{
    if (reinterpret_cast<uintptr_t>(address) < 0x10000)
    {
        return false;
    }
    __try
    {
        out = *reinterpret_cast<const T*>(address);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// Leaf SEH write for live engine structs.
template<typename T>
bool TryWritePod(void* address, const T& value)
{
    if (reinterpret_cast<uintptr_t>(address) < 0x10000)
    {
        return false;
    }
    __try
    {
        *reinterpret_cast<T*>(address) = value;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// Empty stand-in so the wrapper has a typed data pointer.
class KitLimitationEntityData : public DataContainer
{};

constexpr int kMaxChangeLogs = 600;   // Property/event lines per process.
constexpr int32_t kBrokenPrice = 50000; // Native Price at/above this is treated as unset (EraLock maps).
constexpr int32_t kLockedPrice = 9999999; // Price no player can afford: the card shows NOT ENOUGH POINTS and cannot be picked.

std::mutex s_kitIdsMutex;
std::mutex s_trackedMutex;
std::mutex s_entitiesMutex;
std::mutex s_serverLimitsMutex;
std::mutex s_applyMutex[2];
std::atomic<int> s_changeLogs{ 0 };

// Live base-game per-kit and per-group limits published by each team's ServerKitLimitationEntity before GCR1 locks
// apply, keyed by (team, kit id) and (team, group index).
std::map<std::pair<int, uint32_t>, KitLimitationControl::KitLimitInfo> s_serverKitLimits;
std::map<std::pair<int, int>, int32_t> s_serverGroupLimits;

// One team's requested bot caps by kit id: each bot kit's alive max, the alive max of the group holding a kit, and the
// percent of its own battle-point price a bot kit costs.
struct BotLimitRequest
{
    std::unordered_map<uint32_t, int32_t> kitCaps;
    std::unordered_map<uint32_t, int32_t> groupCaps;
    std::unordered_map<uint32_t, int32_t> pricePercents;
};

constexpr int kTeamSlots = 3; // Index 1 = Team1, index 2 = Team2.
std::mutex s_botLimitsMutex;
BotLimitRequest s_botLimits[kTeamSlots];
std::atomic<uint64_t> s_botLimitsGen{ 0 };
constexpr int kMaxBotLimitLogs = 200;
std::atomic<int> s_botLimitLogs{ 0 };

// "0" turns the bridge off; anything else (or unset) leaves it on.
bool Enabled()
{
    static const bool enabled = []() {
        const char* value = std::getenv("GC_KITLIM");
        return value == nullptr || std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

// One KitLimitation row: the kit and the hashed input properties that drive it.
struct LimitationSlot
{
    uint32_t kitId = 0;
    int32_t maxHash = 0;
    int32_t priceHash = 0;
    int32_t stageHash = 0;
    int group = 0;
    mutable CacheData* maxCache = nullptr;
    mutable CacheData* priceCache = nullptr;
    mutable CacheData* stageCache = nullptr;
};

// One LimitationGroup's group-wide MaxCount property hash and cached input.
struct GroupLimitSlot
{
    int group = 0;
    int32_t maxHash = 0;
    mutable CacheData* maxCache = nullptr;
};

// Kit path -> candidate KitLimitation ids cache, filled from GCR1 entries.
struct KitIdCache
{
    std::unordered_map<std::string, std::vector<uint32_t>> ids;
    std::unordered_map<std::string, int> misses;
};
KitIdCache s_kitIds;

// Identifier of each depleted kit (cur == 0); rebuilt only when GCR1 generation changes or unresolved kits retry.
std::unordered_map<uint32_t, std::string> s_depleted;
// GCR1 entry of every tracked kit, keyed by Identifier.
std::unordered_map<uint32_t, ReinforcementLimits::Entry> s_tracked;
// Unlock-mode mark of every marked kit, keyed by Identifier.
std::unordered_map<uint32_t, ReinforcementLimits::Mode> s_modes;
uint64_t s_depletionGen = 0;
uint64_t s_lastLimitGen = 0;
bool s_hasUnresolved = false;
std::chrono::steady_clock::time_point s_lastProbe{};

// Lowercase copy of an asset path (Frostbite paths are case-insensitive).
std::string LowerPath(const std::string& path)
{
    std::string out = path;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// Reads gc-kit-ids.txt next to Kyber.dll: "<asset path> <kit Identifier> <Gameplay Identifier>" per line, hex ids.
std::unordered_map<std::string, std::vector<uint32_t>> LoadKnownKitIds()
{
    std::unordered_map<std::string, std::vector<uint32_t>> table;
    for (const std::vector<std::string>& row : ModuleDataFile::ReadRows(L"gc-kit-ids.txt"))
    {
        const uint32_t kitId = row.size() >= 2 ? static_cast<uint32_t>(std::strtoul(row[1].c_str(), nullptr, 16)) : 0;
        const uint32_t gameplayId = row.size() >= 3 ? static_cast<uint32_t>(std::strtoul(row[2].c_str(), nullptr, 16)) : 0;
        if (kitId != 0)
        {
            table[LowerPath(row[0])] = gameplayId != 0 ? std::vector<uint32_t>{ kitId, gameplayId } : std::vector<uint32_t>{ kitId };
        }
    }
    KYBER_LOG(Info, "[GCKitLim] known kit ids=" << table.size());
    return table;
}

// Ids of kits seen in earlier sessions, for kits whose assets are not loaded yet (heroes and vehicles on most maps).
const std::vector<uint32_t>* KnownKitIds(const std::string& path)
{
    static const std::unordered_map<std::string, std::vector<uint32_t>> table = LoadKnownKitIds();
    const auto it = table.find(LowerPath(path));
    return it != table.end() ? &it->second : nullptr;
}

// Resolves a kit asset path to the ids a KitLimitation row may use (kit and Gameplay Identifier); empty while not loaded.
// Sets resolved=true once cached (or permanently missed) so idle retries stop.
std::vector<uint32_t> ResolveKitIds(const std::string& path, bool& resolved)
{
    resolved = true;
    {
        std::lock_guard<std::mutex> lock(s_kitIdsMutex);
        auto hit = s_kitIds.ids.find(path);
        if (hit != s_kitIds.ids.end())
        {
            return hit->second;
        }
        int& misses = s_kitIds.misses[path];
        if (misses > 40)
        {
            return {};
        }
    }
    DataContainer* kit = ResourceManagerLookupDataContainer(path.c_str());
    uint32_t kitId = 0;
    if (kit == nullptr || !ReadU32(kit, kit->getType(), "Identifier", kitId))
    {
        if (const std::vector<uint32_t>* known = KnownKitIds(path))
        {
            KYBER_LOG(Info, "[GCKitLim] kit " << path << " not loaded, ids from gc-kit-ids.txt");
            std::lock_guard<std::mutex> lock(s_kitIdsMutex);
            s_kitIds.ids[path] = *known;
            return *known;
        }
        std::lock_guard<std::mutex> lock(s_kitIdsMutex);
        int& misses = s_kitIds.misses[path];
        if (misses++ == 0)
        {
            KYBER_LOG(Info, "[GCKitLim] kit " << path << " not resolved (asset=" << (kit != nullptr ? TypeName(kit->getType()) : "null") << ")");
        }
        resolved = (misses > 40);
        return {};
    }
    UnlockCatalog::Probe(kit, path);
    std::vector<uint32_t> ids{ kitId };
    uint32_t gameplayId = 0;
    DataContainer* gameplay = ReadPointerField(kit, kit->getType(), "Gameplay");
    if (gameplay != nullptr && ReadU32(gameplay, gameplay->getType(), "Identifier", gameplayId) && gameplayId != 0)
    {
        ids.push_back(gameplayId);
    }
    KYBER_LOG(Info, "[GCKitLim] kit " << path << " type=" << TypeName(kit->getType()) << " Identifier=0x" << std::hex << kitId
                                      << " Gameplay=" << (gameplay != nullptr ? TypeName(gameplay->getType()) : "null") << " GameplayIdentifier=0x"
                                      << gameplayId);
    std::lock_guard<std::mutex> lock(s_kitIdsMutex);
    s_kitIds.ids[path] = ids;
    return ids;
}

// Rebuilds the depleted-kit set when GCR1 generation changes (or while unresolved kits retry at <= 1 Hz),
// then copies the snapshot to caller iff callerGen is stale.
void SyncDepletionSnapshot(
    uint64_t& callerGen,
    std::unordered_map<uint32_t, std::string>& callerDepleted,
    std::unordered_map<uint32_t, ReinforcementLimits::Entry>& callerTracked)
{
    const uint64_t limitGen = ReinforcementLimits::Generation();
    const auto now = std::chrono::steady_clock::now();

    bool needRebuild = false;
    {
        std::lock_guard<std::mutex> lock(s_trackedMutex);
        if (limitGen != s_lastLimitGen || (s_hasUnresolved && now - s_lastProbe >= std::chrono::seconds(1)))
        {
            needRebuild = true;
            s_lastLimitGen = limitGen;
            s_lastProbe = now;
        }
        else if (callerGen == s_depletionGen)
        {
            return;
        }
        else
        {
            callerDepleted = s_depleted;
            callerTracked = s_tracked;
            callerGen = s_depletionGen;
            return;
        }
    }

    if (needRebuild)
    {
        UnlockCatalog::ProbeFromEnv();
        std::unordered_map<uint32_t, std::string> depleted;
        std::unordered_map<uint32_t, ReinforcementLimits::Entry> tracked;
        bool hasUnresolved = false;
        for (const ReinforcementLimits::Entry& entry : ReinforcementLimits::SnapshotAll())
        {
            bool resolved = true;
            for (uint32_t id : ResolveKitIds(entry.kit, resolved))
            {
                tracked[id] = entry;
                if (entry.cur <= 0)
                {
                    depleted[id] = entry.kit;
                }
            }
            if (!resolved)
            {
                hasUnresolved = true;
            }
        }
        std::unordered_map<uint32_t, ReinforcementLimits::Mode> modes;
        for (const ReinforcementLimits::ModeMark& mark : ReinforcementLimits::SnapshotModes())
        {
            bool resolved = true;
            for (uint32_t id : ResolveKitIds(mark.kit, resolved))
            {
                modes[id] = mark.mode;
            }
            if (!resolved)
            {
                hasUnresolved = true;
            }
        }
        std::lock_guard<std::mutex> lock(s_trackedMutex);
        s_hasUnresolved = hasUnresolved;
        s_depleted.swap(depleted);
        s_tracked.swap(tracked);
        s_modes.swap(modes);
        ++s_depletionGen;
        callerDepleted = s_depleted;
        callerTracked = s_tracked;
        callerGen = s_depletionGen;
    }
}

// "1" makes every GCR1-tracked kit cost 0 battle points (dev test for lock vs. can't-afford).
bool FreeKits()
{
    static const bool enabled = []() {
        const char* value = std::getenv("GC_KITLIM_FREE");
        return value != nullptr && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}

// GC_KITLIM_DUMP=1 appends the full reflected KitLimitation data to the creation log line (about 1 s per entity).
bool DumpData()
{
    static const bool enabled = []() {
        const char* value = std::getenv("GC_KITLIM_DUMP");
        return value != nullptr && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}

// GC_KITLIM_PRICE=count shows the remaining count in the card's price badge.
bool PriceIsCount()
{
    static const bool enabled = []() {
        const char* value = std::getenv("GC_KITLIM_PRICE");
        return value != nullptr && std::strcmp(value, "count") == 0;
    }();
    return enabled;
}

// Lock mode from GC_KITLIM_MODE: "max", "stage", or "both" (default).
const std::string& LockMode()
{
    static const std::string mode = []() {
        const char* value = std::getenv("GC_KITLIM_MODE");
        return std::string(value != nullptr && *value != 0 ? value : "both");
    }();
    return mode;
}

// True when a lock writes MaxCount=0.
bool LockMax()
{
    return LockMode() != "stage";
}

// True when a lock writes EnabledAtStage=false.
bool LockStage()
{
    return LockMode() != "max";
}

// Stock battle-point cost used when native Price is broken (heroes / specials / vehicles).
int32_t StockPrice(int group)
{
    if (group == 0)
        return 4000;
    if (group == 1)
        return 1000;
    return 800;
}

// Stock MaxCount when the host map leaves an EraLock card at 0 (heroes / specials / vehicles).
int32_t StockMax(int group)
{
    if (group == 0)
        return 1;
    if (group == 1)
        return 6;
    return 4;
}

class GcKitLimitationEntity;
std::vector<GcKitLimitationEntity*> s_entities;

// Kit ids seen on this player's spawn screen since the level's first client KitLimitation entity was created.
std::mutex s_spawnCardsMutex;
std::unordered_set<uint32_t> s_spawnCards;

// True when the kit was shown on this player's spawn screen this level.
bool OnSpawnScreen(uint32_t kitId)
{
    std::lock_guard<std::mutex> lock(s_spawnCardsMutex);
    return s_spawnCards.count(kitId) != 0;
}

// Wraps one Client/ServerKitLimitationEntity: logs its table and overrides MaxCount for depleted kits.
class GcKitLimitationEntity : public KyberEntity<KitLimitationEntityData>
{
public:
    // Parses the limitation table, logs it, and registers for Apply.
    GcKitLimitationEntity(EntityManager* entityManager, NativeEntity* entity, KitLimitationEntityData* data)
        : KyberEntity<KitLimitationEntityData>(entity, data)
    {
        TickStats::ProbeScope probe(TickStats::Probe_KitLimitationCreate);
        const TypeInfo* entityType = entity != nullptr ? entity->getType() : nullptr;
        m_entityType = TypeName(entityType);
        m_server = m_entityType.find("Server") != std::string::npos;
        uint32_t team = 0;
        m_team = ReadU32(data, data->getType(), "Team", team) && team >= 1 && team < kTeamSlots ? static_cast<int>(team) : 0;
        ParseSlots();
        KYBER_LOG(Info, "[GCKitLim] created entity=" << std::hex << reinterpret_cast<uintptr_t>(entity) << std::dec << " type=" << m_entityType
                                                     << " slots=" << m_slots.size()
                                                     << (DumpData() ? " data=" + DumpFields(reinterpret_cast<const uint8_t*>(data), data->getType(), 0) : std::string()));
        std::lock_guard<std::mutex> lock(s_entitiesMutex);
        const bool firstClient =
            !m_server && std::none_of(s_entities.begin(), s_entities.end(), [](const GcKitLimitationEntity* other) { return !other->IsServer(); });
        if (firstClient)
        {
            std::lock_guard<std::mutex> cardsLock(s_spawnCardsMutex);
            s_spawnCards.clear();
        }
        s_entities.push_back(this);
    }

    // Makes the next update re-apply locks (a new spawn card changed which kits count as available).
    void MarkDirty()
    {
        m_dirty.store(true, std::memory_order_release);
    }

    // Unregisters before the native entity goes away.
    void OnDestroy() override
    {
        std::lock_guard<std::mutex> applyLock(s_applyMutex[m_server ? 1 : 0]);
        {
            std::lock_guard<std::mutex> lock(s_entitiesMutex);
            for (auto it = s_entities.begin(); it != s_entities.end(); ++it)
            {
                if (*it == this)
                {
                    s_entities.erase(it);
                    break;
                }
            }
            if (m_server && std::none_of(s_entities.begin(), s_entities.end(), [](const GcKitLimitationEntity* other) { return other->IsServer(); }))
            {
                std::lock_guard<std::mutex> limitsLock(s_serverLimitsMutex);
                s_serverKitLimits.clear();
                s_serverGroupLimits.clear();
                std::lock_guard<std::mutex> botLock(s_botLimitsMutex);
                for (BotLimitRequest& request : s_botLimits)
                {
                    request = BotLimitRequest{};
                }
            }
        }
        KYBER_LOG(Info, "[GCKitLim] destroyed entity=" << std::hex << reinterpret_cast<uintptr_t>(m_nativeEntity) << std::dec << " type=" << m_entityType);
        KyberEntityBase::OnDestroy();
    }

    // Forwards, marks dirty on external modifications, and logs up to kMaxChangeLogs entries.
    void PropertyChanged(PropertyModification* modification) override
    {
        KyberEntityBase::PropertyChanged(modification);
        if (!m_applying.load(std::memory_order_acquire))
        {
            m_dirty.store(true, std::memory_order_release);
        }
        if (s_changeLogs.load(std::memory_order_relaxed) >= kMaxChangeLogs ||
            s_changeLogs.fetch_add(1, std::memory_order_relaxed) >= kMaxChangeLogs)
        {
            return;
        }
        int32_t value = 0;
        const bool readable = modification->value != nullptr && TryReadPod(modification->value, value);
        KYBER_LOG(Info, "[GCKitLim] changed type=" << m_entityType << " hash=0x" << std::hex << modification->nameHash << std::dec << " label="
                                                   << LabelFor(static_cast<int32_t>(modification->nameHash)) << " valueType="
                                                   << TypeName(modification->valueType) << " int=" << (readable ? std::to_string(value) : "?"));
    }

    // Forwards, then logs the event id.
    void Event(EntityEvent* event) override
    {
        KyberEntityBase::Event(event);
        if (event != nullptr && s_changeLogs.load(std::memory_order_relaxed) < kMaxChangeLogs &&
            s_changeLogs.fetch_add(1, std::memory_order_relaxed) < kMaxChangeLogs)
        {
            KYBER_LOG(Info, "[GCKitLim] event type=" << m_entityType << " id=0x" << std::hex << event->eventId);
        }
    }

    // True for ServerKitLimitationEntity.
    bool IsServer() const
    {
        return m_server;
    }

    // Applies changes only when inputs became dirty, GCR1 generation changed, or the 3s safety sweep is due.
    void ApplyIfNeeded(
        uint64_t depletionGen,
        const std::unordered_map<uint32_t, std::string>& depleted,
        const std::unordered_map<uint32_t, ReinforcementLimits::Entry>& tracked)
    {
        const auto now = std::chrono::steady_clock::now();
        if (!m_valuesLogged && now - m_created > std::chrono::seconds(5))
        {
            m_valuesLogged = true;
            LogValues();
        }
        const bool dirty = m_dirty.exchange(false, std::memory_order_acq_rel);
        const bool genChanged = (depletionGen != m_appliedGen);
        const bool verifyDue = (now - m_lastVerify >= std::chrono::seconds(3));
        const uint64_t botGen = s_botLimitsGen.load(std::memory_order_acquire);
        const bool botChanged = m_server && botGen != m_botLimitsGen;
        if (!dirty && !genChanged && !verifyDue && !botChanged)
        {
            return;
        }
        m_applying.store(true, std::memory_order_release);
        Apply(depleted, tracked);
        if (m_server)
        {
            ApplyBotLimits();
        }
        m_applying.store(false, std::memory_order_release);
        m_appliedGen = depletionGen;
        m_botLimitsGen = botGen;
        m_lastVerify = now;
    }

    // Locks depleted kits through the inputs the game reads and keeps available kits active.
    // An input is written only when no kit with stock shares it, so a lock never takes an available groupmate with it.
    void Apply(
        const std::unordered_map<uint32_t, std::string>& depleted,
        const std::unordered_map<uint32_t, ReinforcementLimits::Entry>& tracked)
    {
        if (m_server)
        {
            PublishServerLimits();
        }
        const std::unordered_map<const CacheData*, int> alive = CountAliveInputs(depleted, tracked);
        std::vector<LockPlan> plans(m_slots.size());
        std::unordered_set<const CacheData*> lockedCaches;
        for (size_t i = 0; i < m_slots.size(); i++)
        {
            if (depleted.count(m_slots[i].kitId) != 0)
            {
                plans[i] = PlanLock(m_slots[i], alive);
                plans[i].AddCaches(m_slots[i], lockedCaches);
            }
        }
        for (size_t i = 0; i < m_slots.size(); i++)
        {
            LimitationSlot& slot = m_slots[i];
            ShowCountAsPrice(slot, tracked);
            auto locked = m_locked.find(slot.kitId);
            if (depleted.count(slot.kitId) != 0)
            {
                if (locked != m_locked.end())
                    Reassert(slot, locked->second, plans[i]);
                else
                    Lock(slot, depleted.at(slot.kitId), plans[i]);
                continue;
            }
            if (locked != m_locked.end())
            {
                Unlock(slot, locked->second, lockedCaches);
                m_locked.erase(locked);
            }
            EnsureAvailable(slot, tracked, lockedCaches);
        }
    }

private:
    // Which inputs a lock may write for one depleted slot.
    struct LockPlan
    {
        bool max = false;
        bool stage = false;
        bool price = false;

        // Adds the input caches this plan writes to the set.
        void AddCaches(const LimitationSlot& slot, std::unordered_set<const CacheData*>& caches) const
        {
            if (max)
                caches.insert(slot.maxCache);
            if (stage)
                caches.insert(slot.stageCache);
            if (price)
                caches.insert(slot.priceCache);
        }

        // True when the plan writes nothing.
        bool Empty() const
        {
            return !max && !stage && !price;
        }
    };

    // Original inputs of a locked slot, restored on unlock.
    struct LockedInputs
    {
        int32_t max = -1;    // -1 when unread or untouched.
        int stage = -1;      // 0/1, or -1 when unread or untouched.
        int32_t price = -1;  // -1 when unread or untouched.
    };

    // True when the slot's kit can still be spawned. The server entity serves both teams, so any kit this side has not
    // used up counts there; the client entity serves only this player, so only kits GCR1 counts or this player's spawn
    // screen shows count (other factions' kits in a shared group do not).
    bool HasStock(
        uint32_t kitId,
        const std::unordered_map<uint32_t, std::string>& depleted,
        const std::unordered_map<uint32_t, ReinforcementLimits::Entry>& tracked) const
    {
        if (depleted.count(kitId) != 0)
        {
            return false;
        }
        return m_server || tracked.count(kitId) != 0 || OnSpawnScreen(kitId);
    }

    // Number of slots with stock reading each input cache.
    std::unordered_map<const CacheData*, int> CountAliveInputs(
        const std::unordered_map<uint32_t, std::string>& depleted,
        const std::unordered_map<uint32_t, ReinforcementLimits::Entry>& tracked)
    {
        std::unordered_map<const CacheData*, int> alive;
        for (LimitationSlot& slot : m_slots)
        {
            const CacheData* caches[3] = { EnsureCache(slot.maxHash, slot.maxCache), EnsureCache(slot.stageHash, slot.stageCache),
                                           EnsureCache(slot.priceHash, slot.priceCache) };
            if (!HasStock(slot.kitId, depleted, tracked))
            {
                continue;
            }
            for (const CacheData* cache : caches)
            {
                if (cache != nullptr)
                    alive[cache]++;
            }
        }
        return alive;
    }

    // MaxCount and EnabledAtStage when unshared with a kit that has stock. The client falls back to a Price no one can
    // afford when neither can be written (maps that wire one MaxCount to a whole group, such as Hoth_01).
    LockPlan PlanLock(const LimitationSlot& slot, const std::unordered_map<const CacheData*, int>& alive) const
    {
        const auto unshared = [&alive](const CacheData* cache) { return cache != nullptr && alive.count(cache) == 0; };
        LockPlan plan;
        plan.max = LockMax() && unshared(slot.maxCache);
        plan.stage = LockStage() && unshared(slot.stageCache);
        plan.price = !m_server && !plan.max && !plan.stage && !FreeKits() && !PriceIsCount() && unshared(slot.priceCache);
        return plan;
    }

    // Dev modes: the price badge shows the remaining count (GC_KITLIM_PRICE=count) or 0 (GC_KITLIM_FREE=1).
    void ShowCountAsPrice(LimitationSlot& slot, const std::unordered_map<uint32_t, ReinforcementLimits::Entry>& tracked)
    {
        auto trackedIt = tracked.find(slot.kitId);
        if (trackedIt == tracked.end() || !(FreeKits() || PriceIsCount()))
        {
            return;
        }
        const int32_t want = PriceIsCount() ? std::max(0, trackedIt->second.cur) : 0;
        int32_t price = 0;
        if (ReadInt(slot.priceHash, slot.priceCache, price) && price != want)
        {
            const bool ok = WriteInt(slot.priceHash, slot.priceCache, want);
            KYBER_LOG(Info, "[GCKitLim] price type=" << m_entityType << " kit=0x" << std::hex << slot.kitId << std::dec << " " << price << "->" << want
                                                     << " write=" << ok);
        }
    }

    // Saves the slot's inputs and writes the lock values the plan allows.
    void Lock(LimitationSlot& slot, const std::string& kit, const LockPlan& plan)
    {
        LockedInputs saved;
        int32_t value = 0;
        bool stage = false;
        if (plan.max && ReadInt(slot.maxHash, slot.maxCache, value))
            saved.max = value;
        if (plan.stage && ReadBoolInput(slot.stageHash, slot.stageCache, stage))
            saved.stage = stage ? 1 : 0;
        if (plan.price && ReadInt(slot.priceHash, slot.priceCache, value))
            saved.price = value;
        const bool okMax = plan.max && WriteInt(slot.maxHash, slot.maxCache, 0);
        const bool okStage = plan.stage && WriteBoolInput(slot.stageHash, slot.stageCache, false);
        const bool okPrice = plan.price && WriteInt(slot.priceHash, slot.priceCache, kLockedPrice);
        m_locked[slot.kitId] = saved;
        KYBER_LOG(Info, "[GCKitLim] lock type=" << m_entityType << " kit=0x" << std::hex << slot.kitId << std::dec << " (" << kit << ") max " << saved.max
                                                << "->0 write=" << okMax << " stage " << saved.stage << "->0 write=" << okStage << " price "
                                                << saved.price << " write=" << okPrice << (plan.Empty() ? " (shared with a stocked kit, skipped)" : ""));
    }

    // Writes the lock values again when the source entity overwrote them, keeping the source's latest value for Unlock.
    // An input the plan no longer allows (a kit sharing it became available) gets its saved value back.
    void Reassert(LimitationSlot& slot, LockedInputs& saved, const LockPlan& plan)
    {
        ReleaseWithdrawn(slot, saved, plan);
        int32_t value = 0;
        bool stage = false;
        if (plan.max && ReadInt(slot.maxHash, slot.maxCache, value) && value != 0)
        {
            saved.max = value;
            KYBER_LOG(Debug, "[GCKitLim] relock max type=" << m_entityType << " kit=0x" << std::hex << slot.kitId << std::dec << " was=" << value
                                                          << " write=" << WriteInt(slot.maxHash, slot.maxCache, 0));
        }
        if (plan.stage && ReadBoolInput(slot.stageHash, slot.stageCache, stage) && stage)
        {
            saved.stage = 1;
            KYBER_LOG(Debug, "[GCKitLim] relock stage type=" << m_entityType << " kit=0x" << std::hex << slot.kitId << std::dec
                                                            << " write=" << WriteBoolInput(slot.stageHash, slot.stageCache, false));
        }
        if (plan.price && ReadInt(slot.priceHash, slot.priceCache, value) && value != kLockedPrice)
        {
            saved.price = value;
            KYBER_LOG(Debug, "[GCKitLim] relock price type=" << m_entityType << " kit=0x" << std::hex << slot.kitId << std::dec << " was=" << value
                                                            << " write=" << WriteInt(slot.priceHash, slot.priceCache, kLockedPrice));
        }
    }

    // Restores each saved input the plan no longer allows and forgets it, so the lock stops holding it.
    void ReleaseWithdrawn(LimitationSlot& slot, LockedInputs& saved, const LockPlan& plan)
    {
        if (saved.max >= 0 && !plan.max)
        {
            KYBER_LOG(Debug, "[GCKitLim] release max type=" << m_entityType << " kit=0x" << std::hex << slot.kitId << std::dec
                                                           << " write=" << WriteInt(slot.maxHash, slot.maxCache, saved.max));
            saved.max = -1;
        }
        if (saved.stage >= 0 && !plan.stage)
        {
            KYBER_LOG(Info, "[GCKitLim] release stage type=" << m_entityType << " kit=0x" << std::hex << slot.kitId << std::dec
                                                             << " write=" << WriteBoolInput(slot.stageHash, slot.stageCache, saved.stage == 1));
            saved.stage = -1;
        }
        if (saved.price >= 0 && !plan.price)
        {
            KYBER_LOG(Info, "[GCKitLim] release price type=" << m_entityType << " kit=0x" << std::hex << slot.kitId << std::dec
                                                             << " write=" << WriteInt(slot.priceHash, slot.priceCache, saved.price));
            saved.price = -1;
        }
    }

    // Restores the inputs saved by Lock unless another depleted slot keeps that input locked.
    void Unlock(LimitationSlot& slot, const LockedInputs& saved, const std::unordered_set<const CacheData*>& lockedCaches)
    {
        const auto free = [&lockedCaches](const CacheData* cache) { return lockedCaches.count(cache) == 0; };
        const bool okMax = saved.max >= 0 && free(slot.maxCache) && WriteInt(slot.maxHash, slot.maxCache, saved.max);
        const bool okStage = saved.stage >= 0 && free(slot.stageCache) && WriteBoolInput(slot.stageHash, slot.stageCache, saved.stage == 1);
        const bool okPrice = saved.price >= 0 && free(slot.priceCache) && WriteInt(slot.priceHash, slot.priceCache, saved.price);
        KYBER_LOG(Info, "[GCKitLim] unlock type=" << m_entityType << " kit=0x" << std::hex << slot.kitId << std::dec << " max=" << saved.max
                                                  << " write=" << okMax << " stage=" << saved.stage << " write=" << okStage << " price=" << saved.price
                                                  << " write=" << okPrice);
    }

    // Turns on EraLock cards the host map still treats as the wrong era (stage, MaxCount, garbage Price).
    // Inputs a lock holds this pass are left to the lock.
    void EnsureAvailable(
        LimitationSlot& slot,
        const std::unordered_map<uint32_t, ReinforcementLimits::Entry>& tracked,
        const std::unordered_set<const CacheData*>& lockedCaches)
    {
        const auto free = [&lockedCaches](const CacheData* cache) { return lockedCaches.count(cache) == 0; };
        auto trackedIt = tracked.find(slot.kitId);
        if (trackedIt != tracked.end() && trackedIt->second.cur > 0)
        {
            if (free(slot.stageCache) && LockStage())
            {
                bool stage = false;
                if (ReadBoolInput(slot.stageHash, slot.stageCache, stage) && !stage)
                {
                    KYBER_LOG(Info, "[GCKitLim] enable type=" << m_entityType << " kit=0x" << std::hex << slot.kitId << std::dec
                                                              << " write=" << WriteBoolInput(slot.stageHash, slot.stageCache, true));
                }
            }
            if (free(slot.maxCache) && LockMax())
            {
                int32_t max = 0;
                if (ReadInt(slot.maxHash, slot.maxCache, max) && max <= 0)
                {
                    int32_t want = (std::max)(1, trackedIt->second.start);
                    KYBER_LOG(Debug, "[GCKitLim] max type=" << m_entityType << " kit=0x" << std::hex << slot.kitId << std::dec << " 0->" << want
                                                           << " write=" << WriteInt(slot.maxHash, slot.maxCache, want));
                }
            }
        }
        if (FreeKits() || PriceIsCount() || !free(slot.priceCache))
        {
            return;
        }
        int32_t price = 0;
        if (!ReadInt(slot.priceHash, slot.priceCache, price) || price < kBrokenPrice)
        {
            return;
        }
        const int32_t want = StockPrice(slot.group);
        KYBER_LOG(Info, "[GCKitLim] clampPrice type=" << m_entityType << " kit=0x" << std::hex << slot.kitId << std::dec << " " << price << "->"
                                                      << want << " write=" << WriteInt(slot.priceHash, slot.priceCache, want));
    }

private:
    // Reads LimitationGroups[].Limitations[] into m_slots.
    void ParseSlots()
    {
        const TypeInfo* type = m_data->getType();
        const FieldInfoData* groupsField = FindField(type, "LimitationGroups");
        if (groupsField == nullptr)
        {
            return;
        }
        const TypeInfo* groupType = reinterpret_cast<const ArrayTypeInfoData*>(groupsField->fieldTypePtr->typeInfoData)->elementType;
        const uint8_t* groups = nullptr;
        uint32_t groupCount = 0;
        if (groupType == nullptr || !ReadArray(reinterpret_cast<const uint8_t*>(m_data) + groupsField->fieldOffset, groups, groupCount))
        {
            return;
        }
        const FieldInfoData* limitsField = FindField(groupType, "Limitations");
        if (limitsField == nullptr)
        {
            return;
        }
        const TypeInfo* limitType = reinterpret_cast<const ArrayTypeInfoData*>(limitsField->fieldTypePtr->typeInfoData)->elementType;
        // Field lookups and guarded reads are slow (one VirtualQuery each): resolve the fields once and copy each
        // group's rows with one read, falling back to per-field reads when the rows span memory regions.
        const FieldInfoData* groupMaxField = FindField(groupType, "MaxCountProperty");
        const FieldInfoData* rowFields[4] = {};
        if (limitType != nullptr)
        {
            const char* names[4] = { "KitId", "MaxCountProperty", "PriceProperty", "EnabledAtStageProperty" };
            for (int f = 0; f < 4; f++)
            {
                rowFields[f] = FindField(limitType, names[f]);
            }
        }
        std::vector<uint8_t> rowsCopy;
        for (uint32_t g = 0; g < groupCount; g++)
        {
            const uint8_t* group = groups + g * groupType->typeInfoData->totalSize;
            uint32_t groupMax = 0;
            if (groupMaxField != nullptr && SafeRead(group + groupMaxField->fieldOffset, &groupMax, sizeof(groupMax)))
            {
                m_labels[static_cast<int32_t>(groupMax)] = "group" + std::to_string(g) + ".MaxCount";
                GroupLimitSlot gl;
                gl.group = static_cast<int>(g);
                gl.maxHash = static_cast<int32_t>(groupMax);
                m_groupLimits.push_back(gl);
            }
            const uint8_t* limits = nullptr;
            uint32_t limitCount = 0;
            if (limitType == nullptr || !ReadArray(group + limitsField->fieldOffset, limits, limitCount))
            {
                continue;
            }
            const size_t rowSize = limitType->typeInfoData->totalSize;
            rowsCopy.resize(static_cast<size_t>(limitCount) * rowSize);
            const bool copied = !rowsCopy.empty() && SafeRead(limits, rowsCopy.data(), rowsCopy.size());
            for (uint32_t i = 0; i < limitCount; i++)
            {
                const uint8_t* row = limits + i * rowSize;
                // Reads one u32 row field from the copy, or with a guarded read when the copy failed.
                const auto readField = [&](int f, uint32_t& out) {
                    const FieldInfoData* field = rowFields[f];
                    if (field == nullptr)
                    {
                        return false;
                    }
                    if (copied)
                    {
                        std::memcpy(&out, rowsCopy.data() + i * rowSize + field->fieldOffset, sizeof(out));
                        return true;
                    }
                    return SafeRead(row + field->fieldOffset, &out, sizeof(out));
                };
                LimitationSlot slot;
                slot.group = static_cast<int>(g);
                uint32_t v = 0;
                if (readField(0, v))
                    slot.kitId = v;
                if (readField(1, v))
                    slot.maxHash = static_cast<int32_t>(v);
                if (readField(2, v))
                    slot.priceHash = static_cast<int32_t>(v);
                if (readField(3, v))
                    slot.stageHash = static_cast<int32_t>(v);
                std::ostringstream id;
                id << "kit0x" << std::hex << slot.kitId;
                m_labels[slot.maxHash] = id.str() + ".MaxCount";
                m_labels[slot.priceHash] = id.str() + ".Price";
                m_labels[slot.stageHash] = id.str() + ".EnabledAtStage";
                m_slots.push_back(slot);
            }
        }
    }

    // Name of a known slot hash, or "?".
    std::string LabelFor(int32_t hash) const
    {
        auto it = m_labels.find(hash);
        return it != m_labels.end() ? it->second : std::string("?");
    }

    // Resolves and caches the CacheData feeding an input property hash on this entity.
    CacheData* EnsureCache(int32_t hash, CacheData*& cached) const
    {
        if (cached == nullptr)
        {
            cached = InputCache(hash);
        }
        return cached;
    }

    // Reads the current int value bound to a property hash on this entity (using cached CacheData + SEH).
    bool ReadInt(int32_t hash, CacheData*& cached, int32_t& out) const
    {
        CacheData* cache = EnsureCache(hash, cached);
        void* value = nullptr;
        return cache != nullptr && TryReadPod(&cache->value, value) && value != nullptr && TryReadPod(value, out);
    }

    bool ReadInt(int32_t hash, int32_t& out) const
    {
        CacheData* tmp = nullptr;
        return ReadInt(hash, tmp, out);
    }

    // Cache feeding an input property hash on this entity, or nullptr when unconnected.
    CacheData* InputCache(int32_t hash) const
    {
        DataContext dc;
        DataContext_ctor(m_nativeEntity->m_entityBus, &dc);
        PropertyReaderBase reader;
        PropertyReaderBase_set(&reader, &dc, m_data, hash, nullptr, nullptr);
        return reader.m_cache;
    }

    // Reads the current Boolean value bound to an input property hash.
    bool ReadBoolInput(int32_t hash, CacheData*& cached, bool& out) const
    {
        CacheData* cache = EnsureCache(hash, cached);
        void* value = nullptr;
        uint8_t byte = 0;
        if (cache == nullptr || !TryReadPod(&cache->value, value) || value == nullptr || !TryReadPod(value, byte))
        {
            return false;
        }
        out = byte != 0;
        return true;
    }

    bool ReadBoolInput(int32_t hash, bool& out) const
    {
        CacheData* tmp = nullptr;
        return ReadBoolInput(hash, tmp, out);
    }

    // Writes a Boolean into the cache feeding an input property hash and fires its listeners.
    bool WriteBoolInput(int32_t hash, CacheData*& cached, bool value)
    {
        CacheData* cache = EnsureCache(hash, cached);
        void* packed = nullptr;
        if (cache == nullptr || !TryReadPod(&cache->value, packed) || packed == nullptr)
        {
            return false;
        }
        PropertyWriterBase writer;
        writer.m_cache = cache;
        PropertyWriterBase_set(&writer, &value, true);
        bool check = !value;
        return ReadBoolInput(hash, cached, check) && check == value;
    }

    // Writes an Int32 into the cache feeding an input property hash and fires its listeners.
    bool WriteInt(int32_t hash, CacheData*& cached, int32_t value)
    {
        CacheData* cache = EnsureCache(hash, cached);
        void* packed = nullptr;
        if (cache == nullptr || !TryReadPod(&cache->value, packed) || packed == nullptr)
        {
            return false;
        }
        PropertyWriterBase writer;
        writer.m_cache = cache;
        PropertyWriterBase_set(&writer, &value, true);
        int32_t check = -1;
        return ReadInt(hash, cached, check) && check == value;
    }

    // Logs the live MaxCount/Price/EnabledAtStage value of every slot.
    void LogValues() const
    {
        std::ostringstream out;
        for (const LimitationSlot& slot : m_slots)
        {
            int32_t max = 0;
            int32_t price = 0;
            bool stage = false;
            const bool hm = ReadInt(slot.maxHash, max);
            const bool hp = ReadInt(slot.priceHash, price);
            const bool hs = ReadBoolInput(slot.stageHash, stage);
            out << " [g" << slot.group << " kit=0x" << std::hex << slot.kitId << " cache=0x" << reinterpret_cast<uintptr_t>(InputCache(slot.maxHash))
                << std::dec << " max=" << (hm ? std::to_string(max) : "?")
                << " price=" << (hp ? std::to_string(price) : "?") << " stage=" << (hs ? std::to_string(stage) : "?") << "]";
        }
        for (const GroupLimitSlot& gl : m_groupLimits)
        {
            int32_t groupMax = 0;
            CacheData* cache = nullptr;
            const bool connected = ReadInt(gl.maxHash, cache, groupMax);
            out << " [group" << gl.group << " max=" << (connected ? std::to_string(groupMax) : "unconnected") << "]";
        }
        int32_t maxKitCount = 0;
        bool applyMaxKitCount = false;
        const TypeInfo* type = m_data->getType();
        const FieldInfoData* countField = FindField(type, "MaxKitCount");
        const FieldInfoData* applyField = FindField(type, "ApplyMaxKitCount");
        const uint8_t* base = reinterpret_cast<const uint8_t*>(m_data);
        if (countField != nullptr && applyField != nullptr && SafeRead(base + countField->fieldOffset, &maxKitCount, sizeof(maxKitCount)) &&
            SafeRead(base + applyField->fieldOffset, &applyMaxKitCount, sizeof(applyMaxKitCount)))
        {
            out << " [MaxKitCount=" << maxKitCount << " apply=" << applyMaxKitCount << "]";
        }
        KYBER_LOG(Info, "[GCKitLim] values type=" << m_entityType << out.str());
    }

    // Refreshes, at most once a second, the kit ids only this team's bots spawn as and the team's player kit ids.
    void RefreshTeamKitIds()
    {
        const auto now = std::chrono::steady_clock::now();
        if (now - m_botIdsAt >= std::chrono::seconds(1))
        {
            m_botIds = AiKitControl::BotOnlyKitIds(m_team);
            m_playerIds = AiKitControl::PlayerKitIds(m_team);
            m_botIdsAt = now;
        }
    }

    // Kit ids only this team's bots spawn as.
    const std::unordered_set<uint32_t>& BotOnlyIds()
    {
        RefreshTeamKitIds();
        return m_botIds;
    }

    // Writes this team's requested bot caps and prices into the entity's own limit copy, which the bot spawn check reads
    // (0x141BCB350): groups are a vector at entity+0x48/+0x50 (0x60 each, alive max at +0x00, rows vector at
    // +0x08/+0x10), rows are 0x14 bytes (kit id +0x04, alive max +0x08, price +0x0C). Writing the MaxCount inputs does
    // not reach this copy. Only rows of bot-only kits are written, and a group only when none of its rows is a player
    // kit of the team (IOI's bot groups also list other factions' bot kits). A row's own price is kept the first time it
    // is scaled and written back once its kit is no longer scaled.
    void ApplyBotLimits()
    {
        constexpr size_t kGroupsBegin = 0x48;
        constexpr size_t kGroupsEnd = 0x50;
        constexpr size_t kGroupSize = 0x60;
        constexpr size_t kRowsBegin = 0x08;
        constexpr size_t kRowsEnd = 0x10;
        constexpr size_t kRowSize = 0x14;
        constexpr size_t kRowKit = 0x04;
        constexpr size_t kRowMax = 0x08;
        constexpr size_t kRowPrice = 0x0C;
        if (m_team == 0)
        {
            return;
        }
        BotLimitRequest request;
        {
            std::lock_guard<std::mutex> lock(s_botLimitsMutex);
            request = s_botLimits[m_team];
        }
        if (request.kitCaps.empty() && request.groupCaps.empty() && request.pricePercents.empty() && m_botPrices.empty())
        {
            return;
        }
        const std::unordered_set<uint32_t>& botIds = BotOnlyIds();
        if (botIds.empty())
        {
            return;
        }
        const std::unordered_set<uint32_t>& playerIds = m_playerIds;
        uint8_t* entity = reinterpret_cast<uint8_t*>(m_nativeEntity);
        uint8_t* groups = nullptr;
        uint8_t* groupsEnd = nullptr;
        if (!TryReadPod(entity + kGroupsBegin, groups) || !TryReadPod(entity + kGroupsEnd, groupsEnd) || groups == nullptr || groupsEnd < groups ||
            static_cast<size_t>(groupsEnd - groups) > 64 * kGroupSize)
        {
            return;
        }
        int rowWrites = 0;
        int groupWrites = 0;
        int priceWrites = 0;
        for (uint8_t* group = groups; group < groupsEnd; group += kGroupSize)
        {
            uint8_t* rows = nullptr;
            uint8_t* rowsEnd = nullptr;
            if (!TryReadPod(group + kRowsBegin, rows) || !TryReadPod(group + kRowsEnd, rowsEnd) || rows == nullptr || rowsEnd < rows ||
                static_cast<size_t>(rowsEnd - rows) > 512 * kRowSize)
            {
                continue;
            }
            bool noPlayerKit = rows < rowsEnd;
            int32_t groupCap = -1;
            for (uint8_t* row = rows; row < rowsEnd; row += kRowSize)
            {
                uint32_t kit = 0;
                if (!TryReadPod(row + kRowKit, kit) || playerIds.count(kit) != 0)
                {
                    noPlayerKit = false;
                    continue;
                }
                if (botIds.count(kit) == 0)
                {
                    continue;
                }
                const auto wantGroup = request.groupCaps.find(kit);
                if (wantGroup != request.groupCaps.end())
                {
                    groupCap = wantGroup->second;
                }
                const auto want = request.kitCaps.find(kit);
                int32_t max = 0;
                if (want != request.kitCaps.end() && TryReadPod(row + kRowMax, max) && max != want->second && TryWritePod(row + kRowMax, want->second))
                {
                    rowWrites++;
                }
                if (ApplyBotPrice(kit, row + kRowPrice, request.pricePercents))
                {
                    priceWrites++;
                }
            }
            int32_t max = 0;
            if (noPlayerKit && groupCap >= 0 && TryReadPod(group, max) && max != groupCap && TryWritePod(group, groupCap))
            {
                groupWrites++;
            }
        }
        if ((rowWrites > 0 || groupWrites > 0 || priceWrites > 0) && s_botLimitLogs.fetch_add(1, std::memory_order_relaxed) < kMaxBotLimitLogs)
        {
            KYBER_LOG(Info, "[GCKitLim] bot limits team=" << m_team << " rows=" << rowWrites << " groups=" << groupWrites << " prices=" << priceWrites);
        }
    }

    // Sets one bot-only row's price to its requested percent of the row's own price, or back to its own price when no
    // percent is requested; true when it wrote.
    bool ApplyBotPrice(uint32_t kit, uint8_t* priceField, const std::unordered_map<uint32_t, int32_t>& percents)
    {
        const auto percent = percents.find(kit);
        const auto saved = m_botPrices.find(kit);
        int32_t price = 0;
        if (!TryReadPod(priceField, price))
        {
            return false;
        }
        if (percent == percents.end())
        {
            if (saved == m_botPrices.end())
            {
                return false;
            }
            const int32_t own = saved->second;
            m_botPrices.erase(saved);
            return price != own && TryWritePod(priceField, own);
        }
        const int32_t own = saved != m_botPrices.end() ? saved->second : price;
        m_botPrices[kit] = own;
        const int32_t want = static_cast<int32_t>(static_cast<int64_t>(own) * (std::max)(0, percent->second) / 100);
        return price != want && TryWritePod(priceField, want);
    }

    // Publishes this team's base-game per-kit and per-group limits from the MaxCount and Price inputs, which neither
    // GCR1 locks (their saved originals are used) nor bot limits (written into the entity's own copy) change.
    void PublishServerLimits()
    {
        if (m_team == 0)
        {
            return;
        }
        const std::unordered_set<uint32_t>& botIds = BotOnlyIds();
        std::unordered_map<uint32_t, KitLimitationControl::KitLimitInfo> kits;
        kits.reserve(m_slots.size());
        for (LimitationSlot& slot : m_slots)
        {
            if (slot.kitId == 0)
            {
                continue;
            }
            int32_t max = 0;
            int32_t price = 0;
            const auto lockedIt = m_locked.find(slot.kitId);
            if (lockedIt != m_locked.end() && lockedIt->second.max >= 0)
            {
                max = lockedIt->second.max;
            }
            else
            {
                ReadInt(slot.maxHash, slot.maxCache, max);
            }
            if (lockedIt != m_locked.end() && lockedIt->second.price >= 0)
            {
                price = lockedIt->second.price;
            }
            else
            {
                ReadInt(slot.priceHash, slot.priceCache, price);
            }
            if (max <= 0)
            {
                max = StockMax(slot.group);
            }
            if (price <= 0 || price >= kBrokenPrice)
            {
                price = StockPrice(slot.group);
            }
            KitLimitationControl::KitLimitInfo info;
            info.max = max;
            info.price = price;
            info.group = slot.group;
            info.bot = botIds.count(slot.kitId) != 0;
            kits[slot.kitId] = info;
        }
        std::unordered_map<int, int32_t> groups;
        for (GroupLimitSlot& gl : m_groupLimits)
        {
            int32_t groupMax = 0;
            if (ReadInt(gl.maxHash, gl.maxCache, groupMax) && groupMax > 0)
            {
                groups[gl.group] = groupMax;
            }
        }
        std::lock_guard<std::mutex> lock(s_serverLimitsMutex);
        for (const auto& [id, info] : kits)
        {
            s_serverKitLimits[{ m_team, id }] = info;
        }
        for (const auto& [g, gmax] : groups)
        {
            s_serverGroupLimits[{ m_team, g }] = gmax;
        }
    }

    std::string m_entityType;
    bool m_server = false;
    int m_team = 0; // KitLimitationEntityData.Team: 1 or 2, 0 when unreadable.
    uint64_t m_botLimitsGen = 0;
    std::unordered_map<uint32_t, int32_t> m_botPrices; // Own price of each bot row whose price is scaled, by kit id.
    std::unordered_set<uint32_t> m_botIds;
    std::unordered_set<uint32_t> m_playerIds;
    std::chrono::steady_clock::time_point m_botIdsAt{};
    bool m_valuesLogged = false;
    std::atomic<bool> m_dirty{ true };
    std::atomic<bool> m_applying{ false };
    uint64_t m_appliedGen = 0;
    std::chrono::steady_clock::time_point m_created = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point m_lastVerify{};
    std::vector<LimitationSlot> m_slots;
    std::vector<GroupLimitSlot> m_groupLimits;
    std::unordered_map<int32_t, std::string> m_labels;
    std::unordered_map<uint32_t, LockedInputs> m_locked; // kitId -> inputs before the lock.
};

// Runs Apply for the entities of one realm on that realm's thread.
class KitLimitationUpdater : public GenericUpdateListener
{
public:
    explicit KitLimitationUpdater(bool server)
        : m_server(server)
    {}

    // Refreshes depletion when GCR1 generation changes and applies only when dirty or due.
    void Update(UpdateType type, const UpdateParameters& params) override
    {
        (void)type;
        (void)params;
        if (!Enabled())
        {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - m_lastApply < std::chrono::milliseconds(250))
        {
            return;
        }
        m_lastApply = now;
        TickStats::ProbeScope probe(TickStats::Probe_KitLimitation);
        {
            std::lock_guard<std::mutex> lock(s_entitiesMutex);
            bool anyForRealm = false;
            for (const GcKitLimitationEntity* entity : s_entities)
            {
                if (entity->IsServer() == m_server)
                {
                    anyForRealm = true;
                    break;
                }
            }
            if (!anyForRealm)
            {
                return;
            }
        }
        SyncDepletionSnapshot(m_depletionGen, m_depleted, m_tracked);
        std::lock_guard<std::mutex> applyLock(s_applyMutex[m_server ? 1 : 0]);
        std::vector<GcKitLimitationEntity*> entities;
        {
            std::lock_guard<std::mutex> lock(s_entitiesMutex);
            entities.reserve(s_entities.size());
            for (GcKitLimitationEntity* entity : s_entities)
            {
                if (entity->IsServer() == m_server)
                {
                    entities.push_back(entity);
                }
            }
        }
        for (GcKitLimitationEntity* entity : entities)
        {
            entity->ApplyIfNeeded(m_depletionGen, m_depleted, m_tracked);
        }
    }

private:
    bool m_server;
    std::chrono::steady_clock::time_point m_lastApply{};
    uint64_t m_depletionGen = 0;
    std::unordered_map<uint32_t, std::string> m_depleted;
    std::unordered_map<uint32_t, ReinforcementLimits::Entry> m_tracked;
};

KitLimitationUpdater s_clientUpdater(false);
KitLimitationUpdater s_serverUpdater(true);
KB_REGISTER_GENERIC_UPDATE_LISTENER(s_clientUpdater, UpdateType_Client_PostFrame);
KB_REGISTER_GENERIC_UPDATE_LISTENER(s_serverUpdater, UpdateType_Server_PreFrame);

// Creator matching EntityStaticRegistrar's signature.
KyberEntityBase* CreateKitLimitation(EntityManager* entityManager, NativeEntity* entity, DataContainer* data)
{
    return new GcKitLimitationEntity(entityManager, entity, reinterpret_cast<KitLimitationEntityData*>(data));
}

// Registers the wrapper unless GC_KITLIM=0.
bool RegisterKitLimitation()
{
    if (!Enabled())
    {
        return false;
    }
    static EntityStaticRegistrar registrar("KitLimitationEntityData", CreateKitLimitation, false);
    return true;
}

[[maybe_unused]] const bool s_kitLimitationRegistered = RegisterKitLimitation();
} // namespace

void KitLimitationControl::NoteSpawnCard(uint32_t kitId)
{
    {
        std::lock_guard<std::mutex> lock(s_spawnCardsMutex);
        if (kitId == 0 || !s_spawnCards.insert(kitId).second)
        {
            return;
        }
    }
    std::lock_guard<std::mutex> lock(s_entitiesMutex);
    for (GcKitLimitationEntity* entity : s_entities)
    {
        if (!entity->IsServer())
        {
            entity->MarkDirty();
        }
    }
}

bool KitLimitationControl::CountFor(uint32_t kitId, int& cur, int& start)
{
    std::lock_guard<std::mutex> lock(s_trackedMutex);
    auto it = s_tracked.find(kitId);
    if (it == s_tracked.end())
    {
        return false;
    }
    cur = it->second.cur;
    start = it->second.start;
    return true;
}

bool KitLimitationControl::BotsFor(uint32_t kitId, int& bots)
{
    std::lock_guard<std::mutex> lock(s_trackedMutex);
    auto it = s_tracked.find(kitId);
    if (it == s_tracked.end() || it->second.bots < 0)
    {
        return false;
    }
    bots = it->second.bots;
    return true;
}

// Unlock-mode mark for one kit id from the last GCR1 rebuild.
ReinforcementLimits::Mode KitLimitationControl::ModeFor(uint32_t kitId)
{
    std::lock_guard<std::mutex> lock(s_trackedMutex);
    const auto it = s_modes.find(kitId);
    return it != s_modes.end() ? it->second : ReinforcementLimits::Mode::Count;
}

// Returns live base-game limits for the requested kit asset paths from ServerKitLimitationEntity.
KitLimitationControl::ServerLimitsSnapshot KitLimitationControl::SnapshotServerLimits(const std::vector<std::string>& assetPaths)
{
    ServerLimitsSnapshot out;
    std::map<std::pair<int, uint32_t>, KitLimitInfo> rawKits;
    {
        std::lock_guard<std::mutex> lock(s_serverLimitsMutex);
        rawKits = s_serverKitLimits;
        for (const auto& [key, max] : s_serverGroupLimits)
        {
            out[key.first].groups[key.second] = max;
        }
    }
    if (rawKits.empty())
    {
        return out;
    }
    for (const std::string& path : assetPaths)
    {
        if (path.empty())
        {
            continue;
        }
        bool resolved = true;
        const std::vector<uint32_t> ids = ResolveKitIds(path, resolved);
        for (int team = 1; team < kTeamSlots; team++)
        {
            for (uint32_t id : ids)
            {
                const auto it = rawKits.find({ team, id });
                if (it != rawKits.end())
                {
                    out[team].kits[path] = it->second;
                    break;
                }
            }
        }
    }
    return out;
}

void KitLimitationControl::SetBotLimits(
    int teamId,
    const std::unordered_map<std::string, int>& kitCaps,
    const std::unordered_map<std::string, int>& groupCaps,
    const std::unordered_map<std::string, int>& pricePercents)
{
    if (teamId < 1 || teamId >= kTeamSlots)
    {
        return;
    }
    // Resolves each path to its kit ids, keeping the cap (never below 0) for every id.
    const auto byId = [](const std::unordered_map<std::string, int>& caps) {
        std::unordered_map<uint32_t, int32_t> out;
        for (const auto& [path, cap] : caps)
        {
            bool resolved = true;
            for (uint32_t id : ResolveKitIds(path, resolved))
            {
                out[id] = (std::max)(0, cap);
            }
        }
        return out;
    };
    BotLimitRequest request{ byId(kitCaps), byId(groupCaps), byId(pricePercents) };
    std::lock_guard<std::mutex> lock(s_botLimitsMutex);
    if (request.kitCaps == s_botLimits[teamId].kitCaps && request.groupCaps == s_botLimits[teamId].groupCaps &&
        request.pricePercents == s_botLimits[teamId].pricePercents)
    {
        return;
    }
    s_botLimits[teamId] = std::move(request);
    s_botLimitsGen.fetch_add(1, std::memory_order_acq_rel);
}
} // namespace Kyber
