// AppController.cpp - Application state & task orchestration for Windows port.

#include "AppController.h"
#include "DspOffline.h"
#include "VirtualAsioBridge.h"
#include "WasapiDeviceCatalog.h"
#include "WaveFileIo.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace fs = std::filesystem;

namespace ir16 {

namespace {

std::string currentTimestamp() {
    const std::time_t now = std::time(nullptr);
    std::tm tmLocal{};
    localtime_s(&tmLocal, &now);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tmLocal.tm_hour, tmLocal.tm_min, tmLocal.tm_sec);
    return buf;
}

std::string timestampForFilename() {
    const std::time_t now = std::time(nullptr);
    std::tm tmLocal{};
    localtime_s(&tmLocal, &now);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d-%02d%02d%02d", tmLocal.tm_year + 1900, tmLocal.tm_mon + 1,
                  tmLocal.tm_mday, tmLocal.tm_hour, tmLocal.tm_min, tmLocal.tm_sec);
    return buf;
}

std::string trimWhitespace(const std::string& s) {
    const size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    const size_t last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

std::string formatDoubleCompact(double v, int maxDecimals = 2) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", maxDecimals, v);
    std::string s = buf;
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    if (s == "-0") s = "0";
    return s;
}

bool parseDoubleStrict(const std::string& text, double& out) {
    const std::string trimmed = trimWhitespace(text);
    if (trimmed.empty()) return false;
    char* endPtr = nullptr;
    const double val = std::strtod(trimmed.c_str(), &endPtr);
    if (endPtr != trimmed.c_str() + trimmed.size() || !std::isfinite(val)) return false;
    out = val;
    return true;
}

bool parseIntStrict(const std::string& text, int& out) {
    const std::string trimmed = trimWhitespace(text);
    if (trimmed.empty()) return false;
    char* endPtr = nullptr;
    const long val = std::strtol(trimmed.c_str(), &endPtr, 10);
    if (endPtr != trimmed.c_str() + trimmed.size()) return false;
    out = static_cast<int>(val);
    return true;
}

}  // namespace

struct AppController::Impl {
    std::string settingsPathOverride;
    std::string builtInResourceRootOverride;

    mutable std::recursive_mutex stateMutex;
    AppStateSnapshot state;
    std::function<void()> stateChangedCallback;

    std::shared_ptr<AudioMonitorControls> monitorControls = std::make_shared<AudioMonitorControls>(16);
    std::shared_ptr<HeadTrackingControls> headTrackingControls = std::make_shared<HeadTrackingControls>();

    std::unique_ptr<RealTimeBinauralEngine> realtimeEngine;
    double activeRealtimeSampleRate = 0.0;
    int activeRealtimeChannels = 0;

    std::unique_ptr<WasapiWavePlayer> activePlayer;
    std::unique_ptr<HeadTrackerOSCReceiver> oscReceiver;

    std::mutex taskThreadsMutex;
    std::thread measurementThread;
    std::thread offlineThread;
    std::atomic<bool> shuttingDown{false};

    void notifyChanged() {
        std::function<void()> cb;
        {
            std::lock_guard<std::recursive_mutex> lock(stateMutex);
            cb = stateChangedCallback;
        }
        if (cb) cb();
    }

    void addLogLocked(const std::string& message) {
        state.logText += "[" + currentTimestamp() + "] " + message + "\n";
        // Keep log bounded to ~64 KB so UI rendering stays fast.
        if (state.logText.size() > 65536) {
            const size_t cut = state.logText.find('\n', state.logText.size() - 49152);
            if (cut != std::string::npos) {
                state.logText.erase(0, cut + 1);
            }
        }
    }

    void saveSettingsLocked() const {
        try {
            AppSettings s;
            s.sessionLibraryDirectory = state.sessionLibraryDirectory;
            s.selectedSessionID = state.selectedSessionID;
            s.realtimeInputUID = state.realtimeInputUID;
            s.realtimeOutputUID = state.realtimeOutputUID;
            s.measurementInputUID = state.measurementInputUID;
            s.measurementOutputUID = state.measurementOutputUID;
            s.selectedIRSourceRaw = toString(state.selectedIRSource);
            s.headTrackingEnabled = state.headTrackingEnabled;
            s.headTrackingOSCEnabled = state.headTrackingOSCEnabled;
            int oscPort = 8000;
            if (parseIntStrict(state.headTrackingOSCPort, oscPort) && oscPort >= 1 && oscPort <= 65535) {
                s.headTrackingOSCPort = oscPort;
            }

            int bs = 512;
            if (parseIntStrict(state.realtimeBlockSize, bs)) s.realtimeBlockSize = bs;
            double trim = 0.0;
            if (parseDoubleStrict(state.realtimeOutputTrimDB, trim)) s.realtimeOutputTrimDB = trim;
            int pf = 4;
            if (parseIntStrict(state.realtimePrefillBlocks, pf)) s.realtimePrefillBlocks = pf;
            double sw = -18.0;
            if (parseDoubleStrict(state.sweepLevelDB, sw)) s.sweepLevelDB = sw;
            int irl = 4096;
            if (parseIntStrict(state.irLength, irl)) s.irLength = irl;
            int pp = 128;
            if (parseIntStrict(state.prePeakSamples, pp)) s.prePeakSamples = pp;
            s.monitorSoloGroups = state.monitorSoloGroups;

            saveAppSettings(s, settingsPathOverride);
        } catch (...) {
            // Do not crash UI operations if settings write fails.
        }
    }

    void updateEstimatedDurationLocked() {
        double sr = 0.0, sw = 0.0, lead = 0.0, tail = 0.0;
        int ch = 0;
        if (parseDoubleStrict(state.sampleRate, sr) && parseIntStrict(state.channels, ch) &&
            parseDoubleStrict(state.sweepSeconds, sw) && parseDoubleStrict(state.leadSilenceSeconds, lead) &&
            parseDoubleStrict(state.tailSilenceSeconds, tail) && sr > 0.0 && ch > 0 && sw > 0.0) {
            const double sec = (lead + sw + tail) * static_cast<double>(ch);
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%.1f s", sec);
            state.estimatedMeasurementDuration = buf;
        } else {
            state.estimatedMeasurementDuration = "-";
        }
    }

    MeasurementManifest buildManifestFromStateLocked() const {
        MeasurementManifest m;
        if (!parseDoubleStrict(state.sampleRate, m.sampleRate) ||
            !parseIntStrict(state.channels, m.channels) ||
            !parseDoubleStrict(state.sweepSeconds, m.sweepSeconds) ||
            !parseDoubleStrict(state.leadSilenceSeconds, m.leadSilenceSeconds) ||
            !parseDoubleStrict(state.tailSilenceSeconds, m.tailSilenceSeconds) ||
            !parseDoubleStrict(state.startFrequency, m.startFrequency) ||
            !parseDoubleStrict(state.endFrequency, m.endFrequency) ||
            !parseIntStrict(state.irLength, m.irLength) ||
            !parseIntStrict(state.prePeakSamples, m.prePeakSamples)) {
            throw std::runtime_error("参数格式不正确。");
        }
        double swDb = -18.0;
        if (!parseDoubleStrict(state.sweepLevelDB, swDb)) {
            throw std::runtime_error("扫频电平格式不正确。");
        }
        if (m.channels <= 0 || m.channels > 64) throw std::runtime_error("通道数必须在 1 到 64 之间。");
        if (m.sampleRate < 8000.0 || m.sampleRate > 384000.0) throw std::runtime_error("采样率超出有效范围。");
        if (m.sweepSeconds <= 0.05 || m.sweepSeconds > 60.0) throw std::runtime_error("扫频时长必须在 0.05 到 60 秒之间。");
        if (m.leadSilenceSeconds < 0.0 || m.tailSilenceSeconds < 0.0) throw std::runtime_error("静音时长不能为负。");
        if (m.startFrequency <= 0.0 || m.endFrequency <= m.startFrequency || m.endFrequency > m.sampleRate * 0.5) {
            throw std::runtime_error("扫频频率范围无效。");
        }
        if (m.irLength <= 0 || m.prePeakSamples < 0 || m.prePeakSamples >= m.irLength) {
            throw std::runtime_error("IR 长度或 PrePeak 参数无效。");
        }
        m.sweepLevelDB = swDb;
        m.stimulusFilename = "stimulus_" + std::to_string(m.channels) + "ch.wav";
        m.recordedFilename = "recorded_stereo.wav";
        return m;
    }

