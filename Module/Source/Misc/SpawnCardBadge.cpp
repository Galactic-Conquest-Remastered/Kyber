// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Native reinforcement badges on each spawn-screen card: what players may still spawn ("7P", or "X" for a locked
// unlock-mode kit) top-left, and what the team's bots may still spawn from their own pool ("3B") top-right.
// The card layer gets plates and text elements cloned from the card's own price text, so the badges use the game font,
// scale, move, fade and hide with the card. Works on the stock card and on mod variants (IOI, BF+) that keep its names.

#define _WINSOCKAPI_
#include <Misc/SpawnCardBadge.h>

#include <Base/Log.h>
#include <Core/DebugHooks.h>
#include <Core/Program.h>
#include <Entity/NativeEntityManager.h>
#include <Misc/Diagnostics/TickStats.h>
#include <Misc/KitLimitationControl.h>
#include <Misc/ReflectDump.h>
#include <SDK/Funcs.h>
#include <SDK/SDK.h>
#include <Utilities/StringUtils.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_set>
#include <string>
#include <unordered_map>
#include <vector>

namespace Kyber
{
namespace
{
using namespace Reflect;

constexpr const char* kBadgeTextName = "GcCardCount";
constexpr const char* kBadgePlateName = "GcCardCountPlate";
constexpr uint32_t kBadgeTextNameHash = 0x6C0C0002;  // Distinct from every stock InstanceNameHash we saw.
constexpr uint32_t kBadgePlateNameHash = 0x6C0C0001;
constexpr const char* kBotTextName = "GcCardBots";
constexpr const char* kBotPlateName = "GcCardBotsPlate";
constexpr uint32_t kBotTextNameHash = 0x6C0C0004;
constexpr uint32_t kBotPlateNameHash = 0x6C0C0003;
constexpr uint32_t kCharacterClassIdDataHash = 0x128f5f2f; // HashQuick("CharacterClassIdData")
constexpr size_t kDataContainerHeader = 0x18;              // vtable, m_dcType, refcount, flags, compartment.
constexpr float kStockCardSize = 112.0f;

// Badge look: --title text on a black plate; --bad text when depleted.
constexpr float kTextColor[3] = { 0.867f, 0.906f, 0.925f }; // #dde7ec
constexpr float kEmptyColor[3] = { 0.894f, 0.329f, 0.247f }; // #e4543f
constexpr float kPlateAlpha = 0.9f;
constexpr const char* kLockedMark = "X"; // Unlock-mode kit not bought yet.
constexpr const char* kPlayerSuffix = "P";
constexpr const char* kBotSuffix = "B";

// "0" in GC_CARD_COUNTS turns the badge off.
bool BadgeEnabled()
{
    static const bool enabled = []() {
        const char* value = std::getenv("GC_CARD_COUNTS");
        return value == nullptr || std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

// GC_CARD_COUNTS_DEBUG=1 logs patching and card pairing.
bool DebugLog()
{
    static const bool enabled = []() {
        const char* value = std::getenv("GC_CARD_COUNTS_DEBUG");
        return value != nullptr && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}

// Pushes a value into a native entity input the way a property connection would, for inputs that have no connection.
void NotifyInput(KyberEntityBase* entity, const char* fieldName, void* value, const char* typeName)
{
    const TypeInfo* type = g_program != nullptr && g_program->m_entityManager != nullptr
                               ? g_program->m_entityManager->GetNativeType(typeName)
                               : nullptr;
    if (entity == nullptr || type == nullptr)
    {
        return;
    }
    PropertyModification modification{ StringUtils::HashQuick(fieldName), value, const_cast<TypeInfo*>(type) };
    entity->KyberEntityBase::PropertyChanged(&modification);
}

// Cached byte offset of a named field per TypeInfo; -1 when absent. Keeps hot create paths free of VirtualQuery.
int32_t FieldOffset(const TypeInfo* type, const char* fieldName)
{
    static std::mutex cacheMutex;
    static std::map<std::pair<const TypeInfo*, const char*>, int32_t> cache;
    if (type == nullptr)
    {
        return -1;
    }
    std::lock_guard<std::mutex> lock(cacheMutex);
    const auto key = std::make_pair(type, fieldName);
    const auto it = cache.find(key);
    if (it != cache.end())
    {
        return it->second;
    }
    int32_t offset = -1;
    if (ReadableType(type))
    {
        const FieldInfoData* field = FindField(type, fieldName);
        if (field != nullptr)
        {
            offset = static_cast<int32_t>(field->fieldOffset);
        }
    }
    cache.emplace(key, offset);
    return offset;
}

// Address of a named field inside a live DataContainer, or nullptr.
uint8_t* FieldPtr(const DataContainer* data, const char* fieldName)
{
    if (data == nullptr)
    {
        return nullptr;
    }
    const int32_t offset = FieldOffset(data->getType(), fieldName);
    return offset < 0 ? nullptr : const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(data)) + offset;
}

// InstanceName of a UI element/container, or nullptr.
const char* InstanceName(const DataContainer* data)
{
    const uint8_t* slot = FieldPtr(data, "InstanceName");
    if (slot == nullptr)
    {
        return nullptr;
    }
    const char* text = *reinterpret_cast<const char* const*>(slot);
    return reinterpret_cast<uintptr_t>(text) <= 0x10000 ? nullptr : text;
}

// Elements list of a layer or container, or nullptr.
FBArray<DataContainer*>* ElementsOf(const DataContainer* data)
{
    return reinterpret_cast<FBArray<DataContainer*>*>(FieldPtr(data, "Elements"));
}

// Element count of an FBArray (count lives just before the data).
uint32_t CountOf(const FBArray<DataContainer*>* array)
{
    if (array == nullptr || array->m_data == nullptr)
    {
        return 0;
    }
    return reinterpret_cast<const uint32_t*>(array->m_data)[-1];
}

// First element of a list whose InstanceName equals name, or nullptr.
DataContainer* FindByName(const FBArray<DataContainer*>* array, const char* name)
{
    const uint32_t count = CountOf(array);
    for (uint32_t i = 0; i < count; i++)
    {
        DataContainer* element = array->m_data[i];
        const char* text = element != nullptr ? InstanceName(element) : nullptr;
        if (text != nullptr && std::strcmp(text, name) == 0)
        {
            return element;
        }
    }
    return nullptr;
}

// First element of a list whose type name equals typeName, or nullptr.
DataContainer* FindByType(const FBArray<DataContainer*>* array, const char* typeName)
{
    const uint32_t count = CountOf(array);
    for (uint32_t i = 0; i < count; i++)
    {
        DataContainer* element = array->m_data[i];
        if (element != nullptr && std::strcmp(element->getType()->getName(), typeName) == 0)
        {
            return element;
        }
    }
    return nullptr;
}

// Writes a POD value into a named field when the field exists.
template<typename T>
void SetField(DataContainer* data, const char* fieldName, const T& value)
{
    uint8_t* slot = FieldPtr(data, fieldName);
    if (slot != nullptr)
    {
        std::memcpy(slot, &value, sizeof(T));
    }
}

// Writes two floats (Vec2 / UIElementOffset / UIElementAnchor / UIElementRectExpansion head) into a named field.
void SetPair(DataContainer* data, const char* fieldName, float x, float y)
{
    uint8_t* slot = FieldPtr(data, fieldName);
    if (slot != nullptr)
    {
        const float pair[2] = { x, y };
        std::memcpy(slot, pair, sizeof(pair));
    }
}

// Reads the first float of a two-float field, or fallback.
float GetPairX(const DataContainer* data, const char* fieldName, float fallback)
{
    const uint8_t* slot = FieldPtr(data, fieldName);
    float x = fallback;
    if (slot != nullptr)
    {
        std::memcpy(&x, slot, sizeof(x));
    }
    return x > 8.0f && x < 1024.0f ? x : fallback;
}

// Writes a Vec3 color into the Color field.
void SetColor(DataContainer* data, const float rgb[3])
{
    uint8_t* slot = FieldPtr(data, "Color");
    if (slot != nullptr)
    {
        std::memcpy(slot, rgb, sizeof(float) * 3);
    }
}

// New container of the template's type with the template's field bytes. Referenced once more so the level unload never frees it.
DataContainer* CloneElement(const DataContainer* source)
{
    const TypeInfo* type = source != nullptr ? source->getType() : nullptr;
    if (type == nullptr || type->typeInfoData == nullptr || g_program == nullptr || g_program->m_entityManager == nullptr)
    {
        return nullptr;
    }
    const size_t totalSize = type->typeInfoData->totalSize;
    if (totalSize <= kDataContainerHeader)
    {
        return nullptr;
    }
    DataContainer* clone = g_program->m_entityManager->CreateContainer<DataContainer>(type);
    if (clone == nullptr)
    {
        return nullptr;
    }
    std::memcpy(reinterpret_cast<uint8_t*>(clone) + kDataContainerHeader, reinterpret_cast<const uint8_t*>(source) + kDataContainerHeader,
        totalSize - kDataContainerHeader);
    clone->addRef();
    return clone;
}

std::mutex s_patchMutex;

// InputElement data of spawn card layers; only entities built from these get the input wrapper.
std::mutex s_cardInputDataMutex;
std::unordered_set<const DataContainer*> s_cardInputData;

// Records a spawn card's InputElement data.
void RememberCardInput(const DataContainer* input)
{
    if (input != nullptr)
    {
        std::lock_guard<std::mutex> lock(s_cardInputDataMutex);
        s_cardInputData.insert(input);
    }
}

// True when the data is a spawn card's InputElement.
bool IsCardInput(const DataContainer* data)
{
    std::lock_guard<std::mutex> lock(s_cardInputDataMutex);
    return s_cardInputData.count(data) != 0;
}

// One badge corner: its element names and where it sits on the card.
struct BadgeSpec
{
    const char* plateName;
    uint32_t plateHash;
    const char* textName;
    uint32_t textHash;
    float anchorX; // 0 = left edge, 1 = right edge.
    float offsetX; // Inset from that edge (negative from the right).
};

// Styles a cloned plate (square black chip, hidden until the card has a tracked count) and its text (the card's own
// price font, centered on the plate) for one corner.
void StyleBadge(DataContainer* plate, DataContainer* text, const BadgeSpec& spec, float badgeW, float badgeH, float inset)
{
    SetField(plate, "InstanceName", spec.plateName);
    SetField(plate, "InstanceNameHash", spec.plateHash);
    SetPair(plate, "Size", badgeW, badgeH);
    SetPair(plate, "Anchor", spec.anchorX, 0.0f);
    SetPair(plate, "Offset", spec.offsetX, inset);
    SetPair(plate, "Position", 0.0f, 0.0f);
    SetPair(plate, "Expansion", 0.0f, 0.0f);
    SetField(plate, "UseSeparateCornerRoundness", false);
    SetField(plate, "CornerRoundness", 0.0f);
    SetField(plate, "RenderOnTopOffset", int32_t(6));
    SetField(plate, "Alpha", kPlateAlpha);
    SetField(plate, "Visible", false);
    const float black[3] = { 0.0f, 0.0f, 0.0f };
    SetColor(plate, black);

    SetField(text, "InstanceName", spec.textName);
    SetField(text, "InstanceNameHash", spec.textHash);
    SetPair(text, "Size", badgeW, badgeH);
    SetPair(text, "Anchor", spec.anchorX, 0.0f);
    SetPair(text, "Offset", spec.offsetX, inset);
    SetPair(text, "Position", 0.0f, 0.0f);
    SetPair(text, "Expansion", 0.0f, 0.0f);
    SetField(text, "RenderOnTopOffset", int32_t(7));
    SetField(text, "OverflowPolicy", int32_t(6)); // UITextOverflowPolicy_ShrinkText
    SetField(text, "MinimumFontSize", 10.0f);
    SetField(text, "Alpha", 1.0f);
    SetField(text, "Visible", true);
    SetColor(text, kTextColor);
}

// Adds the player and bot badges to one spawn card layer. Returns false when the layer is not a spawn card.
bool PatchCardLayer(DataContainer* layer)
{
    FBArray<DataContainer*>* elements = ElementsOf(layer);
    if (DebugLog())
    {
        static int s_layerLogs = 0;
        if (s_layerLogs < 60)
        {
            s_layerLogs++;
            std::string names;
            const uint32_t count = CountOf(elements);
            for (uint32_t i = 0; i < count && i < 12; i++)
            {
                const char* n = elements->m_data[i] != nullptr ? InstanceName(elements->m_data[i]) : nullptr;
                names += n != nullptr ? n : "?";
                names += ",";
            }
            KYBER_LOG(Info, "[GCCardBadge] layer=" << layer << " elements=" << count << " [" << names << "]");
        }
    }
    if (elements == nullptr || FindByName(elements, "CharacterUnavailablePattern") == nullptr)
    {
        return false;
    }
    RememberCardInput(FindByName(elements, "InputElement"));
    if (FindByName(elements, kBadgeTextName) != nullptr)
    {
        return true;
    }
    DataContainer* selection = FindByName(elements, "SelectionContainer");
    FBArray<DataContainer*>* selectionElements = ElementsOf(selection);
    DataContainer* textTemplate = FindByName(selectionElements, "PriceToSpawn");
    DataContainer* plateTemplate = FindByType(selectionElements, "RectangleElementData");
    if (textTemplate == nullptr || plateTemplate == nullptr)
    {
        static bool s_warned = false;
        if (!s_warned)
        {
            s_warned = true;
            KYBER_LOG(Warning, "[GCCardBadge] spawn card layer without PriceToSpawn/rectangle template; no badge");
        }
        return false;
    }

    const float cardSize = GetPairX(FindByName(elements, "InputElement"), "Size", kStockCardSize);
    const float k = cardSize / kStockCardSize;
    // Scales with the card (112 stock, 72 IOI); two chips per card, so each stays under half the card width (the font
    // shrinks to fit on IOI's small cards).
    const float badgeW = std::max(30.0f, 40.0f * k);
    const float badgeH = std::max(18.0f, 22.0f * k);
    const float inset = std::max(2.0f, 4.0f * k);

    // Players top-left, bots top-right (anchor x 1, offset back in from the right edge).
    const BadgeSpec specs[2] = {
        { kBadgePlateName, kBadgePlateNameHash, kBadgeTextName, kBadgeTextNameHash, 0.0f, inset },
        { kBotPlateName, kBotPlateNameHash, kBotTextName, kBotTextNameHash, 1.0f, -inset },
    };
    DataContainer* added[4] = {};
    for (int i = 0; i < 2; i++)
    {
        added[i * 2] = CloneElement(plateTemplate);
        added[i * 2 + 1] = CloneElement(textTemplate);
        if (added[i * 2] == nullptr || added[i * 2 + 1] == nullptr)
        {
            KYBER_LOG(Warning, "[GCCardBadge] element clone failed; no badge");
            return false;
        }
        StyleBadge(added[i * 2], added[i * 2 + 1], specs[i], badgeW, badgeH, inset);
    }

    const uint32_t before = CountOf(elements);
    elements->extend(4);
    for (int i = 0; i < 4; i++)
    {
        elements->m_data[before + i] = added[i];
    }
    KYBER_LOG(Info, "[GCCardBadge] badge added to spawn card layer=" << layer << " card=" << cardSize << " elements " << before << "->"
                                                                     << CountOf(elements));
    return true;
}

// Card pairing: entity bus of a card -> its CharacterId (KitLimitation kit id).
std::recursive_mutex s_cardMutex;
std::unordered_map<const void*, uint32_t> s_kitByBus;
class GcCardSource;
class GcBadgeText;
class GcBadgeToggle;
class GcCardInput;
std::vector<GcCardSource*> s_sources;
std::vector<GcBadgeText*> s_texts;
std::unordered_map<const void*, GcBadgeToggle*> s_plateByBus;
std::unordered_map<const void*, GcBadgeToggle*> s_botPlateByBus;
std::unordered_map<const void*, GcCardInput*> s_inputByBus;

// CharacterId of the object at p, probing safely: p itself, then the pointer it holds, then a PropertyWrapper's object slot (+24).
// Property values for object inputs are not always a plain DataContainer*, so no virtual call happens before the TypeInfo checks out.
uint32_t ProbeCharacterId(const void* p, int depth)
{
    if (p == nullptr || reinterpret_cast<uintptr_t>(p) < 0x10000)
    {
        return 0;
    }
    const TypeInfo* type = nullptr;
    if (SafeRead(static_cast<const uint8_t*>(p) + sizeof(void*), &type, sizeof(type)) && ReadableType(type) &&
        FindField(type, "CharacterId") != nullptr)
    {
        uint32_t id = 0;
        if (ReadU32(p, type, "CharacterId", id))
        {
            if (DebugLog())
            {
                static int s_logs = 0;
                if (s_logs++ < 4)
                {
                    KYBER_LOG(Info, "[GCCardBadge] card data type=" << TypeName(type) << " depth=" << depth);
                }
            }
            return id;
        }
    }
    if (depth <= 0)
    {
        return 0;
    }
    const void* inner = nullptr;
    if (SafeRead(p, &inner, sizeof(inner)))
    {
        if (const uint32_t id = ProbeCharacterId(inner, depth - 1))
        {
            return id;
        }
    }
    if (SafeRead(static_cast<const uint8_t*>(p) + 24, &inner, sizeof(inner)))
    {
        return ProbeCharacterId(inner, depth - 1);
    }
    return 0;
}

// Watches a card's CharacterClassInfo input and records which kit the card's bus shows.
class GcCardSource : public KyberEntity<DataContainer>
{
public:
    // Registers the source and reads any value delivered before the wrapper existed.
    GcCardSource(NativeEntity* entity, DataContainer* data)
        : KyberEntity<DataContainer>(entity, data)
    {}

    // Records the CharacterId whenever the card's data changes.
    void PropertyChanged(PropertyModification* modification) override
    {
        KyberEntity<DataContainer>::PropertyChanged(modification);
        if (modification == nullptr || modification->nameHash != kCharacterClassIdDataHash || modification->value == nullptr)
        {
            return;
        }
        Record(ProbeCharacterId(modification->value, 2));
    }

    // Reads the connected value once when no change has arrived yet; retries next tick while its storage is not there.
    void Poll()
    {
        if (m_polled)
        {
            return;
        }
        m_polled = true;
        PropertyReader<DataContainer*> reader = GetFieldReader<DataContainer*>("CharacterClassIdData");
        if (!reader.HasConnectionValue())
        {
            return;
        }
        // PropertyReader<T>::Get() dereferences this slot unchecked; during loading it can still be null.
        const void* slot = reader.PropertyReaderBase::Get();
        const void* value = nullptr;
        if (slot == nullptr || !SafeRead(slot, &value, sizeof(value)))
        {
            m_polled = false;
            return;
        }
        Record(ProbeCharacterId(value, 2));
    }

    // Unregisters the bus before the native entity goes away.
    void OnDestroy() override
    {
        {
            std::lock_guard<std::recursive_mutex> lock(s_cardMutex);
            const auto it = s_kitByBus.find(Bus());
            if (it != s_kitByBus.end() && it->second == m_id)
            {
                s_kitByBus.erase(it);
            }
            s_sources.erase(std::remove(s_sources.begin(), s_sources.end(), this), s_sources.end());
        }
        KyberEntityBase::OnDestroy();
    }

    // Entity bus shared with the card's other elements.
    const void* Bus() const
    {
        return m_nativeEntity != nullptr ? m_nativeEntity->m_entityBus : nullptr;
    }

private:
    // Stores the card's kit id for its bus.
    void Record(uint32_t id)
    {
        m_polled = true;
        if (id == 0 || id == m_id)
        {
            return;
        }
        m_id = id;
        KitLimitationControl::NoteSpawnCard(id);
        std::lock_guard<std::recursive_mutex> lock(s_cardMutex);
        s_kitByBus[Bus()] = id;
        if (DebugLog())
        {
            KYBER_LOG(Info, "[GCCardBadge] card bus=" << Bus() << " kit=0x" << std::hex << id << std::dec);
        }
    }

    uint32_t m_id = 0;
    bool m_polled = false;
};


// Shows or hides one card's badge plate.
class GcBadgeToggle : public KyberEntity<DataContainer>
{
public:
    // Registers the element under its card bus in the given registry.
    GcBadgeToggle(NativeEntity* entity, DataContainer* data, std::unordered_map<const void*, GcBadgeToggle*>& registry)
        : KyberEntity<DataContainer>(entity, data)
        , m_registry(registry)
    {
        std::lock_guard<std::recursive_mutex> lock(s_cardMutex);
        m_registry[Bus()] = this;
    }

    // Unregisters before the native entity goes away.
    void OnDestroy() override
    {
        {
            std::lock_guard<std::recursive_mutex> lock(s_cardMutex);
            const auto it = m_registry.find(Bus());
            if (it != m_registry.end() && it->second == this)
            {
                m_registry.erase(it);
            }
        }
        KyberEntityBase::OnDestroy();
    }

    // Writes Visible when it changes.
    void SetShown(bool shown)
    {
        if (m_hasState && m_shown == shown)
        {
            return;
        }
        if (!m_ready && !m_tried)
        {
            m_tried = true;
            const TypeInfo* boolType = g_program->m_entityManager->GetNativeType("Boolean");
            if (boolType != nullptr)
            {
                m_writer = CreateFieldOverride<bool>("Visible", boolType);
                m_ready = m_writer.HasConnection();
            }
        }
        if (m_ready)
        {
            m_writer.Set(&shown);
        }
        else
        {
            NotifyInput(this, "Visible", &shown, "Boolean");
        }
        m_shown = shown;
        m_hasState = true;
    }

    // Entity bus shared with the card's other elements.
    const void* Bus() const
    {
        return m_nativeEntity != nullptr ? m_nativeEntity->m_entityBus : nullptr;
    }

private:
    std::unordered_map<const void*, GcBadgeToggle*>& m_registry;
    PropertyWriter<bool> m_writer;
    bool m_ready = false;
    bool m_tried = false;
    bool m_shown = false;
    bool m_hasState = false;
};

// Turns a spawn card's mouse and button input off while its kit is at 0, so the card cannot be picked.
class GcCardInput : public KyberEntity<DataContainer>
{
public:
    // Registers the input element under its card bus.
    GcCardInput(NativeEntity* entity, DataContainer* data)
        : KyberEntity<DataContainer>(entity, data)
    {
        std::lock_guard<std::recursive_mutex> lock(s_cardMutex);
        s_inputByBus[Bus()] = this;
    }

    // Unregisters before the native entity goes away.
    void OnDestroy() override
    {
        {
            std::lock_guard<std::recursive_mutex> lock(s_cardMutex);
            const auto it = s_inputByBus.find(Bus());
            if (it != s_inputByBus.end() && it->second == this)
            {
                s_inputByBus.erase(it);
            }
        }
        KyberEntityBase::OnDestroy();
    }

    // Writes ListensToMouse/ListensToButton when the blocked state changes.
    void SetBlocked(bool blocked)
    {
        if (m_hasState && m_blocked == blocked)
        {
            return;
        }
        bool listens = !blocked;
        NotifyInput(this, "ListensToMouse", &listens, "Boolean");
        NotifyInput(this, "ListensToButton", &listens, "Boolean");
        m_blocked = blocked;
        m_hasState = true;
    }

    // Entity bus shared with the card's other elements.
    const void* Bus() const
    {
        return m_nativeEntity != nullptr ? m_nativeEntity->m_entityBus : nullptr;
    }

private:
    bool m_blocked = false;
    bool m_hasState = false;
};

// Writes one card's player or bot count into its badge text.
class GcBadgeText : public KyberEntity<DataContainer>
{
public:
    // Registers the text for the badge updater; bots is true for the top-right bot count.
    GcBadgeText(NativeEntity* entity, DataContainer* data, bool bots)
        : KyberEntity<DataContainer>(entity, data)
        , m_bots(bots)
    {
        std::lock_guard<std::recursive_mutex> lock(s_cardMutex);
        s_texts.push_back(this);
    }

    // Unregisters before the native entity goes away.
    void OnDestroy() override
    {
        {
            std::lock_guard<std::recursive_mutex> lock(s_cardMutex);
            s_texts.erase(std::remove(s_texts.begin(), s_texts.end(), this), s_texts.end());
        }
        KyberEntityBase::OnDestroy();
    }

    // Writes the text and color when they change; empty text hides the count.
    void Show(const std::string& text, bool empty)
    {
        if (text == m_lastText && empty == m_lastEmpty && m_hasState)
        {
            return;
        }
        char* copy = StringUtils::CopyWithArena(text);
        if (copy == nullptr)
        {
            return;
        }
        const float* rgb = empty ? kEmptyColor : kTextColor;
        Vec3 color(rgb[0], rgb[1], rgb[2]);
        if (EnsureWriters())
        {
            m_textWriter.Set(&copy);
        }
        else
        {
            NotifyInput(this, "Text", &copy, "CString");
        }
        if (m_colorReady)
        {
            m_colorWriter.Set(&color);
        }
        else
        {
            NotifyInput(this, "Color", &color, "Vec3");
        }
        m_lastText = text;
        m_lastEmpty = empty;
        m_hasState = true;
    }

    // Entity bus shared with the card's other elements.
    const void* Bus() const
    {
        return m_nativeEntity != nullptr ? m_nativeEntity->m_entityBus : nullptr;
    }

    // True once the Text writer exists (diagnostics).
    bool Ready() const
    {
        return m_textReady;
    }

    // True for the bot count badge.
    bool IsBots() const
    {
        return m_bots;
    }

private:
    // Creates the Text (and Color) writers once the native types exist.
    bool EnsureWriters()
    {
        if (m_textReady || m_tried)
        {
            return m_textReady;
        }
        m_tried = true;
        const TypeInfo* stringType = g_program->m_entityManager->GetNativeType("CString");
        if (stringType == nullptr)
        {
            return false;
        }
        m_textWriter = CreateFieldOverride<char*>("Text", stringType);
        m_textReady = m_textWriter.HasConnection();
        const TypeInfo* vecType = g_program->m_entityManager->GetNativeType("Vec3");
        if (vecType != nullptr)
        {
            m_colorWriter = CreateFieldOverride<Vec3>("Color", vecType);
            m_colorReady = m_colorWriter.HasConnection();
        }
        return m_textReady;
    }

    PropertyWriter<char*> m_textWriter;
    PropertyWriter<Vec3> m_colorWriter;
    bool m_textReady = false;
    bool m_colorReady = false;
    bool m_tried = false;
    bool m_hasState = false;
    bool m_lastEmpty = false;
    bool m_bots = false;
    std::string m_lastText;
};

// Refreshes every live badge a few times a second from the GCR1 counts.
class SpawnCardBadgeUpdater : public GenericUpdateListener
{
public:
    // Pairs badges with card kits and writes their counts.
    void Update(UpdateType type, const UpdateParameters& params) override
    {
        (void)type;
        (void)params;
        if (!BadgeEnabled())
        {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - m_last < std::chrono::milliseconds(150))
        {
            return;
        }
        m_last = now;
        TickStats::ProbeScope probe(TickStats::Probe_SpawnBadge);

        std::vector<GcCardSource*> sources;
        {
            std::lock_guard<std::recursive_mutex> lock(s_cardMutex);
            sources = s_sources;
        }
        for (GcCardSource* source : sources)
        {
            source->Poll();
        }

        std::lock_guard<std::recursive_mutex> lock(s_cardMutex);
        for (GcBadgeText* text : s_texts)
        {
            const void* bus = text->Bus();
            const auto kit = s_kitByBus.find(bus);
            int cur = 0;
            int start = 0;
            const bool known = kit != s_kitByBus.end();
            const bool tracked = known && KitLimitationControl::CountFor(kit->second, cur, start);
            const ReinforcementLimits::Mode mode = known ? KitLimitationControl::ModeFor(kit->second) : ReinforcementLimits::Mode::Count;
            const bool lockedMark = tracked && mode == ReinforcementLimits::Mode::Locked && cur <= 0;
            if (text->IsBots())
            {
                int bots = 0;
                const bool shown = tracked && !lockedMark && KitLimitationControl::BotsFor(kit->second, bots);
                text->Show(shown ? std::to_string(std::max(0, bots)) + kBotSuffix : std::string(), shown && bots <= 0);
                const auto plate = s_botPlateByBus.find(bus);
                if (plate != s_botPlateByBus.end())
                {
                    plate->second->SetShown(shown);
                }
                continue;
            }
            if (lockedMark)
            {
                // Unlock mode, not bought: X instead of 0.
                text->Show(kLockedMark, true);
            }
            else if (tracked)
            {
                text->Show(std::to_string(std::max(0, cur)) + kPlayerSuffix, cur <= 0);
            }
            else
            {
                text->Show("", false);
            }
            const auto plate = s_plateByBus.find(bus);
            if (plate != s_plateByBus.end())
            {
                plate->second->SetShown(tracked);
            }
            const auto input = s_inputByBus.find(bus);
            if (input != s_inputByBus.end())
            {
                input->second->SetBlocked(tracked && cur <= 0);
            }
            if (DebugLog() && m_diagLogs < 40)
            {
                m_diagLogs++;
                KYBER_LOG(Info, "[GCCardBadge] diag bus=" << bus << " kit=0x" << std::hex << (kit != s_kitByBus.end() ? kit->second : 0)
                                                          << std::dec << " tracked=" << tracked << " mode=" << static_cast<int>(mode) << " cur=" << cur << " start=" << start
                                                          << " plate=" << (plate != s_plateByBus.end()) << " textReady=" << text->Ready()
                                                          << " texts=" << s_texts.size() << " plates=" << s_plateByBus.size());
            }
        }
    }

private:
    std::chrono::steady_clock::time_point m_last{};
    int m_diagLogs = 0;
};

SpawnCardBadgeUpdater s_badgeUpdater;
KB_REGISTER_GENERIC_UPDATE_LISTENER(s_badgeUpdater, UpdateType_Client_PostFrame);

// Creator for CharacterClassInfoEntityData (every instance; the type is specific to character cards).
KyberEntityBase* CreateCardSource(EntityManager* entityManager, NativeEntity* entity, DataContainer* data)
{
    (void)entityManager;
    auto* source = new GcCardSource(entity, data);
    std::lock_guard<std::recursive_mutex> lock(s_cardMutex);
    s_sources.push_back(source);
    return source;
}

// Creator for TextElementData: wraps only our badge texts.
KyberEntityBase* CreateBadgeText(EntityManager* entityManager, NativeEntity* entity, DataContainer* data)
{
    (void)entityManager;
    const char* name = InstanceName(data);
    if (name == nullptr)
    {
        return nullptr;
    }
    if (std::strcmp(name, kBadgeTextName) == 0)
    {
        return new GcBadgeText(entity, data, false);
    }
    return std::strcmp(name, kBotTextName) == 0 ? new GcBadgeText(entity, data, true) : nullptr;
}

// Creator for RectangleElementData: wraps only our badge plates.
KyberEntityBase* CreateBadgePlate(EntityManager* entityManager, NativeEntity* entity, DataContainer* data)
{
    (void)entityManager;
    const char* name = InstanceName(data);
    if (name == nullptr)
    {
        return nullptr;
    }
    if (std::strcmp(name, kBadgePlateName) == 0)
    {
        return new GcBadgeToggle(entity, data, s_plateByBus);
    }
    return std::strcmp(name, kBotPlateName) == 0 ? new GcBadgeToggle(entity, data, s_botPlateByBus) : nullptr;
}

// Creator for InputElementData: wraps only spawn card inputs (other menus have InputElements too).
KyberEntityBase* CreateCardInput(EntityManager* entityManager, NativeEntity* entity, DataContainer* data)
{
    (void)entityManager;
    return IsCardInput(data) ? new GcCardInput(entity, data) : nullptr;
}

// Registers the wrappers unless GC_CARD_COUNTS=0.
bool RegisterBadgeCreators()
{
    if (!BadgeEnabled())
    {
        return false;
    }
    static EntityStaticRegistrar source("CharacterClassInfoEntityData", CreateCardSource, false);
    static EntityStaticRegistrar text("TextElementData", CreateBadgeText, false);
    static EntityStaticRegistrar plate("RectangleElementData", CreateBadgePlate, false);
    static EntityStaticRegistrar input("InputElementData", CreateCardInput, false);
    return true;
}

[[maybe_unused]] const bool s_badgeRegistered = RegisterBadgeCreators();
} // namespace

namespace SpawnCardBadge
{
// Patches each UIElementLayerEntityData once; only spawn card layers change.
void PatchBeforeCreate(const char* typeName, DataContainer* data)
{
    if (typeName == nullptr || data == nullptr || std::strcmp(typeName, "UIElementLayerEntityData") != 0 || !BadgeEnabled())
    {
        return;
    }
    // No per-pointer memo: layer data addresses are reused across level loads. The badge-name check stops double patching.
    std::lock_guard<std::mutex> lock(s_patchMutex);
    PatchCardLayer(data);
}
} // namespace SpawnCardBadge
} // namespace Kyber
