// VirtualAsioBridge.h - Cross-process Win32 shared-memory ring buffer connecting
// ir16_virtual_asio.dll (ASIO host output) to 16ch IR Renderer (16ch realtime input).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ir16 {

inline constexpr const char* kVirtualAsioInputUID = "ir16://virtual-asio-16ch";
inline constexpr const char* kVirtualAsioDriverName = "IR16 Virtual ASIO (16ch)";
inline constexpr const char* kVirtualAsioClsidStr = "{D7F34A21-6E8B-4A9C-9C12-710616C48001}";

inline constexpr int kVirtualAsioChannels = 16;
inline constexpr uint32_t kVirtualAsioRingFrames = 65536;  // ~1.36 s @ 48 kHz

struct VirtualAsioStatus {
    bool shmAvailable = false;
    bool hostActive = false;
    uint32_t sessionGen = 0;
    double sampleRate = 48000.0;
    int blockSize = 512;
    int activeOutputChannels = 16;
    int64_t writeFrames = 0;
};

class VirtualAsioBridgeWriter {
public:
    VirtualAsioBridgeWriter();
    ~VirtualAsioBridgeWriter();
    VirtualAsioBridgeWriter(const VirtualAsioBridgeWriter&) = delete;
    VirtualAsioBridgeWriter& operator=(const VirtualAsioBridgeWriter&) = delete;

    bool ensureOpen();
    void beginSession(double sampleRate, int bufferSize, int activeOutputChannels);
    void pushPlanarOutput(const float* const* channelPtrs, const int* channelIndices, int numMappedOutputs,
                          int frames);
    void endSession();
    void close();

private:
    void* mappingHandle_ = nullptr;
    void* mappedView_ = nullptr;
    void* dataEvent_ = nullptr;
    bool sessionOpen_ = false;
};

class VirtualAsioBridgeReader {
public:
    VirtualAsioBridgeReader();
    ~VirtualAsioBridgeReader();
    VirtualAsioBridgeReader(const VirtualAsioBridgeReader&) = delete;
    VirtualAsioBridgeReader& operator=(const VirtualAsioBridgeReader&) = delete;

    bool ensureOpen();
    void close();

    // Waits up to timeoutMs for a new ASIO block notification.
    bool waitForData(uint32_t timeoutMs) const;

    // Reads newly produced interleaved 16-channel float frames.
    // Returns number of frames appended/written into outInterleaved (resized to frames * 16).
    int readAvailable(std::vector<float>& outInterleaved, VirtualAsioStatus* outStatus = nullptr,
                      int maxLagFrames = 8192);

    // Lightweight static query without advancing any reader cursor.
    static VirtualAsioStatus probeStatus();

private:
    void* mappingHandle_ = nullptr;
    void* mappedView_ = nullptr;
    void* dataEvent_ = nullptr;
    uint32_t lastSessionGen_ = 0;
    int64_t localReadFrames_ = 0;
    bool hasSyncedSession_ = false;
};

}  // namespace ir16
