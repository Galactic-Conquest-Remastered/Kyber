// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Unequips revoked star cards from the client's saved loadouts through the game's own loadout manager.

#include <Misc/StarCardLoadout.h>

#include <Base/Log.h>
#include <Misc/ReflectDump.h>
#include <Misc/StarCardLevels.h>
#include <ToolLib/Func.h>

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <set>

namespace Kyber
{
namespace StarCardLoadout
{
namespace
{
using Reflect::SafeRead;

// Game addresses (live disassembly of the decrypted image, 2026-12-07). The equip routine at 0x148464940 shows the
// pattern copied here: per loadout set, clear the cached slot, write the ProfileOptions key, then request a save and
// mark the per-user loadout dirty.
constexpr uint64_t kLoadoutProviderGlobal = 0x143AEBAD8; // vtable slot 0: LoadoutManager* (provider, localPlayerIndex)
constexpr uint64_t kDefaultLocalPlayerIndex = 0x143D36F18;
constexpr uint64_t kProfileManagerGlobal = 0x143EEC0F8;
constexpr uint64_t kLoadoutDirtyObjects = 0x1440A6D68; // two per-user objects; MarkLoadoutDirty sets byte +0x29
constexpr uint32_t kProfileOptionsCategory = 5;
constexpr uint32_t kManagerUserOffset = 0x70;
constexpr uint32_t kStarCardSlots = 3;
constexpr uint32_t kLoadoutSets = 3;
constexpr uint32_t kProfileBucketsOffset = 0x38;
constexpr uint32_t kProfileBucketCountOffset = 0x40;
constexpr uint32_t kProfileNodeNextOffset = 0x28;
constexpr uint32_t kMaxBuckets = 1u << 20;
// GCU1 sets arrive as a replace line plus appends, so a signature counts only when two checks this far apart agree.
constexpr uint64_t kCheckIntervalMs = 500;

// Cached int[22] slot array of one (class, loadout set); loads the class from ProfileOptions on first use.
TL_DECLARE_FUNC(0x14190D560, int32_t*, LoadoutSlots, void* manager, uint32_t classId, uint32_t set);
// Writes ProfileOptions key c<class>_as<slot> (set 0) or c<class>_as<slot>_lss<set>; true when the value changed.
TL_DECLARE_FUNC(0x141911BD0, bool, SetLoadoutSlot, uint32_t user, uint32_t classId, uint32_t slot, int32_t value, uint32_t set);
// ProfileOptions object of one user and category; its first member is the CRITICAL_SECTION the game locks on reads.
TL_DECLARE_FUNC(0x140CD5E90, uint8_t*, GetProfileOptions, void* profileManager, uint32_t category, uint32_t user);
// Requests a save of one user's profile category.
TL_DECLARE_FUNC(0x140CD22D0, void, RequestProfileSave, void* profileManager, uint32_t category, uint32_t user);
// Marks a per-user loadout object dirty so the game picks the change up.
TL_DECLARE_FUNC(0x141C621D0, void, MarkLoadoutDirty, void* loadoutObject);

using GetManagerFn = void*(__fastcall*)(void* provider, uint32_t localPlayerIndex);

uint64_t s_appliedSignature = 0;
uint64_t s_lastSignature = 0;
uint64_t s_nextCheckAt = 0;

// Pointer stored at a game global, or nullptr.
void* ReadGlobal(uint64_t address)
{
    void* value = nullptr;
    return SafeRead(reinterpret_cast<const void*>(address), &value, sizeof(value)) ? value : nullptr;
}

// The local player's loadout manager, or nullptr before the provider exists.
uint8_t* LoadoutManager()
{
    void* provider = ReadGlobal(kLoadoutProviderGlobal);
    void** vtable = provider != nullptr ? static_cast<void**>(ReadGlobal(reinterpret_cast<uint64_t>(provider))) : nullptr;
    void* getManager = vtable != nullptr ? ReadGlobal(reinterpret_cast<uint64_t>(vtable)) : nullptr;
    uint32_t localPlayerIndex = 0;
    if (getManager == nullptr || !SafeRead(reinterpret_cast<const void*>(kDefaultLocalPlayerIndex), &localPlayerIndex, sizeof(localPlayerIndex)))
    {
        return nullptr;
    }
    return static_cast<uint8_t*>(reinterpret_cast<GetManagerFn>(getManager)(provider, localPlayerIndex));
}

// Class ids that have a saved star card slot key (c<class>_as<0..2>, with or without _lss) in one ProfileOptions object.
std::set<uint32_t> SavedLoadoutClasses(uint8_t* profile)
{
    std::set<uint32_t> classes;
    uint8_t** buckets = nullptr;
    uint32_t bucketCount = 0;
    auto* lock = reinterpret_cast<CRITICAL_SECTION*>(profile);
    EnterCriticalSection(lock);
    if (SafeRead(profile + kProfileBucketsOffset, &buckets, sizeof(buckets)) && SafeRead(profile + kProfileBucketCountOffset, &bucketCount, sizeof(bucketCount)) &&
        buckets != nullptr && bucketCount < kMaxBuckets)
    {
        for (uint32_t i = 0; i < bucketCount; i++)
        {
            uint8_t* node = nullptr;
            SafeRead(buckets + i, &node, sizeof(node));
            while (node != nullptr)
            {
                const char* key = nullptr;
                char text[24] = {};
                uint32_t classId = 0;
                uint32_t slot = 0;
                int consumed = 0;
                if (SafeRead(node, &key, sizeof(key)) && key != nullptr && SafeRead(key, text, sizeof(text) - 1) &&
                    std::sscanf(text, "c%X_as%X%n", &classId, &slot, &consumed) == 2 && slot < kStarCardSlots &&
                    (text[consumed] == '\0' || text[consumed] == '_'))
                {
                    classes.insert(classId);
                }
                if (!SafeRead(node + kProfileNodeNextOffset, &node, sizeof(node)))
                {
                    node = nullptr;
                }
            }
        }
    }
    LeaveCriticalSection(lock);
    return classes;
}

// Clears revoked cards from slots 0..2 of every loadout set of one class; returns how many slots it cleared.
uint32_t ClearRevokedSlots(uint8_t* manager, uint32_t user, uint32_t classId)
{
    uint32_t cleared = 0;
    for (uint32_t set = 0; set < kLoadoutSets; set++)
    {
        int32_t* slots = LoadoutSlots(manager, classId, set);
        for (uint32_t slot = 0; slots != nullptr && slot < kStarCardSlots; slot++)
        {
            const uint32_t abilityId = static_cast<uint32_t>(slots[slot]);
            if (StarCardLevels::AbilityLock(abilityId) != StarCardLevels::CardLock::Revoked)
            {
                continue;
            }
            slots[slot] = 0;
            SetLoadoutSlot(user, classId, slot, 0, set);
            KYBER_LOG(Info, "[GCStarLoadout] unequipped ability " << abilityId << " class 0x" << std::hex << classId << std::dec << " slot " << slot
                                                              << " set " << set);
            cleared++;
        }
    }
    return cleared;
}

// Sweeps all saved classes once; false when the game objects are not there yet.
bool Sweep()
{
    uint8_t* manager = LoadoutManager();
    void* profileManager = ReadGlobal(kProfileManagerGlobal);
    uint32_t user = 0;
    if (manager == nullptr || profileManager == nullptr || !SafeRead(manager + kManagerUserOffset, &user, sizeof(user)))
    {
        return false;
    }
    uint8_t* profile = GetProfileOptions(profileManager, kProfileOptionsCategory, user);
    if (profile == nullptr)
    {
        return false;
    }
    const std::set<uint32_t> classes = SavedLoadoutClasses(profile);
    uint32_t cleared = 0;
    for (uint32_t classId : classes)
    {
        cleared += ClearRevokedSlots(manager, user, classId);
    }
    if (cleared > 0)
    {
        RequestProfileSave(profileManager, kProfileOptionsCategory, user);
        void* dirty = user < 2 ? ReadGlobal(kLoadoutDirtyObjects + user * sizeof(void*)) : nullptr;
        if (dirty != nullptr)
        {
            MarkLoadoutDirty(dirty);
        }
    }
    KYBER_LOG(Info, "[GCStarLoadout] swept " << classes.size() << " classes, unequipped " << cleared << " revoked cards");
    return true;
}
} // namespace

void Poll()
{
    const uint64_t now = GetTickCount64();
    if (now < s_nextCheckAt)
    {
        return;
    }
    s_nextCheckAt = now + kCheckIntervalMs;
    const uint64_t signature = StarCardLevels::LockSignature();
    const bool stable = signature == s_lastSignature;
    s_lastSignature = signature;
    if (signature == 0 || !stable || signature == s_appliedSignature)
    {
        return;
    }
    if (Sweep())
    {
        s_appliedSignature = signature;
    }
}
} // namespace StarCardLoadout
} // namespace Kyber
