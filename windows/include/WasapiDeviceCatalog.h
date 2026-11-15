// WasapiDeviceCatalog.h - Windows WASAPI endpoint enumeration (replaces AudioDevices.swift).
#pragma once

#include <string>
#include <vector>

#include "CoreTypes.h"

namespace ir16 {

class WasapiDeviceCatalog {
public:
    // Enumerates all ACTIVE capture and render endpoints via IMMDeviceEnumerator.
    //  - id / uid        : WASAPI endpoint ID string (UTF-8)
    //  - name            : PKEY_Device_FriendlyName (UTF-8)
    //  - inputChannels   : IAudioClient::GetMixFormat channel count for capture endpoints (0 for render)
    //  - outputChannels  : IAudioClient::GetMixFormat channel count for render endpoints (0 for capture)
    //  - nominalSampleRate: mix format sample rate
    // Capture endpoints are listed first, then render endpoints; each group sorted by name.
    // Safe to call from any thread (initialises COM if needed). Never throws; returns {} on failure.
    static std::vector<AudioDeviceInfo> listDevices();

    // Convenience helpers (case-sensitive exact match on uid; returns nullptr-equivalent via bool).
    static bool findDevice(const std::string& uid, AudioDeviceInfo* outInfo = nullptr);

    // Default endpoint UIDs (empty string if there is none).
    static std::string defaultCaptureUID();
    static std::string defaultRenderUID();
};

} // namespace ir16
