// CoreTypes.h - shared data model for the Windows port of 16ch-ir-renderer.
// Mirrors Sources/Models.swift. Header-only (all helpers are inline) so it can be
// included from any module without an extra translation unit.
//
// Conventions:
//   * All std::string values (paths, names, device IDs) are UTF-8 encoded.
//     Use ir16::utf8ToWide / ir16::wideToUtf8 / ir16::pathFromUtf8 (WaveFileIo.h)
//     when talking to Win32 APIs or std::filesystem.
//   * Channel indices are 0-based in code (user-facing numbering is index + 1).
#pragma once

#include <cmath>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ir16 {

// ---------------------------------------------------------------------------
// Devices
// ---------------------------------------------------------------------------
struct AudioDeviceInfo {
    std::string id;   // same as uid on Windows (WASAPI endpoint ID string)
    std::string uid;
    std::string name;
    int inputChannels = 0;
    int outputChannels = 0;
    double nominalSampleRate = 48000.0;

    std::string displayName() const {
        return name + " [in " + std::to_string(inputChannels) + " / out " + std::to_string(outputChannels) +
               " @ " + std::to_string(static_cast<int>(nominalSampleRate)) + " Hz]";
    }
};

// ---------------------------------------------------------------------------
// IR sources
// ---------------------------------------------------------------------------
enum class IRRenderSource { CurrentSession = 0, AppleMusic = 1, DolbyRenderer = 2 };

// Raw values identical to the Swift enum (persisted in settings).
inline std::string toString(IRRenderSource source) {
    switch (source) {
    case IRRenderSource::AppleMusic: return "appleMusic";
    case IRRenderSource::DolbyRenderer: return "dolbyRenderer";
    case IRRenderSource::CurrentSession:
    default: return "currentSession";
    }
}

inline std::string displayName(IRRenderSource source) {
    switch (source) {
    case IRRenderSource::AppleMusic: return "Apple Music参考IR";
    case IRRenderSource::DolbyRenderer: return "Dolby Renderer参考IR";
    case IRRenderSource::CurrentSession:
    default: return "当前IR会话";
    }
}

// Unknown strings map to CurrentSession.
inline IRRenderSource irSourceFromString(const std::string& raw) {
    if (raw == "appleMusic") return IRRenderSource::AppleMusic;
    if (raw == "dolbyRenderer") return IRRenderSource::DolbyRenderer;
    return IRRenderSource::CurrentSession;
}

enum class BuiltInIRPreset { AppleMusic, DolbyRenderer };

// Folder name under BuiltInIR/ (same as the Swift raw value).
inline std::string folderName(BuiltInIRPreset preset) {
    return preset == BuiltInIRPreset::AppleMusic ? "AppleMusic" : "DolbyRenderer";
}

inline std::string displayName(BuiltInIRPreset preset) {
    return preset == BuiltInIRPreset::AppleMusic ? std::string("Apple Music参考IR")
                                                 : std::string("Dolby Renderer参考IR");
}

// ---------------------------------------------------------------------------
// Measurement manifest (manifest.json) - field names identical to Swift Codable.
// ---------------------------------------------------------------------------
struct MeasurementManifest {
    int channels = 16;
    double sampleRate = 48000.0;
    double sweepSeconds = 1.0;
    double leadSilenceSeconds = 0.10;
    double tailSilenceSeconds = 0.20;
    double startFrequency = 20.0;
    double endFrequency = 22000.0;
    int irLength = 4096;
    int prePeakSamples = 128;
    std::optional<double> sweepLevelDB = -18.0;  // missing in old sessions -> nullopt -> 0 dB
    std::string stimulusFilename = "stimulus_16ch.wav";
    std::string recordedFilename = "recorded_stereo.wav";