    const SessionInfo* findSelectedSessionLocked() const {
        for (const auto& s : state.availableSessions) {
            if (s.path == state.selectedSessionID) return &s;
        }
        return state.availableSessions.empty() ? nullptr : &state.availableSessions.front();
    }

    RenderIRSelection loadIRSelectionLocked(IRRenderSource source, const std::string& sessionIDOverride = "") const {
        switch (source) {
        case IRRenderSource::CurrentSession: {
            const SessionInfo* target = nullptr;
            if (!sessionIDOverride.empty()) {
                for (const auto& s : state.availableSessions) {
                    if (s.path == sessionIDOverride) {
                        target = &s;
                        break;
                    }
                }
            }
            if (!target) target = findSelectedSessionLocked();
            if (!target) {
                throw std::runtime_error("请先选择一个带 IR 的会话。");
            }
            double irRate = target->manifest.sampleRate;
            IRBankForRendering bank = loadIRBankForRendering(target->path, target->manifest.channels, &irRate);
            RenderIRSelection sel;
            sel.name = target->name;
            sel.channels = target->manifest.channels;
            sel.sampleRate = irRate;
            sel.irBank = std::move(bank);
            return sel;
        }
        case IRRenderSource::AppleMusic:
            return loadBuiltInIRBankForRendering(BuiltInIRPreset::AppleMusic, 16, builtInResourceRootOverride);
        case IRRenderSource::DolbyRenderer:
            return loadBuiltInIRBankForRendering(BuiltInIRPreset::DolbyRenderer, 16, builtInResourceRootOverride);
        }
        throw std::runtime_error("未知 IR 来源。");
    }

    void publishMonitorControlsLocked() {
        AudioMonitorState ms;
        ms.channelMutes = state.monitorChannelMutes;
        ms.channelSolos = state.monitorChannelSolos;
        ms.masterMuted = state.monitorMasterMuted;
        ms.dimEnabled = state.monitorDimEnabled;
        monitorControls->update(ms);
    }

    void publishHeadTrackingControlsLocked() {
        HeadTrackingState ht;
        ht.enabled = state.headTrackingEnabled;
        double y = 0.0, p = 0.0, r = 0.0;
        if (parseDoubleStrict(state.headTrackingYaw, y)) ht.yaw = y;
        if (parseDoubleStrict(state.headTrackingPitch, p)) ht.pitch = p;
        if (parseDoubleStrict(state.headTrackingRoll, r)) ht.roll = r;
        ht.layout = SpeakerDirection::defaultStudio916();
        headTrackingControls->update(ht);
    }

    void logIRSafetyLocked(const IRBankForRendering& irLoad) {
        if (irLoad.appliedScale < 0.999f) {
            const double scaleDB = 20.0 * std::log10(static_cast<double>(irLoad.appliedScale));
            char buf[160];
            std::snprintf(buf, sizeof(buf), "IR 峰值过高: 原始峰值 %.2f，已自动缩放 %.1f dB 用于渲染。",
                          irLoad.originalPeak, scaleDB);
            addLogLocked(buf);
        }
    }

    const AudioDeviceInfo* findDeviceInList(const std::vector<AudioDeviceInfo>& list, const std::string& uid) const {
        for (const auto& d : list) {
            if (d.uid == uid) return &d;
        }
        return list.empty() ? nullptr : &list.front();
    }
};

AppController::AppController(std::string settingsPathOverride, std::string builtInResourceRootOverride)
    : impl_(new Impl()) {
    impl_->settingsPathOverride = std::move(settingsPathOverride);
    impl_->builtInResourceRootOverride = std::move(builtInResourceRootOverride);

    const AppSettings settings = loadAppSettings(impl_->settingsPathOverride);
    impl_->state.sessionLibraryDirectory = settings.sessionLibraryDirectory;
    impl_->state.selectedSessionID = settings.selectedSessionID;
    impl_->state.realtimeInputUID = settings.realtimeInputUID;
    impl_->state.realtimeOutputUID = settings.realtimeOutputUID;
    impl_->state.measurementInputUID = settings.measurementInputUID;
    impl_->state.measurementOutputUID = settings.measurementOutputUID;
    impl_->state.selectedIRSource = irSourceFromString(settings.selectedIRSourceRaw);
    impl_->state.headTrackingEnabled = settings.headTrackingEnabled;
    impl_->state.headTrackingOSCEnabled = settings.headTrackingOSCEnabled;
    const int oscPort = (settings.headTrackingOSCPort >= 1 && settings.headTrackingOSCPort <= 65535)
                            ? settings.headTrackingOSCPort
                            : 8000;
    impl_->state.headTrackingOSCPort = std::to_string(oscPort);
    impl_->state.realtimeBlockSize = std::to_string(settings.realtimeBlockSize);
    impl_->state.realtimeOutputTrimDB = formatDoubleCompact(settings.realtimeOutputTrimDB, 2);
    impl_->state.realtimePrefillBlocks = std::to_string(settings.realtimePrefillBlocks);
    impl_->state.sweepLevelDB = formatDoubleCompact(settings.sweepLevelDB, 2);
    impl_->state.irLength = std::to_string(settings.irLength);
    impl_->state.prePeakSamples = std::to_string(settings.prePeakSamples);
    impl_->state.monitorSoloGroups = settings.monitorSoloGroups;
    impl_->updateEstimatedDurationLocked();
    impl_->publishMonitorControlsLocked();
    impl_->publishHeadTrackingControlsLocked();
}

AppController::~AppController() {
    impl_->shuttingDown = true;
    stopRealtimeRender();
    stopRenderedPlayback();
    stopHeadTrackingOSC();
    waitForBackgroundTasks();
}

void AppController::waitForBackgroundTasks() {
    std::thread mThread;
    std::thread oThread;
    {
        std::lock_guard<std::mutex> lock(impl_->taskThreadsMutex);
        if (impl_->measurementThread.joinable()) mThread = std::move(impl_->measurementThread);
        if (impl_->offlineThread.joinable()) oThread = std::move(impl_->offlineThread);
    }
    if (mThread.joinable()) mThread.join();
    if (oThread.joinable()) oThread.join();
}

void AppController::setStateChangedCallback(std::function<void()> cb) {
    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
    impl_->stateChangedCallback = std::move(cb);
}

void AppController::initialize() {
    loadDevices();
    refreshSessions();

    bool autoStartOSC = false;
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        autoStartOSC = impl_->state.headTrackingOSCEnabled;
    }
    if (autoStartOSC) {
        std::string err;
        startHeadTrackingOSC(&err);
    }
}

AppStateSnapshot AppController::snapshot() const {
    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
    AppStateSnapshot copy = impl_->state;
    if (impl_->realtimeEngine) {
        copy.realtimeIsRunning = impl_->realtimeEngine->isRunning();
        copy.realtimeDiagnostics = impl_->realtimeEngine->diagnostics();
        if (!copy.realtimeIsRunning && impl_->state.realtimeIsRunning) {
            copy.realtimeStatus = "已意外停止（请检查设备状态）";
        }
    }
    if (impl_->activePlayer) {
        copy.isPlayingRendered = !impl_->activePlayer->isFinished();
    }
    return copy;
}

