// RealtimeAudioEngine.h - WASAPI shared-mode audio I/O for the Windows port.
// Replaces AudioQueues.swift (player / recorder) and RealTimeAudio.swift (binaural engine).
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "CoreTypes.h"

namespace ir16 {

// Plays interleaved float samples through a WASAPI shared-mode render endpoint.
// deviceUID: WASAPI endpoint ID (AudioDeviceInfo::uid); empty = default render device.
// start() throws std::runtime_error if the device cannot be opened (missing, too few channels,
// incompatible sample rate...). The device must provide >= `channels` channels.
class WasapiWavePlayer {
public:
    WasapiWavePlayer(std::vector<float> interleavedSamples, double sampleRate, int channels, std::string deviceUID);
    ~WasapiWavePlayer();
    WasapiWavePlayer(const WasapiWavePlayer&) = delete;
    WasapiWavePlayer& operator=(const WasapiWavePlayer&) = delete;

    void start();
    void stop();
    bool isFinished() const;          // true after playback drained, on stop(), or on stream failure
    double progressRatio() const;     // 0..1, based on frames actually played out
    std::string lastError() const;    // non-empty if the stream failed while playing

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Records interleaved float samples from a WASAPI shared-mode capture endpoint.
// deviceUID empty = default capture device. start() throws std::runtime_error on failure.
class WasapiWaveRecorder {
public:
    WasapiWaveRecorder(double sampleRate, int channels, std::string deviceUID);
    ~WasapiWaveRecorder();
    WasapiWaveRecorder(const WasapiWaveRecorder&) = delete;
    WasapiWaveRecorder& operator=(const WasapiWaveRecorder&) = delete;

    void start();
    void stop();
    std::vector<float> capturedSamples() const;   // interleaved, `channels` per frame
    std::string lastError() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Real-time 16ch -> binaural engine.
//   WASAPI capture (inputChannels from inputDeviceUID) -> fixed blockSize assembly ->
//   input peaks -> Solo/Mute (Solo overrides Mute) -> HeadTrackedSpeakerRemapper ->
//   PartitionedStereoConvolver -> master Mute/Dim (0.1) -> output peaks ->
//   bounded stereo ring (prefillBlocks priming) -> WASAPI render (first two channels L/R).
// The constructor throws std::runtime_error if the convolver cannot be created.
// start() throws std::runtime_error with a human readable message (device missing / not enough
// channels / sample rate not supported) so the UI never reports "running" when it is not.
class RealTimeBinauralEngine {
public:
    RealTimeBinauralEngine(
        double sampleRate,
        const std::string& inputDeviceUID,
        const std::string& outputDeviceUID,
        int inputChannels,
        const std::vector<StereoIR>& irBank,
        int blockSize,
        float outputGain,
        int prefillBlocks,
        std::shared_ptr<AudioMonitorControls> monitorControls,
        std::shared_ptr<HeadTrackingControls> headTrackingControls,
        std::function<void(const std::string&)> logCallback,
        std::function<void(const RealtimeDiagnostics&)> diagnosticsCallback);
    ~RealTimeBinauralEngine();
    RealTimeBinauralEngine(const RealTimeBinauralEngine&) = delete;
    RealTimeBinauralEngine& operator=(const RealTimeBinauralEngine&) = delete;

    void start();
    void stop();
    // True only while both streams are alive (turns false if a device fails/disappears).
    bool isRunning() const;

    // Seamless IR hot-swap. The new PartitionedStereoConvolver is built on the calling thread
    // (never under the audio lock), handed to the processing thread, and applied at the next block
    // boundary with a 1-block linear crossfade old->new. Works while running or stopped; the engine
    // is never stopped. Returns false (and fills *outError) if the new bank cannot be built; the
    // current IR bank then stays active untouched.
    bool updateIRBank(const std::vector<StereoIR>& newIRBank, int newActiveChannels, float outputGain,
                      std::string* outError = nullptr);

    // Latest diagnostics snapshot (also delivered through the diagnostics callback).
    RealtimeDiagnostics diagnostics() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ir16