    int sectionFrames() const {
        return static_cast<int>((leadSilenceSeconds + sweepSeconds + tailSilenceSeconds) * sampleRate);
    }
    int leadFrames() const { return static_cast<int>(leadSilenceSeconds * sampleRate); }
    int sweepFrames() const { return static_cast<int>(sweepSeconds * sampleRate); }
    int tailFrames() const { return static_cast<int>(tailSilenceSeconds * sampleRate); }
    double resolvedSweepLevelDB() const { return sweepLevelDB.has_value() ? *sweepLevelDB : 0.0; }
    float resolvedSweepLinearGain() const {
        return static_cast<float>(std::pow(10.0, resolvedSweepLevelDB() / 20.0));
    }
    float convolutionCompensationGain() const {
        return static_cast<float>(std::pow(10.0, -resolvedSweepLevelDB() / 20.0));
    }
};

struct SessionInfo {
    std::string path;  // session directory (UTF-8); also the session ID
    std::string name;  // folder name
    MeasurementManifest manifest;

    // "<name> (<channels>ch, <rate> Hz)"
    std::string displayName() const {
        return name + " (" + std::to_string(manifest.channels) + "ch, " +
               std::to_string(static_cast<int>(manifest.sampleRate)) + " Hz)";
    }
};

// ---------------------------------------------------------------------------
// Audio / IR data
// ---------------------------------------------------------------------------
struct AudioFileData {
    double sampleRate = 48000.0;
    std::vector<std::vector<float>> channels;  // planar

    int channelCount() const { return static_cast<int>(channels.size()); }
    int frameCount() const { return channels.empty() ? 0 : static_cast<int>(channels.front().size()); }
};

struct StereoIR {
    std::vector<float> left;
    std::vector<float> right;
};

struct IRBankForRendering {
    std::vector<StereoIR> irs;
    float originalPeak = 0.0f;
    float appliedScale = 1.0f;
};

struct RenderIRSelection {
    std::string name;
    int channels = 16;
    double sampleRate = 48000.0;
    IRBankForRendering irBank;
};

// ---------------------------------------------------------------------------
// Head tracking
// ---------------------------------------------------------------------------
struct SpeakerDirection {
    int channel = 0;
    std::string name;
    double azimuth = 0.0;    // degrees, positive = right
    double elevation = 0.0;  // degrees, positive = up
    bool participatesInHeadTracking = true;

    static std::vector<SpeakerDirection> defaultStudio916() {
        return {
            {0, "L", -30, 0, true},     {1, "R", 30, 0, true},      {2, "C", 0, 0, true},
            {3, "LFE", 0, 0, false},    {4, "Ls", -110, 0, true},   {5, "Rs", 110, 0, true},
            {6, "Lrs", -150, 0, true},  {7, "Rrs", 150, 0, true},   {8, "Lw", -60, 0, true},
            {9, "Rw", 60, 0, true},     {10, "Ltf", -45, 45, true}, {11, "Rtf", 45, 45, true},
            {12, "Ltm", -90, 45, true}, {13, "Rtm", 90, 45, true},  {14, "Ltr", -135, 45, true},
            {15, "Rtr", 135, 45, true},
        };
    }
};

struct HeadTrackingState {
    bool enabled = false;
    double yaw = 0.0;    // degrees
    double pitch = 0.0;  // degrees
    double roll = 0.0;   // degrees
    std::vector<SpeakerDirection> layout = SpeakerDirection::defaultStudio916();
};

class HeadTrackingControls {
public:
    HeadTrackingControls() = default;
    HeadTrackingControls(const HeadTrackingControls&) = delete;
    HeadTrackingControls& operator=(const HeadTrackingControls&) = delete;

    void update(const HeadTrackingState& newState) {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = newState;
    }
    HeadTrackingState snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_;
    }

private:
    mutable std::mutex mutex_;
    HeadTrackingState state_;
};

// ---------------------------------------------------------------------------
// Monitor controls
// ---------------------------------------------------------------------------
struct AudioMonitorState {
    std::vector<bool> channelMutes = std::vector<bool>(16, false);
    std::vector<bool> channelSolos = std::vector<bool>(16, false);
    bool masterMuted = false;
    bool dimEnabled = false;

