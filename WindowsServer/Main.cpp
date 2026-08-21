#include <iostream>
#include <thread>
#include <atomic>
#include <vector>
#include "CaptureManager.h"
#include "NetworkServer.h"
#include "Encoder.h"

std::atomic<bool> g_Running = true;

int main(int argc, char* argv[]) {
    std::cout << "SuperClone Server Starting..." << std::endl;

    CaptureManager captureMgr;
    if (!captureMgr.Initialize()) {
        std::cerr << "Failed to initialize CaptureManager" << std::endl;
        return -1;
    }

    NetworkServer server(8080);
    if (!server.Start()) {
        std::cerr << "Failed to start NetworkServer on port 8080" << std::endl;
        return -1;
    }

    Encoder encoder;
    if (!encoder.Initialize(captureMgr.GetDevice(), 2200, 1440, 60)) {
        std::cerr << "Failed to initialize Media Foundation Encoder" << std::endl;
        return -1;
    }

    while (g_Running) {
        ID3D11Texture2D* pFrame = nullptr;
        if (captureMgr.CaptureFrame(&pFrame) && pFrame) {
            std::vector<uint8_t> encodedData;
            if (encoder.EncodeFrame(pFrame, encodedData)) {
                if (!encodedData.empty()) {
                    server.SendVideoData(encodedData);
                }
            }
            pFrame->Release();
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    std::cout << "SuperClone Server Stopping..." << std::endl;
    return 0;
}
