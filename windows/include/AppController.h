// AppController.h - UI-independent application controller for the Windows port.
// Mirrors Sources/ViewModel.swift with Windows-specific enhancements from docs/WINDOWS_REQUIREMENTS.md:
//   * Click-free IR source & session hot-swapping while realtime rendering is running
//   * Rollback protection when selecting an uninstalled built-in IR preset (never stops working playback)
//   * Allowing built-in IR sources even when the local session library is empty
//   * Recording clipping detection warning during measurement extraction
//   * Sample rate validation / resampling for offline rendering
//   * Full settings persistence (Solo Groups, devices, advanced parameters, OSC auto-start)
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "CoreTypes.h"
#include "OscReceiver.h"
#include "RealtimeAudioEngine.h"

namespace ir16 {

struct AppStateSnapshot {
    std::vector<AudioDeviceInfo> inputDevices;
    std::vector<AudioDeviceInfo> outputDevices;

    std::string realtimeInputUID;
    std::string realtimeOutputUID;
    std::string measurementInputUID;
    std::string measurementOutputUID;

    std::string sessionLibraryDirectory;
    std::string selectedSessionID;
    IRRenderSource selectedIRSource = IRRenderSource::CurrentSession;
    std::vector<SessionInfo> availableSessions;
    std::string newMeasurementSessionName = "session-01";

    std::string sourceFilePath;
    std::string renderedFilePath;
    std::string logText;

    // Measurement parameters (strings matching UI inputs)
    std::string sampleRate = "48000";
    std::string channels = "16";
    std::string sweepSeconds = "1.0";
    std::string leadSilenceSeconds = "0.10";
    std::string tailSilenceSeconds = "0.20";
    std::string startFrequency = "20";
    std::string endFrequency = "22000";
    std::string irLength = "4096";
    std::string prePeakSamples = "128";
    std::string sweepLevelDB = "-18";
    std::string estimatedMeasurementDuration = "20.8 s";

    // Realtime parameters & status
    std::string realtimeBlockSize = "512";
    std::string realtimeOutputTrimDB = "0";
    std::string realtimePrefillBlocks = "4";
    std::string realtimeStatus = "未启动";
    bool realtimeIsRunning = false;
    RealtimeDiagnostics realtimeDiagnostics;

    // Monitor controls
    std::vector<bool> monitorChannelMutes = std::vector<bool>(16, false);
    std::vector<bool> monitorChannelSolos = std::vector<bool>(16, false);
    bool monitorMasterMuted = false;
    bool monitorDimEnabled = false;
    std::vector<std::vector<bool>> monitorSoloGroups = defaultMonitorSoloGroups();

    // Head tracking
    bool headTrackingEnabled = false;
    bool headTrackingOSCEnabled = false;
    std::string headTrackingOSCPort = "8000";
    std::string headTrackingYaw = "0";
    std::string headTrackingPitch = "0";
    std::string headTrackingRoll = "0";
    std::string headTrackingStatus = "头追未启动";

    // Background tasks
    double measurementProgress = 0.0;
    std::string measurementStatus = "等待开始";
    bool isMeasuring = false;
    bool isGeneratingMeasurement = false;

    double renderProgress = 0.0;
    std::string renderStatus = "等待渲染";
    bool isRendering = false;
    bool isPlayingRendered = false;

    std::string lastAlertMessage;
};

class AppController {
public:
    explicit AppController(std::string settingsPathOverride = "", std::string builtInResourceRootOverride = "");
    ~AppController();

    AppController(const AppController&) = delete;
    AppController& operator=(const AppController&) = delete;

    // Callback invoked on state changes (may be called from background threads; UI should post/invalidate).
    void setStateChangedCallback(std::function<void()> cb);

    // Initialize devices, sessions, and auto-start OSC if persisted.
    void initialize();

    AppStateSnapshot snapshot() const;

    // Devices & sessions
    void loadDevices();
    void refreshSessions();
    void setSessionLibraryDirectory(const std::string& directory);
    void setRealtimeInputUID(const std::string& uid);
    void setRealtimeOutputUID(const std::string& uid);
    void setMeasurementInputUID(const std::string& uid);
    void setMeasurementOutputUID(const std::string& uid);

    // IR source & session selection (supports hot-swap & rollback on failure)
    bool selectIRSource(IRRenderSource source, std::string* outError = nullptr);
    bool selectSession(const std::string& sessionID, std::string* outError = nullptr);

    // Parameter setters
    void setNewMeasurementSessionName(const std::string& name);
    void setMeasurementParams(const std::string& sampleRate, const std::string& channels,
                              const std::string& sweepSeconds, const std::string& leadSilenceSeconds,
                              const std::string& tailSilenceSeconds, const std::string& startFrequency,
                              const std::string& endFrequency, const std::string& irLength,
                              const std::string& prePeakSamples, const std::string& sweepLevelDB);
    void setRealtimeAdvancedParams(const std::string& blockSize, const std::string& trimDB,
                                   const std::string& prefillBlocks);
    void setSourceFilePath(const std::string& path);
    void setRenderedFilePath(const std::string& path);

    // Realtime rendering
    bool canStartRealtime() const;
    bool startRealtimeRender(std::string* outError = nullptr);
    void stopRealtimeRender();

    // Measurement & extraction
    void generateMeasurementSession();
    void startMeasurement();
    void extractExistingRecording();

    // Offline rendering & playback
    bool canRenderOffline() const;
    void renderBinaural();
    bool playRendered(std::string* outError = nullptr);
    void stopRenderedPlayback();

    // Monitor controls
    void toggleMonitorMute(int channel);
    void toggleMonitorSolo(int channel);
    void resetMonitorChannels();
    void applyMonitorSoloGroup(int groupIndex);
    bool monitorSoloGroupIsActive(int groupIndex) const;
    void toggleSoloGroupMembership(int groupIndex, int channel);
    void resetSoloGroupsToDefaults();
    void setMonitorMasterMuted(bool muted);
    void setMonitorDimEnabled(bool enabled);

    // Head tracking & OSC
    void setHeadTrackingEnabled(bool enabled);
    void setHeadTrackingAngles(const std::string& yaw, const std::string& pitch, const std::string& roll);
    void zeroHeadTracking();
    bool setHeadTrackingOSCPort(const std::string& portText, bool restartIfRunning = false,
                                std::string* outError = nullptr);
    bool startHeadTrackingOSC(std::string* outError = nullptr);
    void stopHeadTrackingOSC();

    void clearAlertMessage();
    void appendLog(const std::string& message);

    // Wait for any background measurement/offline tasks (used during shutdown & tests).
    void waitForBackgroundTasks();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ir16
