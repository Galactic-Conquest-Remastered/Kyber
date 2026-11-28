// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Enforces GC star-card locks, rarities, 0 skill points, and upgrade blocks in the Customize UI.

#define _WINSOCKAPI_
#include <Entity/NativeEntityManager.h>

#include <Base/Log.h>
#include <Core/Program.h>
#include <Misc/ReflectDump.h>
#include <Misc/SafeMemory.h>
#include <Misc/Diagnostics/TickStats.h>
#include <Misc/StarCardLevels.h>
#include <SDK/SDK.h>
#include <SDK/TypeInfo.h>

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace Kyber
{
namespace StarCardLevels
{
namespace
{
using namespace Reflect;

constexpr uint32_t kInDataHash = 0xa5ddc732;      // StringUtils::HashQuick("InData")
constexpr uint32_t kAbilityListHash = 0x19e8ae75; // PlayerAbilityFilterEntityData UIStarCardListData output

// TypeInfo pointers already checked with ReadableType (checked once per type, then trusted).
std::mutex s_typeMutex;
std::unordered_set<const TypeInfo*> s_goodTypes;

// Cached field offset per (type, name); -1 when absent.
int32_t FieldOffset(const TypeInfo* type, const char* name)
{
    static std::mutex cacheMutex;
    static std::map<std::pair<const TypeInfo*, const char*>, int32_t> cache;
    std::lock_guard<std::mutex> lock(cacheMutex);
    const auto key = std::make_pair(type, name);
    const auto it = cache.find(key);
    if (it != cache.end())
    {
        return it->second;
    }
    const FieldInfoData* field = FindField(type, name);
    const int32_t offset = field != nullptr ? static_cast<int32_t>(field->fieldOffset) : -1;
    cache.emplace(key, offset);
    return offset;
}

// Returns the TypeInfo stored in an object's header when readable, or nullptr.
const TypeInfo* ObjectType(const void* object)
{
    const TypeInfo* type = nullptr;
    if (object == nullptr || !SafeReadMemory(static_cast<const uint8_t*>(object) + sizeof(void*), &type, sizeof(type)) || type == nullptr)
    {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(s_typeMutex);
    if (s_goodTypes.count(type) != 0)
    {
        return type;
    }
    if (!ReadableType(type))
    {
        return nullptr;
    }
    s_goodTypes.insert(type);
    return type;
}

// Name of a checked TypeInfo.
const char* CheckedTypeName(const TypeInfo* type)
{
    return type->typeInfoData->name;
}

// Pointer stored in a named field, or nullptr.
DataContainer* PointerField(const void* object, const TypeInfo* type, const char* name)
{
    const int32_t offset = type != nullptr ? FieldOffset(type, name) : -1;
    DataContainer* value = nullptr;
    if (offset < 0 || !SafeReadMemory(static_cast<const uint8_t*>(object) + offset, &value, sizeof(value)))
    {
        return nullptr;
    }
    return value;
}

// Writes one POD field in a DataContainer when present and writable.
template<typename T>
void WriteField(DataContainer* obj, const TypeInfo* type, const char* name, T value)
{
    const int32_t offset = FieldOffset(type, name);
    if (offset >= 0)
    {
        SafeWriteMemory(reinterpret_cast<uint8_t*>(obj) + offset, &value, sizeof(value));
    }
}

// Unwraps either a direct DataContainer* or a pointer-to-DataContainer* from a PropertyModification value.
DataContainer* UnwrapDataContainer(const void* value)
{
    if (value == nullptr)
    {
        return nullptr;
    }
    if (ObjectType(value) != nullptr)
    {
        return const_cast<DataContainer*>(static_cast<const DataContainer*>(value));
    }
    DataContainer* inner = nullptr;
    if (SafeReadMemory(value, &inner, sizeof(inner)) && inner != nullptr && ObjectType(inner) != nullptr)
    {
        return inner;
    }
    return nullptr;
}

// Reads StarCardData -> AbilityId -> AbilityId (UInt32), or 0 when missing.
uint32_t ReadStarCardAbilityId(const DataContainer* starCard)
{
    const TypeInfo* cardType = ObjectType(starCard);
    if (cardType == nullptr)
    {
        return 0;
    }
    const DataContainer* idObj = PointerField(starCard, cardType, "AbilityId");
    const TypeInfo* idType = ObjectType(idObj);
    const int32_t offset = idType != nullptr ? FieldOffset(idType, "AbilityId") : -1;
    uint32_t abilityId = 0;
    if (offset < 0 || !SafeReadMemory(reinterpret_cast<const uint8_t*>(idObj) + offset, &abilityId, sizeof(abilityId)))
    {
        return 0;
    }
    return abilityId;
}

// Applies GC star-card rarity to a StarCardData instance; returns its resolved AbilityId.
uint32_t SanitizeStarCard(DataContainer* starCard, bool revoked, int forcedRarity)
{
    const TypeInfo* cardType = ObjectType(starCard);
    if (cardType == nullptr)
    {
        return 0;
    }
    const uint32_t abilityId = ReadStarCardAbilityId(starCard);
    if (revoked)
    {
        WriteField<int32_t>(starCard, cardType, "Rarity", 0);
    }
    else if (forcedRarity >= 0)
    {
        WriteField<int32_t>(starCard, cardType, "Rarity", forcedRarity);
    }
    return abilityId;
}

// Enforces GC lock status and rarity on one UIStarCardData instance and returns its lock. A card with no known unlock bit
// keeps the game's own owned/equippable state.
CardLock SanitizeUiStarCard(DataContainer* uiCard, int forcedRarity)
{
    const TypeInfo* uiType = ObjectType(uiCard);
    if (uiType == nullptr)
    {
        return CardLock::Unknown;
    }
    DataContainer* starCard = PointerField(uiCard, uiType, "StarCard");
    const CardLock lock = AbilityLock(ReadStarCardAbilityId(starCard));
    const bool revoked = lock == CardLock::Revoked;
    SanitizeStarCard(starCard, revoked, forcedRarity);
    if (lock == CardLock::Unknown)
    {
        return lock;
    }
    const uint8_t no = 0;
    const uint8_t yes = 1;
    WriteField<uint8_t>(uiCard, uiType, "Owned", revoked ? no : yes);
    WriteField<uint8_t>(uiCard, uiType, "Equippable", revoked ? no : yes);
    WriteField<uint8_t>(uiCard, uiType, "HasBonusLevels", no);
    if (revoked)
    {
        WriteField<uint8_t>(uiCard, uiType, "Equipped", no);
    }
    return lock;
}

// Reads a DataContainer* property slot safely without dereferencing a null PropertyReaderBase pointer.
DataContainer* SafeReadContainerProperty(NativeEntity* entity, const DataContainer* data, uint32_t nameHash)
{
    if (entity == nullptr || data == nullptr || entity->m_entityBus == nullptr)
    {
        return nullptr;
    }
    PropertyReader<DataContainer*> reader;
    DataContext dc;
    DataContext_ctor(entity->m_entityBus, &dc);
    PropertyReaderBase_set(&reader, &dc, data, nameHash, nullptr, nullptr);
    if (!reader.HasConnectionValue())
    {
        return nullptr;
    }
    const void* slot = PropertyReaderBase_get(&reader);
    DataContainer* container = nullptr;
    if (slot == nullptr || !SafeReadMemory(slot, &container, sizeof(container)))
    {
        return nullptr;
    }
    return container;
}

std::atomic<int> s_uiLogBudget{ 16 };

// Sanitizes UIStarCardListData, UIStarCardData, or StarCardData containers when GC limits are active.
void SanitizeContainer(DataContainer* obj)
{
    if (obj == nullptr || !IsUiOverrideActive())
    {
        return;
    }
    const TypeInfo* type = ObjectType(obj);
    if (type == nullptr)
    {
        return;
    }
    const char* name = CheckedTypeName(type);
    const int forcedRarity = LocalTeamStarLevel();
    if (std::strcmp(name, "UIStarCardListData") == 0)
    {
        const int32_t offset = FieldOffset(type, "StarCards");
        const uint8_t* items = nullptr;
        uint32_t count = 0;
        if (offset < 0 || !SafeReadMemory(reinterpret_cast<const uint8_t*>(obj) + offset, &items, sizeof(items)) || items == nullptr ||
            !SafeReadMemory(items - sizeof(uint32_t), &count, sizeof(count)) || count > 4096)
        {
            return;
        }
        uint32_t revokedCount = 0;
        uint32_t unknownCount = 0;
        for (uint32_t i = 0; i < count; i++)
        {
            DataContainer* entry = nullptr;
            if (!SafeReadMemory(items + i * sizeof(void*), &entry, sizeof(entry)) || entry == nullptr)
            {
                continue;
            }
            const CardLock lock = SanitizeUiStarCard(entry, forcedRarity);
            revokedCount += lock == CardLock::Revoked ? 1 : 0;
            unknownCount += lock == CardLock::Unknown ? 1 : 0;
        }
        if (count > 0 && s_uiLogBudget.load(std::memory_order_relaxed) > 0 && s_uiLogBudget.fetch_sub(1, std::memory_order_relaxed) > 0)
        {
            KYBER_LOG(Info, "[GCStarUI] sanitized list cards=" << count << " revoked=" << revokedCount << " unknown=" << unknownCount
                                                               << " rarity=" << forcedRarity);
        }
    }
    else if (std::strcmp(name, "UIStarCardData") == 0)
    {
        SanitizeUiStarCard(obj, forcedRarity);
    }
    else if (std::strcmp(name, "StarCardData") == 0)
    {
        SanitizeStarCard(obj, AbilityLock(ReadStarCardAbilityId(obj)) == CardLock::Revoked, forcedRarity);
    }
}

// Names of the containers SanitizeContainer edits.
constexpr const char* kStarCardTypes[] = { "UIStarCardListData", "UIStarCardData", "StarCardData" };

// True when a declared property type can hold a container SanitizeContainer edits: one of kStarCardTypes or one of
// their base classes. Any other class can only hold unrelated objects, so their values skip the guarded reads.
// Until all three types are registered, every value counts as a possible holder.
bool MayHoldStarCardData(const TypeInfo* declared)
{
    static std::mutex mutex;
    static std::unordered_set<const TypeInfo*> holders;
    static bool built = false;
    if (declared == nullptr || declared->getBasicType() != kTypeCode_Class)
    {
        return true;
    }
    std::lock_guard<std::mutex> lock(mutex);
    if (!built)
    {
        if (g_program == nullptr || g_program->m_entityManager == nullptr)
        {
            return true;
        }
        std::unordered_set<const TypeInfo*> found;
        for (const char* name : kStarCardTypes)
        {
            const TypeInfo* type = g_program->m_entityManager->GetNativeType(name);
            if (type == nullptr)
            {
                static bool loggedMissing = false;
                if (!loggedMissing)
                {
                    loggedMissing = true;
                    KYBER_LOG(Info, "[GCStarUI] star card type " << name << " not registered; checking every value");
                }
                return true;
            }
            for (const ClassInfo* cls = reinterpret_cast<const ClassInfo*>(type);
                 cls != nullptr && found.insert(reinterpret_cast<const TypeInfo*>(cls)).second;)
            {
                const ClassInfo* super = cls->typeInfoData->superClass;
                cls = super != cls ? super : nullptr;
            }
        }
        holders = std::move(found);
        built = true;
        KYBER_LOG(Info, "[GCStarUI] star card holder types=" << holders.size());
    }
    return holders.count(declared) != 0;
}

// GC_TICK_STATS: tallies the declared types of sanitized values and logs the most common every 1000 calls.
void CountSanitizedType(const TypeInfo* declared)
{
    static std::mutex mutex;
    static std::map<const TypeInfo*, int> counts;
    static int calls = 0;
    std::lock_guard<std::mutex> lock(mutex);
    counts[declared]++;
    if (++calls % 1000 != 0)
    {
        return;
    }
    std::vector<std::pair<int, const TypeInfo*>> sorted;
    for (const auto& [type, count] : counts)
    {
        sorted.push_back({ count, type });
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string line;
    for (size_t i = 0; i < sorted.size() && i < 6; i++)
    {
        line += " " + std::to_string(sorted[i].first) + "x " + (sorted[i].second != nullptr ? TypeName(sorted[i].second) : "null");
    }
    KYBER_LOG(Info, "[GCStarUI] sanitized value types after " << calls << " calls:" << line);
}

// True when obj is one of the containers SanitizeContainer edits (GC_TICK_STATS check of MayHoldStarCardData).
bool HoldsStarCardData(DataContainer* obj)
{
    const TypeInfo* type = obj != nullptr ? ObjectType(obj) : nullptr;
    if (type == nullptr)
    {
        return false;
    }
    for (const char* name : kStarCardTypes)
    {
        if (std::strcmp(CheckedTypeName(type), name) == 0)
        {
            return true;
        }
    }
    return false;
}

class GcSkillpointZeroEntity;
std::mutex s_skillpointMutex;
std::unordered_set<GcSkillpointZeroEntity*> s_skillpointEntities;

// Lazily overrides the "Skillpoints" integer property to 0 while GC limits are active.
class GcSkillpointZeroEntity : public KyberEntity<DataContainer>
{
public:
    // Registers this wallet/skillpoint entity for safe post-init tick zeroing.
    GcSkillpointZeroEntity(EntityManager* entityManager, NativeEntity* entity, DataContainer* data)
        : KyberEntity<DataContainer>(entity, data)
    {
        std::lock_guard<std::mutex> lock(s_skillpointMutex);
        s_skillpointEntities.insert(this);
    }

    // Deregisters this wallet/skillpoint entity before destruction.
    void OnDestroy() override
    {
        {
            std::lock_guard<std::mutex> lock(s_skillpointMutex);
            s_skillpointEntities.erase(this);
        }
        KyberEntity<DataContainer>::OnDestroy();
    }

    // Re-applies 0 skillpoints after Frostbite processes any input property change.
    void PropertyChanged(PropertyModification* modification) override
    {
        KyberEntity<DataContainer>::PropertyChanged(modification);
        ApplyZero();
    }

    // Ensures "Skillpoints" reads 0 while GC limits are active; no-op outside GC matches or before init.
    void ApplyZero()
    {
        if (!IsUiOverrideActive() || m_writing || m_nativeEntity == nullptr || m_nativeEntity->m_entityBus == nullptr || !EnsureWriter())
        {
            return;
        }
        if (m_writer.HasConnectionValue())
        {
            // Engine-owned value slot of our own writer: read directly, this runs every frame.
            const void* raw = PropertyWriterBase_get(&m_writer);
            if (raw != nullptr && *static_cast<const int32_t*>(raw) == 0)
            {
                return;
            }
        }
        m_writing = true;
        int32_t zero = 0;
        m_writer.Set(&zero);
        m_writing = false;
        if (!m_loggedZero)
        {
            m_loggedZero = true;
            KYBER_LOG(Info, "[GCStarUI] forced Skillpoints -> 0");
        }
    }

private:
    // Creates the Int32 override on first GC activation.
    bool EnsureWriter()
    {
        if (m_ready)
        {
            return true;
        }
        if (g_program == nullptr || g_program->m_entityManager == nullptr)
        {
            return false;
        }
        const TypeInfo* intType = g_program->m_entityManager->GetNativeType("Int32");
        if (intType == nullptr)
        {
            intType = g_program->m_entityManager->GetNativeType("int");
        }
        if (intType == nullptr)
        {
            return false;
        }
        m_writer = CreateFieldOverride<int32_t>("Skillpoints", intType);
        m_ready = m_writer.HasConnection();
        return m_ready;
    }

    PropertyWriter<int32_t> m_writer;
    bool m_ready = false;
    bool m_writing = false;
    bool m_loggedZero = false;
};

// Sanitizes UIStarCardListData/UIStarCardData objects as they enter DataSourceQueryEntityData:InData.
class GcDataSourceQueryEntity : public KyberEntity<DataContainer>
{
public:
    // Constructs without reading properties so Frostbite finishes NativeEntity initialization first.
    GcDataSourceQueryEntity(EntityManager* entityManager, NativeEntity* entity, DataContainer* data)
        : KyberEntity<DataContainer>(entity, data)
    {}

    // Mutates incoming StarCard objects before DataSourceQueryEntity reads Owned/Rarity/Equippable.
    void PropertyChanged(PropertyModification* modification) override
    {
        if (IsUiOverrideActive())
        {
            TickStats::ProbeScope probe(TickStats::Probe_StarCardQuery);
            if (modification != nullptr && modification->value != nullptr &&
                (modification->nameHash == kInDataHash ||
                    (modification->valueType != nullptr && modification->valueType->getBasicType() == kTypeCode_Class)))
            {
                if (MayHoldStarCardData(modification->valueType))
                {
                    if (TickStats::Enabled())
                    {
                        CountSanitizedType(modification->valueType);
                    }
                    SanitizeContainer(UnwrapDataContainer(modification->value));
                }
                else if (TickStats::Enabled())
                {
                    TickStats::AddProbe(TickStats::Probe_StarCardSkipped, 0);
                    if (HoldsStarCardData(UnwrapDataContainer(modification->value)))
                    {
                        TickStats::AddProbe(TickStats::Probe_StarCardFilterMiss, 0);
                    }
                }
            }
            else if (modification != nullptr && modification->nameHash == kInDataHash)
            {
                SanitizeContainer(SafeReadContainerProperty(m_nativeEntity, m_data, kInDataHash));
            }
        }
        KyberEntity<DataContainer>::PropertyChanged(modification);
    }

    // Sanitizes bound InData before the query executes on an incoming entity event.
    void Event(EntityEvent* event) override
    {
        if (IsUiOverrideActive())
        {
            TickStats::ProbeScope probe(TickStats::Probe_StarCardEvent);
            SanitizeContainer(SafeReadContainerProperty(m_nativeEntity, m_data, kInDataHash));
        }
        KyberEntity<DataContainer>::Event(event);
    }
};

// Sanitizes UIStarCardListData outputs produced by PlayerAbilityFilterEntity.
class GcPlayerAbilityFilterEntity : public KyberEntity<DataContainer>
{
public:
    // Constructs without reading properties so Frostbite finishes NativeEntity initialization first.
    GcPlayerAbilityFilterEntity(EntityManager* entityManager, NativeEntity* entity, DataContainer* data)
        : KyberEntity<DataContainer>(entity, data)
    {}

    // Re-sanitizes the filter list whenever filter inputs update.
    void PropertyChanged(PropertyModification* modification) override
    {
        KyberEntity<DataContainer>::PropertyChanged(modification);
        SanitizeOutput();
    }

    // Re-sanitizes the filter list after filter events execute.
    void Event(EntityEvent* event) override
    {
        KyberEntity<DataContainer>::Event(event);
        SanitizeOutput();
    }

private:
    // Reads the entity's UIStarCardListData property and enforces GC card states.
    void SanitizeOutput()
    {
        if (!IsUiOverrideActive())
        {
            return;
        }
        TickStats::ProbeScope probe(TickStats::Probe_StarCardFilter);
        SanitizeContainer(SafeReadContainerProperty(m_nativeEntity, m_data, kAbilityListHash));
    }
};

// Blocks star-card crafting/upgrade events while GC limits are active.
class GcCardCraftingEntity : public KyberEntity<DataContainer>
{
public:
    // Constructs the crafting guard wrapper.
    GcCardCraftingEntity(EntityManager* entityManager, NativeEntity* entity, DataContainer* data)
        : KyberEntity<DataContainer>(entity, data)
    {}

    // Drops incoming craft/upgrade trigger events when GC limits are active.
    void Event(EntityEvent* event) override
    {
        if (IsUiOverrideActive())
        {
            KYBER_LOG(Info, "[GCStarUI] blocked card crafting event");
            return;
        }
        KyberEntity<DataContainer>::Event(event);
    }
};

// Generic factory matching KB_INTERNAL_IMPLEMENT_ENTITY's creator signature.
template<class W>
KyberEntityBase* CreateUiWrapper(EntityManager* entityManager, NativeEntity* entity, DataContainer* data)
{
    return new W(entityManager, entity, data);
}

// Registers the GC customize-screen UI entity wrappers unconditionally; hooks are no-ops outside GC matches.
bool RegisterStarCardUiCreators()
{
    static EntityStaticRegistrar wallet("ClientWalletStatusEntityData", CreateUiWrapper<GcSkillpointZeroEntity>, false);
    static EntityStaticRegistrar skillpoints("ClientSkillpointInfoEntityData", CreateUiWrapper<GcSkillpointZeroEntity>, false);
    static EntityStaticRegistrar query("DataSourceQueryEntityData", CreateUiWrapper<GcDataSourceQueryEntity>, false);
    static EntityStaticRegistrar filter("PlayerAbilityFilterEntityData", CreateUiWrapper<GcPlayerAbilityFilterEntity>, false);
    static EntityStaticRegistrar craft("ClientCardCraftingEntityData", CreateUiWrapper<GcCardCraftingEntity>, false);
    return true;
}

[[maybe_unused]] const bool s_starCardUiRegistered = RegisterStarCardUiCreators();
} // namespace

// Re-zeros active wallet entities from Poll so late-arriving GCS1/GCU1 or async wallet refreshes stay 0.
void TickStarCardUi()
{
    if (!IsUiOverrideActive())
    {
        return;
    }
    TickStats::ProbeScope probe(TickStats::Probe_StarCardTick);
    std::lock_guard<std::mutex> lock(s_skillpointMutex);
    for (GcSkillpointZeroEntity* entity : s_skillpointEntities)
    {
        if (entity != nullptr)
        {
            entity->ApplyZero();
        }
    }
}
} // namespace StarCardLevels
} // namespace Kyber
