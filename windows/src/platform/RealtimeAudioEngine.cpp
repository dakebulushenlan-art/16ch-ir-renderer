// RealtimeAudioEngine.cpp - WASAPI shared-mode player, recorder, and 16ch -> 2ch realtime binaural engine.
// Supports variable WASAPI buffer sizes, prefill priming, Solo/Mute/Dim, head-tracking rotation,
// bounded stereo output queue, and click-free 1-block crossfaded IR hot-swapping.

#include "RealtimeAudioEngine.h"
#include "DspOffline.h"
#include "VirtualAsioBridge.h"
#include "WaveFileIo.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <mmreg.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace ir16 {

namespace {

struct ScopedComInit {
    bool shouldUninit = false;

    explicit ScopedComInit(DWORD coinit = COINIT_MULTITHREADED) {
        const HRESULT hr = CoInitializeEx(nullptr, coinit);
        if (SUCCEEDED(hr)) {
            shouldUninit = true;
        }
    }

    ~ScopedComInit() {
        if (shouldUninit) {
            CoUninitialize();
        }
    }
};

struct ScopedMmcss {
    HANDLE task = nullptr;
    ScopedMmcss() {
        DWORD taskIndex = 0;
        task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    }
    ~ScopedMmcss() {
        if (task != nullptr) {
            AvRevertMmThreadCharacteristics(task);
        }
    }
};

template <typename T>
struct ComPtr {
    T* ptr = nullptr;
    ComPtr() = default;
    ~ComPtr() { reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    void reset(T* p = nullptr) {
        if (ptr) ptr->Release();
        ptr = p;
    }

    T** put() {
        reset();
        return &ptr;
    }

    T* operator->() const { return ptr; }
    explicit operator bool() const { return ptr != nullptr; }
};

enum class SampleEncoding { Float32, Pcm16, Pcm24, Pcm32 };

struct WasapiFormatDesc {
    SampleEncoding encoding = SampleEncoding::Float32;
    int channels = 0;
    double sampleRate = 0.0;
};

WasapiFormatDesc inspectMixFormat(const WAVEFORMATEX* wfx) {
    if (wfx == nullptr) {
        throw std::runtime_error("音频设备 MixFormat 为空。");
    }
    WasapiFormatDesc desc;
    desc.channels = static_cast<int>(wfx->nChannels);
    desc.sampleRate = static_cast<double>(wfx->nSamplesPerSec);

    if (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wfx->wBitsPerSample == 32) {
        desc.encoding = SampleEncoding::Float32;
        return desc;
    }
    if (wfx->wFormatTag == WAVE_FORMAT_PCM) {
        if (wfx->wBitsPerSample == 16) {
            desc.encoding = SampleEncoding::Pcm16;
            return desc;
        }
        if (wfx->wBitsPerSample == 24) {
            desc.encoding = SampleEncoding::Pcm24;
            return desc;
        }
        if (wfx->wBitsPerSample == 32) {
            desc.encoding = SampleEncoding::Pcm32;
            return desc;
        }
    }
    if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);
        if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) && wfx->wBitsPerSample == 32) {
            desc.encoding = SampleEncoding::Float32;
            return desc;
        }
        if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) {
            if (wfx->wBitsPerSample == 16) {
                desc.encoding = SampleEncoding::Pcm16;
                return desc;
            }
            if (wfx->wBitsPerSample == 24) {
                desc.encoding = SampleEncoding::Pcm24;
                return desc;
            }
            if (wfx->wBitsPerSample == 32) {
                desc.encoding = SampleEncoding::Pcm32;
                return desc;
            }
        }
    }
    throw std::runtime_error("不支持的 WASAPI 音频设备采样格式。");
}

void decodeWasapiSamples(const uint8_t* src, UINT32 frames, int srcChannels, int dstChannels, SampleEncoding enc,
                         std::vector<float>& dst) {
    dst.resize(static_cast<size_t>(frames) * static_cast<size_t>(dstChannels));
    const int copyChannels = std::min(srcChannels, dstChannels);

    for (UINT32 f = 0; f < frames; ++f) {
        float* outFrame = dst.data() + static_cast<size_t>(f) * dstChannels;
        for (int c = 0; c < copyChannels; ++c) {
            const size_t idx = static_cast<size_t>(f) * srcChannels + c;
            float val = 0.0f;
            switch (enc) {
            case SampleEncoding::Float32: {
                std::memcpy(&val, src + idx * 4, sizeof(float));
                break;
            }
            case SampleEncoding::Pcm16: {
                int16_t raw = 0;
                std::memcpy(&raw, src + idx * 2, sizeof(int16_t));
                val = static_cast<float>(raw) / 32768.0f;
                break;
            }
            case SampleEncoding::Pcm24: {
                const uint8_t* p = src + idx * 3;
                int32_t v = static_cast<int32_t>(p[0]) | (static_cast<int32_t>(p[1]) << 8) |
                            (static_cast<int32_t>(p[2]) << 16);
                if (v & 0x800000) v |= ~0xFFFFFF;
                val = static_cast<float>(v) / 8388608.0f;
                break;
            }
            case SampleEncoding::Pcm32: {
                int32_t raw = 0;
                std::memcpy(&raw, src + idx * 4, sizeof(int32_t));
                val = static_cast<float>(static_cast<double>(raw) / 2147483648.0);
                break;
            }
            }
            outFrame[c] = val;
        }
        for (int c = copyChannels; c < dstChannels; ++c) {
            outFrame[c] = 0.0f;
        }
    }
}