void AppController::loadDevices() {
    const auto allDevices = WasapiDeviceCatalog::listDevices();
    const std::string defIn = WasapiDeviceCatalog::defaultCaptureUID();
    const std::string defOut = WasapiDeviceCatalog::defaultRenderUID();
    const VirtualAsioStatus asioSt = VirtualAsioBridgeReader::probeStatus();

    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        impl_->state.inputDevices.clear();
        impl_->state.outputDevices.clear();

        AudioDeviceInfo virtualAsio;
        virtualAsio.id = kVirtualAsioInputUID;
        virtualAsio.uid = kVirtualAsioInputUID;
        virtualAsio.name = "IR16 Virtual ASIO (16ch Bridge)";
        virtualAsio.inputChannels = kVirtualAsioChannels;
        virtualAsio.outputChannels = 0;
        virtualAsio.nominalSampleRate = asioSt.hostActive ? asioSt.sampleRate : 48000.0;
        impl_->state.inputDevices.push_back(virtualAsio);

        for (const auto& d : allDevices) {
            if (d.inputChannels >= 2) impl_->state.inputDevices.push_back(d);
            if (d.outputChannels >= 2) impl_->state.outputDevices.push_back(d);
        }

        auto hasUID = [](const std::vector<AudioDeviceInfo>& list, const std::string& uid) {
            if (uid.empty()) return false;
            return std::any_of(list.begin(), list.end(), [&](const AudioDeviceInfo& d) { return d.uid == uid; });
        };

        std::string firstPhysicalIn;
        for (const auto& d : impl_->state.inputDevices) {
            if (d.uid != kVirtualAsioInputUID) {
                firstPhysicalIn = d.uid;
                break;
            }
        }

        if (!hasUID(impl_->state.inputDevices, impl_->state.realtimeInputUID)) {
            impl_->state.realtimeInputUID = hasUID(impl_->state.inputDevices, defIn)
                                                ? defIn
                                                : (!firstPhysicalIn.empty() ? firstPhysicalIn : kVirtualAsioInputUID);
        }
        if (!hasUID(impl_->state.outputDevices, impl_->state.realtimeOutputUID)) {
            impl_->state.realtimeOutputUID = hasUID(impl_->state.outputDevices, defOut)
                                                 ? defOut
                                                 : (impl_->state.outputDevices.empty() ? "" : impl_->state.outputDevices.front().uid);
        }
        if (!hasUID(impl_->state.inputDevices, impl_->state.measurementInputUID) ||
            impl_->state.measurementInputUID == kVirtualAsioInputUID) {
            impl_->state.measurementInputUID = hasUID(impl_->state.inputDevices, defIn) ? defIn : firstPhysicalIn;
        }
        if (!hasUID(impl_->state.outputDevices, impl_->state.measurementOutputUID)) {
            impl_->state.measurementOutputUID = impl_->state.realtimeOutputUID;
        }

        impl_->addLogLocked("已刷新音频设备列表 (输入 " + std::to_string(impl_->state.inputDevices.size()) +
                            " 个, 输出 " + std::to_string(impl_->state.outputDevices.size()) + " 个)。");
        impl_->saveSettingsLocked();
    }
    impl_->notifyChanged();
}

void AppController::refreshSessions() {
    std::string libDir;
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        libDir = impl_->state.sessionLibraryDirectory;
    }

    std::error_code ec;
    fs::create_directories(pathFromUtf8(libDir), ec);
    auto sessions = scanSessionLibrary(libDir);

    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        impl_->state.availableSessions = std::move(sessions);
        bool found = false;
        for (const auto& s : impl_->state.availableSessions) {
            if (s.path == impl_->state.selectedSessionID) {
                found = true;
                break;
            }
        }
        if (!found) {
            impl_->state.selectedSessionID =
                impl_->state.availableSessions.empty() ? "" : impl_->state.availableSessions.front().path;
        }
        impl_->addLogLocked("已刷新会话列表，共 " + std::to_string(impl_->state.availableSessions.size()) + " 个。");
        impl_->saveSettingsLocked();
    }
    impl_->notifyChanged();
}

void AppController::setSessionLibraryDirectory(const std::string& directory) {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        impl_->state.sessionLibraryDirectory = directory;
        impl_->saveSettingsLocked();
    }
    refreshSessions();
}

void AppController::setRealtimeInputUID(const std::string& uid) {
    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
    impl_->state.realtimeInputUID = uid;
    impl_->saveSettingsLocked();
    impl_->notifyChanged();
}

void AppController::setRealtimeOutputUID(const std::string& uid) {
    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
    impl_->state.realtimeOutputUID = uid;
    impl_->saveSettingsLocked();
    impl_->notifyChanged();
}

void AppController::setMeasurementInputUID(const std::string& uid) {
    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
    impl_->state.measurementInputUID = uid;
    impl_->saveSettingsLocked();
    impl_->notifyChanged();
}

void AppController::setMeasurementOutputUID(const std::string& uid) {
    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
    impl_->state.measurementOutputUID = uid;
    impl_->saveSettingsLocked();
    impl_->notifyChanged();
}

bool AppController::selectIRSource(IRRenderSource source, std::string* outError) {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        const IRRenderSource previous = impl_->state.selectedIRSource;
        const bool isRunning = impl_->realtimeEngine && impl_->realtimeEngine->isRunning();

        // Validate built-in sources immediately (and also validate session source when running)
        // so selecting an uninstalled reference IR clearly informs the user and rolls back,
        // never interrupting working playback or showing a mismatched source.
        const bool shouldValidateLoad = isRunning || (source != IRRenderSource::CurrentSession);
        if (shouldValidateLoad) {
            try {
                const RenderIRSelection nextSel = impl_->loadIRSelectionLocked(source);
                if (isRunning) {
                    if (std::abs(nextSel.sampleRate - impl_->activeRealtimeSampleRate) >= 1.0) {
                        throw std::runtime_error("所选 IR 采样率 (" +
                                                 std::to_string(static_cast<int>(nextSel.sampleRate)) +
                                                 " Hz) 与当前运行采样率 (" +
                                                 std::to_string(static_cast<int>(impl_->activeRealtimeSampleRate)) +
                                                 " Hz) 不一致，无法无缝切换。");
                    }
                    double trimDB = 0.0;
                    parseDoubleStrict(impl_->state.realtimeOutputTrimDB, trimDB);
                    const float gain = static_cast<float>(std::pow(10.0, trimDB / 20.0));
                    std::string swapErr;
                    if (!impl_->realtimeEngine->updateIRBank(nextSel.irBank.irs, nextSel.channels, gain, &swapErr)) {
                        throw std::runtime_error(swapErr.empty() ? "切换卷积核失败。" : swapErr);
                    }
                    const int usedCh = std::min(nextSel.channels, impl_->activeRealtimeChannels);
                    impl_->state.realtimeStatus =
                        "运行中: " + nextSel.name + ", " + std::to_string(usedCh) + "ch -> 输出前2路, block " +
                        impl_->state.realtimeBlockSize + ", prefill " + impl_->state.realtimePrefillBlocks;
                    impl_->addLogLocked("已无缝热切换 IR 来源: " + nextSel.name);
                    impl_->logIRSafetyLocked(nextSel.irBank);
                } else {
                    impl_->addLogLocked("已选择 IR 来源: " + displayName(source));
                }
                impl_->state.selectedIRSource = source;
                impl_->state.lastAlertMessage.clear();
                impl_->saveSettingsLocked();
            } catch (const std::exception& e) {
                const std::string msg = e.what();
                impl_->state.selectedIRSource = previous;
                impl_->state.lastAlertMessage = msg;
                impl_->addLogLocked("切换 IR 来源失败（已保留原来源 " + displayName(previous) + "）: " + msg);
                if (outError) *outError = msg;
                impl_->notifyChanged();
                return false;
            }
        } else {
            impl_->state.selectedIRSource = source;
            impl_->state.lastAlertMessage.clear();
            impl_->addLogLocked("已选择 IR 来源: " + displayName(source));
            impl_->saveSettingsLocked();
        }
    }
    impl_->notifyChanged();
    return true;
}