    static AudioMonitorState defaults(int channelCount = 16) {
        AudioMonitorState state;
        state.channelMutes.assign(static_cast<size_t>(channelCount < 0 ? 0 : channelCount), false);
        state.channelSolos.assign(static_cast<size_t>(channelCount < 0 ? 0 : channelCount), false);
        return state;
    }
};

class AudioMonitorControls {
public:
    explicit AudioMonitorControls(int channelCount = 16) : state_(AudioMonitorState::defaults(channelCount)) {}
    AudioMonitorControls(const AudioMonitorControls&) = delete;
    AudioMonitorControls& operator=(const AudioMonitorControls&) = delete;

    void update(const AudioMonitorState& newState) {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = newState;
    }
    AudioMonitorState snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_;
    }

private:
    mutable std::mutex mutex_;
    AudioMonitorState state_;
};

// ---------------------------------------------------------------------------
// Diagnostics / results
// ---------------------------------------------------------------------------
struct RealtimeDiagnostics {
    uint64_t inputCallbackCount = 0;
    uint64_t outputCallbackCount = 0;
    uint64_t renderedBlockCount = 0;
    uint64_t outputUnderrunCount = 0;
    int queueFramesAvailable = 0;
    bool isOutputPrimed = false;
    int pendingInputFrames = 0;
    int lastInputFrames = 0;
    int lastOutputFrames = 0;
    float inputPeak = 0.0f;
    float outputPeak = 0.0f;
    std::vector<float> inputChannelPeaks = std::vector<float>(16, 0.0f);
    std::vector<float> outputChannelPeaks = std::vector<float>(2, 0.0f);
};

struct ExtractionResult {
    bool recordingClipped = false;    // any |sample| >= 0.999 in recorded ch 0/1
    float recordingPeak = 0.0f;       // peak |sample| of recorded ch 0/1
    float extractedGlobalPeak = 0.0f; // global peak of cropped IRs before scaling
    float appliedScale = 1.0f;        // common scale applied before saving (<= 1)
    int commonIRStart = 0;            // common crop start (samples into full deconvolution)
};

// ---------------------------------------------------------------------------
// Persistent settings (settings.json)
// ---------------------------------------------------------------------------
// Default solo groups: A = ch 1-10, B = ch 11-16, C = ch 5-16 (1-based).
inline std::vector<std::vector<bool>> defaultMonitorSoloGroups(int channelCount = 16) {
    std::vector<std::vector<bool>> groups(3, std::vector<bool>(static_cast<size_t>(channelCount), false));
    for (int ch = 0; ch < channelCount; ++ch) {
        groups[0][static_cast<size_t>(ch)] = ch < 10;
        groups[1][static_cast<size_t>(ch)] = ch >= 10 && ch < 16;
        groups[2][static_cast<size_t>(ch)] = ch >= 4 && ch < 16;
    }
    return groups;
}

struct AppSettings {
    std::string sessionLibraryDirectory;  // empty -> defaultSessionLibraryDirectory()
    std::string selectedSessionID;        // session directory path
    std::string realtimeInputUID;
    std::string realtimeOutputUID;
    std::string measurementInputUID;
    std::string measurementOutputUID;
    std::string selectedIRSourceRaw = "currentSession";
    bool headTrackingEnabled = false;
    bool headTrackingOSCEnabled = false;
    int headTrackingOSCPort = 8000;
    int realtimeBlockSize = 512;
    double realtimeOutputTrimDB = 0.0;
    int realtimePrefillBlocks = 4;
    double sweepLevelDB = -18.0;
    int irLength = 4096;
    int prePeakSamples = 128;
    std::vector<std::vector<bool>> monitorSoloGroups = defaultMonitorSoloGroups();  // 3 x 16
};

}  // namespace ir16
