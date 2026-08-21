#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <vector>
#include <thread>
#include <atomic>

class NetworkServer {
public:
    NetworkServer(int port);
    ~NetworkServer();

    bool Start();
    void Stop();

    bool SendVideoData(const std::vector<uint8_t>& data);

private:
    void ListenerThread();
    void ClientHandlerThread();

    int m_Port;
    SOCKET m_ListenSocket;
    SOCKET m_ClientSocket;
    
    std::atomic<bool> m_Running;
    std::thread m_ListenerThread;
    std::thread m_ClientHandlerThread;
};
