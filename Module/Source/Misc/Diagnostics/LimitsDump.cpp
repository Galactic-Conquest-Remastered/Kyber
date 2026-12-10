// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Test probe: the headless battle test asks a game for the GC limits its client applied and, on a host, the unlock bits
// the engine holds for each server player, and compares them with the match config.

#include <Misc/Diagnostics/LimitsDump.h>

#include <Base/Log.h>
#include <Core/Console.h>
#include <Core/Program.h>
#include <Misc/ReinforcementLimits.h>
#include <Misc/SafeMemory.h>
#include <Misc/StarCardLevels.h>
#include <Persistence/UnlockMask.h>
#include <SDK/SDK.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

namespace Kyber
{
namespace
{
// The text as a JSON string literal.
std::string JsonString(const std::string& text)
{
    std::string out = "\"";
    for (const char c : text)
    {
        if (c == '"' || c == '\\')
        {
            out += '\\';
            out += c;
        }
        else if (static_cast<unsigned char>(c) < 0x20)
        {
            out += ' ';
        }
        else
        {
            out += c;
        }
    }
    return out + "\"";
}

// Most bit indices one list of the server dump prints; the counts stay exact.
constexpr size_t kMaxListedBits = 64;

// Where the extent keeps its unlock bits, read live: a 32-bit bit count, then the bit words inline (a set bit is
// unlocked). The SDK's `m_unlockArray` (an FBBitArray at 0x0E58 by its comment) does not match: its padding places
// the field at 0x0E68, and the engine has no FBBitArray header here.
constexpr size_t kUnlockArrayOffset = 0x0E58;

// Largest unlock array the dump reads (the game's has 1217 bits); a bigger count is an array not set up yet.
constexpr uint32_t kMaxUnlockBits = 8192;

// Writes `bits` as a JSON array of at most kMaxListedBits entries.
void WriteBits(std::ostringstream& json, const std::vector<uint32_t>& bits)
{
    json << "[";
    for (size_t i = 0; i < bits.size() && i < kMaxListedBits; ++i)
    {
        json << (i == 0 ? "" : ",") << bits[i];
    }
    json << "]";
}

// The bits the engine's unlock array for the player holds cleared, read with guarded copies; false when unreadable.
bool EngineClearedBits(ServerPlayer* player, uint32_t& bitCount, std::vector<uint32_t>& cleared)
{
    ServerGamePlayerExtent* extent = player->GetServerGamePlayerExtent();
    if (extent == nullptr)
    {
        return false;
    }
    const uint8_t* array = reinterpret_cast<const uint8_t*>(extent) + kUnlockArrayOffset;
    if (!SafeReadMemory(array, &bitCount, sizeof(bitCount)) || bitCount == 0 || bitCount > kMaxUnlockBits)
    {
        return false;
    }
    const uint32_t* words = reinterpret_cast<const uint32_t*>(array + sizeof(bitCount));
    std::vector<uint32_t> copy((static_cast<size_t>(bitCount) + 31) / 32);
    if (!SafeReadMemory(words, copy.data(), copy.size() * sizeof(uint32_t)))
    {
        return false;
    }
    for (uint32_t bit = 0; bit < bitCount; ++bit)
    {
        if ((copy[bit / 32] & (1U << (bit % 32))) == 0)
        {
            cleared.push_back(bit);
        }
    }
    return true;
}

// On a running server, logs each player's engine unlock array against the revoked set our mask asked for: bits we
// revoked that the engine still grants (missing) and bits it holds cleared that we did not revoke (extra).
void DumpServer()
{
    if (g_program->m_server == nullptr || !g_program->m_server->IsRunning() || g_program->m_server->m_playerManager == nullptr)
    {
        return;
    }
    std::ostringstream json;
    json << "{\"players\":[";
    bool first = true;
    for (ServerPlayer* player : g_program->m_server->m_playerManager->m_players)
    {
        if (player == nullptr || player->IsSpectator())
        {
            continue;
        }
        uint32_t bitCount = 0;
        std::vector<uint32_t> cleared;
        const bool readable = EngineClearedBits(player, bitCount, cleared);
        const std::vector<uint32_t> expected = RevokedUnlockBits(player);
        std::vector<uint32_t> missing;
        std::vector<uint32_t> extra;
        std::set_difference(expected.begin(), expected.end(), cleared.begin(), cleared.end(), std::back_inserter(missing));
        std::set_difference(cleared.begin(), cleared.end(), expected.begin(), expected.end(), std::back_inserter(extra));
        json << (first ? "" : ",") << "{\"name\":" << JsonString(player->m_name != nullptr ? player->m_name : "") << ",\"team\":" << player->m_teamId
             << ",\"bot\":" << (player->IsAIPlayer() ? "true" : "false") << ",\"readable\":" << (readable ? "true" : "false")
             << ",\"bits\":" << bitCount << ",\"cleared\":" << cleared.size() << ",\"expected\":" << expected.size()
             << ",\"missingCount\":" << missing.size() << ",\"extraCount\":" << extra.size() << ",\"missing\":";
        WriteBits(json, missing);
        json << ",\"extra\":";
        WriteBits(json, extra);
        json << "}";
        first = false;
    }
    json << "]}";
    KYBER_LOG(Info, "[GCLimitsServer] " << json.str());
}

// Kyber.GcLimitsDump: logs this client's local team, star levels, revoked unlock bits, and reinforcement store.
void DumpCommand(ConsoleContext&)
{
    const StarCardLevels::ClientState state = StarCardLevels::Snapshot();
    std::ostringstream json;
    json << "{\"team\":" << state.localTeam << ",\"levels\":[" << state.team1Level << "," << state.team2Level << "]"
         << ",\"catalogReady\":" << (state.catalogReady ? "true" : "false") << ",\"unlockMapReady\":" << (state.unlockMapReady ? "true" : "false")
         << ",\"mappedCards\":" << state.mappedCards << ",\"revokedCards\":" << state.revokedCards << ",\"revoked\":[";
    for (size_t i = 0; i < state.revokedBits.size(); ++i)
    {
        json << (i == 0 ? "" : ",") << state.revokedBits[i];
    }
    json << "],\"reinforcements\":[";
    bool first = true;
    for (const ReinforcementLimits::Entry& entry : ReinforcementLimits::SnapshotAll())
    {
        json << (first ? "" : ",") << "{\"kit\":" << JsonString(entry.kit) << ",\"cur\":" << entry.cur << ",\"start\":" << entry.start << "}";
        first = false;
    }
    json << "],\"locked\":[";
    first = true;
    for (const ReinforcementLimits::ModeMark& mark : ReinforcementLimits::SnapshotModes())
    {
        if (mark.mode == ReinforcementLimits::Mode::Locked)
        {
            json << (first ? "" : ",") << JsonString(mark.kit);
            first = false;
        }
    }
    json << "]}";
    KYBER_LOG(Info, "[GCLimits] " << json.str());
    DumpServer();
}
} // namespace

namespace LimitsDump
{
void Install()
{
    const char* flag = std::getenv("GC_LIMITS_DUMP");
    if (flag == nullptr || std::strcmp(flag, "1") != 0)
    {
        return;
    }
    g_program->m_consoleRegistrationCallbacks.push_back([]() { RegisterConsoleCommand(&DumpCommand, "GcLimitsDump"); });
    KYBER_LOG(Info, "[GCLimits] Kyber.GcLimitsDump registered");
}
} // namespace LimitsDump
} // namespace Kyber
