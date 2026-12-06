// Copyright Armchair Developers / Sean Kahler. Licensed under GPLv3.

#include <Network/WebSocket.h>

#include <Base/Log.h>
#include <Core/Program.h>
#include <Network/SocketManager.h>
#include <Utilities/ErrorUtils.h>
#include <Utilities/PlatformUtils.h>
#include <Utilities/StringUtils.h>
#include <SDK/Funcs.h>

#include <winnt.h>
#include <winsock.h>
#include <ws2tcpip.h>

#include <ixwebsocket/IXWebSocket.h>
#include <ixwebsocket/IXNetSystem.h>

#include <algorithm>

#ifdef SIMULATE_OLD_PROXY
    #include <nlohmann/json.hpp>
#endif

namespace Kyber
{
WebSocket::WebSocket(std::string id, uint32_t index, std::shared_ptr<ReceiveQueue> queue)
    : m_state(std::make_shared<CallbackState>())
{
    m_state->id = std::move(id);
    m_state->index = index;
    m_state->failedAttempts = 0;
    m_state->receiveQueue = std::move(queue);
    m_socket = std::make_shared<ix::WebSocket>();
}

bool WebSocket::ConnectAsServer(const std::string& proxyAddress, const std::string& joinToken)
{
    Close();

    m_socket->setUrl("ws://" + proxyAddress + "/server");

    ix::WebSocketHttpHeaders headers;
    headers["Compression"] = "None";
    headers["X-KProxy"] = "true";
    headers["Authorization"] = joinToken;
    m_socket->setExtraHeaders(headers);

    Start();
    return true;
}

bool WebSocket::ConnectAsClient(const std::string& proxyAddress, const std::string& joinToken)
{
    Close();

    m_socket->setUrl("ws://" + proxyAddress + "/client");

    ix::WebSocketHttpHeaders headers;
    headers["Compression"] = "None";
    headers["X-KProxy"] = "true";
    headers["Authorization"] = joinToken;
    m_socket->setExtraHeaders(headers);

    Start();
    return true;
}

void WebSocket::Reconnect(const std::string& joinToken)
{
    Close();

    ix::WebSocketHttpHeaders headers;
    headers["Compression"] = "None";
    headers["X-KProxy"] = "true";
    headers["Authorization"] = joinToken;
    m_socket->setExtraHeaders(headers);

    m_state->failedAttempts = 0;

    Start();
}

void WebSocket::Start()
{
    KYBER_LOG(Debug, "Connecting to " << m_socket->getUrl());

    m_socket->setPingInterval(10);
    m_socket->disablePerMessageDeflate();
    m_socket->enableAutomaticReconnection();
    m_socket->setMinWaitBetweenReconnectionRetries(1);
    m_socket->setMaxWaitBetweenReconnectionRetries(3 * 1000);

    // The callback belongs to m_socket, so the raw socket pointer lives as long as the callback does.
    m_socket->setOnMessageCallback([state = m_state, socket = m_socket.get()](const ix::WebSocketMessagePtr& msg) {
        Receive(*state, *socket, msg);
    });
    m_socket->start();
}

// Handles one ix event on the socket's thread (or the closing thread): queues game packets, counts server closes.
void WebSocket::Receive(CallbackState& state, ix::WebSocket& socket, const ix::WebSocketMessagePtr& msg)
{
    switch (msg->type)
    {
    case ix::WebSocketMessageType::Message: {
        // Reset closes
        state.failedAttempts = 0;

        if (msg->str.size() > sizeof(WebSocketMessage::data))
        {
            KYBER_LOG(Error, "[Network] Proxy Connection '" << state.id << "' received message larger than buffer size: " << msg->str.size());
            return;
        }

        WebSocketMessage* message = new (FB_GLOBAL_ARENA) WebSocketMessage;
        message->socketId = state.index;
        message->timestamp = NetTick();
        message->size = msg->str.size();
        memcpy(message->data, msg->str.data(), message->size);
        state.receiveQueue->enqueue(message);
        break;
    }
    case ix::WebSocketMessageType::Open:
        KYBER_LOG(Info, "[Network] Proxy Connection '" << state.id << "' Opened");
        break;
    case ix::WebSocketMessageType::Close: {
        KYBER_LOG(Info, "[Network] Proxy Connection '" << state.id << "' Closed: " << msg->closeInfo.code << " " << msg->closeInfo.reason);

        // Count how many closes we get; the shift is capped so the wait stays defined.
        uint32_t failedAttempts = std::min<uint32_t>(state.failedAttempts.fetch_add(1), 15);
        socket.setMinWaitBetweenReconnectionRetries((1u << failedAttempts) * 100);
        break;
    }
    case ix::WebSocketMessageType::Error:
        KYBER_LOG(Info, "[Network] Proxy Connection '" << state.id << "' Error: " << msg->errorInfo.http_status << " " << msg->errorInfo.reason);
        break;
    case ix::WebSocketMessageType::Ping:
        break;
    case ix::WebSocketMessageType::Pong:
        break;
    case ix::WebSocketMessageType::Fragment:
        break;
    }
}

// int WebSocket::ReceiveFrom(uint8_t* buffer, int bufferSize)
// {
//     if (m_receiveQueue->empty())
//     {
//         return 0;
//     }

//     std::vector<uint8_t>& data = m_receiveQueue->front();
//     int size = std::min(bufferSize, static_cast<int>(data.size()));
//     memcpy(buffer, data.data(), size);
//     m_receiveQueue->pop();
//     return size;
// }

void WebSocket::Close()
{
    m_socket->stop();
}

bool WebSocket::Send(const uint8_t* buffer, int bufferSize, unsigned int flags)
{
    if (m_socket->getReadyState() != ix::ReadyState::Open)
    {
        KYBER_LOG(Debug, "[Network] Tried to send packet without open proxy connection");
        return false;
    }

    ix::IXWebSocketSendData sendData(reinterpret_cast<const char*>(buffer), bufferSize);
    return m_socket->sendBinary(sendData).success;
}
} // namespace Kyber