bool AppController::selectSession(const std::string& sessionID, std::string* outError) {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        const std::string previousSessionID = impl_->state.selectedSessionID;
        const bool isRunning = impl_->realtimeEngine && impl_->realtimeEngine->isRunning();

        if (isRunning && impl_->state.selectedIRSource == IRRenderSource::CurrentSession) {
            try {
                const RenderIRSelection nextSel =
                    impl_->loadIRSelectionLocked(IRRenderSource::CurrentSession, sessionID);
                if (std::abs(nextSel.sampleRate - impl_->activeRealtimeSampleRate) >= 1.0) {
                    throw std::runtime_error("所选会话采样率 (" +
                                             std::to_string(static_cast<int>(nextSel.sampleRate)) +
                                             " Hz) 与当前运行采样率 (" +
                                             std::to_string(static_cast<int>(impl_->activeRealtimeSampleRate)) +
                                             " Hz) 不一致，无法无缝切换。");
                }
                double trimDB = 0.0;
                parseDoubleStrict(impl_->state.realtimeOutputTrimDB, trimDB);
                const float gain = static_cast<float>(std::pow(10.0, trimDB / 20.0));
                std::string swapErr;
                if (!impl_->realtimeEngine->updateIRBank(nextSel.irBank.irs, nextSel.channels, gain, &swapErr)) {
                    throw std::runtime_error(swapErr.empty() ? "切换会话卷积核失败。" : swapErr);
                }
                impl_->state.selectedSessionID = sessionID;
                const int usedCh = std::min(nextSel.channels, impl_->activeRealtimeChannels);
                impl_->state.realtimeStatus = "运行中: " + nextSel.name + ", " + std::to_string(usedCh) +
                                              "ch -> 输出前2路, block " + impl_->state.realtimeBlockSize + ", prefill " +
                                              impl_->state.realtimePrefillBlocks;
                impl_->addLogLocked("已热切换 IR 会话: " + nextSel.name);
                impl_->logIRSafetyLocked(nextSel.irBank);
                impl_->saveSettingsLocked();
            } catch (const std::exception& e) {
                const std::string msg = e.what();
                impl_->state.selectedSessionID = previousSessionID;
                impl_->state.lastAlertMessage = msg;
                impl_->addLogLocked("切换会话失败（已保留原会话）: " + msg);
                if (outError) *outError = msg;
                impl_->notifyChanged();
                return false;
            }
        } else {
            impl_->state.selectedSessionID = sessionID;
            impl_->saveSettingsLocked();
        }
    }
    impl_->notifyChanged();
    return true;
}

void AppController::setNewMeasurementSessionName(const std::string& name) {
    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
    impl_->state.newMeasurementSessionName = name;
}

void AppController::setMeasurementParams(const std::string& sampleRate, const std::string& channels,
                                         const std::string& sweepSeconds, const std::string& leadSilenceSeconds,
                                         const std::string& tailSilenceSeconds, const std::string& startFrequency,
                                         const std::string& endFrequency, const std::string& irLength,
                                         const std::string& prePeakSamples, const std::string& sweepLevelDB) {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        impl_->state.sampleRate = sampleRate;
        impl_->state.channels = channels;
        impl_->state.sweepSeconds = sweepSeconds;
        impl_->state.leadSilenceSeconds = leadSilenceSeconds;
        impl_->state.tailSilenceSeconds = tailSilenceSeconds;
        impl_->state.startFrequency = startFrequency;
        impl_->state.endFrequency = endFrequency;
        impl_->state.irLength = irLength;
        impl_->state.prePeakSamples = prePeakSamples;
        impl_->state.sweepLevelDB = sweepLevelDB;
        impl_->updateEstimatedDurationLocked();
        impl_->saveSettingsLocked();
    }
    impl_->notifyChanged();
}

void AppController::setRealtimeAdvancedParams(const std::string& blockSize, const std::string& trimDB,
                                              const std::string& prefillBlocks) {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        impl_->state.realtimeBlockSize = blockSize;
        impl_->state.realtimeOutputTrimDB = trimDB;
        impl_->state.realtimePrefillBlocks = prefillBlocks;
        impl_->saveSettingsLocked();
    }
    impl_->notifyChanged();
}

void AppController::setSourceFilePath(const std::string& path) {
    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
    impl_->state.sourceFilePath = path;
    impl_->notifyChanged();
}

void AppController::setRenderedFilePath(const std::string& path) {
    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
    impl_->state.renderedFilePath = path;
    impl_->notifyChanged();
}

bool AppController::canStartRealtime() const {
    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
    if (impl_->realtimeEngine && impl_->realtimeEngine->isRunning()) return false;
    if (impl_->state.selectedIRSource == IRRenderSource::CurrentSession) {
        return !impl_->state.availableSessions.empty();
    }
    return true;
}

