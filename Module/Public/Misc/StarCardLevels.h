// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

#pragma once

// Per-team star card levels: a hook on the game's ability-level provider answers star card queries with the team's level.

#include <cstdint>
#include <string>
#include <vector>

namespace Kyber
{
class DataContainer;

namespace StarCardLevels
{
// Unlock bit of an unlock asset: its guid in gc-unlock-bits.txt, else the game's own index; -1 when unknown.
int32_t UnlockBit(const DataContainer* unlock);

// Sets the 0-based PlayerAbilityLevel for teams 1 and 2; -1 keeps the game's own level.
void SetTeamLevels(int team1, int team2);

// Parses a "GCS1|<team1>:<team2>" line into the team levels; false when it is not one.
bool ParseLine(const std::string& line);

// Parses a "GCU1|S|..." or "GCU1|A|..." line into the client's revoked unlock bits; false when not one.
bool ParseUnlockLine(const std::string& line);

// True when a GC match has active star-card level or unlock UI overrides for this client.
bool IsUiOverrideActive();

// Returns the local player's 0-based forced star card level (0..3), or -1 when unrestricted.
int LocalTeamStarLevel();

// Whether a star card ability is locked for this client's side.
enum class CardLock
{
    Unknown, // No unlock bit known for the ability, or no GC limits: the game's own state stands.
    Open,
    Revoked,
};

// Lock state of a star card ability for this client's side.
CardLock AbilityLock(uint32_t abilityId);

// Hash of the revoked set AbilityLock uses and the local team; 0 while no revoked set, team, or ability-to-bit map is ready.
uint64_t LockSignature();

// This client's applied star card limits, for the GC_LIMITS_DUMP test probe.
struct ClientState
{
    int32_t localTeam = 0;
    int team1Level = -1;
    int team2Level = -1;
    bool catalogReady = false;
    bool unlockMapReady = false;
    // Sorted revoked unlock bits of the set AbilityLock uses for the local team.
    std::vector<uint32_t> revokedBits;
    // Star cards with a known unlock bit, and how many of them that set revokes.
    uint32_t mappedCards = 0;
    uint32_t revokedCards = 0;
};
// Copies this client's local team, team levels, and effective revoked set.
ClientState Snapshot();
// Drops the team levels (new client session).
void Clear();

// Installs the provider hook once the provider exists; called every server and client frame.
void Poll();
} // namespace StarCardLevels
} // namespace Kyber
