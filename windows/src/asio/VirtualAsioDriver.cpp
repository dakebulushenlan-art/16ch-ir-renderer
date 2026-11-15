// VirtualAsioDriver.cpp - User-mode 64-bit Windows COM ASIO driver DLL (IASIO).
// Exposes 16 input channels (silent) + 16 output channels (9.1.6 speaker labels)
// and forwards planar float32 output blocks over Win32 shared memory to 16ch IR Renderer.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <avrt.h>
#include <objbase.h>
#include <timeapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "AsioAbi.h"
#include "VirtualAsioBridge.h"

namespace {

using namespace ir16;
using namespace ir16::asio;

// {D7F34A21-6E8B-4A9C-9C12-710616C48001}
constexpr CLSID kDriverClsid = {0xD7F34A21, 0x6E8B, 0x4A9C, {0x9C, 0x12, 0x71, 0x06, 0x16, 0xC4, 0x80, 0x01}};
constexpr wchar_t kDriverClsidWide[] = L"{D7F34A21-6E8B-4A9C-9C12-710616C48001}";
constexpr wchar_t kDriverNameWide[] = L"IR16 Virtual ASIO (16ch)";

constexpr const char* kOutputLabels916[16] = {
    "01: L",   "02: R",   "03: C",   "04: LFE", "05: Ls",  "06: Rs",  "07: Lrs", "08: Rrs",
    "09: Lw",  "10: Rw",  "11: Ltf", "12: Rtf", "13: Ltm", "14: Rtm", "15: Ltr", "16: Rtr",
};

HMODULE g_module = nullptr;
std::atomic<LONG> g_dllRefCount{0};

bool isSupportedRate(double sr) {
    constexpr double kRates[] = {44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0};
    for (double r : kRates) {
        if (std::abs(sr - r) < 1.0) return true;
    }
    return false;
}

uint64_t queryPerfNanoseconds(uint64_t qpcFreq) {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const unsigned long long ticks = static_cast<unsigned long long>(now.QuadPart);
    const unsigned long long sec = ticks / qpcFreq;
    const unsigned long long rem = ticks % qpcFreq;
    return sec * 1000000000ULL + (rem * 1000000000ULL) / qpcFreq;
}

struct AllocatedChannelBuffer {
    bool isInput = false;
    int channelIndex = 0;
    std::vector<float> buf0;
    std::vector<float> buf1;
};

class VirtualAsioDriver final : public IASIO {
public:
    VirtualAsioDriver() {
        g_dllRefCount.fetch_add(1, std::memory_order_relaxed);
    }

    virtual ~VirtualAsioDriver() {
        stop();
        disposeBuffers();
        writer_.close();
        g_dllRefCount.fetch_sub(1, std::memory_order_relaxed);
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualCLSID(riid, kDriverClsid)) {
            *ppvObject = static_cast<IASIO*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const LONG next = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (next == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(next);
    }

    // IASIO
    ASIOBool init(void* sysHandle) override {
        std::lock_guard<std::mutex> lock(mutex_);
        sysHandle_ = sysHandle;
        lastError_.clear();
        writer_.ensureOpen();
        initialized_ = true;
        return ASIOTrue;
    }

    void getDriverName(char* name) override {
        if (!name) return;
        std::strncpy(name, kVirtualAsioDriverName, 31);
        name[31] = '\0';
    }

    long getDriverVersion() override { return 1; }

    void getErrorMessage(char* string) override {
        if (!string) return;
        std::lock_guard<std::mutex> lock(mutex_);
        std::strncpy(string, lastError_.c_str(), 123);
        string[123] = '\0';
    }

    ASIOError start() override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!initialized_) {
            lastError_ = "Driver not initialized.";
            return ASE_NotPresent;
        }
        if (buffers_.empty() || !callbacks_.bufferSwitch) {
            lastError_ = "Buffers not created before start().";
            return ASE_InvalidMode;
        }
        if (running_.load()) return ASE_OK;

        // Collect output channel pointers ahead of real-time thread start (zero allocation in audio loop).
        outChanIndices_.clear();
        outPtrs0_.clear();
        outPtrs1_.clear();
        for (auto& ch : buffers_) {
            if (!ch.isInput && ch.channelIndex >= 0 && ch.channelIndex < kVirtualAsioChannels) {
                outChanIndices_.push_back(ch.channelIndex);
                outPtrs0_.push_back(ch.buf0.data());
                outPtrs1_.push_back(ch.buf1.data());
            }
            std::fill(ch.buf0.begin(), ch.buf0.end(), 0.0f);
            std::fill(ch.buf1.begin(), ch.buf1.end(), 0.0f);
        }