void encodeWasapiSamples(const float* src, UINT32 frames, int srcChannels, int dstChannels, SampleEncoding enc,
                         uint8_t* dst) {
    const int copyChannels = std::min(srcChannels, dstChannels);
    for (UINT32 f = 0; f < frames; ++f) {
        const float* inFrame = src + static_cast<size_t>(f) * srcChannels;
        for (int c = 0; c < dstChannels; ++c) {
            const float sample = (c < copyChannels) ? std::max(-1.0f, std::min(1.0f, inFrame[c])) : 0.0f;
            const size_t idx = static_cast<size_t>(f) * dstChannels + c;
            switch (enc) {
            case SampleEncoding::Float32: {
                std::memcpy(dst + idx * 4, &sample, sizeof(float));
                break;
            }
            case SampleEncoding::Pcm16: {
                const int16_t v = static_cast<int16_t>(std::lrint(sample * 32767.0f));
                std::memcpy(dst + idx * 2, &v, sizeof(int16_t));
                break;
            }
            case SampleEncoding::Pcm24: {
                const int32_t v = static_cast<int32_t>(std::lrint(sample * 8388607.0f));
                uint8_t* p = dst + idx * 3;
                p[0] = static_cast<uint8_t>(v & 0xFF);
                p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
                p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
                break;
            }
            case SampleEncoding::Pcm32: {
                const int32_t v = static_cast<int32_t>(std::llround(static_cast<double>(sample) * 2147483647.0));
                std::memcpy(dst + idx * 4, &v, sizeof(int32_t));
                break;
            }
            }
        }
    }
}

struct OpenedWasapiStream {
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    WasapiFormatDesc format;
    UINT32 bufferFrames = 0;
    HANDLE eventHandle = nullptr;
    bool usesEventCallback = false;

    ~OpenedWasapiStream() {
        if (eventHandle != nullptr) {
            CloseHandle(eventHandle);
            eventHandle = nullptr;
        }
    }
};

std::unique_ptr<OpenedWasapiStream> openWasapiStream(EDataFlow flow, const std::string& deviceUID,
                                                     double requiredSampleRate, int minRequiredChannels,
                                                     const char* roleLabel) {
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(enumerator.put()))) ||
        !enumerator) {
        throw std::runtime_error("无法创建 Windows 音频设备枚举器 (IMMDeviceEnumerator)。");
    }

    auto stream = std::make_unique<OpenedWasapiStream>();
    HRESULT hr = S_OK;
    if (deviceUID.empty()) {
        hr = enumerator->GetDefaultAudioEndpoint(flow, eConsole, stream->device.put());
    } else {
        const std::wstring wideId = utf8ToWide(deviceUID);
        hr = enumerator->GetDevice(wideId.c_str(), stream->device.put());
    }
    if (FAILED(hr) || !stream->device) {
        throw std::runtime_error(std::string("无法打开") + roleLabel + "设备（设备不存在或已被移除）。");
    }

    hr = stream->device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(stream->client.put()));
    if (FAILED(hr) || !stream->client) {
        throw std::runtime_error(std::string("无法激活") + roleLabel + "音频客户端。");
    }

    WAVEFORMATEX* mixFormat = nullptr;
    hr = stream->client->GetMixFormat(&mixFormat);
    if (FAILED(hr) || mixFormat == nullptr) {
        throw std::runtime_error(std::string("无法读取") + roleLabel + "设备的混音格式。");
    }

    struct MixGuard {
        WAVEFORMATEX* p;
        ~MixGuard() {
            if (p) CoTaskMemFree(p);
        }
    } mixGuard{mixFormat};

    stream->format = inspectMixFormat(mixFormat);

    if (std::abs(stream->format.sampleRate - requiredSampleRate) >= 1.0) {
        throw std::runtime_error(std::string(roleLabel) + "设备采样率是 " +
                                 std::to_string(static_cast<int>(stream->format.sampleRate)) + " Hz，但需要 " +
                                 std::to_string(static_cast<int>(requiredSampleRate)) +
                                 " Hz。请在 Windows 声音设置中调整设备默认格式采样率。");
    }

    if (stream->format.channels < minRequiredChannels) {
        throw std::runtime_error(std::string(roleLabel) + "设备仅有 " +
                                 std::to_string(stream->format.channels) + " 个通道，但至少需要 " +
                                 std::to_string(minRequiredChannels) + " 个通道。");
    }

    // Request 20 ms shared-mode buffer; fall back to polling if event-driven callback is rejected.
    const REFERENCE_TIME bufferDuration = 200000;  // 20 ms in 100-ns units
    hr = stream->client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, bufferDuration, 0,
                                    mixFormat, nullptr);
    if (SUCCEEDED(hr)) {
        stream->eventHandle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (stream->eventHandle == nullptr || FAILED(stream->client->SetEventHandle(stream->eventHandle))) {
            throw std::runtime_error(std::string("无法绑定") + roleLabel + "事件句柄。");
        }
        stream->usesEventCallback = true;
    } else {
        hr = stream->client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, bufferDuration, 0, mixFormat, nullptr);
        if (FAILED(hr)) {
            throw std::runtime_error(std::string("无法初始化") + roleLabel + "音频流 (HRESULT=" +
                                     std::to_string(static_cast<int32_t>(hr)) + ")。");
        }
        stream->usesEventCallback = false;
    }

    if (FAILED(stream->client->GetBufferSize(&stream->bufferFrames)) || stream->bufferFrames == 0) {
        throw std::runtime_error(std::string("无法查询") + roleLabel + "缓冲区大小。");
    }
    return stream;
}

class BoundedStereoQueue {
public:
    explicit BoundedStereoQueue(size_t maxFrames) : maxSamples_(maxFrames * 2) {}

    void push(const float* samples, size_t sampleCount) {
        std::lock_guard<std::mutex> lock(mutex_);
        samples_.insert(samples_.end(), samples, samples + sampleCount);
        const size_t available = samples_.size() - readOffset_;
        if (available > maxSamples_) {
            readOffset_ = samples_.size() - maxSamples_;
        }
        compactIfNeeded();
    }

    // Returns true if an underrun occurred (not enough samples to fill frameCount * 2).
    bool pop(float* dst, int frameCount) {
        const size_t needed = static_cast<size_t>(frameCount) * 2;
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t available = std::min(samples_.size() - readOffset_, needed);
        if (available > 0) {
            std::memcpy(dst, samples_.data() + readOffset_, available * sizeof(float));
            readOffset_ += available;
            compactIfNeeded();
        }
        if (available < needed) {
            std::memset(dst + available, 0, (needed - available) * sizeof(float));
            return true;
        }
        return false;
    }

    int availableFrames() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return static_cast<int>((samples_.size() - readOffset_) / 2);
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        samples_.clear();
        readOffset_ = 0;
    }

