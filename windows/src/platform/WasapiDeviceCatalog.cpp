// WasapiDeviceCatalog.cpp - Windows WASAPI audio device enumeration.

#include "WasapiDeviceCatalog.h"
#include "WaveFileIo.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <initguid.h>
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace ir16 {

namespace {

struct ScopedComInit {
    bool shouldUninit = false;

    ScopedComInit() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr)) {
            shouldUninit = true;
        } else if (hr == RPC_E_CHANGED_MODE) {
            // Already initialized on this thread (e.g. STA on UI thread); safe to use COM.
            shouldUninit = false;
        }
    }

    ~ScopedComInit() {
        if (shouldUninit) {
            CoUninitialize();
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
        if (ptr) {
            ptr->Release();
        }
        ptr = p;
    }

    T** put() {
        reset();
        return &ptr;
    }

    T* operator->() const { return ptr; }
    explicit operator bool() const { return ptr != nullptr; }
};

std::string queryFriendlyName(IMMDevice* device) {
    ComPtr<IPropertyStore> store;
    if (FAILED(device->OpenPropertyStore(STGM_READ, store.put())) || !store) {
        return "Unknown Audio Device";
    }
    PROPVARIANT var;
    PropVariantInit(&var);
    std::string name = "Unknown Audio Device";
    if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &var))) {
        if (var.vt == VT_LPWSTR && var.pwszVal != nullptr) {
            name = wideToUtf8(var.pwszVal);
        }
    }
    PropVariantClear(&var);
    return name;
}

bool queryMixFormat(IMMDevice* device, int& outChannels, double& outSampleRate) {
    ComPtr<IAudioClient> client;
    if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(client.put()))) ||
        !client) {
        return false;
    }
    WAVEFORMATEX* wfx = nullptr;
    if (FAILED(client->GetMixFormat(&wfx)) || wfx == nullptr) {
        return false;
    }
    outChannels = static_cast<int>(wfx->nChannels);
    outSampleRate = static_cast<double>(wfx->nSamplesPerSec);
    CoTaskMemFree(wfx);
    return outChannels > 0 && outSampleRate > 0.0;
}

std::vector<AudioDeviceInfo> enumerateFlow(IMMDeviceEnumerator* enumerator, EDataFlow flow) {
    std::vector<AudioDeviceInfo> list;
    ComPtr<IMMDeviceCollection> collection;
    if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, collection.put())) || !collection) {
        return list;
    }

    UINT count = 0;
    if (FAILED(collection->GetCount(&count))) {
        return list;
    }

    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> device;
        if (FAILED(collection->Item(i, device.put())) || !device) {
            continue;
        }
        LPWSTR rawId = nullptr;
        if (FAILED(device->GetId(&rawId)) || rawId == nullptr) {
            continue;
        }
        const std::string uid = wideToUtf8(rawId);
        CoTaskMemFree(rawId);

        int channels = 0;
        double sampleRate = 48000.0;
        if (!queryMixFormat(device.ptr, channels, sampleRate)) {
            continue;
        }

        AudioDeviceInfo info;
        info.id = uid;
        info.uid = uid;
        info.name = queryFriendlyName(device.ptr);
        info.inputChannels = (flow == eCapture) ? channels : 0;
        info.outputChannels = (flow == eRender) ? channels : 0;
        info.nominalSampleRate = sampleRate;
        list.push_back(std::move(info));
    }

    std::sort(list.begin(), list.end(),
              [](const AudioDeviceInfo& a, const AudioDeviceInfo& b) { return a.name < b.name; });
    return list;
}

std::string defaultEndpointForFlow(EDataFlow flow) {
    ScopedComInit com;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(enumerator.put()))) ||
        !enumerator) {
        return {};
    }
    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, device.put())) || !device) {
        return {};
    }
    LPWSTR rawId = nullptr;
    if (FAILED(device->GetId(&rawId)) || rawId == nullptr) {
        return {};
    }
    std::string uid = wideToUtf8(rawId);
    CoTaskMemFree(rawId);
    return uid;
}

}  // namespace

std::vector<AudioDeviceInfo> WasapiDeviceCatalog::listDevices() {
    ScopedComInit com;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(enumerator.put()))) ||
        !enumerator) {
        return {};
    }

    std::vector<AudioDeviceInfo> capture = enumerateFlow(enumerator.ptr, eCapture);
    std::vector<AudioDeviceInfo> render = enumerateFlow(enumerator.ptr, eRender);

    std::vector<AudioDeviceInfo> combined;
    combined.reserve(capture.size() + render.size());
    combined.insert(combined.end(), std::make_move_iterator(capture.begin()), std::make_move_iterator(capture.end()));
    combined.insert(combined.end(), std::make_move_iterator(render.begin()), std::make_move_iterator(render.end()));
    return combined;
}

bool WasapiDeviceCatalog::findDevice(const std::string& uid, AudioDeviceInfo* outInfo) {
    if (uid.empty()) {
        return false;
    }
    const auto devices = listDevices();
    for (const auto& d : devices) {
        if (d.uid == uid) {
            if (outInfo != nullptr) {
                *outInfo = d;
            }
            return true;
        }
    }
    return false;
}

std::string WasapiDeviceCatalog::defaultCaptureUID() {
    return defaultEndpointForFlow(eCapture);
}

std::string WasapiDeviceCatalog::defaultRenderUID() {
    return defaultEndpointForFlow(eRender);
}

}  // namespace ir16
