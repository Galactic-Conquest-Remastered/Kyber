// Copyright Armchair Developers / Sean Kahler. Licensed under GPLv3.

#include <Persistence/PersistenceManager.h>
#include <Misc/StarCardLevels.h>
#include <Persistence/UnlockMask.h>

#include <Core/Program.h>
#include <Base/Log.h>
#include <Hook/HookManager.h>
#include <Core/Memory.h>
#include <Core/Console.h>
#include <Utilities/MemoryUtils.h>
#include <SDK/SDK.h>

#include <ToolLib/Func.h>

#include <atomic>
#include <mutex>
#include <set>
#include <unordered_map>
#include <vector>

namespace Kyber
{
TL_DECLARE_FUNC(0x1483EFEB0, __int64, ReplicatePersistence, void* inst, ServerPlayer* player);
TL_DECLARE_FUNC(0x1483EA700, int32_t, ServerPersistenceUnlocksGetBitIndex, intptr_t inst, const Guid& guid);

enum
{
    kPlayerUnlockArraySize = 1217
};

void LogPlayerStats(ConsoleContext& cc)
{
    KYBER_LOG(Info, "Player Manager: " << std::hex << g_program->m_server->m_playerManager);
    for (ServerPlayer* player : g_program->m_server->m_playerManager->m_players)
    {
        if (player != nullptr)
        {
            KYBER_LOG(Info, "Offset: " << PersistenceServerPlayerExtent::s_registration->offset);
            PersistenceServerPlayerExtent* extent = player->GetPersistenceServerPlayerExtent();
            PersistentStorage* storage = extent->m_persistentStorage;
            KYBER_LOG(Info, "Offset: " << offsetof(PersistentStorage, m_template) << " " << std::hex << player << " " << extent << " "
                                       << (((__int64)player) + 10800)); // no i do not know what +10800 is for

            uint32_t offset = storage->m_template->GetOffset("c_cta__crax_ghva");

            PersistentStorage::Value& value = storage->m_values[offset];
            KYBER_LOG(Info, "Player: " << player->m_name << " " << value.current);
        }
    }
}

static uint32_t GetUnlockCount()
{
    if (ServerPersistenceManager* manager = ServerPersistenceManager::Get())
    {
        return manager->m_unlockInfo->GetUnlockBitCount();
    }

    return kPlayerUnlockArraySize;
}

// Unlock bit indices revoked per human player; every other base-game bit stays granted.
static std::unordered_map<const ServerPlayer*, std::set<uint32_t>> g_revokedUnlocks;
static std::mutex g_revokedMutex;

// Copy of the player's revoked bits.
static std::set<uint32_t> RevokedFor(const ServerPlayer* player)
{
    std::lock_guard<std::mutex> lock(g_revokedMutex);
    const auto it = g_revokedUnlocks.find(player);
    return it != g_revokedUnlocks.end() ? it->second : std::set<uint32_t>{};
}

// Rebuilds the player's unlock array as all granted minus their revoked bits (same calls as InitUnlockArrayHk).
static void ApplyUnlockMask(ServerPlayer* player)
{
    ServerGamePlayerExtent* extent = player->GetServerGamePlayerExtent();
    extent->InitUnlockArray(kPlayerUnlockArraySize);

    FBBitArray* bitArray = new (FB_SERVER_ARENA) FBBitArray(kPlayerUnlockArraySize);
    bitArray->SetAllBits();
    const std::set<uint32_t> revoked = RevokedFor(player);
    for (uint32_t index : revoked)
    {
        if (index < kPlayerUnlockArraySize)
        {
            bitArray->m_bits[index / 32] &= ~(1U << (index % 32));
        }
    }
    extent->SetUnlocks(bitArray);

    bitArray->Destroy(nullptr);
    FB_SERVER_ARENA->del(bitArray);
    KYBER_LOG(Info, "[GCUnlock] mask " << player->m_name << " revoked=" << revoked.size());
}

void ServerPlayerSetUnlock(ServerPlayer* player, const Guid& guid, bool value)
{
    int32_t index = ServerPersistenceUnlocksGetBitIndex(*reinterpret_cast<__int64*>(0x143ED4480), guid);
    KYBER_LOG(Info, "[GCUnlock] SetUnlock guid=" << guid.ToString() << " index=" << index << " value=" << value);
    if (index < 0 || static_cast<uint32_t>(index) >= kPlayerUnlockArraySize)
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_revokedMutex);
        if (value)
        {
            g_revokedUnlocks[player].erase(static_cast<uint32_t>(index));
        }
        else
        {
            g_revokedUnlocks[player].insert(static_cast<uint32_t>(index));
        }
    }
    ApplyUnlockMask(player);
}

void ServerPlayerSetRevokedUnlocks(ServerPlayer* player, const std::vector<uint32_t>& indices)
{
    {
        std::lock_guard<std::mutex> lock(g_revokedMutex);
        g_revokedUnlocks[player] = std::set<uint32_t>(indices.begin(), indices.end());
    }
    ApplyUnlockMask(player);
}

