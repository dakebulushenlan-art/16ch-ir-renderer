// VirtualAsioBridge.cpp - Win32 shared memory 16ch SPSC audio bridge.

#include "VirtualAsioBridge.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ir16 {

namespace {

constexpr wchar_t kShmBaseName[] = L"Local\\IR16_VirtualAsioBridge_v1";
constexpr wchar_t kEventBaseName[] = L"Local\\IR16_VirtualAsioDataEvent_v1";
constexpr uint32_t kMagic = 0x36315249u;  // "IR16"
constexpr uint32_t kVersion = 1u;

std::wstring resolveIpcName(const wchar_t* baseName) {
    wchar_t suffix[128] = {};
    const DWORD len = GetEnvironmentVariableW(L"IR16_VIRTUAL_ASIO_IPC_SUFFIX", suffix, 128);
    if (len > 0 && len < 128) {
        return std::wstring(baseName) + suffix;
    }
    return baseName;
}

struct alignas(64) SharedHeader {
    volatile LONG magic;
    volatile LONG version;
    volatile LONG channels;
    volatile LONG ringFrames;
    volatile LONG hostActive;
    volatile LONG sessionGen;
    volatile LONG blockSize;
    volatile LONG activeOutputChannels;
    volatile LONG64 sampleRateMilliHz;
    volatile LONG64 writeFrames;
    volatile LONG64 droppedFrames;
};

struct SharedLayout {
    SharedHeader header;
    float samples[kVirtualAsioRingFrames * kVirtualAsioChannels];
};

bool openOrCreateIpc(void** outMapping, void** outView, void** outEvent) {
    const std::wstring shmName = resolveIpcName(kShmBaseName);
    const std::wstring evtName = resolveIpcName(kEventBaseName);
    HANDLE hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                     static_cast<DWORD>(sizeof(SharedLayout)), shmName.c_str());
    if (!hMap) return false;
    const bool alreadyExisted = (GetLastError() == ERROR_ALREADY_EXISTS);

    void* view = MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedLayout));
    if (!view) {
        CloseHandle(hMap);
        return false;
    }

    auto* layout = static_cast<SharedLayout*>(view);
    if (!alreadyExisted || layout->header.magic != static_cast<LONG>(kMagic) ||
        layout->header.version != static_cast<LONG>(kVersion)) {
        std::memset(&layout->header, 0, sizeof(layout->header));
        layout->header.channels = kVirtualAsioChannels;
        layout->header.ringFrames = static_cast<LONG>(kVirtualAsioRingFrames);
        layout->header.sampleRateMilliHz = 48000000LL;
        layout->header.blockSize = 512;
        layout->header.activeOutputChannels = kVirtualAsioChannels;
        layout->header.version = static_cast<LONG>(kVersion);
        MemoryBarrier();
        InterlockedExchange(&layout->header.magic, static_cast<LONG>(kMagic));
    }

    HANDLE hEvt = CreateEventW(nullptr, FALSE, FALSE, evtName.c_str());
    if (!hEvt) {
        UnmapViewOfFile(view);
        CloseHandle(hMap);
        return false;
    }

    *outMapping = hMap;
    *outView = view;
    *outEvent = hEvt;
    return true;
}

void closeIpc(void*& mapping, void*& view, void*& evt) {
    if (evt) {
        CloseHandle(static_cast<HANDLE>(evt));
        evt = nullptr;
    }
    if (view) {
        UnmapViewOfFile(view);
        view = nullptr;
    }
    if (mapping) {
        CloseHandle(static_cast<HANDLE>(mapping));
        mapping = nullptr;
    }
}

inline LONG loadLongAcquire(const volatile LONG* p) {
    const LONG v = *p;
    MemoryBarrier();
    return v;
}

inline LONG64 loadLong64Acquire(const volatile LONG64* p) {
    const LONG64 v = *p;
    MemoryBarrier();
    return v;
}

