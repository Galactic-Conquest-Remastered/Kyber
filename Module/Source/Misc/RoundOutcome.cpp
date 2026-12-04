// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Captures the winner the game mode declares: PF_GameMode_Controller sends Out_VictoryDeclarationTeam1Won, Team2Won or
// Draw into ServerEndOfRoundStateEntity at the end of every round, and this wrapper records which one arrived.

#define _WINSOCKAPI_
#include <Entity/NativeEntityManager.h>

#include <Base/Log.h>
#include <Misc/RoundOutcome.h>
#include <SDK/SDK.h>

#include <atomic>
#include <cstdint>
#include <string>

namespace Kyber
{
namespace
{
// Target event ids of the controller's three victory declaration connections into the end-of-round entity
// (Gameplay/GameModes/Shared/PF_GameMode_Controller, read with Frosty 2026-12-03).
constexpr uint32_t kTeam1WonEvent = 0x27284035u;
constexpr uint32_t kTeam2WonEvent = 0x27284036u;
constexpr uint32_t kDrawEvent = 0xA41CF0C7u;

// Declarations logged per process, so a mode that repeats them cannot flood the log.
constexpr int kMaxDeclarationLogs = 32;

std::atomic<int> s_outcome{RoundOutcome::kUnknown};
std::atomic<int> s_declarationLogs{0};

// The outcome an end-of-round event id declares, or kUnknown for any other event.
int OutcomeFor(uint32_t eventId)
{
    switch (eventId)
    {
    case kTeam1WonEvent:
        return 1;
    case kTeam2WonEvent:
        return 2;
    case kDrawEvent:
        return RoundOutcome::kDraw;
    default:
        return RoundOutcome::kUnknown;
    }
}

// Readable name of an outcome for the log.
std::string Describe(int outcome)
{
    return outcome == RoundOutcome::kDraw ? std::string("draw") : "team " + std::to_string(outcome);
}

// Empty typed wrapper target for ServerEndOfRoundStateEntityData.
class EndOfRoundStateDataStub : public DataContainer
{};

// Wraps ServerEndOfRoundStateEntity and keeps the latest victory declaration of the round.
class GcEndOfRoundStateEntity : public KyberEntity<EndOfRoundStateDataStub>
{
public:
    GcEndOfRoundStateEntity(NativeEntity* entity, EndOfRoundStateDataStub* data)
        : KyberEntity<EndOfRoundStateDataStub>(entity, data)
    {}

    // Forwards the event, then records it when it is a victory declaration.
    void Event(EntityEvent* event) override
    {
        KyberEntityBase::Event(event);
        if (event == nullptr)
        {
            return;
        }
        const int outcome = OutcomeFor(static_cast<uint32_t>(event->eventId));
        if (outcome == RoundOutcome::kUnknown)
        {
            return;
        }
        s_outcome.store(outcome, std::memory_order_release);
        if (s_declarationLogs.fetch_add(1, std::memory_order_relaxed) < kMaxDeclarationLogs)
        {
            KYBER_LOG(Info, "[GC] Round outcome declared: " << Describe(outcome));
        }
    }
};

// Creates the end-of-round wrapper.
KyberEntityBase* CreateEndOfRoundState(EntityManager* entityManager, NativeEntity* entity, DataContainer* data)
{
    (void)entityManager;
    return new GcEndOfRoundStateEntity(entity, reinterpret_cast<EndOfRoundStateDataStub*>(data));
}

// Registers the wrapper for ServerEndOfRoundStateEntityData.
bool RegisterEndOfRoundState()
{
    static EntityStaticRegistrar registrar("ServerEndOfRoundStateEntityData", CreateEndOfRoundState, false);
    return true;
}

[[maybe_unused]] const bool s_endOfRoundRegistered = RegisterEndOfRoundState();
} // namespace

void RoundOutcome::Reset()
{
    s_outcome.store(kUnknown, std::memory_order_release);
}

int RoundOutcome::Current()
{
    return s_outcome.load(std::memory_order_acquire);
}
} // namespace Kyber
