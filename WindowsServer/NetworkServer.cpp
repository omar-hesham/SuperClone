#include "NetworkServer.h"
#include <iostream>

#pragma comment(lib, "Ws2_32.lib")

NetworkServer::NetworkServer(int port) : m_Port(port), m_ListenSocket(INVALID_SOCKET), m_ClientSocket(INVALID_SOCKET), m_Running(false) {
    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);
}

NetworkServer::~NetworkServer() {
    Stop();
    WSACleanup();
}

bool NetworkServer::Start() {
    m_ListenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_ListenSocket == INVALID_SOCKET) return false;

    sockaddr_in serverAddr = {};
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_addr.s_addr = INADDR_ANY;
    serverAddr.sin_port = htons(m_Port);

    if (bind(m_ListenSocket, (SOCKADDR*)&serverAddr, sizeof(serverAddr)) == SOCKET_ERROR) {
        closesocket(m_ListenSocket);
        return false;
    }

    if (listen(m_ListenSocket, SOMAXCONN) == SOCKET_ERROR) {
        closesocket(m_ListenSocket);
        return false;
    }

    m_Running = true;
    m_ListenerThread = std::thread(&NetworkServer::ListenerThread, this);
    return true;
}

void NetworkServer::Stop() {
    m_Running = false;
    if (m_ListenSocket != INVALID_SOCKET) {
        closesocket(m_ListenSocket);
        m_ListenSocket = INVALID_SOCKET;
    }
    if (m_ClientSocket != INVALID_SOCKET) {
        closesocket(m_ClientSocket);
        m_ClientSocket = INVALID_SOCKET;
    }

    if (m_ListenerThread.joinable()) m_ListenerThread.join();
    if (m_ClientHandlerThread.joinable()) m_ClientHandlerThread.join();
}

void NetworkServer::ListenerThread() {
    while (m_Running) {
        sockaddr_in clientAddr;
        int clientAddrLen = sizeof(clientAddr);
        SOCKET clientSocket = accept(m_ListenSocket, (SOCKADDR*)&clientAddr, &clientAddrLen);
        
        if (clientSocket != INVALID_SOCKET) {
            std::cout << "Client connected!" << std::endl;
            if (m_ClientSocket != INVALID_SOCKET) closesocket(m_ClientSocket);
            m_ClientSocket = clientSocket;

            if (m_ClientHandlerThread.joinable()) m_ClientHandlerThread.join();
            m_ClientHandlerThread = std::thread(&NetworkServer::ClientHandlerThread, this);
        }
    }
}

void NetworkServer::ClientHandlerThread() {
    char buffer[1024];
    while (m_Running && m_ClientSocket != INVALID_SOCKET) {
        int bytesReceived = recv(m_ClientSocket, buffer, sizeof(buffer), 0);
        if (bytesReceived > 0) {
            // TODO: Parse input events (touch/stylus) and call SendInput()
        } else if (bytesReceived == 0 || bytesReceived == SOCKET_ERROR) {
            std::cout << "Client disconnected." << std::endl;
            closesocket(m_ClientSocket);
            m_ClientSocket = INVALID_SOCKET;
            break;
        }
    }
}

bool NetworkServer::SendVideoData(const std::vector<uint8_t>& data) {
    if (m_ClientSocket == INVALID_SOCKET) return false;

    // Send length prefix
    uint32_t len = static_cast<uint32_t>(data.size());
    uint32_t netLen = htonl(len);
    send(m_ClientSocket, (char*)&netLen, sizeof(netLen), 0);

    // Send payload
    int totalSent = 0;
    while (totalSent < data.size()) {
        int sent = send(m_ClientSocket, (char*)data.data() + totalSent, data.size() - totalSent, 0);
        if (sent == SOCKET_ERROR) return false;
        totalSent += sent;
    }
    return true;
}