private:
    void compactIfNeeded() {
        if (readOffset_ > 0 && (readOffset_ > samples_.size() / 2 || readOffset_ > 65536)) {
            samples_.erase(samples_.begin(), samples_.begin() + static_cast<std::ptrdiff_t>(readOffset_));
            readOffset_ = 0;
        }
    }

    size_t maxSamples_;
    mutable std::mutex mutex_;
    std::vector<float> samples_;
    size_t readOffset_ = 0;
};

}  // namespace

// ---------------------------------------------------------------------------
// WasapiWavePlayer
// ---------------------------------------------------------------------------
struct WasapiWavePlayer::Impl {
    std::vector<float> samples;
    double sampleRate = 48000.0;
    int channels = 2;
    std::string deviceUID;

    std::atomic<bool> stopRequested{false};
    std::atomic<bool> finished{false};
    std::atomic<size_t> cursorFrame{0};
    size_t totalFrames = 0;

    mutable std::mutex errMutex;
    std::string errorMsg;
    std::thread worker;
    std::mutex lifecycleMutex;
};

WasapiWavePlayer::WasapiWavePlayer(std::vector<float> interleavedSamples, double sampleRate, int channels,
                                   std::string deviceUID)
    : impl_(new Impl()) {
    impl_->samples = std::move(interleavedSamples);
    impl_->sampleRate = sampleRate;
    impl_->channels = std::max(1, channels);
    impl_->deviceUID = std::move(deviceUID);
    impl_->totalFrames = impl_->samples.size() / static_cast<size_t>(impl_->channels);
}

WasapiWavePlayer::~WasapiWavePlayer() {
    stop();
}