std::vector<uint32_t> RevokedUnlockBits(const ServerPlayer* player)
{
    const std::set<uint32_t> revoked = RevokedFor(player);
    return std::vector<uint32_t>(revoked.begin(), revoked.end());
}

void ForgetRevokedUnlocks(const ServerPlayer* player)
{
    std::lock_guard<std::mutex> lock(g_revokedMutex);
    g_revokedUnlocks.erase(player);
}

bool IsUnlockBitRevoked(const ServerPlayer* player, uint32_t bit)
{
    std::lock_guard<std::mutex> lock(g_revokedMutex);
    const auto it = g_revokedUnlocks.find(player);
    return it != g_revokedUnlocks.end() && it->second.count(bit) != 0;
}

int32_t UnlockBitIndex(const DataContainer* unlock)
{
    const Guid* guid = unlock != nullptr ? unlock->GetInstanceGuid() : nullptr;
    return guid != nullptr ? ServerPersistenceUnlocksGetBitIndex(*reinterpret_cast<__int64*>(0x143ED4480), *guid) : -1;
}

bool IsUnlockAssetRevoked(const ServerPlayer* player, const DataContainer* unlock)
{
    const int32_t index = player != nullptr ? StarCardLevels::UnlockBit(unlock) : -1;
    return index >= 0 && IsUnlockBitRevoked(player, static_cast<uint32_t>(index));
}

// Refuses a human player's pick of a revoked gun and drops revoked attachments from the pick; the player keeps the
// slot's current weapon. The weapon menu only draws locks, so without this a saved loadout spawns with any gun.
static bool OnPlayerSelectedWeaponMessageHk(SoldierServerPlayerExtent* inst, NetworkPlayerSelectedWeaponMessage* message)
{
    static const auto trampoline = HookManager::Call(OnPlayerSelectedWeaponMessageHk);
    ServerPlayer* player = inst != nullptr && message != nullptr ? inst->GetPlayer() : nullptr;
    if (player == nullptr || player->IsAIPlayer() || player->IsSpectator())
    {
        return trampoline(inst, message);
    }
    if (IsUnlockAssetRevoked(player, message->m_soldierWeaponUnlockAsset))
    {
        KYBER_LOG(Info, "[GCUnlock] refused weapon " << player->m_name << " slot=" << message->m_slot);
        return false;
    }
    FBArray<DataContainer*>& parts = message->m_unlockAssets;
    uint32_t kept = 0;
    const uint32_t count = parts.size();
    for (uint32_t i = 0; i < count; i++)
    {
        if (!IsUnlockAssetRevoked(player, parts.m_data[i]))
        {
            parts.m_data[kept++] = parts.m_data[i];
        }
    }
    if (kept != count)
    {
        reinterpret_cast<uint32_t*>(parts.m_data)[-1] = kept;
        KYBER_LOG(Info, "[GCUnlock] dropped " << (count - kept) << " revoked attachment(s) " << player->m_name << " slot=" << message->m_slot);
    }
    return trampoline(inst, message);
}

__int64 InitUnlockArrayHk(__int64 a1, ServerPlayer* player)
{
    static const auto trampoline = HookManager::Call(InitUnlockArrayHk);
    if (!g_program->m_server->IsRunning() || player->IsAIPlayer())
    {
        return trampoline(a1, player);
    }

    // Uncomment to disable everything being unlocked
    // return trampoline(a1, player);

    // Preserve any revoked unlock mask queued during ServerPlayer:Joined before persistence initialized.
    KYBER_LOG(Debug, "[Persistence] Initialized unlock array " << player->m_name);
    ApplyUnlockMask(player);
    return 0;
}

void LoadPlayerPersistenceHk(void* inst, ServerPlayer* player)
{
    static const auto trampoline = HookManager::Call(LoadPlayerPersistenceHk);
    trampoline(inst, player);

    if (!g_program->m_server->IsRunning() || player->IsAIPlayer() || player->IsSpectator() || !g_program->m_isDedicatedServer)
    {
        return;
    }

    KYBER_LOG(Info, "[Persistence] Loading persistence for player " << player->m_onlineId.m_nativeData << " " << std::hex << player);
    g_program->m_server->m_persistenceManager->LoadPlayerStats(inst, player);
}

PlayerStatsMap ExtractPlayerStats(ServerPlayer* player)
{
    PlayerStatsMap stats;
    if (player->IsAIPlayer() || player->IsSpectator())
    {
        return stats;
    }

    PersistenceServerPlayerExtent* extent = player->GetPersistenceServerPlayerExtent();
    PersistentStorage* storage = extent->m_persistentStorage;

    uint32_t count = storage->m_template->GetCount();
    for (uint32_t i = 0; i < count; i++)
    {
        const char* name = storage->m_template->GetName(i);
        uint32_t offset = storage->m_template->GetOffset(name);
        PersistentStorage::Value& value = storage->m_values[offset];
        if (!(fabsf(value.current - value.reference) > 0.000001))
        {
            continue;
        }

        stats[name] = value.current;
    }

    return stats;
}