bool AppController::startRealtimeRender(std::string* outError) {
    try {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);

        const AudioDeviceInfo* inDev = impl_->findDeviceInList(impl_->state.inputDevices, impl_->state.realtimeInputUID);
        const AudioDeviceInfo* outDev = impl_->findDeviceInList(impl_->state.outputDevices, impl_->state.realtimeOutputUID);
        if (!inDev || !outDev) {
            throw std::runtime_error("请先选择实时输入和输出设备。");
        }

        const RenderIRSelection selectedIR = impl_->loadIRSelectionLocked(impl_->state.selectedIRSource);
        if (selectedIR.irBank.irs.empty()) {
            throw std::runtime_error("当前 IR 来源没有可用 IR。");
        }

        const int requestedChannels = std::min(selectedIR.channels, inDev->inputChannels);
        if (requestedChannels <= 0) {
            throw std::runtime_error("所选输入设备没有可用输入通道。");
        }

        int blockSize = 0;
        if (!parseIntStrict(impl_->state.realtimeBlockSize, blockSize) || blockSize <= 0 ||
            (blockSize & (blockSize - 1)) != 0) {
            throw std::runtime_error("实时块大小必须是 2 的幂，比如 128/256/512。");
        }
        double outputTrimDB = 0.0;
        if (!parseDoubleStrict(impl_->state.realtimeOutputTrimDB, outputTrimDB)) {
            throw std::runtime_error("实时输出增益参数无效。");
        }
        int prefillBlocks = 0;
        if (!parseIntStrict(impl_->state.realtimePrefillBlocks, prefillBlocks) || prefillBlocks < 2 ||
            prefillBlocks > 32) {
            throw std::runtime_error("预充缓冲块数建议设置在 2 到 32 之间。");
        }

        const double targetRate = selectedIR.sampleRate;
        if (inDev->uid == kVirtualAsioInputUID) {
            const VirtualAsioStatus asioSt = VirtualAsioBridgeReader::probeStatus();
            if (asioSt.hostActive && std::abs(asioSt.sampleRate - targetRate) >= 1.0) {
                impl_->state.realtimeStatus = "Virtual ASIO 采样率不匹配";
                throw std::runtime_error("Virtual ASIO 上游采样率当前为 " +
                                         std::to_string(static_cast<int>(asioSt.sampleRate)) + " Hz，但会话是 " +
                                         std::to_string(static_cast<int>(targetRate)) +
                                         " Hz。请在 Dolby Atmos Renderer / DAW 中匹配采样率。");
            }
        } else if (std::abs(inDev->nominalSampleRate - targetRate) >= 1.0) {
            impl_->state.realtimeStatus = "输入采样率不匹配";
            throw std::runtime_error("实时输入设备采样率是 " + std::to_string(static_cast<int>(inDev->nominalSampleRate)) +
                                     " Hz，但会话是 " + std::to_string(static_cast<int>(targetRate)) +
                                     " Hz。请在 Windows 声音设置里把输入设备调到 " +
                                     std::to_string(static_cast<int>(targetRate)) + " Hz。");
        }
        if (std::abs(outDev->nominalSampleRate - targetRate) >= 1.0) {
            impl_->state.realtimeStatus = "输出采样率不匹配";
            throw std::runtime_error("实时输出设备采样率是 " + std::to_string(static_cast<int>(outDev->nominalSampleRate)) +
                                     " Hz，但会话是 " + std::to_string(static_cast<int>(targetRate)) +
                                     " Hz。请在 Windows 声音设置里把输出设备调到 " +
                                     std::to_string(static_cast<int>(targetRate)) + " Hz。");
        }

        if (impl_->realtimeEngine) {
            impl_->realtimeEngine->stop();
            impl_->realtimeEngine.reset();
        }
        impl_->state.realtimeDiagnostics = RealtimeDiagnostics{};
        const float outputGain = static_cast<float>(std::pow(10.0, outputTrimDB / 20.0));

        impl_->realtimeEngine = std::make_unique<RealTimeBinauralEngine>(
            targetRate, inDev->uid, outDev->uid, requestedChannels, selectedIR.irBank.irs, blockSize, outputGain,
            prefillBlocks, impl_->monitorControls, impl_->headTrackingControls,
            [this](const std::string& msg) { appendLog(msg); },
            [this](const RealtimeDiagnostics& diag) {
                {
                    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
                    impl_->state.realtimeDiagnostics = diag;
                }
                impl_->notifyChanged();
            });

        impl_->realtimeEngine->start();
        impl_->activeRealtimeSampleRate = targetRate;
        impl_->activeRealtimeChannels = requestedChannels;
        impl_->state.realtimeIsRunning = true;
        impl_->state.realtimeStatus = "运行中: " + selectedIR.name + ", " + std::to_string(requestedChannels) +
                                      "ch -> 输出前2路, block " + std::to_string(blockSize) + ", prefill " +
                                      std::to_string(prefillBlocks);
        impl_->state.lastAlertMessage.clear();
        impl_->addLogLocked("实时渲染 IR: " + selectedIR.name);
        impl_->publishHeadTrackingControlsLocked();
        impl_->logIRSafetyLocked(selectedIR.irBank);
        if (requestedChannels < selectedIR.channels) {
            impl_->addLogLocked("输入设备通道数不足，仅使用前 " + std::to_string(requestedChannels) + " 个输入通道。");
        }
        impl_->saveSettingsLocked();
        impl_->notifyChanged();
        return true;
    } catch (const std::exception& e) {
        const std::string msg = e.what();
        {
            std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
            if (impl_->realtimeEngine) {
                impl_->realtimeEngine->stop();
                impl_->realtimeEngine.reset();
            }
            impl_->state.realtimeIsRunning = false;
            if (impl_->state.realtimeStatus.find("采样率") == std::string::npos) {
                impl_->state.realtimeStatus = "启动失败";
            }
            impl_->state.lastAlertMessage = msg;
            impl_->addLogLocked("启动实时渲染失败: " + msg);
        }
        if (outError) *outError = msg;
        impl_->notifyChanged();
        return false;
    }
}

void AppController::stopRealtimeRender() {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        if (impl_->realtimeEngine) {
            impl_->realtimeEngine->stop();
            impl_->realtimeEngine.reset();
        }
        impl_->activeRealtimeSampleRate = 0.0;
        impl_->activeRealtimeChannels = 0;
        impl_->state.realtimeIsRunning = false;
        impl_->state.realtimeStatus = "已停止";
    }
    impl_->notifyChanged();
}

void AppController::generateMeasurementSession() {
    std::string libDir;
    std::string sessionName;
    MeasurementManifest manifest;
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        if (impl_->state.isGeneratingMeasurement || impl_->state.isMeasuring) return;
        try {
            manifest = impl_->buildManifestFromStateLocked();
        } catch (const std::exception& e) {
            impl_->state.measurementStatus = "参数错误";
            impl_->state.lastAlertMessage = e.what();
            impl_->addLogLocked(std::string("生成测量会话失败: ") + e.what());
            impl_->notifyChanged();
            return;
        }
        impl_->state.isGeneratingMeasurement = true;
        impl_->state.measurementProgress = 0.0;
        impl_->state.measurementStatus = "生成测量会话...";
        libDir = impl_->state.sessionLibraryDirectory;
        std::string trimmed = trimWhitespace(impl_->state.newMeasurementSessionName);
        sessionName = trimmed.empty() ? ("session-" + timestampForFilename()) : trimmed;
    }
    impl_->notifyChanged();

    std::lock_guard<std::mutex> tlock(impl_->taskThreadsMutex);
    if (impl_->measurementThread.joinable()) impl_->measurementThread.join();
    impl_->measurementThread = std::thread([this, libDir, sessionName, manifest]() {
        try {
            const fs::path sessionDir = pathFromUtf8(libDir) / utf8ToWide(sessionName);
            const std::string sessionPath = pathToUtf8(sessionDir);
            writeMeasurementSessionFiles(sessionPath, manifest, [this](double p) {
                {
                    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
                    impl_->state.measurementProgress = p;
                    impl_->state.measurementStatus =
                        p < 0.75 ? ("正在生成 " + std::to_string(impl_->state.channels.empty() ? 16 : std::stoi(impl_->state.channels)) +
                                    " 通道测试信号...")
                                 : "正在写入会话文件...";
                }
                impl_->notifyChanged();
            });

            {
                std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
                impl_->state.selectedSessionID = sessionPath;
                impl_->state.measurementProgress = 1.0;
                impl_->state.measurementStatus = "测量会话已生成";
                impl_->state.isGeneratingMeasurement = false;
                char buf[128];
                std::snprintf(buf, sizeof(buf), "已生成测量会话: %s，扫频峰值 %.1f dBFS", sessionPath.c_str(),
                              manifest.resolvedSweepLevelDB());
                impl_->addLogLocked(buf);
            }
            refreshSessions();
        } catch (const std::exception& e) {
            std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
            impl_->state.isGeneratingMeasurement = false;
            impl_->state.measurementStatus = "生成失败";
            impl_->state.lastAlertMessage = e.what();
            impl_->addLogLocked(std::string("生成测量会话失败: ") + e.what());
            impl_->notifyChanged();
        }
    });
}