void WasapiWavePlayer::start() {
    stop();
    std::lock_guard<std::mutex> lock(impl_->lifecycleMutex);
    impl_->stopRequested = false;
    impl_->finished = false;
    impl_->cursorFrame = 0;
    {
        std::lock_guard<std::mutex> el(impl_->errMutex);
        impl_->errorMsg.clear();
    }

    if (impl_->totalFrames == 0) {
        impl_->finished = true;
        return;
    }

    std::promise<void> readyPromise;
    auto readyFuture = readyPromise.get_future();

    Impl* impl = impl_.get();
    impl_->worker = std::thread([impl, &readyPromise]() {
        ScopedComInit com(COINIT_MULTITHREADED);
        ScopedMmcss mmcss;
        std::unique_ptr<OpenedWasapiStream> stream;
        ComPtr<IAudioRenderClient> renderClient;

        try {
            stream = openWasapiStream(eRender, impl->deviceUID, impl->sampleRate, impl->channels, "播放输出");
            if (FAILED(stream->client->GetService(__uuidof(IAudioRenderClient),
                                                  reinterpret_cast<void**>(renderClient.put()))) ||
                !renderClient) {
                throw std::runtime_error("无法获取 IAudioRenderClient 接口。");
            }
            if (FAILED(stream->client->Start())) {
                throw std::runtime_error("无法启动 WASAPI 播放流。");
            }
            readyPromise.set_value();
        } catch (...) {
            try {
                readyPromise.set_exception(std::current_exception());
            } catch (...) {}
            impl->finished = true;
            return;
        }

        const int devCh = stream->format.channels;
        const int srcCh = impl->channels;
        const SampleEncoding enc = stream->format.encoding;
        bool draining = false;

        while (!impl->stopRequested.load()) {
            if (stream->usesEventCallback) {
                WaitForSingleObject(stream->eventHandle, 50);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (impl->stopRequested.load()) break;

            UINT32 padding = 0;
            HRESULT hr = stream->client->GetCurrentPadding(&padding);
            if (FAILED(hr)) {
                std::lock_guard<std::mutex> el(impl->errMutex);
                impl->errorMsg = "WASAPI 播放设备中断或已断开。";
                break;
            }

            if (draining) {
                if (padding == 0) break;
                continue;
            }

            const UINT32 available = stream->bufferFrames - padding;
            if (available == 0) continue;

            const size_t cur = impl->cursorFrame.load();
            const size_t remaining = impl->totalFrames - cur;
            if (remaining == 0) {
                draining = true;
                continue;
            }

            const UINT32 toWrite = static_cast<UINT32>(std::min<size_t>(available, remaining));
            BYTE* buffer = nullptr;
            hr = renderClient->GetBuffer(toWrite, &buffer);
            if (FAILED(hr)) {
                std::lock_guard<std::mutex> el(impl->errMutex);
                impl->errorMsg = "WASAPI 播放缓冲区获取失败。";
                break;
            }
            encodeWasapiSamples(impl->samples.data() + cur * static_cast<size_t>(srcCh), toWrite, srcCh, devCh, enc,
                                buffer);
            renderClient->ReleaseBuffer(toWrite, 0);
            impl->cursorFrame.store(cur + toWrite);
            if (cur + toWrite >= impl->totalFrames) {
                draining = true;
            }
        }

        stream->client->Stop();
        impl->finished = true;
    });

    readyFuture.get();
}

void WasapiWavePlayer::stop() {
    std::lock_guard<std::mutex> lock(impl_->lifecycleMutex);
    impl_->stopRequested = true;
    if (impl_->worker.joinable()) {
        impl_->worker.join();
    }
    impl_->finished = true;
}

bool WasapiWavePlayer::isFinished() const {
    return impl_->finished.load();
}

double WasapiWavePlayer::progressRatio() const {
    if (impl_->totalFrames == 0) return 1.0;
    return std::min(1.0, static_cast<double>(impl_->cursorFrame.load()) / static_cast<double>(impl_->totalFrames));
}

std::string WasapiWavePlayer::lastError() const {
    std::lock_guard<std::mutex> el(impl_->errMutex);
    return impl_->errorMsg;
}

// ---------------------------------------------------------------------------
// WasapiWaveRecorder
// ---------------------------------------------------------------------------
struct WasapiWaveRecorder::Impl {
    double sampleRate = 48000.0;
    int channels = 2;
    std::string deviceUID;

    std::atomic<bool> stopRequested{false};
    mutable std::mutex dataMutex;
    std::vector<float> samples;
    std::string errorMsg;

    std::thread worker;
    std::mutex lifecycleMutex;
};

WasapiWaveRecorder::WasapiWaveRecorder(double sampleRate, int channels, std::string deviceUID) : impl_(new Impl()) {
    impl_->sampleRate = sampleRate;
    impl_->channels = std::max(1, channels);
    impl_->deviceUID = std::move(deviceUID);
}

WasapiWaveRecorder::~WasapiWaveRecorder() {
    stop();
}

void WasapiWaveRecorder::start() {
    stop();
    std::lock_guard<std::mutex> lock(impl_->lifecycleMutex);
    impl_->stopRequested = false;
    {
        std::lock_guard<std::mutex> dl(impl_->dataMutex);
        impl_->samples.clear();
        impl_->errorMsg.clear();
    }

    std::promise<void> readyPromise;
    auto readyFuture = readyPromise.get_future();

    Impl* impl = impl_.get();
    impl_->worker = std::thread([impl, &readyPromise]() {
        ScopedComInit com(COINIT_MULTITHREADED);
        ScopedMmcss mmcss;
        std::unique_ptr<OpenedWasapiStream> stream;
        ComPtr<IAudioCaptureClient> captureClient;

        try {
            stream = openWasapiStream(eCapture, impl->deviceUID, impl->sampleRate, impl->channels, "测量录音输入");
            if (FAILED(stream->client->GetService(__uuidof(IAudioCaptureClient),
                                                  reinterpret_cast<void**>(captureClient.put()))) ||
                !captureClient) {
                throw std::runtime_error("无法获取 IAudioCaptureClient 接口。");
            }
            if (FAILED(stream->client->Start())) {
                throw std::runtime_error("无法启动 WASAPI 录音流。");
            }
            readyPromise.set_value();
        } catch (...) {
            try {
                readyPromise.set_exception(std::current_exception());
            } catch (...) {}
            return;
        }

        const int devCh = stream->format.channels;
        const int dstCh = impl->channels;
        const SampleEncoding enc = stream->format.encoding;
        std::vector<float> chunk;

        while (!impl->stopRequested.load()) {
            if (stream->usesEventCallback) {
                WaitForSingleObject(stream->eventHandle, 50);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (impl->stopRequested.load()) break;

            UINT32 packetFrames = 0;
            HRESULT hr = captureClient->GetNextPacketSize(&packetFrames);
            while (SUCCEEDED(hr) && packetFrames > 0) {
                BYTE* data = nullptr;
                UINT32 framesAvailable = 0;
                DWORD flags = 0;
                hr = captureClient->GetBuffer(&data, &framesAvailable, &flags, nullptr, nullptr);
                if (FAILED(hr)) break;

                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                    chunk.assign(static_cast<size_t>(framesAvailable) * static_cast<size_t>(dstCh), 0.0f);
                } else {
                    decodeWasapiSamples(data, framesAvailable, devCh, dstCh, enc, chunk);
                }
                captureClient->ReleaseBuffer(framesAvailable);

                {
                    std::lock_guard<std::mutex> dl(impl->dataMutex);
                    impl->samples.insert(impl->samples.end(), chunk.begin(), chunk.end());
                }

                hr = captureClient->GetNextPacketSize(&packetFrames);
            }
            if (FAILED(hr)) {
                std::lock_guard<std::mutex> dl(impl->dataMutex);
                impl->errorMsg = "WASAPI 录音设备中断或已断开。";
                break;
            }
        }

        stream->client->Stop();
    });

    readyFuture.get();
}

void WasapiWaveRecorder::stop() {
    std::lock_guard<std::mutex> lock(impl_->lifecycleMutex);
    impl_->stopRequested = true;
    if (impl_->worker.joinable()) {
        impl_->worker.join();
    }
}

std::vector<float> WasapiWaveRecorder::capturedSamples() const {
    std::lock_guard<std::mutex> dl(impl_->dataMutex);
    return impl_->samples;
}

std::string WasapiWaveRecorder::lastError() const {
    std::lock_guard<std::mutex> dl(impl_->dataMutex);
    return impl_->errorMsg;
}

// ---------------------------------------------------------------------------
// RealTimeBinauralEngine
// ---------------------------------------------------------------------------
struct RealTimeBinauralEngine::Impl {
    double sampleRate = 48000.0;
    std::string inputDeviceUID;
    std::string outputDeviceUID;
    int inputChannels = 16;
    int blockSize = 512;
    int prefillBlocks = 4;

    std::shared_ptr<AudioMonitorControls> monitorControls;
    std::shared_ptr<HeadTrackingControls> headTrackingControls;
    std::function<void(const std::string&)> logCallback;
    std::function<void(const RealtimeDiagnostics&)> diagnosticsCallback;

    std::unique_ptr<PartitionedStereoConvolver> convolver;
    std::unique_ptr<PartitionedStereoConvolver> pendingConvolver;
    std::mutex convolverSwapMutex;

    HeadTrackedSpeakerRemapper remapper;
    BoundedStereoQueue stereoQueue;

    std::atomic<bool> running{false};
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> isOutputPrimed{false};

    // Pending input assembly (accessed from capture thread)
    std::vector<float> inputPending;
    size_t inputPendingReadOffset = 0;

    // Processing thread queue
    std::mutex procMutex;
    std::condition_variable procCv;
    std::deque<std::vector<float>> procBlocks;

    // Diagnostics
    mutable std::mutex diagMutex;
    RealtimeDiagnostics diag;
    std::chrono::steady_clock::time_point lastDiagEmit = std::chrono::steady_clock::now();

    std::thread captureThread;
    std::thread procThread;
    std::thread renderThread;
    std::mutex lifecycleMutex;

    Impl(double sr, const std::string& inUid, const std::string& outUid, int inCh,
         const std::vector<StereoIR>& irBank, int blk, float gain, int prefill,
         std::shared_ptr<AudioMonitorControls> mon, std::shared_ptr<HeadTrackingControls> ht,
         std::function<void(const std::string&)> logCb,
         std::function<void(const RealtimeDiagnostics&)> diagCb)
        : sampleRate(sr),
          inputDeviceUID(inUid),
          outputDeviceUID(outUid),
          inputChannels(inCh),
          blockSize(blk),
          prefillBlocks(std::max(2, prefill)),
          monitorControls(std::move(mon)),
          headTrackingControls(std::move(ht)),
          logCallback(std::move(logCb)),
          diagnosticsCallback(std::move(diagCb)),
          remapper(inCh),
          stereoQueue(static_cast<size_t>(std::max(1, static_cast<int>(sr))) * 4) {
        convolver = std::make_unique<PartitionedStereoConvolver>(irBank, inCh, blk, gain);
    }

    void emitDiagIfNeeded(bool force = false) {
        RealtimeDiagnostics copy;
        bool shouldEmit = false;
        {
            std::lock_guard<std::mutex> lock(diagMutex);
            const auto now = std::chrono::steady_clock::now();
            if (force || std::chrono::duration_cast<std::chrono::milliseconds>(now - lastDiagEmit).count() >= 100) {
                lastDiagEmit = now;
                diag.queueFramesAvailable = stereoQueue.availableFrames();
                diag.isOutputPrimed = isOutputPrimed.load();
                copy = diag;
                shouldEmit = true;
            }
        }
        if (shouldEmit && diagnosticsCallback) {
            diagnosticsCallback(copy);
        }
    }

    void updateInputPeaks(const float* samples, int frames) {
        std::lock_guard<std::mutex> lock(diagMutex);
        diag.inputCallbackCount += 1;
        diag.lastInputFrames = frames;

        float overall = 0.0f;
        const int metered = std::min(inputChannels, static_cast<int>(diag.inputChannelPeaks.size()));
        for (int c = 0; c < metered; ++c) {
            float chPeak = 0.0f;
            for (int f = 0; f < frames; ++f) {
                const float a = std::abs(samples[static_cast<size_t>(f) * inputChannels + c]);
                if (a > chPeak) chPeak = a;
            }
            if (chPeak > overall) overall = chPeak;
            diag.inputChannelPeaks[static_cast<size_t>(c)] =
                std::max(diag.inputChannelPeaks[static_cast<size_t>(c)] * 0.88f, chPeak);
        }
        for (size_t c = static_cast<size_t>(metered); c < diag.inputChannelPeaks.size(); ++c) {
            diag.inputChannelPeaks[c] *= 0.88f;
        }
        diag.inputPeak = std::max(diag.inputPeak * 0.92f, overall);
        diag.pendingInputFrames = static_cast<int>((inputPending.size() - inputPendingReadOffset) /
                                                   static_cast<size_t>(std::max(1, inputChannels)));
    }

    void applyInputMonitorControls(std::vector<float>& block, const AudioMonitorState& controls) const {
        bool hasSolo = false;
        for (bool s : controls.channelSolos) {
            if (s) {
                hasSolo = true;
                break;
            }
        }
        bool hasMute = false;
        for (bool m : controls.channelMutes) {
            if (m) {
                hasMute = true;
                break;
            }
        }
        if (!hasSolo && !hasMute) return;

        const int frames = static_cast<int>(block.size()) / inputChannels;
        for (int c = 0; c < inputChannels; ++c) {
            const bool soloed = (static_cast<size_t>(c) < controls.channelSolos.size()) && controls.channelSolos[static_cast<size_t>(c)];
            const bool muted = (static_cast<size_t>(c) < controls.channelMutes.size()) && controls.channelMutes[static_cast<size_t>(c)];
            const bool active = hasSolo ? soloed : !muted;
            if (active) continue;
            for (int f = 0; f < frames; ++f) {
                block[static_cast<size_t>(f) * inputChannels + c] = 0.0f;
            }
        }
    }

    void applyMasterControls(std::vector<float>& stereo, const AudioMonitorState& controls) const {
        if (controls.masterMuted) {
            std::fill(stereo.begin(), stereo.end(), 0.0f);
            return;
        }
        if (!controls.dimEnabled) return;
        constexpr float kDimGain = 0.1f;  // -20 dB
        for (float& s : stereo) {
            s *= kDimGain;
        }
    }

    void processingLoop() {
        std::vector<float> oldOut(static_cast<size_t>(blockSize) * 2, 0.0f);
        std::vector<float> newOut(static_cast<size_t>(blockSize) * 2, 0.0f);
        std::vector<float> rotated(static_cast<size_t>(blockSize) * static_cast<size_t>(inputChannels), 0.0f);

        while (true) {
            std::vector<float> block;
            {
                std::unique_lock<std::mutex> lock(procMutex);
                procCv.wait(lock, [this]() { return stopRequested.load() || !procBlocks.empty(); });
                if (stopRequested.load() && procBlocks.empty()) {
                    break;
                }
                block = std::move(procBlocks.front());
                procBlocks.pop_front();
            }

            try {
                const AudioMonitorState controls =
                    monitorControls ? monitorControls->snapshot() : AudioMonitorState::defaults(inputChannels);
                const HeadTrackingState ht =
                    headTrackingControls ? headTrackingControls->snapshot() : HeadTrackingState{};

                applyInputMonitorControls(block, controls);
                remapper.process(block.data(), rotated.data(), blockSize, ht);

                std::unique_ptr<PartitionedStereoConvolver> nextConv;
                {
                    std::lock_guard<std::mutex> swapLock(convolverSwapMutex);
                    if (pendingConvolver) {
                        nextConv = std::move(pendingConvolver);
                    }
                }

                if (nextConv) {
                    // Run both old and new convolvers for 1 block and linearly crossfade for click-free transition.
                    convolver->processInPlace(rotated.data(), blockSize, oldOut.data());
                    nextConv->processInPlace(rotated.data(), blockSize, newOut.data());
                    const float invN = 1.0f / static_cast<float>(std::max(1, blockSize));
                    for (int f = 0; f < blockSize; ++f) {
                        const float alpha = static_cast<float>(f) * invN;
                        const float beta = 1.0f - alpha;
                        newOut[static_cast<size_t>(f) * 2] =
                            oldOut[static_cast<size_t>(f) * 2] * beta + newOut[static_cast<size_t>(f) * 2] * alpha;
                        newOut[static_cast<size_t>(f) * 2 + 1] =
                            oldOut[static_cast<size_t>(f) * 2 + 1] * beta + newOut[static_cast<size_t>(f) * 2 + 1] * alpha;
                    }
                    convolver = std::move(nextConv);
                } else {
                    convolver->processInPlace(rotated.data(), blockSize, newOut.data());
                }

                applyMasterControls(newOut, controls);

                float peakL = 0.0f;
                float peakR = 0.0f;
                for (int f = 0; f < blockSize; ++f) {
                    peakL = std::max(peakL, std::abs(newOut[static_cast<size_t>(f) * 2]));
                    peakR = std::max(peakR, std::abs(newOut[static_cast<size_t>(f) * 2 + 1]));
                }

                stereoQueue.push(newOut.data(), newOut.size());

                {
                    std::lock_guard<std::mutex> lock(diagMutex);
                    diag.renderedBlockCount += 1;
                    diag.outputChannelPeaks[0] = std::max(diag.outputChannelPeaks[0] * 0.88f, peakL);
                    diag.outputChannelPeaks[1] = std::max(diag.outputChannelPeaks[1] * 0.88f, peakR);
                    diag.outputPeak = std::max(diag.outputPeak * 0.92f, std::max(peakL, peakR));
                    if (!isOutputPrimed.load() && diag.renderedBlockCount >= static_cast<uint64_t>(prefillBlocks)) {
                        isOutputPrimed.store(true);
                    }
                }
                emitDiagIfNeeded();
            } catch (const std::exception& e) {
                if (logCallback) logCallback(std::string("实时卷积失败: ") + e.what());
            }
        }
    }
};

RealTimeBinauralEngine::RealTimeBinauralEngine(
    double sampleRate, const std::string& inputDeviceUID, const std::string& outputDeviceUID, int inputChannels,
    const std::vector<StereoIR>& irBank, int blockSize, float outputGain, int prefillBlocks,
    std::shared_ptr<AudioMonitorControls> monitorControls,
    std::shared_ptr<HeadTrackingControls> headTrackingControls,
    std::function<void(const std::string&)> logCallback,
    std::function<void(const RealtimeDiagnostics&)> diagnosticsCallback)
    : impl_(new Impl(sampleRate, inputDeviceUID, outputDeviceUID, inputChannels, irBank, blockSize, outputGain,
                     prefillBlocks, std::move(monitorControls), std::move(headTrackingControls),
                     std::move(logCallback), std::move(diagnosticsCallback))) {}

RealTimeBinauralEngine::~RealTimeBinauralEngine() {
    stop();
}

void RealTimeBinauralEngine::start() {
    stop();
    std::lock_guard<std::mutex> lock(impl_->lifecycleMutex);

    impl_->stopRequested = false;
    impl_->isOutputPrimed = false;
    impl_->stereoQueue.clear();
    impl_->inputPending.clear();
    impl_->inputPendingReadOffset = 0;
    {
        std::lock_guard<std::mutex> pl(impl_->procMutex);
        impl_->procBlocks.clear();
    }
    {
        std::lock_guard<std::mutex> dl(impl_->diagMutex);
        impl_->diag = RealtimeDiagnostics{};
    }

    std::promise<void> captureReadyPromise;
    auto captureReadyFuture = captureReadyPromise.get_future();
    std::promise<void> renderReadyPromise;
    auto renderReadyFuture = renderReadyPromise.get_future();

    Impl* impl = impl_.get();

    // Start processing thread first
    impl_->procThread = std::thread([impl]() { impl->processingLoop(); });

    // Start capture thread (either WASAPI capture endpoint or Virtual ASIO 16ch shared-memory bridge)
    impl_->captureThread = std::thread([impl, &captureReadyPromise]() {
        ScopedComInit com(COINIT_MULTITHREADED);
        ScopedMmcss mmcss;

        if (impl->inputDeviceUID == kVirtualAsioInputUID) {
            VirtualAsioBridgeReader reader;
            try {
                if (!reader.ensureOpen()) {
                    throw std::runtime_error("无法打开 Virtual ASIO 共享内存通道。");
                }
                captureReadyPromise.set_value();
            } catch (...) {
                try {
                    captureReadyPromise.set_exception(std::current_exception());
                } catch (...) {}
                return;
            }

            const int inCh = impl->inputChannels;
            const size_t neededSamples = static_cast<size_t>(impl->blockSize) * static_cast<size_t>(inCh);
            std::vector<float> raw16;
            std::vector<float> chunk;
            bool wasHostActive = false;
            uint32_t lastWarnedGen = 0;

            while (!impl->stopRequested.load()) {
                VirtualAsioStatus st{};
                const int frames = reader.readAvailable(raw16, &st);
                if (frames <= 0) {
                    if (wasHostActive && !st.hostActive) {
                        wasHostActive = false;
                        if (impl->logCallback) impl->logCallback("Virtual ASIO 上游已暂停输出，等待继续播放...");
                    }
                    reader.waitForData(20);
                    continue;
                }

                if (!wasHostActive) {
                    wasHostActive = true;
                    if (impl->logCallback) {
                        impl->logCallback("已连接 Virtual ASIO 上游输出 (" +
                                          std::to_string(static_cast<int>(st.sampleRate)) + " Hz, block " +
                                          std::to_string(st.blockSize) + ")。");
                    }
                }
                if (std::abs(st.sampleRate - impl->sampleRate) >= 1.0 && lastWarnedGen != st.sessionGen) {
                    lastWarnedGen = st.sessionGen;
                    if (impl->logCallback) {
                        impl->logCallback("警告: Virtual ASIO 宿主采样率 (" +
                                          std::to_string(static_cast<int>(st.sampleRate)) + " Hz) 与当前渲染采样率 (" +
                                          std::to_string(static_cast<int>(impl->sampleRate)) + " Hz) 不一致。");
                    }
                }

                const float* pushPtr = raw16.data();
                size_t pushSamples = raw16.size();
                if (inCh != kVirtualAsioChannels) {
                    chunk.resize(static_cast<size_t>(frames) * static_cast<size_t>(inCh));
                    const int copyCh = std::min(inCh, kVirtualAsioChannels);
                    for (int f = 0; f < frames; ++f) {
                        const float* s = raw16.data() + static_cast<size_t>(f) * kVirtualAsioChannels;
                        float* d = chunk.data() + static_cast<size_t>(f) * static_cast<size_t>(inCh);
                        for (int c = 0; c < copyCh; ++c) d[c] = s[c];
                        for (int c = copyCh; c < inCh; ++c) d[c] = 0.0f;
                    }
                    pushPtr = chunk.data();
                    pushSamples = chunk.size();
                }

                impl->inputPending.insert(impl->inputPending.end(), pushPtr, pushPtr + pushSamples);
                impl->updateInputPeaks(pushPtr, frames);

                std::vector<std::vector<float>> readyBlocks;
                while (impl->inputPending.size() - impl->inputPendingReadOffset >= neededSamples) {
                    const size_t start = impl->inputPendingReadOffset;
                    readyBlocks.emplace_back(
                        impl->inputPending.begin() + static_cast<std::ptrdiff_t>(start),
                        impl->inputPending.begin() + static_cast<std::ptrdiff_t>(start + neededSamples));
                    impl->inputPendingReadOffset += neededSamples;
                }
                if (impl->inputPendingReadOffset > 0 &&
                    (impl->inputPendingReadOffset > impl->inputPending.size() / 2 ||
                     impl->inputPendingReadOffset > neededSamples * 16)) {
                    impl->inputPending.erase(
                        impl->inputPending.begin(),
                        impl->inputPending.begin() + static_cast<std::ptrdiff_t>(impl->inputPendingReadOffset));
                    impl->inputPendingReadOffset = 0;
                }

                if (!readyBlocks.empty()) {
                    {
                        std::lock_guard<std::mutex> pl(impl->procMutex);
                        for (auto& b : readyBlocks) {
                            if (impl->procBlocks.size() >= 32) {
                                impl->procBlocks.pop_front();
                            }
                            impl->procBlocks.push_back(std::move(b));
                        }
                    }
                    impl->procCv.notify_one();
                }
                impl->emitDiagIfNeeded();
            }
            return;
        }

        std::unique_ptr<OpenedWasapiStream> stream;
        ComPtr<IAudioCaptureClient> captureClient;

        try {
            stream = openWasapiStream(eCapture, impl->inputDeviceUID, impl->sampleRate, impl->inputChannels,
                                      "实时输入");
            if (FAILED(stream->client->GetService(__uuidof(IAudioCaptureClient),
                                                  reinterpret_cast<void**>(captureClient.put()))) ||
                !captureClient) {
                throw std::runtime_error("无法获取实时输入 IAudioCaptureClient 接口。");
            }
            if (FAILED(stream->client->Start())) {
                throw std::runtime_error("无法启动 WASAPI 实时输入流。");
            }
            captureReadyPromise.set_value();
        } catch (...) {
            try {
                captureReadyPromise.set_exception(std::current_exception());
            } catch (...) {}
            return;
        }

        const int devCh = stream->format.channels;
        const int inCh = impl->inputChannels;
        const SampleEncoding enc = stream->format.encoding;
        const size_t neededSamples = static_cast<size_t>(impl->blockSize) * static_cast<size_t>(inCh);
        std::vector<float> chunk;

        while (!impl->stopRequested.load()) {
            if (stream->usesEventCallback) {
                WaitForSingleObject(stream->eventHandle, 40);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
            }
            if (impl->stopRequested.load()) break;

            UINT32 packetFrames = 0;
            HRESULT hr = captureClient->GetNextPacketSize(&packetFrames);
            while (SUCCEEDED(hr) && packetFrames > 0) {
                BYTE* data = nullptr;
                UINT32 framesAvailable = 0;
                DWORD flags = 0;
                hr = captureClient->GetBuffer(&data, &framesAvailable, &flags, nullptr, nullptr);
                if (FAILED(hr)) break;

                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                    chunk.assign(static_cast<size_t>(framesAvailable) * static_cast<size_t>(inCh), 0.0f);
                } else {
                    decodeWasapiSamples(data, framesAvailable, devCh, inCh, enc, chunk);
                }
                captureClient->ReleaseBuffer(framesAvailable);

                impl->inputPending.insert(impl->inputPending.end(), chunk.begin(), chunk.end());
                impl->updateInputPeaks(chunk.data(), static_cast<int>(framesAvailable));

                std::vector<std::vector<float>> readyBlocks;
                while (impl->inputPending.size() - impl->inputPendingReadOffset >= neededSamples) {
                    const size_t start = impl->inputPendingReadOffset;
                    readyBlocks.emplace_back(impl->inputPending.begin() + static_cast<std::ptrdiff_t>(start),
                                             impl->inputPending.begin() + static_cast<std::ptrdiff_t>(start + neededSamples));
                    impl->inputPendingReadOffset += neededSamples;
                }
                if (impl->inputPendingReadOffset > 0 &&
                    (impl->inputPendingReadOffset > impl->inputPending.size() / 2 ||
                     impl->inputPendingReadOffset > neededSamples * 16)) {
                    impl->inputPending.erase(impl->inputPending.begin(),
                                             impl->inputPending.begin() + static_cast<std::ptrdiff_t>(impl->inputPendingReadOffset));
                    impl->inputPendingReadOffset = 0;
                }

                if (!readyBlocks.empty()) {
                    {
                        std::lock_guard<std::mutex> pl(impl->procMutex);
                        for (auto& b : readyBlocks) {
                            if (impl->procBlocks.size() >= 32) {
                                impl->procBlocks.pop_front();
                            }
                            impl->procBlocks.push_back(std::move(b));
                        }
                    }
                    impl->procCv.notify_one();
                }

                impl->emitDiagIfNeeded();
                hr = captureClient->GetNextPacketSize(&packetFrames);
            }
            if (FAILED(hr)) {
                impl->running = false;
                if (impl->logCallback) impl->logCallback("实时输入设备意外断开。");
                break;
            }
        }

        stream->client->Stop();
    });

    // Start render thread (opens & validates WASAPI render endpoint)
    impl_->renderThread = std::thread([impl, &renderReadyPromise]() {
        ScopedComInit com(COINIT_MULTITHREADED);
        ScopedMmcss mmcss;
        std::unique_ptr<OpenedWasapiStream> stream;
        ComPtr<IAudioRenderClient> renderClient;

        try {
            stream = openWasapiStream(eRender, impl->outputDeviceUID, impl->sampleRate, 2, "实时输出");
            if (FAILED(stream->client->GetService(__uuidof(IAudioRenderClient),
                                                  reinterpret_cast<void**>(renderClient.put()))) ||
                !renderClient) {
                throw std::runtime_error("无法获取实时输出 IAudioRenderClient 接口。");
            }
            if (FAILED(stream->client->Start())) {
                throw std::runtime_error("无法启动 WASAPI 实时输出流。");
            }
            renderReadyPromise.set_value();
        } catch (...) {
            try {
                renderReadyPromise.set_exception(std::current_exception());
            } catch (...) {}
            return;
        }

        const int devCh = stream->format.channels;
        const SampleEncoding enc = stream->format.encoding;
        std::vector<float> outChunk;

        while (!impl->stopRequested.load()) {
            if (stream->usesEventCallback) {
                WaitForSingleObject(stream->eventHandle, 40);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
            }
            if (impl->stopRequested.load()) break;

            UINT32 padding = 0;
            HRESULT hr = stream->client->GetCurrentPadding(&padding);
            if (FAILED(hr)) {
                impl->running = false;
                if (impl->logCallback) impl->logCallback("实时输出设备意外断开。");
                break;
            }

            const UINT32 framesToWrite = stream->bufferFrames - padding;
            if (framesToWrite == 0) continue;

            outChunk.resize(static_cast<size_t>(framesToWrite) * 2);
            bool underrun = false;
            if (!impl->isOutputPrimed.load()) {
                std::fill(outChunk.begin(), outChunk.end(), 0.0f);
            } else {
                underrun = impl->stereoQueue.pop(outChunk.data(), static_cast<int>(framesToWrite));
            }

            BYTE* buffer = nullptr;
            hr = renderClient->GetBuffer(framesToWrite, &buffer);
            if (FAILED(hr)) {
                impl->running = false;
                if (impl->logCallback) impl->logCallback("实时输出缓冲区获取失败。");
                break;
            }
            encodeWasapiSamples(outChunk.data(), framesToWrite, 2, devCh, enc, buffer);
            renderClient->ReleaseBuffer(framesToWrite, 0);

            {
                std::lock_guard<std::mutex> dl(impl->diagMutex);
                impl->diag.outputCallbackCount += 1;
                impl->diag.lastOutputFrames = static_cast<int>(framesToWrite);
                if (underrun) {
                    impl->diag.outputUnderrunCount += 1;
                }
            }
            impl->emitDiagIfNeeded();
        }

        stream->client->Stop();
    });

    try {
        captureReadyFuture.get();
        renderReadyFuture.get();
    } catch (...) {
        impl_->stopRequested = true;
        impl_->procCv.notify_all();
        if (impl_->captureThread.joinable()) impl_->captureThread.join();
        if (impl_->renderThread.joinable()) impl_->renderThread.join();
        if (impl_->procThread.joinable()) impl_->procThread.join();
        impl_->running = false;
        throw;
    }

    impl_->running = true;
    if (impl_->logCallback) {
        impl_->logCallback("实时渲染已启动。");
    }
}