        samplePos_.store(0, std::memory_order_relaxed);
        {
            LARGE_INTEGER freq{};
            QueryPerformanceFrequency(&freq);
            qpcFreq_ = static_cast<uint64_t>(std::max<LONGLONG>(1, freq.QuadPart));
            lastTimestampNs_.store(queryPerfNanoseconds(qpcFreq_), std::memory_order_relaxed);
        }

        writer_.beginSession(sampleRate_, bufferSize_, static_cast<int>(outChanIndices_.size()));
        stopRequested_.store(false);
        running_.store(true);
        audioThread_ = std::thread([this]() { runAudioThread(); });
        return ASE_OK;
    }

    ASIOError stop() override {
        stopRequested_.store(true);
        std::thread toJoin;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (audioThread_.joinable()) {
                toJoin = std::move(audioThread_);
            }
        }
        if (toJoin.joinable()) {
            toJoin.join();
        }
        running_.store(false);
        writer_.endSession();
        return ASE_OK;
    }

    ASIOError getChannels(long* numInputChannels, long* numOutputChannels) override {
        if (numInputChannels) *numInputChannels = kVirtualAsioChannels;
        if (numOutputChannels) *numOutputChannels = kVirtualAsioChannels;
        return ASE_OK;
    }

    ASIOError getLatencies(long* inputLatency, long* outputLatency) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (inputLatency) *inputLatency = bufferSize_;
        if (outputLatency) *outputLatency = bufferSize_;
        return ASE_OK;
    }

    ASIOError getBufferSize(long* minSize, long* maxSize, long* preferredSize, long* granularity) override {
        if (minSize) *minSize = 128;
        if (maxSize) *maxSize = 4096;
        if (preferredSize) *preferredSize = 512;
        if (granularity) *granularity = -1;  // Powers of two between minSize and maxSize
        return ASE_OK;
    }

    ASIOError canSampleRate(ASIOSampleRate sampleRate) override {
        return isSupportedRate(sampleRate) ? ASE_OK : ASE_NoClock;
    }

    ASIOError getSampleRate(ASIOSampleRate* sampleRate) override {
        if (!sampleRate) return ASE_InvalidParameter;
        std::lock_guard<std::mutex> lock(mutex_);
        *sampleRate = sampleRate_;
        return ASE_OK;
    }

    ASIOError setSampleRate(ASIOSampleRate sampleRate) override {
        if (!isSupportedRate(sampleRate)) return ASE_NoClock;
        std::lock_guard<std::mutex> lock(mutex_);
        if (std::abs(sampleRate_ - sampleRate) >= 0.5) {
            sampleRate_ = sampleRate;
            if (callbacks_.sampleRateDidChange) {
                callbacks_.sampleRateDidChange(sampleRate_);
            }
        }
        return ASE_OK;
    }

    ASIOError getClockSources(ASIOClockSource* clocks, long* numSources) override {
        if (!clocks || !numSources || *numSources <= 0) return ASE_InvalidParameter;
        clocks[0].index = 0;
        clocks[0].associatedChannel = -1;
        clocks[0].associatedGroup = -1;
        clocks[0].isCurrentSource = ASIOTrue;
        std::strncpy(clocks[0].name, "Internal IR16 Bridge Clock", 31);
        clocks[0].name[31] = '\0';
        *numSources = 1;
        return ASE_OK;
    }

    ASIOError setClockSource(long reference) override {
        return (reference == 0) ? ASE_OK : ASE_InvalidParameter;
    }

    ASIOError getSamplePosition(ASIOSamples* sPos, ASIOTimeStamp* tStamp) override {
        if (sPos) *sPos = packAsio64(samplePos_.load(std::memory_order_relaxed));
        if (tStamp) *tStamp = packAsio64(lastTimestampNs_.load(std::memory_order_relaxed));
        return ASE_OK;
    }

    ASIOError getChannelInfo(ASIOChannelInfo* info) override {
        if (!info || info->channel < 0 || info->channel >= kVirtualAsioChannels) {
            return ASE_InvalidParameter;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        info->channelGroup = 0;
        info->type = ASIOSTFloat32LSB;
        info->isActive = ASIOFalse;
        for (const auto& b : buffers_) {
            if ((b.isInput ? ASIOTrue : ASIOFalse) == info->isInput && b.channelIndex == info->channel) {
                info->isActive = ASIOTrue;
                break;
            }
        }
        if (info->isInput) {
            std::snprintf(info->name, sizeof(info->name), "IR16 In %02ld", info->channel + 1);
        } else {
            std::strncpy(info->name, kOutputLabels916[info->channel], sizeof(info->name) - 1);
            info->name[sizeof(info->name) - 1] = '\0';
        }
        return ASE_OK;
    }

    ASIOError createBuffers(ASIOBufferInfo* bufferInfos, long numChannels, long bufferSize,
                            ASIOCallbacks* callbacks) override {
        if (!bufferInfos || numChannels <= 0 || !callbacks || !callbacks->bufferSwitch) {
            return ASE_InvalidParameter;
        }
        if (bufferSize < 64 || bufferSize > 8192) {
            return ASE_InvalidParameter;
        }

        stop();

        std::lock_guard<std::mutex> lock(mutex_);
        buffers_.clear();
        buffers_.resize(static_cast<size_t>(numChannels));
        bufferSize_ = bufferSize;
        callbacks_ = *callbacks;

        for (long i = 0; i < numChannels; ++i) {
            const bool isIn = (bufferInfos[i].isInput != ASIOFalse);
            const long ch = bufferInfos[i].channelNum;
            if (ch < 0 || ch >= kVirtualAsioChannels) {
                buffers_.clear();
                lastError_ = "Channel index out of range (expected 0..15).";
                return ASE_InvalidParameter;
            }
            auto& alloc = buffers_[static_cast<size_t>(i)];
            alloc.isInput = isIn;
            alloc.channelIndex = static_cast<int>(ch);
            alloc.buf0.assign(static_cast<size_t>(bufferSize), 0.0f);
            alloc.buf1.assign(static_cast<size_t>(bufferSize), 0.0f);
            bufferInfos[i].buffers[0] = alloc.buf0.data();
            bufferInfos[i].buffers[1] = alloc.buf1.data();
        }

        useTimeInfo_ = false;
        if (callbacks_.asioMessage && callbacks_.bufferSwitchTimeInfo) {
            const long selSupported =
                callbacks_.asioMessage(kAsioSelectorSupported, kAsioSupportsTimeInfo, nullptr, nullptr);
            if (selSupported == 1) {
                const long wantsTimeInfo =
                    callbacks_.asioMessage(kAsioSupportsTimeInfo, 0, nullptr, nullptr);
                useTimeInfo_ = (wantsTimeInfo == 1);
            }
        }
        return ASE_OK;
    }

    ASIOError disposeBuffers() override {
        stop();
        std::lock_guard<std::mutex> lock(mutex_);
        buffers_.clear();
        outChanIndices_.clear();
        outPtrs0_.clear();
        outPtrs1_.clear();
        callbacks_ = ASIOCallbacks{};
        useTimeInfo_ = false;
        return ASE_OK;
    }

    ASIOError controlPanel() override {
        double sr = 48000.0;
        long bs = 512;
        bool isRun = running_.load();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            sr = sampleRate_;
            bs = bufferSize_;
        }
        wchar_t msg[512];
        std::swprintf(msg, 512,
                      L"IR16 Virtual ASIO (16ch Bridge)\n\n"
                      L"状态: %s\n采样率: %.0f Hz\n缓冲区: %ld samples\n输出通道: 16 (9.1.6 标准映射)\n\n"
                      L"请保持本虚拟 ASIO 处于启用状态，并在 16ch IR Renderer 的\n"
                      L"“实时输入设备”中选择 [IR16 Virtual ASIO (16ch Bridge)]。",
                      isRun ? L"运行中" : L"待机", sr, bs);
        MessageBoxW(static_cast<HWND>(sysHandle_), msg, L"IR16 Virtual ASIO Control Panel",
                    MB_OK | MB_ICONINFORMATION);
        return ASE_OK;
    }

    ASIOError future(long selector, void* /*opt*/) override {
        switch (selector) {
        case kAsioCanTimeInfo:
            return ASE_SUCCESS;
        case kAsioCanInputMonitor:
        case kAsioCanTimeCode:
        case kAsioCanTransport:
        case kAsioCanInputGain:
        case kAsioCanInputMeter:
        case kAsioCanOutputGain:
        case kAsioCanOutputMeter:
        case kAsioCanDoIoFormat:
            return ASE_NotPresent;
        default:
            return ASE_InvalidParameter;
        }
    }

    ASIOError outputReady() override { return ASE_OK; }