VirtualAsioStatus readStatusFromHeader(const SharedHeader* hdr) {
    VirtualAsioStatus st;
    if (!hdr) return st;
    if (loadLongAcquire(&hdr->magic) != static_cast<LONG>(kMagic) ||
        loadLongAcquire(&hdr->version) != static_cast<LONG>(kVersion)) {
        return st;
    }
    st.shmAvailable = true;
    st.hostActive = (loadLongAcquire(&hdr->hostActive) != 0);
    st.sessionGen = static_cast<uint32_t>(loadLongAcquire(&hdr->sessionGen));
    st.blockSize = static_cast<int>(loadLongAcquire(&hdr->blockSize));
    st.activeOutputChannels = static_cast<int>(loadLongAcquire(&hdr->activeOutputChannels));
    const LONG64 milliHz = loadLong64Acquire(&hdr->sampleRateMilliHz);
    st.sampleRate = milliHz > 0 ? static_cast<double>(milliHz) / 1000.0 : 48000.0;
    st.writeFrames = loadLong64Acquire(&hdr->writeFrames);
    return st;
}

}  // namespace

// ---------------------------------------------------------------------------
// VirtualAsioBridgeWriter
// ---------------------------------------------------------------------------
VirtualAsioBridgeWriter::VirtualAsioBridgeWriter() = default;

VirtualAsioBridgeWriter::~VirtualAsioBridgeWriter() {
    close();
}

bool VirtualAsioBridgeWriter::ensureOpen() {
    if (mappedView_ && dataEvent_) return true;
    return openOrCreateIpc(&mappingHandle_, &mappedView_, &dataEvent_);
}

void VirtualAsioBridgeWriter::beginSession(double sampleRate, int bufferSize, int activeOutputChannels) {
    if (!ensureOpen()) return;
    auto* layout = static_cast<SharedLayout*>(mappedView_);

    InterlockedExchange(&layout->header.hostActive, 0);
    MemoryBarrier();

    InterlockedExchange64(&layout->header.sampleRateMilliHz,
                          static_cast<LONG64>(std::llround(sampleRate * 1000.0)));
    InterlockedExchange(&layout->header.blockSize, static_cast<LONG>(bufferSize));
    InterlockedExchange(&layout->header.activeOutputChannels,
                        static_cast<LONG>(std::max(1, std::min(kVirtualAsioChannels, activeOutputChannels))));
    InterlockedExchange64(&layout->header.writeFrames, 0);
    InterlockedIncrement(&layout->header.sessionGen);
    MemoryBarrier();
    InterlockedExchange(&layout->header.hostActive, 1);
    sessionOpen_ = true;

    if (dataEvent_) {
        SetEvent(static_cast<HANDLE>(dataEvent_));
    }
}

void VirtualAsioBridgeWriter::pushPlanarOutput(const float* const* channelPtrs, const int* channelIndices,
                                               int numMappedOutputs, int frames) {
    if (!mappedView_ || frames <= 0) return;
    auto* layout = static_cast<SharedLayout*>(mappedView_);

    const float* ordered[kVirtualAsioChannels] = {};
    for (int i = 0; i < numMappedOutputs; ++i) {
        const int ch = channelIndices ? channelIndices[i] : i;
        if (ch >= 0 && ch < kVirtualAsioChannels && channelPtrs && channelPtrs[i]) {
            ordered[ch] = channelPtrs[i];
        }
    }

    const int64_t startPos = InterlockedCompareExchange64(&layout->header.writeFrames, 0, 0);
    for (int f = 0; f < frames; ++f) {
        const uint32_t ringIdx = static_cast<uint32_t>((startPos + f) % kVirtualAsioRingFrames);
        float* dst = layout->samples + static_cast<size_t>(ringIdx) * kVirtualAsioChannels;
        for (int c = 0; c < kVirtualAsioChannels; ++c) {
            dst[c] = ordered[c] ? ordered[c][f] : 0.0f;
        }
    }

    MemoryBarrier();
    InterlockedExchange64(&layout->header.writeFrames, startPos + frames);
    if (dataEvent_) {
        SetEvent(static_cast<HANDLE>(dataEvent_));
    }
}

void VirtualAsioBridgeWriter::endSession() {
    if (mappedView_ && sessionOpen_) {
        auto* layout = static_cast<SharedLayout*>(mappedView_);
        InterlockedExchange(&layout->header.hostActive, 0);
        sessionOpen_ = false;
        if (dataEvent_) {
            SetEvent(static_cast<HANDLE>(dataEvent_));
        }
    }
}

void VirtualAsioBridgeWriter::close() {
    endSession();
    closeIpc(mappingHandle_, mappedView_, dataEvent_);
}

// ---------------------------------------------------------------------------
// VirtualAsioBridgeReader
// ---------------------------------------------------------------------------
VirtualAsioBridgeReader::VirtualAsioBridgeReader() = default;

