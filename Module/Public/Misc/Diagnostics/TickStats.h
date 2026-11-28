// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

#pragma once

// Diagnostic frame timing (GC_TICK_STATS=1): per-section time inside the server and client pre-frame hooks, logged every 10 s.

#include <cstdint>

namespace Kyber
{
namespace TickStats
{
// Pre-frame sections timed on each side.
enum Section
{
    Section_Game,
    Section_Entities,
    Section_Listeners,
    Section_Heartbeat,
    Section_Executor,
    Section_Events,
    Section_Api,
    Section_Lua,
    Section_Generic,
    Section_Count
};

// GC hook bodies timed by ProbeScope.
enum Probe
{
    Probe_EntityCreateTrace,
    Probe_EntityCreate,
    Probe_EntityCreated,
    Probe_StarCardQuery,
    Probe_StarCardEvent,
    Probe_StarCardFilterMiss,
    Probe_StarCardSkipped,
    Probe_StarCardFilter,
    Probe_StarCardTick,
    Probe_SpawnBadge,
    Probe_KitLimitation,
    Probe_KitLimitationCreate,
    Probe_TeamCapture,
    Probe_ChatIncoming,
    Probe_Count
};

// True when GC_TICK_STATS=1.
bool Enabled();

// Adds one timed call to a probe.
void AddProbe(Probe probe, uint64_t ticks);

// Times its own lifetime into a probe when GC_TICK_STATS=1; one flag check otherwise.
class ProbeScope
{
public:
    explicit ProbeScope(Probe probe);
    ~ProbeScope();
    ProbeScope(const ProbeScope&) = delete;
    ProbeScope& operator=(const ProbeScope&) = delete;

private:
    Probe m_probe;
    uint64_t m_start;
};

// QueryPerformanceCounter now, or 0 when disabled.
uint64_t Now();

// Adds the time since `start` to one section and returns the new now.
uint64_t Add(bool server, Section section, uint64_t start);

// Counts one frame for a side, logs gaps of 300 ms or more and the window and probes every 10 s; the first call starts the sampler.
void Frame(bool server);
} // namespace TickStats
} // namespace Kyber