private:
    void invokeSwitch(long dbIdx, uint64_t nowNs, uint64_t pos) {
        if (useTimeInfo_ && callbacks_.bufferSwitchTimeInfo) {
            ASIOTime t{};
            t.timeInfo.speed = 1.0;
            t.timeInfo.systemTime = packAsio64(nowNs);
            t.timeInfo.samplePosition = packAsio64(pos);
            t.timeInfo.sampleRate = sampleRate_;
            t.timeInfo.flags = kSystemTimeValid | kSamplePositionValid | kSampleRateValid | kSpeedValid;
            callbacks_.bufferSwitchTimeInfo(&t, dbIdx, ASIOTrue);
        } else if (callbacks_.bufferSwitch) {
            callbacks_.bufferSwitch(dbIdx, ASIOTrue);
        }
    }

    void runAudioThread() {
        DWORD taskIndex = 0;
        HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
        timeBeginPeriod(1);

        const int frames = static_cast<int>(bufferSize_);
        const double periodSec = static_cast<double>(frames) / std::max(8000.0, sampleRate_);
        const uint64_t periodNs = static_cast<uint64_t>(std::llround(periodSec * 1e9));

        long dbIdx = 0;
        uint64_t pos = 0;
        uint64_t nextDeadlineNs = queryPerfNanoseconds(qpcFreq_);
        lastTimestampNs_.store(nextDeadlineNs, std::memory_order_relaxed);

        // Initial buffer request: host populates buffer 0 before the first block interval completes.
        invokeSwitch(dbIdx, nextDeadlineNs, pos);

        while (!stopRequested_.load(std::memory_order_acquire)) {
            nextDeadlineNs += periodNs;
            while (!stopRequested_.load(std::memory_order_acquire)) {
                const uint64_t now = queryPerfNanoseconds(qpcFreq_);
                if (now >= nextDeadlineNs) break;
                const uint64_t remainNs = nextDeadlineNs - now;
                if (remainNs > 2500000ULL) {
                    const DWORD sleepMs = static_cast<DWORD>((remainNs - 1500000ULL) / 1000000ULL);
                    if (sleepMs > 0) Sleep(sleepMs);
                } else {
                    SwitchToThread();
                }
            }
            if (stopRequested_.load(std::memory_order_acquire)) break;

            const long readyIdx = dbIdx;
            if (!outChanIndices_.empty()) {
                const auto& ptrs = (readyIdx == 0) ? outPtrs0_ : outPtrs1_;
                writer_.pushPlanarOutput(ptrs.data(), outChanIndices_.data(), static_cast<int>(outChanIndices_.size()),
                                         frames);
            }

            pos += static_cast<uint64_t>(frames);
            samplePos_.store(pos, std::memory_order_relaxed);
            const uint64_t switchNowNs = queryPerfNanoseconds(qpcFreq_);
            lastTimestampNs_.store(switchNowNs, std::memory_order_relaxed);

            dbIdx = 1 - dbIdx;
            invokeSwitch(dbIdx, switchNowNs, pos);

            // Prevent unbounded catch-up burst if OS stalled longer than 4 blocks.
            if (switchNowNs > nextDeadlineNs + periodNs * 4ULL) {
                nextDeadlineNs = switchNowNs;
            }
        }

        timeEndPeriod(1);
        if (mmcss) {
            AvRevertMmThreadCharacteristics(mmcss);
        }
    }

    std::atomic<LONG> refCount_{1};
    std::mutex mutex_;
    void* sysHandle_ = nullptr;
    bool initialized_ = false;
    std::string lastError_;

    double sampleRate_ = 48000.0;
    long bufferSize_ = 512;
    ASIOCallbacks callbacks_{};
    bool useTimeInfo_ = false;

    std::vector<AllocatedChannelBuffer> buffers_;
    std::vector<int> outChanIndices_;
    std::vector<const float*> outPtrs0_;
    std::vector<const float*> outPtrs1_;

    VirtualAsioBridgeWriter writer_;
    std::thread audioThread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<uint64_t> samplePos_{0};
    std::atomic<uint64_t> lastTimestampNs_{0};
    uint64_t qpcFreq_ = 10000000ULL;
};