void ApplyPlayerStats(void* inst, ServerPlayer* player, const PlayerStatsMap& stats)
{
    PersistenceServerPlayerExtent* extent = player->GetPersistenceServerPlayerExtent();
    PersistentStorage* storage = extent->m_persistentStorage;
    if (storage == nullptr)
    {
        return;
    }

    for (const auto& entry : stats)
    {
        uint32_t offset = storage->m_template->GetOffset(entry.first.c_str());
        if (offset == 0xFFFFFFFF)
        {
            continue;
        }

        PersistentStorage::Value& value = storage->m_values[offset];
        value.current = entry.second;
    }

    ReplicatePersistence(inst, player);
}

void SavePlayerDataCommand(ConsoleContext& cc)
{
    auto stream = cc.stream();
    std::string playerName;
    stream >> playerName;

    ServerPlayer* player = g_program->m_server->m_playerManager->GetPlayer(playerName.c_str());
    if (player == nullptr)
    {
        KYBER_LOG(Error, "Couldn't find player " << playerName);
        return;
    }

    PlayerStatsMap stats = ExtractPlayerStats(player);
    KYBER_LOG(Info, "Stats: " << stats.size());

    g_program->m_server->m_persistenceManager->SavePlayerStats(player, stats);
}

void SetUnlockCommand(ConsoleContext& cc, bool grant)
{
    auto stream = cc.stream();
    std::string playerName;
    std::string assetGuid;
    stream >> playerName >> assetGuid;

    ServerPlayer* player = g_program->m_server->m_playerManager->GetPlayer(playerName.c_str());
    if (player == nullptr)
    {
        KYBER_LOG(Info, "[Persistence] Couldn't find player '" << playerName.c_str() << "'");
        return;
    }

    Guid guid = Guid::FromString(assetGuid);
    ServerPlayerSetUnlock(player, guid, grant);
}

void GrantUnlockCommand(ConsoleContext& cc)
{
    SetUnlockCommand(cc, true);
}

void RevokeUnlockCommand(ConsoleContext& cc)
{
    SetUnlockCommand(cc, false);
}

PersistenceManager::PersistenceManager()
{
    // API db is hardcoded for now, may add more in the future
    m_database = new APIPersistenceDatabase(kyber_api::StatsSource::KYBER);
}

void PersistenceManager::LoadPlayerStats(void* persistenceInst, ServerPlayer* player)
{
    m_database->Load(player->m_onlineId, [persistenceInst, player](PlayerStatsMap stats) {
        KYBER_LOG(Info, "[Persistence] Persistence loaded, applying...");
        ApplyPlayerStats(persistenceInst, player, stats);
    });
}

void PersistenceManager::SavePlayerStats(ServerPlayer* player)
{
    if (player->IsAIPlayer() || player->IsSpectator())
    {
        return;
    }

    SavePlayerStats(player, ExtractPlayerStats(player));
}

void PersistenceManager::SavePlayerStats(ServerPlayer* player, const PlayerStatsMap& stats)
{
    m_database->Save(player->m_onlineId, stats);
}

void PersistenceManager::Initialize()
{
    HookTemplate hookOffsets[] = {
        { HOOK_OFFSET(0x1418A81A0), InitUnlockArrayHk },
        { HOOK_OFFSET(0x1483F0160), LoadPlayerPersistenceHk },
        { HOOK_OFFSET(0x1416A7840), OnPlayerSelectedWeaponMessageHk },
    };

    for (HookTemplate& hook : hookOffsets)
    {
        HookManager::CreateHook(hook.offset, hook.hook);
    }

    Hook::ApplyQueuedActions();

    g_program->m_consoleRegistrationCallbacks.push_back([&]() {
        RegisterConsoleCommand(&LogPlayerStats, "LogPlayerStats");
        RegisterConsoleCommand(&GrantUnlockCommand, "GrantUnlock", "<player> <guid>");
        RegisterConsoleCommand(&RevokeUnlockCommand, "RevokeUnlock", "<player> <guid>");
        RegisterConsoleCommand(&SavePlayerDataCommand, "SaveData");
    });

    // Enable stats system
    if (g_program->m_isDedicatedServer)
    {
        BYTE ptch[] = { 0x74 };
        MemoryUtils::Patch(HOOK_OFFSET(0x1418B6ECC), (void*)ptch, sizeof(ptch));
    }

    BYTE ptch2[] = { 0x0F, 0x85 };
    MemoryUtils::Patch(HOOK_OFFSET(0x1418B6ED5), (void*)ptch2, sizeof(ptch2));
}
} // namespace Kyber