void AppController::startMeasurement() {
    AudioDeviceInfo inDev;
    AudioDeviceInfo outDev;
    std::string sessionPath;
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        if (impl_->state.isMeasuring || impl_->state.isGeneratingMeasurement) return;
        const AudioDeviceInfo* pIn = impl_->findDeviceInList(impl_->state.inputDevices, impl_->state.measurementInputUID);
        const AudioDeviceInfo* pOut = impl_->findDeviceInList(impl_->state.outputDevices, impl_->state.measurementOutputUID);
        if (!pIn || !pOut) {
            impl_->addLogLocked("请先选择测量输入和输出设备。");
            impl_->state.lastAlertMessage = "请先选择测量输入和输出设备。";
            impl_->notifyChanged();
            return;
        }
        if (pIn->uid == kVirtualAsioInputUID) {
            impl_->addLogLocked("测量录音不支持 Virtual ASIO 桥接输入，请选择物理声卡或麦克风输入设备。");
            impl_->state.lastAlertMessage = "测量录音请选择物理输入设备，不支持 Virtual ASIO。";
            impl_->notifyChanged();
            return;
        }
        inDev = *pIn;
        outDev = *pOut;

        std::string trimmed = trimWhitespace(impl_->state.newMeasurementSessionName);
        if (trimmed.empty()) trimmed = "session-" + timestampForFilename();
        sessionPath = pathToUtf8(pathFromUtf8(impl_->state.sessionLibraryDirectory) / utf8ToWide(trimmed));

        impl_->state.isMeasuring = true;
        impl_->state.measurementProgress = 0.0;
        impl_->state.measurementStatus = "准备测量...";
    }
    impl_->notifyChanged();

    std::lock_guard<std::mutex> tlock(impl_->taskThreadsMutex);
    if (impl_->measurementThread.joinable()) impl_->measurementThread.join();
    impl_->measurementThread = std::thread([this, inDev, outDev, sessionPath]() {
        try {
            const MeasurementManifest manifest = loadManifestFile(sessionPath);
            const AudioFileData stimulus = WaveIO::read(pathToUtf8(pathFromUtf8(sessionPath) / utf8ToWide(manifest.stimulusFilename)));
            const std::vector<float> interleaved = interleaveChannels(stimulus.channels);

            WasapiWaveRecorder recorder(stimulus.sampleRate, 2, inDev.uid);
            WasapiWavePlayer player(interleaved, stimulus.sampleRate, stimulus.channelCount(), outDev.uid);

            recorder.start();
            player.start();
            {
                std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
                impl_->addLogLocked("开始测量: 输出 " + outDev.name + ", 输入 " + inDev.name);
            }
            impl_->notifyChanged();

            while (!player.isFinished() && !impl_->shuttingDown.load()) {
                const double ratio = player.progressRatio();
                {
                    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
                    impl_->state.measurementProgress = std::min(0.82, ratio * 0.82);
                    impl_->state.measurementStatus =
                        "测量播放中 " + std::to_string(static_cast<int>(ratio * 100.0)) + "%";
                }
                impl_->notifyChanged();
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            if (!player.lastError().empty()) {
                throw std::runtime_error(player.lastError());
            }

            if (!impl_->shuttingDown.load()) {
                const int waitMs = static_cast<int>(manifest.tailSilenceSeconds * 1000.0) + 150;
                std::this_thread::sleep_for(std::chrono::milliseconds(std::max(150, waitMs)));
            }
            recorder.stop();
            if (!recorder.lastError().empty()) {
                throw std::runtime_error(recorder.lastError());
            }

            const auto recorded = deinterleaveSamples(recorder.capturedSamples(), 2);
            const std::string recordedPath = pathToUtf8(pathFromUtf8(sessionPath) / utf8ToWide(manifest.recordedFilename));
            WaveIO::writeFloat32(recordedPath, stimulus.sampleRate, recorded);

            {
                std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
                impl_->state.measurementProgress = 0.84;
                impl_->state.measurementStatus = "录音完成，提取 IR...";
            }
            impl_->notifyChanged();

            AudioFileData recordedData;
            recordedData.sampleRate = stimulus.sampleRate;
            recordedData.channels = recorded;

            const ExtractionResult res = extractIRsToDisk(sessionPath, manifest, recordedData, [this](double p) {
                {
                    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
                    impl_->state.measurementProgress = 0.84 + p * 0.16;
                    impl_->state.measurementStatus = "提取 IR " + std::to_string(static_cast<int>(p * 100.0)) + "%";
                }
                impl_->notifyChanged();
            });

            {
                std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
                impl_->state.measurementProgress = 1.0;
                impl_->state.isMeasuring = false;
                if (res.recordingClipped) {
                    impl_->state.measurementStatus = "⚠ 测量完成（检测到录音削波！）";
                    impl_->state.lastAlertMessage = "警告：测量录音发生削波（峰值 >= 0.999），请降低增益后重测！";
                    impl_->addLogLocked("⚠ 警告：测量录音检测到削波，缩放 IR 无法修复前端失真。");
                } else {
                    impl_->state.measurementStatus = "测量完成";
                }
                impl_->addLogLocked("IR 提取完成，保存在 " + pathToUtf8(pathFromUtf8(sessionPath) / L"ir"));
            }
            refreshSessions();
        } catch (const std::exception& e) {
            std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
            impl_->state.isMeasuring = false;
            impl_->state.measurementStatus = "测量失败";
            impl_->state.lastAlertMessage = e.what();
            impl_->addLogLocked(std::string("测量失败: ") + e.what());
            impl_->notifyChanged();
        }
    });
}

void AppController::extractExistingRecording() {
    SessionInfo session;
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        if (impl_->state.isMeasuring || impl_->state.isGeneratingMeasurement) return;
        const SessionInfo* s = impl_->findSelectedSessionLocked();
        if (!s) {
            impl_->addLogLocked("请先选择一个已有会话。");
            impl_->state.lastAlertMessage = "请先选择一个已有会话。";
            impl_->notifyChanged();
            return;
        }
        session = *s;
        impl_->state.isMeasuring = true;
        impl_->state.measurementProgress = 0.0;
        impl_->state.measurementStatus = "重新提取 IR...";
    }
    impl_->notifyChanged();

    std::lock_guard<std::mutex> tlock(impl_->taskThreadsMutex);
    if (impl_->measurementThread.joinable()) impl_->measurementThread.join();
    impl_->measurementThread = std::thread([this, session]() {
        try {
            const std::string recPath =
                pathToUtf8(pathFromUtf8(session.path) / utf8ToWide(session.manifest.recordedFilename));
            const AudioFileData recorded = WaveIO::read(recPath);
            const ExtractionResult res = extractIRsToDisk(session.path, session.manifest, recorded, [this](double p) {
                {
                    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
                    impl_->state.measurementProgress = p;
                    impl_->state.measurementStatus = "重提取 IR " + std::to_string(static_cast<int>(p * 100.0)) + "%";
                }
                impl_->notifyChanged();
            });
            {
                std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
                impl_->state.isMeasuring = false;
                impl_->state.measurementProgress = 1.0;
                if (res.recordingClipped) {
                    impl_->state.measurementStatus = "⚠ IR 重提取完成（原录音含削波！）";
                    impl_->state.lastAlertMessage = "警告：原录音存在削波，提取缩放无法修复失真。";
                    impl_->addLogLocked("⚠ 警告：现有录音检测到削波，提取后 IR 仍受失真影响。");
                } else {
                    impl_->state.measurementStatus = "IR 重提取完成";
                }
                impl_->addLogLocked("已从现有录音重新提取 IR。");
            }
            refreshSessions();
        } catch (const std::exception& e) {
            std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
            impl_->state.isMeasuring = false;
            impl_->state.measurementStatus = "IR 提取失败";
            impl_->state.lastAlertMessage = e.what();
            impl_->addLogLocked(std::string("IR 提取失败: ") + e.what());
            impl_->notifyChanged();
        }
    });
}

bool AppController::canRenderOffline() const {
    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
    if (impl_->state.isRendering) return false;
    if (impl_->state.selectedIRSource == IRRenderSource::CurrentSession) {
        return !impl_->state.availableSessions.empty();
    }
    return true;
}

