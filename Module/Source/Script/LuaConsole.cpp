// Copyright Armchair Developers / Sean Kahler. Licensed under GPLv3.

#include <Script/LuaConsole.h>

#include <Core/Program.h>
#include <Misc/ChatFilter.h>
#include <Misc/KitLimitationControl.h>
#include <Misc/ReinforcementLimits.h>
#include <Misc/AiKitControl.h>
#include <Misc/StarCardLevels.h>

#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Kyber::Script
{
class LuaConsoleCommand
{
public:
    LuaConsoleCommand(lua_State* L, int instanceRef, int callbackRef)
        : L(L)
        , instanceRef(instanceRef)
        , callbackRef(callbackRef)
    {}

    void Execute(ConsoleContext& cc)
    {
        KB_LUA_LOCK;

        lua_rawgeti(L, LUA_REGISTRYINDEX, instanceRef);
        lua_rawgeti(L, LUA_REGISTRYINDEX, callbackRef);
        lua_pushvalue(L, -2);

        lua_pushstring(L, cc.rawArguments);
        if (lua_pcall(L, 2, 1, 0) != LUA_OK)
        {
            KYBER_LOG(Warning, "Error calling Lua function: " << lua_tostring(L, -1));
            lua_pop(L, 1);
        }

        if (lua_isstring(L, -1))
        {
            cc.pushOutput(lua_tostring(L, -1));
        }

        lua_pop(L, 1);
    }

private:
    lua_State* L;
    int instanceRef;
    int callbackRef;
};

static int ConsoleRegisterFunc(lua_State* L)
{
    if (false && g_program->m_scriptManager->IsPostInitialization(PluginRealm_Server))
    {
        KYBER_LOG(Warning, "Attempted to register a command after initialization!");
        return 0;
    }

    if (!lua_isstring(L, 1))
    {
        return 0;
    }
    std::string groupName = luaL_checkstring(L, 1);

    if (!lua_isstring(L, 2))
    {
        return 0;
    }
    std::string name = luaL_checkstring(L, 2);

    if (!lua_isstring(L, 3))
    {
        return 0;
    }
    std::string description = luaL_checkstring(L, 3);

    if (!lua_istable(L, 4))
    {
        return 0;
    }

    lua_pushvalue(L, 4);
    int instanceRef = luaL_ref(L, LUA_REGISTRYINDEX);

    if (!lua_isfunction(L, 5))
    {
        return 0;
    }
    lua_pushvalue(L, 5);
    int callbackRef = luaL_ref(L, LUA_REGISTRYINDEX);

    auto registerLambda = [=]() {
        KYBER_LOG(Info, "Registering console command: " << groupName.c_str() << " " << name.c_str() << " " << description.c_str());
        LuaConsoleCommand* command = new LuaConsoleCommand(L, instanceRef, callbackRef);
        auto delegate = fastdelegate::MakeDelegate(command, &LuaConsoleCommand::Execute);
        ConsoleRegistry_registerInstanceMethod(delegate, name.c_str(), groupName.c_str());
    };

    if (g_program->m_console != nullptr || g_program->m_startupInitialized)
    {
        registerLambda();
    }
    else
    {
        g_program->m_consoleRegistrationCallbacks.push_back(registerLambda);
    }

    // @TODO: Log registered commands to a list, and when hot reloading, remove them

    return 0;
}

static int ConsoleExecuteFunc(lua_State* L)
{
    if (!lua_isstring(L, 1))
    {
        return 0;
    }
    const char* command = luaL_checkstring(L, 1);

    if (g_program->m_console != nullptr)
    {
        g_program->m_console->EnqueueCommand(command);
    }

    return 0;
}

// Feeds a GCR1 line straight into this process's reinforcement store (listen-server host client).
static int ConsolePushReinforcementsFunc(lua_State* L)
{
    if (lua_isstring(L, 1))
    {
        const char* line = luaL_checkstring(L, 1);
        if (!ReinforcementLimits::ParseLine(line) && !StarCardLevels::ParseLine(line))
        {
            StarCardLevels::ParseUnlockLine(line);
        }
    }
    return 0;
}

// Console.PushLocalChat(line) shows a campaign chat line in this process's own chat (the listen-server host's client).
static int ConsolePushLocalChatFunc(lua_State* L)
{
    if (lua_isstring(L, 1))
    {
        ChatFilter::ShowLocal(luaL_checkstring(L, 1));
    }
    return 0;
}

// Console.SetStarCardLevels(team1, team2) sets this process's star card level per team (0-based, -1 = game default).
static int ConsoleSetStarCardLevelsFunc(lua_State* L)
{
    StarCardLevels::SetTeamLevels(static_cast<int>(luaL_optinteger(L, 1, -1)), static_cast<int>(luaL_optinteger(L, 2, -1)));
    return 0;
}

// Console.SetBotReinforcements(allowTeam1, allowTeam2[, reset]) enables and updates per-team AI reinforcement policy.
static int ConsoleSetBotReinforcementsFunc(lua_State* L)
{
    const bool team1 = lua_toboolean(L, 1) != 0;
    const bool team2 = lua_toboolean(L, 2) != 0;
    const bool reset = lua_toboolean(L, 3) != 0;
    AiKitControl::SetBotReinforcements(team1, team2, reset);
    return 0;
}

// Console.SetBotHeroesAllowed(allowTeam1, allowTeam2) allows or blocks bots from picking AutoPlayerHeroes per team.
static int ConsoleSetBotHeroesAllowedFunc(lua_State* L)
{
    const bool team1 = lua_toboolean(L, 1) != 0;
    const bool team2 = lua_toboolean(L, 2) != 0;
    AiKitControl::SetBotHeroesAllowed(team1, team2);
    return 0;
}

// Console.GetKitLimitations(assetPaths) returns, per team, live server KitLimitation max/price/group/bot for each kit path
// plus that team's group caps.
static int ConsoleGetKitLimitationsFunc(lua_State* L)
{
    std::vector<std::string> paths;
    if (lua_istable(L, 1))
    {
        const lua_Integer n = luaL_len(L, 1);
        paths.reserve(static_cast<size_t>(n > 0 ? n : 0));
        for (lua_Integer i = 1; i <= n; ++i)
        {
            lua_rawgeti(L, 1, i);
            if (lua_isstring(L, -1))
            {
                const char* s = lua_tostring(L, -1);
                if (s != nullptr && *s != 0)
                {
                    paths.emplace_back(s);
                }
            }
            lua_pop(L, 1);
        }
    }
    const KitLimitationControl::ServerLimitsSnapshot snap = KitLimitationControl::SnapshotServerLimits(paths);
    lua_newtable(L);
    for (const auto& [team, limits] : snap)
    {
        lua_newtable(L);
        lua_newtable(L);
        for (const auto& [path, info] : limits.kits)
        {
            lua_newtable(L);
            lua_pushinteger(L, info.max);
            lua_setfield(L, -2, "max");
            lua_pushinteger(L, info.price);
            lua_setfield(L, -2, "price");
            lua_pushinteger(L, info.group);
            lua_setfield(L, -2, "group");
            lua_pushboolean(L, info.bot ? 1 : 0);
            lua_setfield(L, -2, "bot");
            lua_setfield(L, -2, path.c_str());
        }
        lua_setfield(L, -2, "kits");
        lua_newtable(L);
        for (const auto& [group, max] : limits.groups)
        {
            lua_pushinteger(L, max);
            lua_rawseti(L, -2, group);
        }
        lua_setfield(L, -2, "groups");
        lua_rawseti(L, -2, team);
    }
    return 1;
}

// Reads a Lua table of kit path -> integer at index into out; other entries are skipped.
static void ReadPathCaps(lua_State* L, int index, std::unordered_map<std::string, int>& out)
{
    if (!lua_istable(L, index))
    {
        return;
    }
    lua_pushnil(L);
    while (lua_next(L, index) != 0)
    {
        if (lua_type(L, -2) == LUA_TSTRING && lua_isinteger(L, -1))
        {
            out[lua_tostring(L, -2)] = static_cast<int>(lua_tointeger(L, -1));
        }
        lua_pop(L, 1);
    }
}

// Console.SetBotLimits(teamId, kitCaps, groupCaps[, pricePercents]): per bot kit path, its alive max, the alive max of
// its group, and the percent of its battle-point price it costs.
static int ConsoleSetBotLimitsFunc(lua_State* L)
{
    const int teamId = static_cast<int>(luaL_checkinteger(L, 1));
    std::unordered_map<std::string, int> kitCaps;
    std::unordered_map<std::string, int> groupCaps;
    std::unordered_map<std::string, int> pricePercents;
    ReadPathCaps(L, 2, kitCaps);
    ReadPathCaps(L, 3, groupCaps);
    ReadPathCaps(L, 4, pricePercents);
    KitLimitationControl::SetBotLimits(teamId, kitCaps, groupCaps, pricePercents);
    return 0;
}

// Console.SetTeamFallbackKits(kit1, kit2) sets per-team fallback trooper customization paths.
static int ConsoleSetTeamFallbackKitsFunc(lua_State* L)
{
    const char* kit1 = lua_isstring(L, 1) ? lua_tostring(L, 1) : "";
    const char* kit2 = lua_isstring(L, 2) ? lua_tostring(L, 2) : "";
    AiKitControl::SetTeamFallbackKits(kit1 != nullptr ? kit1 : "", kit2 != nullptr ? kit2 : "");
    return 0;
}

// Console.SetTeamKitQuotas(teamId, quotasTable) replaces per-team live quota counts (assetPath -> remaining).
static int ConsoleSetTeamKitQuotasFunc(lua_State* L)
{
    const int teamId = static_cast<int>(luaL_optinteger(L, 1, 0));
    if ((teamId != 1 && teamId != 2) || !lua_istable(L, 2))
    {
        return 0;
    }
    std::unordered_map<std::string, int> quotas;
    lua_pushnil(L);
    while (lua_next(L, 2) != 0)
    {
        if (lua_isstring(L, -2) && lua_isnumber(L, -1))
        {
            const char* kit = lua_tostring(L, -2);
            if (kit != nullptr && *kit != 0)
            {
                quotas[kit] = static_cast<int>(lua_tointeger(L, -1));
            }
        }
        lua_pop(L, 1);
    }
    AiKitControl::SetTeamKitQuotas(teamId, std::move(quotas));
    return 0;
}

// Console.SetBotProgressionLimits(t1Gun, t1Att, t1CardRank, t2Gun, t2Att, t2CardRank) sets IOI bot progression caps per team.
static int ConsoleSetBotProgressionLimitsFunc(lua_State* L)
{
    const int t1Gun = static_cast<int>(luaL_optinteger(L, 1, -1));
    const int t1Att = static_cast<int>(luaL_optinteger(L, 2, -1));
    const int t1Card = static_cast<int>(luaL_optinteger(L, 3, -1));
    const int t2Gun = static_cast<int>(luaL_optinteger(L, 4, -1));
    const int t2Att = static_cast<int>(luaL_optinteger(L, 5, -1));
    const int t2Card = static_cast<int>(luaL_optinteger(L, 6, -1));
    AiKitControl::SetTeamProgressionLimits(t1Gun, t1Att, t1Card, t2Gun, t2Att, t2Card);
    return 0;
}

// Console.IsIoiLoaded() returns true when the IOI mod is loaded on this process.
static int ConsoleIsIoiLoadedFunc(lua_State* L)
{
    lua_pushboolean(L, AiKitControl::IsIoiModLoaded() ? 1 : 0);
    return 1;
}

static int ConsoleGetSettingsFunc(lua_State* L)
{
    if (!lua_isstring(L, 1))
    {
        return 0;
    }
    std::string name = luaL_checkstring(L, 1);
    DataContainer* container = SettingsManager_getSettingsById(g_program->GetSettingsManager(), name.c_str());
    if (container == nullptr)
    {
        KYBER_LOG(Warning, ScriptManager::GetPlugin(L)->LogPrefix() << " Settings object not found: " << name);
        lua_pushnil(L);
        return 1;
    }

    KYBER_LOG(Debug, "Settings container ptr: " << std::hex << container);
    KYBER_LOG(Debug, "Settings container name: " << std::hex << container->getType()->typeInfoData->name);

    LuaUtils::Push(L, container);
    return 1;
}

// clang-format off
static const luaL_Reg s_consoleTableFuncs[] = { 
    { "Register", ConsoleRegisterFunc }, 
    { "Execute", ConsoleExecuteFunc }, 
    { "GetSettings", ConsoleGetSettingsFunc },
    { "PushReinforcements", ConsolePushReinforcementsFunc },
    { "PushLocalChat", ConsolePushLocalChatFunc },
    { "SetStarCardLevels", ConsoleSetStarCardLevelsFunc },
    { "SetBotReinforcements", ConsoleSetBotReinforcementsFunc },
    { "SetBotHeroesAllowed", ConsoleSetBotHeroesAllowedFunc },
    { "GetKitLimitations", ConsoleGetKitLimitationsFunc },
    { "SetBotLimits", ConsoleSetBotLimitsFunc },
    { "SetTeamFallbackKits", ConsoleSetTeamFallbackKitsFunc },
    { "SetTeamKitQuotas", ConsoleSetTeamKitQuotasFunc },
    { "SetBotProgressionLimits", ConsoleSetBotProgressionLimitsFunc },
    { "IsIoiLoaded", ConsoleIsIoiLoadedFunc },
    { NULL, NULL } 
};
// clang-format on

static void RegisterConsoleTable(lua_State* L)
{
    KB_LUA_NEW_GLOBAL_LIB(L, "Console", s_consoleTableFuncs);
}

KB_REGISTER_LUA_CONTENT(RegisterConsoleTable);
} // namespace Kyber::Script
