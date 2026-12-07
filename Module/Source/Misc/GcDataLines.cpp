// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Carries the plugin's GC data lines to one player's client over Kyber's reliable event stream instead of admin chat.

#include <Misc/GcDataLines.h>

#include <Base/Log.h>
#include <Core/Program.h>
#include <Misc/ReinforcementLimits.h>
#include <Misc/StarCardLevels.h>
#include <Utilities/StringUtils.h>

#include <cstring>
#include <deque>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace Kyber
{
KB_REGISTER_STREAMED_EVENT(GcDataLinesStreamedEvent);

namespace
{
// Bits for the chunk's byte count on the wire.
constexpr uint32_t kChunkLengthBits = 7;
static_assert(GcDataLinesStreamedEvent::kMaxChunkBytes < (1u << kChunkLengthBits));

// Server ticks a joiner's lines wait for its connection's event stream before they are dropped (~20 s at 60 Hz).
constexpr uint32_t kMaxWaitTicks = 1200;

// Lines waiting for one player, and how many ticks they have waited.
struct Pending
{
    std::deque<std::string> lines;
    std::unordered_set<std::string> waiting;
    uint32_t waitedTicks = 0;
};

// Pending lines per player. Touched only on the server thread (plugin Lua and the server tick).
std::unordered_map<const ServerPlayer*, Pending> s_pending;

// Bytes of a line not yet ended by '\n'. Touched only on the client thread.
std::string s_partial;

// Received lines logged this session or level, per kind; the log shows the first few of each. Touched only on the client thread.
std::unordered_map<std::string, int> s_loggedByKind;

// The player's connection when it carries the KyberEvent stream, else null.
ServerConnection* StreamConnectionFor(ServerPlayer* player)
{
    ServerGameContext* context = g_program->m_server->GetServerGameContext();
    if (context == nullptr || context->m_serverPeer == nullptr)
    {
        return nullptr;
    }
    ServerConnection* connection = context->m_serverPeer->GetConnectionForPlayer(player);
    if (connection == nullptr || connection->GetStreamManagerByName(StreamManagerKyberEvent::Name) == nullptr)
    {
        return nullptr;
    }
    return connection;
}

// The live player at `key`, or null when no such player is in the server any more.
ServerPlayer* LivePlayer(const ServerPlayer* key)
{
    ServerPlayerManager* manager = g_program->m_server->m_playerManager;
    if (manager == nullptr)
    {
        return nullptr;
    }
    for (ServerPlayer* player : manager->m_players)
    {
        if (player == key)
        {
            return player;
        }
    }
    return nullptr;
}

// Sends `lines` to `connection` as newline-ended text cut into chunk events; returns how many events it sent.
uint32_t SendChunked(ServerConnection* connection, const std::deque<std::string>& lines)
{
    std::string text;
    for (const std::string& line : lines)
    {
        text += line;
        text += '\n';
    }
    uint32_t events = 0;
    for (size_t offset = 0; offset < text.size(); offset += GcDataLinesStreamedEvent::kMaxChunkBytes)
    {
        const size_t size = std::min<size_t>(GcDataLinesStreamedEvent::kMaxChunkBytes, text.size() - offset);
        GcDataLinesStreamedEvent* event = new (FB_GLOBAL_ARENA) GcDataLinesStreamedEvent();
        event->bytes.assign(text.data() + offset, size);
        ServerStreamedEventManager::Send(connection, event);
        ++events;
    }
    return events;
}
} // namespace

// Writes the chunk's byte count, then its bytes 8 bits each.
void GcDataLinesStreamedEvent::Write(BitStreamWrite* stream)
{
    stream->WriteUnsigned(static_cast<uint32_t>(bytes.size()), kChunkLengthBits);
    for (const char byte : bytes)
    {
        stream->WriteUnsigned(static_cast<uint8_t>(byte), 8);
    }
}

// Reads what Write wrote; an out-of-range count leaves the chunk empty.
void GcDataLinesStreamedEvent::Read(BitStreamRead* stream)
{
    const uint32_t size = stream->ReadUnsigned(kChunkLengthBits);
    if (size > kMaxChunkBytes)
    {
        return;
    }
    char buffer[kMaxChunkBytes];
    for (uint32_t offset = 0; offset < size; ++offset)
    {
        buffer[offset] = static_cast<char>(stream->ReadUnsigned(8));
    }
    bytes.assign(buffer, size);
}

namespace GcDataLines
{
// True for "GC" + two characters + "|", the shape of every plugin data line.
bool IsDataLine(const char* message)
{
    return message != nullptr && strncmp(message, "GC", 2) == 0 && message[2] != '\0' && message[3] != '\0' && message[4] == '|';
}

// Appends the line to the player's queue; drops lines too long to accept and lines already waiting.
void Queue(const ServerPlayer* player, const std::string& line)
{
    if (player == nullptr)
    {
        return;
    }
    if (line.size() > GcDataLinesStreamedEvent::kMaxLineBytes || line.find('\n') != std::string::npos)
    {
        KYBER_LOG(Warning, "[GcData] dropped a " << line.substr(0, 4) << " line of " << line.size() << " bytes");
        return;
    }
    Pending& pending = s_pending[player];
    if (pending.waiting.insert(line).second)
    {
        pending.lines.push_back(line);
    }
}

// Sends each ready player's queue; waits for joiners and forgets players who left.
void Flush()
{
    if (s_pending.empty())
    {
        return;
    }
    for (auto it = s_pending.begin(); it != s_pending.end();)
    {
        ServerPlayer* player = LivePlayer(it->first);
        if (player == nullptr || it->second.lines.empty())
        {
            it = s_pending.erase(it);
            continue;
        }
        ServerConnection* connection = StreamConnectionFor(player);
        if (connection == nullptr)
        {
            if (++it->second.waitedTicks > kMaxWaitTicks)
            {
                KYBER_LOG(Warning, "[GcData] no event stream for '" << player->m_name << "', dropped " << it->second.lines.size() << " line(s)");
                it = s_pending.erase(it);
                continue;
            }
            ++it;
            continue;
        }
        const uint32_t events = SendChunked(connection, it->second.lines);
        KYBER_LOG(Debug, "[GcData] sent " << it->second.lines.size() << " line(s) in " << events << " event(s) to '" << player->m_name << "'");
        it = s_pending.erase(it);
    }
}

// Tries the reinforcement store, then the star card level and unlock stores.
bool Consume(const std::string& line)
{
    return ReinforcementLimits::ParseLine(line) || StarCardLevels::ParseLine(line) || StarCardLevels::ParseUnlockLine(line);
}

// Forgets bytes of a line a previous session never finished, and restarts the receipt log for the new session.
void ResetClient()
{
    s_partial.clear();
    RestartReceiptLog();
}

// Clears the per-kind receipt counts.
void RestartReceiptLog()
{
    s_loggedByKind.clear();
}
} // namespace GcDataLines

// Listens for GC data chunks on the client's event manager.
ClientGcDataLines::ClientGcDataLines(EventManager* clientEventManager)
{
    clientEventManager->RegisterListener<GcDataLinesStreamedEvent>(this);
}

// Joins chunks into lines and feeds each finished line to the limit stores, logging the first few of each kind per
// session; runs on the client thread, which processes the client event queue.
void ClientGcDataLines::OnEvent(const Event& event)
{
    if (!event.is<GcDataLinesStreamedEvent>())
    {
        return;
    }
    const eastl::string& bytes = event.as<GcDataLinesStreamedEvent>().bytes;
    for (const char byte : bytes)
    {
        if (byte != '\n')
        {
            if (s_partial.size() < GcDataLinesStreamedEvent::kMaxLineBytes)
            {
                s_partial += byte;
            }
            continue;
        }
        const bool consumed = GcDataLines::Consume(s_partial);
        int& logged = s_loggedByKind[s_partial.substr(0, 4)];
        if (logged < 5)
        {
            ++logged;
            KYBER_LOG(Info, "[GcData] received kind=" << s_partial.substr(0, 4) << " consumed=" << (consumed ? 1 : 0));
        }
        s_partial.clear();
    }
}
} // namespace Kyber
