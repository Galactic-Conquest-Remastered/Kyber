// Copyright Armchair Developers / Sean Kahler. Licensed under GPLv3.

#include <Core/Client.h>

#include <Core/Program.h>
#include <Hook/HookManager.h>
#include <Base/Log.h>
#include <Utilities/MemoryUtils.h>
#include <SDK/TypeInfo.h>
#include <SDK/SDK.h>
#include <SDK/Funcs.h>
#include <Misc/ChatFilter.h>
#include <Misc/ReinforcementLimits.h>
#include <Misc/ReinforcementText.h>
#include <Misc/ReinforcementWidgets.h>
#include <Misc/StarCardLevels.h>
#include <Misc/StarCardLoadout.h>
#include <Misc/Diagnostics/TickStats.h>
#include <Misc/Diagnostics/LoadoutProbe.h>
#include <Misc/Diagnostics/JoinFaults.h>

#include <atomic>
#include <optional>

namespace Kyber
{

Client::Client()
    : m_joining(false)
    , m_spectator(false)
    , m_connected(false)
    , m_pendingLeave(false)
    , m_firstStartupDone(false)
    , m_voipManager(nullptr)
    , m_socketManager(nullptr)
    , m_eventManager(new EventManager())
    , m_squadManager(new ClientSquadManager(m_eventManager))
    , m_gameplayManager(new ClientPlayerGameplayManager(m_eventManager))
    , m_gcDataLines(new ClientGcDataLines(m_eventManager))
    , m_clientState(ClientState_None)
{
    m_eventManager->RegisterListener<MainLoopInitJoinServerEvent>(this);
}

Client::~Client()
{
    KYBER_LOG(Debug, "[Client] Destroying");
}

void Client::HandleClientServerJoin(NetworkCreatePlayerMessage* message)
{
    if (!m_joining && !m_connected && !g_program->m_server->m_runningHosted)
    {
        return;
    }

    if (!g_program->m_server->m_onlineMode)
    {
        return;
    }

    char* name = StringUtils::CopyWithArena("KyberAuthentication:" + m_joinToken);
    message->playerName = name;
    message->isSpectator = m_spectator;

    KYBER_LOG(Info, "[Client] Joining game with authentication");
    KYBER_LOG(Debug, "[Client] Joining game as '" << message->playerName << "'");

    AttemptJoinVoip();
}

void Client::AttemptJoinVoip()
{
    if (m_voipManager == nullptr || !m_voipManager->IsLoggedIn() ||
        g_program->m_server->m_socketSpawnInfo.serverName.empty() || m_voipManager->IsConnected())
    {
        return;
    }

    KYBER_LOG(Info, "[Client] Joining VoIP");
    g_program->GetAPI()->GetVoip()->JoinChannel(
        g_program->m_server->m_socketSpawnInfo.serverName, [&](std::optional<const VoipJoinChannelResponse*> response) {
            if (!response)
            {
                KYBER_LOG(Error, "[VoIP] Failed to retrieve vivox channel credentials. Proximity chat will not work!");
                return;
            }

            m_voipManager->AddSession((*response)->channel(), (*response)->accesstoken());
        });
}

void Client::JoinServer(const std::string& id, std::string ip, uint16_t port, bool spectate, bool proxied, bool changeState)
{
    if (!id.empty())
    {
        auto server = g_program->GetAPI()->GetServerBrowser()->GetServer(id);
        if (!server || JoinFaults::TakeLookupFailure())
        {
            KYBER_LOG(Error, "[Client] Server " << id << " not found, connection failed!");
            return;
        }

        auto meta = server->meta();
        auto proxy_id_it = meta.find("pinned_proxy_id");
        if (proxy_id_it != meta.end())
        {
            auto proxies = g_program->GetAPI()->GetProxy()->GetList();
            for (const auto& proxy : proxies)
            {
                if (proxy.id() == proxy_id_it->second)
                {
                    ip = proxy.ip();
                    KYBER_LOG(Info, "[Client] Overriding with pinned proxy '" << proxy.id() << "'");
                    break;
                }
            }
        }
    }

    ClientSettings* clientSettings = Settings<ClientSettings>("Client");
    clientSettings->ServerIp = StringUtils::CopyWithArena(ip);

    SocketSpawnInfo info(proxied, proxied ? ip : "", id, "");
    g_program->m_server->m_socketSpawnInfo = info;
    m_joining = true;
    m_spectator = spectate;

    KYBER_LOG(Info, "[Client] Joining server " << id << " at " << ip << ":" << port << " [Proxied: " << proxied
                                               << ", Spectate: " << spectate << ", ChangeState: " << changeState << "]");

    Settings<NetworkSettings>("Network")->ServerPort = port;
    if (changeState)
    {
        ChangeClientState(ClientState_Startup);
    }
}

// Clears any pending client join or leave requests.
void Client::ClearPendingTransitions()
{
    std::lock_guard<std::mutex> lock(m_transitionMutex);
    m_pendingJoin.reset();
    m_pendingLeave = false;
}

// Queues or executes a live server join across boot and level-load states.
void Client::RequestJoinServer(
    const std::string& id, const std::string& ip, uint16_t port, bool spectate, bool proxied, const std::string& joinToken)
{
    {
        std::lock_guard<std::mutex> lock(m_transitionMutex);
        m_pendingLeave = false;
        m_pendingJoin = PendingJoinRequest{ id, ip, port, spectate, proxied, joinToken };
    }
    if (g_program->m_server != nullptr)
    {
        g_program->m_server->ClearPendingStart();
    }
    if (m_firstStartupDone && (m_clientState == ClientState_Ingame || m_clientState == ClientState_LostConnection))
    {
        g_threadExecutor->Queue(GameThread_Client, []() {
            if (g_program != nullptr && g_program->m_client != nullptr)
            {
                g_program->m_client->ConsumePendingActions(true);
            }
        });
    }
}

// Queues or executes returning the client/server to Levels/FrontEnd/FrontEnd.
void Client::RequestLeaveServer()
{
    {
        std::lock_guard<std::mutex> lock(m_transitionMutex);
        m_pendingJoin.reset();
        m_pendingLeave = true;
    }
    if (g_program->m_server != nullptr)
    {
        g_program->m_server->ClearPendingStart();
    }
    if (m_firstStartupDone && (m_clientState == ClientState_Ingame || m_clientState == ClientState_LostConnection))
    {
        g_threadExecutor->Queue(GameThread_Client, []() {
            if (g_program != nullptr && g_program->m_client != nullptr)
            {
                g_program->m_client->ConsumePendingActions(true);
            }
        });
    }
}

static bool DisconnectAsTheGameDoes();

// True from the game's handling of a closed client connection until the client next reaches Startup or Ingame.
static std::atomic<bool> g_gameDisconnectSeen{false};

// Transitions an active client or hosted server session back to FrontEnd.
void Client::ExecuteLeaveServer()
{
    Server* server = g_program->m_server;
    bool hosting = server != nullptr && server->m_runningHosted;
    if (!hosting && !m_connected && !m_joining)
    {
        return;
    }
    KYBER_LOG(Info, "[Client] Leaving active match and returning to FrontEnd");
    m_joining = false;
    if (server != nullptr)
    {
        server->m_restarting = false;
    }
    ClientSettings* clientSettings = Settings<ClientSettings>("Client");
    if (clientSettings != nullptr)
    {
        clientSettings->ServerIp = const_cast<char*>(StringUtils::CopyWithArena(""));
    }
    GameSettings* gameSettings = Settings<GameSettings>("Game");
    if (gameSettings != nullptr)
    {
        gameSettings->Level = const_cast<char*>(StringUtils::CopyWithArena("Levels/FrontEnd/FrontEnd"));
        gameSettings->DefaultLayerInclusion = const_cast<char*>(StringUtils::CopyWithArena(""));
    }
    // A client in a level leaves through the game's own disconnect handling (Ingame, LeaveIngame, LostConnection,
    // Startup), which unloads the level before the connection goes. Forcing Startup first tore the connection down and
    // then freed the level under actor callbacks still queued for the next frame, which crashed the return to FrontEnd.
    // The host's own client takes the same path; its server stops at Startup, once the level is gone.
    // A client whose server already closed its connection (a host stopping its server as the round ends) is on that
    // path already: a leave that lands then must not close it again or force Startup, or the level is freed under it.
    // The Level setting above already points that path at FrontEnd.
    const bool inLevel = m_clientState == ClientState_Ingame || m_clientState == ClientState_LeaveIngame ||
                         m_clientState == ClientState_LostConnection;
    if ((hosting || m_connected) && inLevel)
    {
        if (g_gameDisconnectSeen.load() || m_clientState != ClientState_Ingame || !DisconnectAsTheGameDoes())
        {
            KYBER_LOG(Info, "[Client] Connection already closing (state " << static_cast<int>(m_clientState)
                                                                         << "); the game's own disconnect returns to FrontEnd");
        }
        return;
    }
    ChangeClientState(ClientState_Startup);
}

// Consumes any pending start, join, or leave request on the client game thread.
bool Client::ConsumePendingActions(bool changeState)
{
    if (g_program->m_server != nullptr && g_program->m_server->ConsumePendingStart(changeState))
    {
        return true;
    }

    std::optional<PendingJoinRequest> joinReq;
    bool leaveReq = false;
    {
        std::lock_guard<std::mutex> lock(m_transitionMutex);
        joinReq = m_pendingJoin;
        m_pendingJoin.reset();
        leaveReq = m_pendingLeave;
        m_pendingLeave = false;
    }

    if (joinReq)
    {
        if (!joinReq->joinToken.empty())
        {
            m_joinToken = joinReq->joinToken;
        }
        JoinServer(joinReq->id, joinReq->ip, joinReq->port, joinReq->spectate, joinReq->proxied, changeState);
        return true;
    }

    if (leaveReq && changeState)
    {
        ExecuteLeaveServer();
        return true;
    }

    return false;
}

__int64 ClientCtorHk(__int64 inst, void* a2, __int64 a3)
{
    static const auto trampoline = HookManager::Call(ClientCtorHk);
    KYBER_LOG(Info, "[Client] Creating client");

    if (g_program->m_client->m_voipManager != nullptr)
    {
        g_program->m_client->m_voipManager->Init();
    }

    if (g_program->m_scriptManager != nullptr)
    {
        g_program->m_scriptManager->LoadScripts(PluginRealm_Client);
    }

    return trampoline(inst, a2, a3);
}

__int64 ClientStateChangeHk(__int64 inst, ClientState currentClientState, ClientState lastClientState)
{
    static const auto trampoline = HookManager::Call(ClientStateChangeHk);
    g_program->m_client->m_clientState = currentClientState;
    KYBER_LOG(Info, "[Client] Client state changed to " << ClientStateToString(currentClientState));
    Server* server = g_program->m_server;
    if (!server)
    {
        return trampoline(inst, currentClientState, lastClientState);
    }

    if (currentClientState == ClientState_StartLoadingLevel)
    {
        // A client that stays connected through a server's level change never passes Startup; log its next lines too.
        GcDataLines::RestartReceiptLog();
    }

    if (currentClientState == ClientState_Startup || currentClientState == ClientState_Ingame)
    {
        g_gameDisconnectSeen = false;
    }

    if (currentClientState == ClientState_Startup)
    {
        static bool firstStartup = true;
        g_program->m_client->m_firstStartupDone = true;

        // New client session: drop stale GCR1 counts and spawn-card bindings from a prior match.
        ReinforcementLimits::Clear();
        ReinforcementText::ClearUi();
        ReinforcementWidgets::Clear();
        StarCardLevels::Clear();
        GcDataLines::ResetClient();

        // g_program->m_console->UnregisterCommands();
        g_program->m_allowInteraction = false;

        if ((server->m_runningHosted || g_program->m_client->m_connected) && g_program->m_client->m_socketManager)
        {
            // g_program->m_clientSocketManager->CloseSockets();
            g_program->m_client->m_socketManager = nullptr;
        }

        if (g_program->m_client->m_connected)
        {
            KYBER_LOG(Info, "[Client] Leaving server");

            if (g_program->m_client->m_voipManager != nullptr)
            {
                g_program->m_client->m_voipManager->RemoveSession();
            }

            g_program->m_client->m_spectator = false;
        }

        g_program->m_client->m_connected = false;

        if (server->m_runningHosted)
        {
            if (!server->m_restarting)
            {
                KYBER_LOG(Info, "[Server] Stopping server");
                server->Stop();

                if (g_program->m_client->m_voipManager != nullptr)
                {
                    g_program->m_client->m_voipManager->RemoveSession();
                }

                g_program->m_client->m_spectator = false;

                GameSettings* gameSettings = Settings<GameSettings>("Game");
                gameSettings->Level = const_cast<char*>(StringUtils::CopyWithArena("Levels/FrontEnd/FrontEnd"));
                gameSettings->DefaultLayerInclusion = const_cast<char*>(StringUtils::CopyWithArena(""));
            }
            else
            {
                server->m_restarting = false;
            }
        }

        g_program->m_client->ConsumePendingActions(false);
        server->OnClientStartup();

        if (!g_program->m_client->m_joining && !server->m_runningHosted && !firstStartup)
        {
            Settings<ClientSettings>("Client")->ServerIp = const_cast<char*>(StringUtils::CopyWithArena(""));
            GameSettings* gameSettings = Settings<GameSettings>("Game");
            gameSettings->Level = const_cast<char*>(StringUtils::CopyWithArena("Levels/FrontEnd/FrontEnd"));
            gameSettings->DefaultLayerInclusion = const_cast<char*>(StringUtils::CopyWithArena(""));
        }

        firstStartup = false;
    }
    else if (currentClientState == ClientState_Ingame)
    {
        g_program->GetAPI()->GetLauncherInterface()->OnServerJoined();
        g_program->m_allowInteraction = true;
        if (server->m_runningHosted)
        {
            server->InitializeGameSettings();
        }
        g_threadExecutor->Queue(GameThread_Client, []() {
            if (g_program != nullptr && g_program->m_client != nullptr)
            {
                g_program->m_client->ConsumePendingActions(true);
            }
        });
    }
    else if (currentClientState == ClientState_LostConnection)
    {
        g_threadExecutor->Queue(GameThread_Client, []() {
            if (g_program != nullptr && g_program->m_client != nullptr)
            {
                g_program->m_client->ConsumePendingActions(true);
            }
        });
    }

    return trampoline(inst, currentClientState, lastClientState);
}

// TODO: Properly implement the EngineConnection type to not have this garbage
class EngineConnection2
{
public:
    char pad_0000[1544];   // 0x0000
    char* m_reasonText;    // 0x0608
    char pad_0610[24];     // 0x0610
    SecureReason m_reason; // 0x0628
};

void ClientConnectionOnDisconnectedHk(__int64 inst)
{
    static const auto trampoline = HookManager::Call(ClientConnectionOnDisconnectedHk);

    EngineConnection2* connBase = (EngineConnection2*)(inst - 0x10); // ClientConnection -> EngineConnection
    SecureReason reason = connBase->m_reason;
    char* reasonText = connBase->m_reasonText;

    if (reason == SecureReason_TimedOut)
    {
        reason = SecureReason_KickedViaFairFight;
        reasonText = StringUtils::CopyWithArena("Timed out.", FB_CLIENT_ARENA);
    }
    else if (reason == SecureReason_NoReply)
    {
        reason = SecureReason_KickedViaFairFight;
        reasonText = StringUtils::CopyWithArena("The server did not reply.", FB_CLIENT_ARENA);
    }
    else if (reason == SecureReason_KickedByAdmin)
    {
        reason = SecureReason_KickedViaFairFight;
        reasonText =
            StringUtils::CopyWithArena("You were kicked by a server admin.\n\nReason: " + std::string(reasonText), FB_CLIENT_ARENA);
    }

    KYBER_LOG(Info, "[Client] Disconnected from server: " << std::hex << reason << " " << reasonText);
    g_gameDisconnectSeen = true;

    g_program->GetAPI()->GetLauncherInterface()->OnServerDisconnect();

    connBase->m_reason = reason;
    connBase->m_reasonText = reasonText;
    trampoline(inst);
}

// Runs the game's handler for a closed client connection on the live one, with a clean reason, so the client leaves
// the way a dropped connection does. False when there is no client connection to close.
static bool DisconnectAsTheGameDoes()
{
    ClientGameContext* context = ClientGameContext::Get();
    OnlineManager* onlineManager = context != nullptr ? context->GetOnlineManager() : nullptr;
    ClientConnection* connection = onlineManager != nullptr ? onlineManager->GetClientConnection() : nullptr;
    if (connection == nullptr)
    {
        return false;
    }
    EngineConnection2* connBase = reinterpret_cast<EngineConnection2*>(connection);
    connBase->m_reason = SecureReason_Ok;
    connBase->m_reasonText = const_cast<char*>(StringUtils::CopyWithArena("", FB_CLIENT_ARENA));
    ClientConnectionOnDisconnectedHk(reinterpret_cast<__int64>(connection) + 0x10);
    return true;
}

void ClientConnectionSendMessageHk(void* inst, Message* message)
{
    static const auto trampoline = HookManager::Call(ClientConnectionSendMessageHk);
    if (message != nullptr && message->Is("NetworkCreatePlayerMessage"))
    {
        NetworkCreatePlayerMessage* msg = static_cast<NetworkCreatePlayerMessage*>(message);
        g_program->m_client->HandleClientServerJoin(msg);
    }
    trampoline(inst, message);
}

bool ClientInitNetworkHk(__int64 inst, bool singleplayer, bool localhost, bool coop, bool hosted)
{
    static const auto trampoline = HookManager::Call(ClientInitNetworkHk);
    KYBER_LOG(Info, "[Client] Client is initializing network, singleplayer: " << singleplayer);
    if (g_program->m_server->m_runningHosted || strlen(Settings<ClientSettings>("Client")->ServerIp) > 0)
    {
        *reinterpret_cast<void**>(inst + 0xA8) =
            reinterpret_cast<void*>(new SocketManagerCreator(&g_program->m_client->m_socketManager, g_program->m_server->m_socketSpawnInfo));
        KYBER_LOG(Info, "[Client] Using custom socket manager");
    }
    return trampoline(inst, singleplayer, localhost, coop, hosted);
}

void ClientConnectToAddressHk(__int64 inst, const char* ipAddress, const char* serverPassword)
{
    static const auto trampoline = HookManager::Call(ClientConnectToAddressHk);
    SocketSpawnInfo info = g_program->m_server->m_socketSpawnInfo;
    if (false && g_program->m_client->m_joining && info.isProxied)
    {
        KYBER_LOG(Info, "[Client] Connecting to server (proxied)");
        trampoline(inst, (std::string(info.proxyAddress) + ":25201").c_str(), serverPassword);
    }
    else
    {
        KYBER_LOG(Info, "[Client] Connecting to server " << ipAddress);
        trampoline(inst, ipAddress, serverPassword);
    }

    if (g_program->m_client->m_joining)
    {
        g_program->m_client->m_connected = true;
        g_program->m_client->m_joining = false;
    }
}

void** OnlineManagerConnectHk(void* inst, const SocketAddr& address)
{
    static const auto trampoline = HookManager::Call(OnlineManagerConnectHk);

    StringBuilder builder;
    char buf[256];

    builder.Ctor(buf, sizeof(buf));
    networkAddressToString(&address, builder);

    KYBER_LOG(Info, "[Client] Connecting to server (2) " << buf);

    return trampoline(inst, address);
}

__int64 ClientUpdatePassPreFrameHk(void* inst, const UpdateParameters& params)
{
    static const auto trampoline = HookManager::Call(ClientUpdatePassPreFrameHk);
    TickStats::Frame(false);
    uint64_t t = TickStats::Now();
    __int64 result = trampoline(inst, params);
    t = TickStats::Add(false, TickStats::Section_Game, t);

    if (g_program->m_entityManager != nullptr)
    {
        g_program->m_entityManager->UpdateEntities(Realm_Client, params);
    }
    t = TickStats::Add(false, TickStats::Section_Entities, t);

    for (const auto& listener : g_program->m_client->m_updatePassListeners)
    {
        listener->Call(ClientUpdatePass_PreFrame);
    }
    t = TickStats::Add(false, TickStats::Section_Listeners, t);

    g_threadExecutor->Process(GameThread_Client);
    t = TickStats::Add(false, TickStats::Section_Executor, t);
    g_program->m_client->m_eventManager->ProcessEventQueue();
    t = TickStats::Add(false, TickStats::Section_Events, t);

    if (!g_program->m_server->IsRunning())
    {
        g_program->GetAPI()->Update();
    }
    t = TickStats::Add(false, TickStats::Section_Api, t);

    if (g_program->m_scriptManager != nullptr)
    {
        g_program->m_scriptManager->GetEventManager().Fire("Client:UpdatePre", params.simulationDeltaTime.toSecondsAsFloat());
    }
    t = TickStats::Add(false, TickStats::Section_Lua, t);

    StarCardLevels::Poll();
    StarCardLoadout::Poll();
    LoadoutProbe::Poll();
    GenericUpdateManager::Get().Call(UpdateType_Client_PreFrame, params);
    TickStats::Add(false, TickStats::Section_Generic, t);
    return result;
}

__int64 ClientUpdatePassPostFrameHk(void* inst, const UpdateParameters& params)
{
    static const auto trampoline = HookManager::Call(ClientUpdatePassPostFrameHk);
    __int64 result = trampoline(inst, params);

    for (const auto& listener : g_program->m_client->m_updatePassListeners)
    {
        listener->Call(ClientUpdatePass_PostFrame);
    }

    if (g_program->m_scriptManager != nullptr)
    {
        g_program->m_scriptManager->GetEventManager().Fire("Client:UpdatePost", params.simulationDeltaTime.toSecondsAsFloat());
    }

    GenericUpdateManager::Get().Call(UpdateType_Client_PostFrame, params);
    return result;
}

__int64 ClientAuthHk(__int64 a1, OnlineId* a2, unsigned int a3)
{
    static const auto trampoline = HookManager::Call(ClientAuthHk);
    __int64 result = trampoline(a1, a2, a3);
    KYBER_LOG(Info, "[Client] Joining server authenticated as " << a2->m_nativeData << " " << a2->m_id << " " << a3);
    return result;
}

void Client::OnEvent(const Event& event)
{
    if (event.is<MainLoopInitJoinServerEvent>())
    {
        const auto& e = event.as<MainLoopInitJoinServerEvent>();
        JoinServer(e.id, e.ip, e.port, e.spectate, e.proxied, false);
    }
}

void Client::RegisterClientUpdatePassListener(ClientUpdatePassListener* listener)
{
    m_updatePassListeners.push_back(listener);
}

void Client::Initialize()
{
    InitializeHooks();
}

void Client::InitializeHooks()
{
    // clang-format off
    HookTemplate hookOffsets[] = {
        { HOOK_OFFSET(0x140A8C7A0), ClientStateChangeHk },
        { HOOK_OFFSET(0x140CB7800), ClientConnectionOnDisconnectedHk },
        { HOOK_OFFSET(0x140CBA480), ClientConnectionSendMessageHk },
        { HOOK_OFFSET(0x140A874C0), ClientCtorHk },
        { HOOK_OFFSET(0x1465D9FA0), ClientUpdatePassPreFrameHk },
        { HOOK_OFFSET(0x1465D9C30), ClientUpdatePassPostFrameHk },
        { HOOK_OFFSET(0x1418D92B0), ClientAuthHk },
        { HOOK_OFFSET(0x140A8DE80), ClientInitNetworkHk },
        { HOOK_OFFSET(0x140CB3990), ClientConnectToAddressHk },
        { HOOK_OFFSET(0x140CB3640), OnlineManagerConnectHk },
    };
    // clang-format on

    for (HookTemplate& hook : hookOffsets)
    {
        HookManager::CreateHook(hook.offset, hook.hook);
    }
    
    m_squadManager->InitializeHooks();
    ChatFilter::InitializeHooks();

    Hook::ApplyQueuedActions();
    KYBER_LOG(Debug, "[Client] Initialized Client Hooks");
}

} // namespace Kyber