void AppController::renderBinaural() {
    std::string sourcePath;
    std::string requestedOutPath;
    IRRenderSource irSource;
    RenderIRSelection selectedIR;
    std::string defaultOutPath;
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        if (impl_->state.isRendering) return;
        if (impl_->state.sourceFilePath.empty()) {
            impl_->addLogLocked("请先选择要渲染的源文件。");
            impl_->state.lastAlertMessage = "请先选择要渲染的源文件。";
            impl_->notifyChanged();
            return;
        }
        try {
            selectedIR = impl_->loadIRSelectionLocked(impl_->state.selectedIRSource);
        } catch (const std::exception& e) {
            impl_->addLogLocked(e.what());
            impl_->state.lastAlertMessage = e.what();
            impl_->notifyChanged();
            return;
        }
        sourcePath = impl_->state.sourceFilePath;
        requestedOutPath = impl_->state.renderedFilePath;
        irSource = impl_->state.selectedIRSource;

        const fs::path srcP = pathFromUtf8(sourcePath);
        if (irSource == IRRenderSource::CurrentSession) {
            if (const SessionInfo* s = impl_->findSelectedSessionLocked()) {
                defaultOutPath = pathToUtf8(pathFromUtf8(s->path) / L"binaural_render.wav");
            } else {
                defaultOutPath = pathToUtf8(srcP.parent_path() / L"binaural_render.wav");
            }
        } else {
            defaultOutPath = pathToUtf8(srcP.parent_path() / utf8ToWide(selectedIR.name + "-binaural_render.wav"));
        }

        impl_->state.isRendering = true;
        impl_->state.renderProgress = 0.02;
        impl_->state.renderStatus = "读取源文件...";
    }
    impl_->notifyChanged();

    std::lock_guard<std::mutex> tlock(impl_->taskThreadsMutex);
    if (impl_->offlineThread.joinable()) impl_->offlineThread.join();
    impl_->offlineThread = std::thread([this, sourcePath, requestedOutPath, defaultOutPath, selectedIR]() {
        try {
            AudioFileData source = WaveIO::read(sourcePath);

            if (std::abs(source.sampleRate - selectedIR.sampleRate) >= 1.0) {
                {
                    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
                    impl_->state.renderStatus = "重采样源文件...";
                    impl_->addLogLocked("源文件采样率 (" + std::to_string(static_cast<int>(source.sampleRate)) +
                                        " Hz) 与 IR (" + std::to_string(static_cast<int>(selectedIR.sampleRate)) +
                                        " Hz) 不匹配，已自动线性重采样。");
                }
                impl_->notifyChanged();
                for (auto& ch : source.channels) {
                    ch = DSP::resampleLinear(ch, source.sampleRate, selectedIR.sampleRate);
                }
                source.sampleRate = selectedIR.sampleRate;
            }

            const int usedChannels = std::min(source.channelCount(), static_cast<int>(selectedIR.irBank.irs.size()));
            if (usedChannels <= 0) {
                throw std::runtime_error("源文件没有可用于渲染的声道，或当前会话没有可用 IR。");
            }

            {
                std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
                impl_->state.renderProgress = 0.12;
                impl_->state.renderStatus = "开始卷积...";
                impl_->addLogLocked("准备渲染: 源文件 " + std::to_string(source.channelCount()) + " 声道, 使用 " +
                                    std::to_string(usedChannels) + " 声道, " + std::to_string(source.frameCount()) + " 帧");
                impl_->logIRSafetyLocked(selectedIR.irBank);
            }
            impl_->notifyChanged();

            const auto stereo = DSP::renderBinauralOffline(source, selectedIR.irBank.irs, [this, usedChannels](double p) {
                const int done = static_cast<int>(std::llround(p * usedChannels));
                {
                    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
                    impl_->state.renderProgress = 0.12 + p * 0.80;
                    impl_->state.renderStatus = "卷积中 " + std::to_string(done) + "/" + std::to_string(usedChannels);
                }
                impl_->notifyChanged();
            });

            const std::string outputPath = requestedOutPath.empty() ? defaultOutPath : requestedOutPath;
            {
                std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
                impl_->state.renderProgress = 0.95;
                impl_->state.renderStatus = "写入文件...";
            }
            impl_->notifyChanged();

            WaveIO::writeFloat32(outputPath, source.sampleRate, stereo);

            {
                std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
                impl_->state.renderedFilePath = outputPath;
                impl_->state.renderProgress = 1.0;
                impl_->state.renderStatus = "渲染完成";
                impl_->state.isRendering = false;
                impl_->addLogLocked("已完成双耳渲染: " + outputPath);
            }
            impl_->notifyChanged();
        } catch (const std::exception& e) {
            std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
            impl_->state.isRendering = false;
            impl_->state.renderStatus = "渲染失败";
            impl_->state.lastAlertMessage = e.what();
            impl_->addLogLocked(std::string("双耳渲染失败: ") + e.what());
            impl_->notifyChanged();
        }
    });
}

bool AppController::playRendered(std::string* outError) {
    try {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        if (impl_->state.renderedFilePath.empty()) {
            throw std::runtime_error("请先渲染双耳输出。");
        }
        const AudioDeviceInfo* outDev = impl_->findDeviceInList(impl_->state.outputDevices, impl_->state.realtimeOutputUID);
        if (!outDev) {
            throw std::runtime_error("请先选择主界面输出设备。");
        }
        const AudioFileData rendered = WaveIO::read(impl_->state.renderedFilePath);
        const std::vector<float> interleaved = interleaveChannels(rendered.channels);

        if (impl_->activePlayer) {
            impl_->activePlayer->stop();
            impl_->activePlayer.reset();
        }
        impl_->activePlayer = std::make_unique<WasapiWavePlayer>(interleaved, rendered.sampleRate,
                                                                 rendered.channelCount(), outDev->uid);
        impl_->activePlayer->start();
        impl_->state.isPlayingRendered = true;
        impl_->addLogLocked("开始回放双耳结果: " + impl_->state.renderedFilePath);
        impl_->notifyChanged();
        return true;
    } catch (const std::exception& e) {
        const std::string msg = e.what();
        {
            std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
            impl_->state.lastAlertMessage = msg;
            impl_->addLogLocked("回放失败: " + msg);
        }
        if (outError) *outError = msg;
        impl_->notifyChanged();
        return false;
    }
}

void AppController::stopRenderedPlayback() {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        if (impl_->activePlayer) {
            impl_->activePlayer->stop();
            impl_->activePlayer.reset();
        }
        impl_->state.isPlayingRendered = false;
    }
    impl_->notifyChanged();
}

void AppController::toggleMonitorMute(int channel) {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        if (channel < 0 || static_cast<size_t>(channel) >= impl_->state.monitorChannelMutes.size()) return;
        impl_->state.monitorChannelMutes[static_cast<size_t>(channel)] =
            !impl_->state.monitorChannelMutes[static_cast<size_t>(channel)];
        impl_->publishMonitorControlsLocked();
    }
    impl_->notifyChanged();
}

void AppController::toggleMonitorSolo(int channel) {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        if (channel < 0 || static_cast<size_t>(channel) >= impl_->state.monitorChannelSolos.size()) return;
        impl_->state.monitorChannelSolos[static_cast<size_t>(channel)] =
            !impl_->state.monitorChannelSolos[static_cast<size_t>(channel)];
        impl_->publishMonitorControlsLocked();
    }
    impl_->notifyChanged();
}

void AppController::resetMonitorChannels() {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        std::fill(impl_->state.monitorChannelMutes.begin(), impl_->state.monitorChannelMutes.end(), false);
        std::fill(impl_->state.monitorChannelSolos.begin(), impl_->state.monitorChannelSolos.end(), false);
        impl_->state.monitorMasterMuted = false;
        impl_->state.monitorDimEnabled = false;
        impl_->publishMonitorControlsLocked();
    }
    impl_->notifyChanged();
}

