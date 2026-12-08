// Screen streaming PC -> iPad: desktop capture (DXGI Desktop Duplication), GPU scale + colour conversion
// (D3D11 video processor), hardware H.264 (Media Foundation encoder MFT: NVENC / AMF / Quick Sync).
// Runs on its own thread with its own TCP connection, so video never delays pen data.
// Wire format: see PROTOCOL.md "Video".
#pragma once
#include <winsock2.h>
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <functional>

static const uint16_t kVideoPort = 47812;

struct StreamOptions {
    int fps = 60;          // upper bound; frames are only sent when the screen changes
    int kbps = 30000;      // target bitrate
};

struct StreamHooks {
    RECT (*target)();                       // screen area mapped to the iPad (virtual desktop coordinates)
    void (*log)(const char* fmt, ...);
};

class VideoStreamer {
public:
    ~VideoStreamer() { stop(); }
    // Starts the streaming thread. `connect` runs on that thread (so a slow connect never stalls pen
    // input) and returns a socket connected to the iPad's video port, or INVALID_SOCKET to retry later.
    void start(std::function<SOCKET()> connect, const StreamOptions& o, const StreamHooks& h);
    void stop();
    bool running() const { return thread_ != nullptr && !done_; }
    // live numbers for the status line
    std::atomic<int> width{ 0 }, height{ 0 };
    std::atomic<float> fps{ 0 }, mbps{ 0 };
    std::atomic<bool> hardware{ false };
private:
    static DWORD WINAPI threadMain(LPVOID p);
    void run();
    SOCKET sock_ = INVALID_SOCKET;
    HANDLE thread_ = nullptr;
    std::atomic<bool> stop_{ false }, done_{ false };
    StreamOptions opt_;
    StreamHooks hooks_{};
    std::function<SOCKET()> connect_;
};
