// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

#pragma once

// GC data lines ("GCR1|", "GCS1|", "GCU1|") sent from the server plugin to one player's client over Kyber's event stream.
// Admin chat to a single connection never reached remote clients and could crash the host while a joiner connected.

#include <Core/EventManager.h>
#include <Network/StreamManager.h>

#include <EASTL/string.h>

#include <string>

namespace Kyber
{
class ServerPlayer;

// One small piece of a player's newline-separated line stream. Kyber's stream sends one event per packet and the
// packet must stay small (a 400-byte event dropped every client), so lines travel in chunks the client joins again.
class GcDataLinesStreamedEvent : public KyberStreamedEvent
{
public:
    // Largest chunk one event carries, and the largest line either side accepts.
    static constexpr uint32_t kMaxChunkBytes = 96;
    static constexpr uint32_t kMaxLineBytes = 400;

    void Write(BitStreamWrite* stream) override;
    void Read(BitStreamRead* stream) override;

    eastl::string bytes;
};

namespace GcDataLines
{
// True for a plugin data line: "GC" plus a two-character kind and "|".
bool IsDataLine(const char* message);

// Queues `line` for `player` unless the same line already waits; the server tick sends the queue. Server thread only.
void Queue(const ServerPlayer* player, const std::string& line);

// Sends queued lines to players whose connection carries the event stream; keeps them while a joiner's connection
// is not ready yet and drops them once the player leaves or the wait runs out. Called once per server tick.
void Flush();

// Feeds one received line to the client's limit stores; true when a store took it.
bool Consume(const std::string& line);

// Drops a partly received line; called when the client starts a new session.
void ResetClient();

// Restarts the receipt log, so each level a client loads logs its first lines of each kind.
void RestartReceiptLog();
} // namespace GcDataLines

// Client listener that joins received chunks into lines and hands them to the limit stores.
class ClientGcDataLines : public EventListener
{
public:
    explicit ClientGcDataLines(EventManager* clientEventManager);
    ~ClientGcDataLines() override = default;

    void OnEvent(const Event& event) override;
};
} // namespace Kyber