void RealTimeBinauralEngine::stop() {
    std::lock_guard<std::mutex> lock(impl_->lifecycleMutex);
    const bool wasRunning = impl_->running.exchange(false);
    impl_->stopRequested = true;
    impl_->procCv.notify_all();

    if (impl_->captureThread.joinable()) impl_->captureThread.join();
    if (impl_->renderThread.joinable()) impl_->renderThread.join();
    if (impl_->procThread.joinable()) impl_->procThread.join();

    impl_->stereoQueue.clear();
    impl_->inputPending.clear();
    impl_->inputPendingReadOffset = 0;
    impl_->isOutputPrimed = false;
    {
        std::lock_guard<std::mutex> pl(impl_->procMutex);
        impl_->procBlocks.clear();
    }
    {
        std::lock_guard<std::mutex> dl(impl_->diagMutex);
        impl_->diag.isOutputPrimed = false;
        impl_->diag.queueFramesAvailable = 0;
    }
    impl_->emitDiagIfNeeded(true);

    if (wasRunning && impl_->logCallback) {
        impl_->logCallback("实时渲染已停止。");
    }
}

bool RealTimeBinauralEngine::isRunning() const {
    return impl_->running.load();
}

bool RealTimeBinauralEngine::updateIRBank(const std::vector<StereoIR>& newIRBank, int newActiveChannels,
                                          float outputGain, std::string* outError) {
    try {
        const int effectiveInputChannels = std::min(impl_->inputChannels, std::max(1, newActiveChannels));
        // Build a matching-inputChannels convolver so frame stride aligns with inputPending, while
        // limiting activeChannels via irBank size (or passing sliced irBank).
        std::vector<StereoIR> activeBank = newIRBank;
        if (static_cast<int>(activeBank.size()) > effectiveInputChannels) {
            activeBank.resize(static_cast<size_t>(effectiveInputChannels));
        }
        auto next = std::make_unique<PartitionedStereoConvolver>(activeBank, impl_->inputChannels, impl_->blockSize,
                                                                 outputGain);
        std::lock_guard<std::mutex> swapLock(impl_->convolverSwapMutex);
        if (!impl_->running.load()) {
            impl_->convolver = std::move(next);
            impl_->pendingConvolver.reset();
        } else {
            impl_->pendingConvolver = std::move(next);
        }
        return true;
    } catch (const std::exception& e) {
        if (outError != nullptr) {
            *outError = e.what();
        }
        return false;
    }
}

RealtimeDiagnostics RealTimeBinauralEngine::diagnostics() const {
    std::lock_guard<std::mutex> lock(impl_->diagMutex);
    RealtimeDiagnostics copy = impl_->diag;
    copy.queueFramesAvailable = impl_->stereoQueue.availableFrames();
    copy.isOutputPrimed = impl_->isOutputPrimed.load();
    return copy;
}

}  // namespace ir16