class DriverClassFactory final : public IClassFactory {
public:
    DriverClassFactory() { g_dllRefCount.fetch_add(1, std::memory_order_relaxed); }
    ~DriverClassFactory() { g_dllRefCount.fetch_sub(1, std::memory_order_relaxed); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const LONG next = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (next == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(next);
    }

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        if (pUnkOuter != nullptr) return CLASS_E_NOAGGREGATION;

        VirtualAsioDriver* drv = new (std::nothrow) VirtualAsioDriver();
        if (!drv) return E_OUTOFMEMORY;
        const HRESULT hr = drv->QueryInterface(riid, ppvObject);
        drv->Release();
        return hr;
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        if (fLock) {
            g_dllRefCount.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_dllRefCount.fetch_sub(1, std::memory_order_relaxed);
        }
        return S_OK;
    }

private:
    std::atomic<LONG> refCount_{1};
};

LONG writeRegString(HKEY root, const wchar_t* subKey, const wchar_t* valueName, const wchar_t* data) {
    HKEY key = nullptr;
    LONG rc = RegCreateKeyExW(root, subKey, 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &key, nullptr);
    if (rc != ERROR_SUCCESS) return rc;
    const DWORD bytes = static_cast<DWORD>((std::wcslen(data) + 1) * sizeof(wchar_t));
    rc = RegSetValueExW(key, valueName, 0, REG_SZ, reinterpret_cast<const BYTE*>(data), bytes);
    RegCloseKey(key);
    return rc;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID /*lpReserved*/) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        g_module = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (!IsEqualCLSID(rclsid, kDriverClsid)) return CLASS_E_CLASSNOTAVAILABLE;

    DriverClassFactory* factory = new (std::nothrow) DriverClassFactory();
    if (!factory) return E_OUTOFMEMORY;
    const HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

