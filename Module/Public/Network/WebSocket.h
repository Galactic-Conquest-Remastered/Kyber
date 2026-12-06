// Copyright Armchair Developers / Sean Kahler. Licensed under GPLv3.

#pragma once

#include <Network/SocketCreator.h>
#include <SDK/SDK.h>
#include <Network/SafeQueue.h>

#include <atomic>
#include <cstdint>

#include <ws2tcpip.h>

#include <ixwebsocket/IXWebSocket.h>

#include <EASTL/vector.h>

namespace Kyber
{
struct WebSocketMessage
{
    uint32_t socketId;
    uint32_t timestamp;
    uint8_t data[2048];
    size_t size;
};

class WebSocket
{
public:
    using ReceiveQueue = SafeQueue<WebSocketMessage*>;

    WebSocket(std::string id, uint32_t index, std::shared_ptr<ReceiveQueue> queue);

    bool ConnectAsServer(const std::string& proxyAddress, const std::string& joinToken);
    bool ConnectAsClient(const std::string& proxyAddress, const std::string& joinToken);
    void Reconnect(const std::string& joinToken);

    void Close();
    bool Send(const uint8_t* buffer, int bufferSize, unsigned int flags = 0);

    const std::string& GetId() const
    {
        return m_state->id;
    }

private:
    // What the ix thread's callback touches. The callback holds its own reference, so a moved or destroyed
    // WebSocket (vector growth, the game deleting its UDPSocket mid-close) never leaves it pointing at freed memory.
    struct CallbackState
    {
        std::string id;
        uint32_t index;
        std::atomic<uint32_t> failedAttempts; // Connects but server closes connection
        std::shared_ptr<ReceiveQueue> receiveQueue;
    };

    void Start();

    static void Receive(CallbackState& state, ix::WebSocket& socket, const ix::WebSocketMessagePtr& msg);

    std::shared_ptr<CallbackState> m_state;
    std::shared_ptr<ix::WebSocket> m_socket;
};
} // namespace Kyber