VirtualAsioBridgeReader::~VirtualAsioBridgeReader() {
    close();
}

bool VirtualAsioBridgeReader::ensureOpen() {
    if (mappedView_ && dataEvent_) return true;
    return openOrCreateIpc(&mappingHandle_, &mappedView_, &dataEvent_);
}

void VirtualAsioBridgeReader::close() {
    hasSyncedSession_ = false;
    localReadFrames_ = 0;
    lastSessionGen_ = 0;
    closeIpc(mappingHandle_, mappedView_, dataEvent_);
}

bool VirtualAsioBridgeReader::waitForData(uint32_t timeoutMs) const {
    if (!dataEvent_) return false;
    return WaitForSingleObject(static_cast<HANDLE>(dataEvent_), timeoutMs) == WAIT_OBJECT_0;
}

int VirtualAsioBridgeReader::readAvailable(std::vector<float>& outInterleaved, VirtualAsioStatus* outStatus,
                                           int maxLagFrames) {
    outInterleaved.clear();
    if (!ensureOpen()) {
        if (outStatus) *outStatus = VirtualAsioStatus{};
        return 0;
    }

    const auto* layout = static_cast<const SharedLayout*>(mappedView_);
    const VirtualAsioStatus st = readStatusFromHeader(&layout->header);
    if (outStatus) *outStatus = st;
    if (!st.shmAvailable || !st.hostActive) {
        hasSyncedSession_ = false;
        return 0;
    }

    if (!hasSyncedSession_ || st.sessionGen != lastSessionGen_) {
        lastSessionGen_ = st.sessionGen;
        hasSyncedSession_ = true;
        // Start from at most 1 block behind the live write pointer so startup stays crisp.
        const int64_t initialBack = std::max<int64_t>(0, std::min<int64_t>(st.writeFrames, st.blockSize));
        localReadFrames_ = st.writeFrames - initialBack;
    }

    const int64_t boundedLag = std::max<int64_t>(512, std::min<int64_t>(maxLagFrames, kVirtualAsioRingFrames - 512));
    int64_t available = st.writeFrames - localReadFrames_;
    if (available <= 0) {
        return 0;
    }
    if (available > boundedLag) {
        localReadFrames_ = st.writeFrames - boundedLag;
        available = boundedLag;
    }

    const int toRead = static_cast<int>(available);
    outInterleaved.resize(static_cast<size_t>(toRead) * kVirtualAsioChannels);
    for (int f = 0; f < toRead; ++f) {
        const uint32_t ringIdx = static_cast<uint32_t>((localReadFrames_ + f) % kVirtualAsioRingFrames);
        const float* src = layout->samples + static_cast<size_t>(ringIdx) * kVirtualAsioChannels;
        float* dst = outInterleaved.data() + static_cast<size_t>(f) * kVirtualAsioChannels;
        std::memcpy(dst, src, sizeof(float) * kVirtualAsioChannels);
    }

    MemoryBarrier();
    const int64_t afterWrite =
        InterlockedCompareExchange64(const_cast<volatile LONG64*>(&layout->header.writeFrames), 0, 0);
    const uint32_t afterGen =
        static_cast<uint32_t>(InterlockedCompareExchange(const_cast<volatile LONG*>(&layout->header.sessionGen), 0, 0));
    if (afterGen != lastSessionGen_ || (afterWrite - localReadFrames_) >= static_cast<int64_t>(kVirtualAsioRingFrames)) {
        // Producer lapped or restarted during read; discard potentially torn chunk and re-sync cleanly.
        outInterleaved.clear();
        hasSyncedSession_ = false;
        return 0;
    }

    localReadFrames_ += toRead;
    return toRead;
}

VirtualAsioStatus VirtualAsioBridgeReader::probeStatus() {
    const std::wstring shmName = resolveIpcName(kShmBaseName);
    HANDLE hMap = OpenFileMappingW(FILE_MAP_READ, FALSE, shmName.c_str());
    if (!hMap) return VirtualAsioStatus{};
    void* view = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, sizeof(SharedHeader));
    VirtualAsioStatus st;
    if (view) {
        st = readStatusFromHeader(static_cast<const SharedHeader*>(view));
        UnmapViewOfFile(view);
    }
    CloseHandle(hMap);
    return st;
}

}  // namespace ir16