STDAPI DllCanUnloadNow() {
    return g_dllRefCount.load(std::memory_order_acquire) == 0 ? S_OK : S_FALSE;
}

STDAPI DllRegisterServer() {
    wchar_t dllPath[MAX_PATH] = {};
    if (GetModuleFileNameW(g_module, dllPath, MAX_PATH) == 0) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    const std::wstring clsidBase = std::wstring(L"SOFTWARE\\Classes\\CLSID\\") + kDriverClsidWide;
    const std::wstring inprocKey = clsidBase + L"\\InprocServer32";
    const std::wstring asioKey = std::wstring(L"SOFTWARE\\ASIO\\") + kDriverNameWide;

    LONG rc = writeRegString(HKEY_LOCAL_MACHINE, clsidBase.c_str(), nullptr, kDriverNameWide);
    if (rc != ERROR_SUCCESS) return HRESULT_FROM_WIN32(rc);

    rc = writeRegString(HKEY_LOCAL_MACHINE, inprocKey.c_str(), nullptr, dllPath);
    if (rc != ERROR_SUCCESS) return HRESULT_FROM_WIN32(rc);

    rc = writeRegString(HKEY_LOCAL_MACHINE, inprocKey.c_str(), L"ThreadingModel", L"Both");
    if (rc != ERROR_SUCCESS) return HRESULT_FROM_WIN32(rc);

    rc = writeRegString(HKEY_LOCAL_MACHINE, asioKey.c_str(), L"CLSID", kDriverClsidWide);
    if (rc != ERROR_SUCCESS) return HRESULT_FROM_WIN32(rc);

    rc = writeRegString(HKEY_LOCAL_MACHINE, asioKey.c_str(), L"Description", kDriverNameWide);
    if (rc != ERROR_SUCCESS) return HRESULT_FROM_WIN32(rc);

    return S_OK;
}

STDAPI DllUnregisterServer() {
    const std::wstring clsidBase = std::wstring(L"SOFTWARE\\Classes\\CLSID\\") + kDriverClsidWide;
    const std::wstring asioKey = std::wstring(L"SOFTWARE\\ASIO\\") + kDriverNameWide;

    RegDeleteTreeW(HKEY_LOCAL_MACHINE, asioKey.c_str());
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, clsidBase.c_str());
    return S_OK;
}
