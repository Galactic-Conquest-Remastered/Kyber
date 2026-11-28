// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Ensures bot spawning (WSTeamData AutoPlayer* lists) works even without IOI. The scoreboard is left stock.

#define _WINSOCKAPI_
#include <Misc/NoIoiBotSupport.h>

#include <Base/Log.h>
#include <Core/Program.h>
#include <Entity/NativeEntityManager.h>
#include <Misc/ReflectDump.h>
#include <SDK/SDK.h>
#include <SDK/TypeInfo.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>

namespace Kyber
{
namespace
{
using namespace Reflect;

std::mutex s_patchMutex;
std::unordered_set<const DataContainer*> s_patchedTeams;

// True when ptr looks like a live object (non-null vtable).
bool IsPlausibleObjectPtr(const void* ptr)
{
    uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    if (addr < 0x10000)
    {
        return false;
    }
    uintptr_t vtable = 0;
    return SafeRead(ptr, &vtable, sizeof(vtable)) && vtable >= 0x10000;
}

bool CopyPointerIfNull(DataContainer* obj, const TypeInfo* type, const char* srcName, const char* dstName)
{
    const FieldInfoData* dstField = type != nullptr ? FindField(type, dstName) : nullptr;
    if (dstField == nullptr)
    {
        return false;
    }
    DataContainer* existing = ReadPointerField(obj, type, dstName);
    if (existing != nullptr)
    {
        return false;
    }
    DataContainer* src = ReadPointerField(obj, type, srcName);
    if (!IsPlausibleObjectPtr(src) || !ReadableType(src->getType()))
    {
        return false;
    }
    // Keep Frostbite asset refcounts balanced on level unload.
    src->addRef();
    *reinterpret_cast<DataContainer**>(reinterpret_cast<uint8_t*>(obj) + dstField->fieldOffset) = src;
    return true;
}

// Populates missing AutoPlayer* kit lists on stock Galactic Assault WSTeamData so bots can spawn without IOI.
void PatchWSTeamData(DataContainer* teamData)
{
    if (teamData == nullptr || !ReadableType(teamData->getType()))
    {
        return;
    }
    const TypeInfo* teamType = teamData->getType();
    if (std::strcmp(TypeName(teamType), "WSTeamData") != 0)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(s_patchMutex);
    if (s_patchedTeams.count(teamData) != 0)
    {
        return;
    }
    s_patchedTeams.insert(teamData);

    int filled = 0;
    if (CopyPointerIfNull(teamData, teamType, "Soldiers", "AutoPlayerSoldiers"))
    {
        filled++;
    }
    if (CopyPointerIfNull(teamData, teamType, "SpecialSoldiers", "AutoPlayerSpecialSoldiers"))
    {
        filled++;
    }
    if (CopyPointerIfNull(teamData, teamType, "Heroes", "AutoPlayerHeroes"))
    {
        filled++;
    }
    if (CopyPointerIfNull(teamData, teamType, "Vehicles", "AutoPlayerVehicles"))
    {
        filled++;
    }
    if (CopyPointerIfNull(teamData, teamType, "HeroVehicles", "AutoPlayerHeroVehicles"))
    {
        filled++;
    }
    if (filled > 0)
    {
        KYBER_LOG(Info, "[GCNoIoi] Populated " << filled << " missing AutoPlayer* kit list(s) on WSTeamData=" << teamData);
    }
}

} // namespace

namespace NoIoiBotSupport
{
// Fills missing bot kit lists on team data; cheap name compare first because this runs on every entity create.
void PatchEntityDataBeforeCreate(const char* typeName, DataContainer* data)
{
    if (typeName == nullptr || data == nullptr)
    {
        return;
    }
    if (std::strcmp(typeName, "WSTeamEntityData") != 0 && std::strcmp(typeName, "TeamEntityData") != 0)
    {
        return;
    }
    if (!ReadableType(data->getType()))
    {
        return;
    }
    DataContainer* teamData = ReadPointerField(data, data->getType(), "Team");
    if (IsPlausibleObjectPtr(teamData))
    {
        PatchWSTeamData(teamData);
    }
}
} // namespace NoIoiBotSupport
} // namespace Kyber