void AppController::applyMonitorSoloGroup(int groupIndex) {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        if (groupIndex < 0 || static_cast<size_t>(groupIndex) >= impl_->state.monitorSoloGroups.size()) return;
        const auto& group = impl_->state.monitorSoloGroups[static_cast<size_t>(groupIndex)];
        if (impl_->state.monitorChannelSolos == group) {
            std::fill(impl_->state.monitorChannelSolos.begin(), impl_->state.monitorChannelSolos.end(), false);
        } else {
            impl_->state.monitorChannelSolos = group;
        }
        impl_->publishMonitorControlsLocked();
    }
    impl_->notifyChanged();
}

bool AppController::monitorSoloGroupIsActive(int groupIndex) const {
    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
    if (groupIndex < 0 || static_cast<size_t>(groupIndex) >= impl_->state.monitorSoloGroups.size()) return false;
    return impl_->state.monitorChannelSolos == impl_->state.monitorSoloGroups[static_cast<size_t>(groupIndex)];
}

void AppController::toggleSoloGroupMembership(int groupIndex, int channel) {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        if (groupIndex < 0 || static_cast<size_t>(groupIndex) >= impl_->state.monitorSoloGroups.size()) return;
        auto& group = impl_->state.monitorSoloGroups[static_cast<size_t>(groupIndex)];
        if (channel < 0 || static_cast<size_t>(channel) >= group.size()) return;
        const bool wasActive = (impl_->state.monitorChannelSolos == group);
        group[static_cast<size_t>(channel)] = !group[static_cast<size_t>(channel)];
        if (wasActive) {
            impl_->state.monitorChannelSolos = group;
            impl_->publishMonitorControlsLocked();
        }
        impl_->saveSettingsLocked();
    }
    impl_->notifyChanged();
}

void AppController::resetSoloGroupsToDefaults() {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        impl_->state.monitorSoloGroups = defaultMonitorSoloGroups();
        impl_->publishMonitorControlsLocked();
        impl_->saveSettingsLocked();
    }
    impl_->notifyChanged();
}

void AppController::setMonitorMasterMuted(bool muted) {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        impl_->state.monitorMasterMuted = muted;
        impl_->publishMonitorControlsLocked();
    }
    impl_->notifyChanged();
}

void AppController::setMonitorDimEnabled(bool enabled) {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        impl_->state.monitorDimEnabled = enabled;
        impl_->publishMonitorControlsLocked();
    }
    impl_->notifyChanged();
}

void AppController::setHeadTrackingEnabled(bool enabled) {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        impl_->state.headTrackingEnabled = enabled;
        impl_->publishHeadTrackingControlsLocked();
        impl_->saveSettingsLocked();
    }
    impl_->notifyChanged();
}

void AppController::setHeadTrackingAngles(const std::string& yaw, const std::string& pitch, const std::string& roll) {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        impl_->state.headTrackingYaw = yaw;
        impl_->state.headTrackingPitch = pitch;
        impl_->state.headTrackingRoll = roll;
        impl_->publishHeadTrackingControlsLocked();
    }
    impl_->notifyChanged();
}

void AppController::zeroHeadTracking() {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        impl_->state.headTrackingYaw = "0";
        impl_->state.headTrackingPitch = "0";
        impl_->state.headTrackingRoll = "0";
        impl_->publishHeadTrackingControlsLocked();
    }
    impl_->notifyChanged();
}

bool AppController::setHeadTrackingOSCPort(const std::string& portText, bool restartIfRunning,
                                          std::string* outError) {
    bool shouldStart = false;
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        impl_->state.headTrackingOSCPort = portText;
        int port = 0;
        const bool valid = parseIntStrict(portText, port) && port >= 1 && port <= 65535;
        if (valid) {
            if (restartIfRunning) {
                impl_->state.headTrackingOSCPort = std::to_string(port);
            }
            impl_->saveSettingsLocked();
            shouldStart = restartIfRunning && impl_->state.headTrackingOSCEnabled;
            if (restartIfRunning && !shouldStart) {
                impl_->addLogLocked("头追 OSC 端口已设置为 UDP " + std::to_string(port) + "。");
            }
        } else if (restartIfRunning) {
            const std::string msg = "OSC 端口必须是 1~65535 之间的整数。";
            impl_->state.lastAlertMessage = msg;
            impl_->addLogLocked(msg);
            if (outError) *outError = msg;
            impl_->notifyChanged();
            return false;
        }
    }
    if (shouldStart) {
        return startHeadTrackingOSC(outError);
    }
    impl_->notifyChanged();
    return true;
}

bool AppController::startHeadTrackingOSC(std::string* outError) {
    try {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        int port = 0;
        if (!parseIntStrict(impl_->state.headTrackingOSCPort, port) || port < 1 || port > 65535) {
            throw std::runtime_error("OSC 端口必须是 1~65535 之间的整数。");
        }
        impl_->state.headTrackingOSCPort = std::to_string(port);
        if (impl_->oscReceiver) {
            impl_->oscReceiver->stop();
            impl_->oscReceiver.reset();
        }
        auto receiver =
            std::make_unique<HeadTrackerOSCReceiver>(static_cast<uint16_t>(port), [this](const HeadTrackerPose& pose) {
            {
                std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
                if (pose.yaw.has_value()) impl_->state.headTrackingYaw = formatDoubleCompact(*pose.yaw, 2);
                if (pose.pitch.has_value()) impl_->state.headTrackingPitch = formatDoubleCompact(*pose.pitch, 2);
                if (pose.roll.has_value()) impl_->state.headTrackingRoll = formatDoubleCompact(*pose.roll, 2);
                impl_->state.headTrackingStatus = "OSC: " + pose.debugSummary;
                impl_->publishHeadTrackingControlsLocked();
            }
            impl_->notifyChanged();
        });
        receiver->start();
        impl_->oscReceiver = std::move(receiver);
        impl_->state.headTrackingOSCEnabled = true;
        impl_->state.headTrackingStatus = "OSC 监听中: UDP " + std::to_string(port);
        impl_->addLogLocked("头追 OSC 已启动: UDP " + std::to_string(port) + "。");
        impl_->saveSettingsLocked();
        impl_->notifyChanged();
        return true;
    } catch (const std::exception& e) {
        const std::string msg = e.what();
        {
            std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
            impl_->oscReceiver.reset();
            impl_->state.headTrackingOSCEnabled = false;
            impl_->state.headTrackingStatus = "OSC 启动失败";
            impl_->state.lastAlertMessage = msg;
            impl_->addLogLocked("头追 OSC 启动失败: " + msg);
            impl_->saveSettingsLocked();
        }
        if (outError) *outError = msg;
        impl_->notifyChanged();
        return false;
    }
}

void AppController::stopHeadTrackingOSC() {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        if (impl_->oscReceiver) {
            impl_->oscReceiver->stop();
            impl_->oscReceiver.reset();
        }
        impl_->state.headTrackingOSCEnabled = false;
        impl_->state.headTrackingStatus = "头追未启动";
        impl_->addLogLocked("头追 OSC 已停止。");
        impl_->saveSettingsLocked();
    }
    impl_->notifyChanged();
}

void AppController::clearAlertMessage() {
    std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
    impl_->state.lastAlertMessage.clear();
    impl_->notifyChanged();
}

void AppController::appendLog(const std::string& message) {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->stateMutex);
        impl_->addLogLocked(message);
    }
    impl_->notifyChanged();
}

}  // namespace ir16
