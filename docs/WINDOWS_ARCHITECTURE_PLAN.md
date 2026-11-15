# Windows Port Architecture & Interface Specification

This document defines the exact file ownership, module boundaries, and C++17 header contracts for porting `16ch-ir-renderer` to Windows (`./windows`).

## 1. Toolchain & Environment
- **Repository Root**: `<repo-root>`
- **Compiler**: Visual Studio 2022 Community (`C:\Program Files\Microsoft Visual Studio\2022\Community`, MSVC `14.44.35207`, Windows 11 SDK `10.0.26100.0`)
- **CMake**: `C:\Program Files\CMake\bin\cmake.exe`
- **Standard**: C++17 (`/std:c++17` / `/utf-8` / `UNICODE` / `_UNICODE` / `NOMINMAX`)
- **System Libraries**: `ole32`, `uuid`, `avrt`, `mmdevapi`, `ws2_32`, `d2d1`, `dwrite`, `windowscodecs`, `comctl32`, `comdlg32`, `shell32`, `user32`, `gdi32`, `dwmapi`

## 2. Strict File Ownership (No Overlapping Edits)

### Worker 1: `opus-core` (Claude Opus 5.5 High)
Owns ALL headers in `windows/include/` for Core AND implementation files in `windows/src/core/`:
- `windows/include/CoreTypes.h`
- `windows/include/RealtimeDSP.h`
- `windows/include/DspOffline.h`
- `windows/include/WaveFileIo.h`
- `windows/src/core/RealtimeDSP.cpp`
- `windows/src/core/DspOffline.cpp`
- `windows/src/core/WaveFileIo.cpp`

### Worker 2: `sonnet-audio` (Claude Sonnet 5.5 High)
Owns platform audio & OSC headers and implementation files in `windows/src/platform/`:
- `windows/include/WasapiDeviceCatalog.h`
- `windows/include/RealtimeAudioEngine.h`
- `windows/include/OscReceiver.h`
- `windows/src/platform/WasapiDeviceCatalog.cpp`
- `windows/src/platform/RealtimeAudioEngine.cpp`
- `windows/src/platform/OscReceiver.cpp`

### Worker 3: `sonnet-ui` (Claude Sonnet 5.5 High)
Owns UI & controller headers and implementation files in `windows/src/ui/` + `windows/src/main.cpp`:
- `windows/include/AppController.h`
- `windows/include/MainWindow.h`
- `windows/src/ui/AppController.cpp`
- `windows/src/ui/MainWindow.cpp`
- `windows/src/main.cpp`

### Worker 4: `opus-verifier` (Claude Opus 5.5 High)
Owns CMake build, automated verification test suite, integration, and packaging:
- `windows/CMakeLists.txt`
- `windows/tests/VerificationTests.cpp`
- `scripts/package-windows.ps1`

---

## 3. Exact Header Contracts (`namespace ir16`)

### 3.1 `windows/include/CoreTypes.h` (`opus-core`)
Must define under `namespace ir16`:
- `struct AudioDeviceInfo`:
  - `std::string id;` (same as `uid` on Windows WASAPI endpoint ID)
  - `std::string uid;`
  - `std::string name;`
  - `int inputChannels = 0;`
  - `int outputChannels = 0;`
  - `double nominalSampleRate = 48000.0;`
  - `std::string displayName() const;` -> `name + " [in " + inputChannels + " / out " + outputChannels + " @ " + int(nominalSampleRate) + " Hz]"`
- `enum class IRRenderSource { CurrentSession = 0, AppleMusic = 1, DolbyRenderer = 2 };`
  - Helper functions: `std::string toString(IRRenderSource)`, `std::string displayName(IRRenderSource)`, `IRRenderSource irSourceFromString(const std::string&)`
- `enum class BuiltInIRPreset { AppleMusic, DolbyRenderer };`
  - Helper functions: `std::string folderName(BuiltInIRPreset)`, `std::string displayName(BuiltInIRPreset)`
- `struct MeasurementManifest`:
  - `int channels = 16;`
  - `double sampleRate = 48000.0;`
  - `double sweepSeconds = 1.0;`
  - `double leadSilenceSeconds = 0.10;`
  - `double tailSilenceSeconds = 0.20;`
  - `double startFrequency = 20.0;`
  - `double endFrequency = 22000.0;`
  - `int irLength = 4096;`
  - `int prePeakSamples = 128;`
  - `std::optional<double> sweepLevelDB = -18.0;`
  - `std::string stimulusFilename = "stimulus_16ch.wav";`
  - `std::string recordedFilename = "recorded_stereo.wav";`
  - Computed helpers matching `Models.swift`: `int sectionFrames() const`, `int leadFrames() const`, `int sweepFrames() const`, `int tailFrames() const`, `double resolvedSweepLevelDB() const`, `float resolvedSweepLinearGain() const`, `float convolutionCompensationGain() const`.
- `struct SessionInfo`:
  - `std::string path;` (directory path)
  - `std::string name;` (folder name)
  - `MeasurementManifest manifest;`
  - `std::string displayName() const;`
- `struct AudioFileData`:
  - `double sampleRate = 48000.0;`
  - `std::vector<std::vector<float>> channels;`
  - `int channelCount() const;`
  - `int frameCount() const;`
- `struct StereoIR`:
  - `std::vector<float> left;`
  - `std::vector<float> right;`
- `struct IRBankForRendering`:
  - `std::vector<StereoIR> irs;`
  - `float originalPeak = 0.0f;`
  - `float appliedScale = 1.0f;`
- `struct RenderIRSelection`:
  - `std::string name;`
  - `int channels = 16;`
  - `double sampleRate = 48000.0;`
  - `IRBankForRendering irBank;`
- `struct SpeakerDirection`:
  - `int channel = 0;`
  - `std::string name;`
  - `double azimuth = 0.0;`
  - `double elevation = 0.0;`
  - `bool participatesInHeadTracking = true;`
  - `static std::vector<SpeakerDirection> defaultStudio916();` (exact 16 speakers from `Models.swift`)
- `struct HeadTrackingState`:
  - `bool enabled = false;`
  - `double yaw = 0.0;`
  - `double pitch = 0.0;`
  - `double roll = 0.0;`
  - `std::vector<SpeakerDirection> layout = SpeakerDirection::defaultStudio916();`
- `class HeadTrackingControls` (thread-safe `std::mutex` wrapper with `void update(const HeadTrackingState&)` and `HeadTrackingState snapshot() const`)
- `struct AudioMonitorState`:
  - `std::vector<bool> channelMutes;` (size 16, false)
  - `std::vector<bool> channelSolos;` (size 16, false)
  - `bool masterMuted = false;`
  - `bool dimEnabled = false;`
  - `static AudioMonitorState defaults(int channelCount = 16);`
- `class AudioMonitorControls` (thread-safe `std::mutex` wrapper with `void update(const AudioMonitorState&)` and `AudioMonitorState snapshot() const`)
- `struct RealtimeDiagnostics`:
  - `uint64_t inputCallbackCount = 0;`
  - `uint64_t outputCallbackCount = 0;`
  - `uint64_t renderedBlockCount = 0;`
  - `uint64_t outputUnderrunCount = 0;`
  - `int queueFramesAvailable = 0;`
  - `bool isOutputPrimed = false;`
  - `int pendingInputFrames = 0;`
  - `int lastInputFrames = 0;`
  - `int lastOutputFrames = 0;`
  - `float inputPeak = 0.0f;`
  - `float outputPeak = 0.0f;`
  - `std::vector<float> inputChannelPeaks = std::vector<float>(16, 0.0f);`
  - `std::vector<float> outputChannelPeaks = std::vector<float>(2, 0.0f);`
- `struct ExtractionResult`:
  - `bool recordingClipped = false;`
  - `float recordingPeak = 0.0f;`
  - `float extractedGlobalPeak = 0.0f;`
  - `float appliedScale = 1.0f;`
  - `int commonIRStart = 0;`
- `struct AppSettings`:
  - `std::string sessionLibraryDirectory;`
  - `std::string selectedSessionID;`
  - `std::string realtimeInputUID;`
  - `std::string realtimeOutputUID;`
  - `std::string measurementInputUID;`
  - `std::string measurementOutputUID;`
  - `std::string selectedIRSourceRaw = "currentSession";`
  - `bool headTrackingEnabled = false;`
  - `bool headTrackingOSCEnabled = false;`
  - `int realtimeBlockSize = 512;`
  - `double realtimeOutputTrimDB = 0.0;`
  - `int realtimePrefillBlocks = 4;`
  - `double sweepLevelDB = -18.0;`
  - `int irLength = 4096;`
  - `int prePeakSamples = 128;`
  - `std::vector<std::vector<bool>> monitorSoloGroups;` (3 groups x 16 channels)

### 3.2 `windows/include/RealtimeDSP.h` (`opus-core`)
Exact same C ABI as `Sources/RealtimeDSP/include/RealtimeDSP.h`:
- `RTConvolver *RTConvolverCreate(...)`
- `void RTConvolverDestroy(RTConvolver *convolver)`
- `bool RTConvolverProcess(...)`
Implemented in `windows/src/core/RealtimeDSP.cpp` with a self-contained pure C++17 Radix-2 Cooley-Tukey FFT (no Apple Accelerate dependency).

### 3.3 `windows/include/DspOffline.h` (`opus-core`)
Under `namespace ir16`:
- `class FFTPlan` & `struct ComplexSpectrum`
- `namespace DSP`:
  - `std::vector<float> makeLogSweep(double sampleRate, double seconds, double startFrequency, double endFrequency);`
  - `std::vector<float> makeInverseSweep(const std::vector<float>& sweep, double sampleRate, double startFrequency, double endFrequency);`
  - `std::vector<float> normalize(const std::vector<float>& samples, float peak = 0.98f);`
  - `std::vector<float> convolve(const std::vector<float>& signal, const std::vector<float>& kernel);`
  - `int argMaxMagnitude(const std::vector<float>& left, const std::vector<float>& right, int lowerBound, int upperBound);`
  - `std::vector<float> resampleLinear(const std::vector<float>& input, double sourceRate, double targetRate);`
- `class PartitionedStereoConvolver` (C++ RAII wrapper over `RTConvolver*`, with `std::vector<float> process(const std::vector<float>& interleavedInput, int frames)` and `void processInPlace(const float* interleavedInput, int frames, float* interleavedOutput)`)
- `class HeadTrackedSpeakerRemapper`:
  - `explicit HeadTrackedSpeakerRemapper(int inputChannels);`
  - `std::vector<float> process(const std::vector<float>& block, const HeadTrackingState& state);`
  - `void process(const float* inputBlock, float* outputBlock, int frames, const HeadTrackingState& state);`

### 3.4 `windows/include/WaveFileIo.h` (`opus-core`)
Under `namespace ir16`:
- `class WaveIO`:
  - `static AudioFileData read(const std::string& path);`
  - `static void writeFloat32(const std::string& path, double sampleRate, const std::vector<std::vector<float>>& channels);`
  - `static void writeInterleavedFloat32(const std::string& path, double sampleRate, int channelCount, const std::vector<float>& interleavedSamples);`
- Session & IR functions:
  - `std::vector<float> interleaveChannels(const std::vector<std::vector<float>>& channels);`
  - `std::vector<std::vector<float>> deinterleaveSamples(const std::vector<float>& samples, int channels);`
  - `std::vector<float> padSamples(const std::vector<float>& samples, int length);`
  - `MeasurementManifest loadManifestFile(const std::string& sessionDirPath);`
  - `void saveManifestFile(const std::string& sessionDirPath, const MeasurementManifest& manifest);`
  - `std::vector<StereoIR> loadIRBankFiles(const std::string& sessionDirPath, int channels, double* outSampleRate = nullptr);`
  - `IRBankForRendering prepareIRBankForRendering(const std::vector<StereoIR>& rawIRs);`
  - `IRBankForRendering loadIRBankForRendering(const std::string& sessionDirPath, int channels, double* outSampleRate = nullptr);`
  - `RenderIRSelection loadBuiltInIRBankForRendering(BuiltInIRPreset preset, int channels = 16, const std::string& resourceRootOverride = "");`
  - `ExtractionResult extractIRsToDisk(const std::string& sessionDirPath, const MeasurementManifest& manifest, const AudioFileData& recorded, std::function<void(double)> progress = nullptr);`
  - `std::string defaultSessionLibraryDirectory();`
  - `std::string defaultSettingsFilePath();`
  - `AppSettings loadAppSettings(const std::string& path = "");`
  - `void saveAppSettings(const AppSettings& settings, const std::string& path = "");`

### 3.5 `windows/include/WasapiDeviceCatalog.h` (`sonnet-audio`)
Under `namespace ir16`:
- `class WasapiDeviceCatalog`:
  - `static std::vector<AudioDeviceInfo> listDevices();` (Enumerates active capture & render endpoints via WASAPI `IMMDeviceEnumerator`, queries friendly name, endpoint ID string as `uid`, max/mix channel count, and nominal sample rate).

### 3.6 `windows/include/RealtimeAudioEngine.h` (`sonnet-audio`)
Under `namespace ir16`:
- `class WasapiWavePlayer`:
  - Plays multi-channel or stereo interleaved `float` samples to a target `deviceUID` at `sampleRate` (used by Measurement stimulus playback and Offline render playback).
  - `WasapiWavePlayer(std::vector<float> interleavedSamples, double sampleRate, int channels, std::string deviceUID);`
  - `void start();`
  - `void stop();`
  - `bool isFinished() const;`
  - `double progressRatio() const;`
- `class WasapiWaveRecorder`:
  - Captures stereo (or N-channel) float samples from a target `deviceUID` at `sampleRate`.
  - `WasapiWaveRecorder(double sampleRate, int channels, std::string deviceUID);`
  - `void start();`
  - `void stop();`
  - `std::vector<float> capturedSamples() const;`
- `class RealTimeBinauralEngine`:
  - Manages WASAPI capture from `inputDeviceUID` (up to 16 channels) + WASAPI render to `outputDeviceUID` (first 2 channels, stereo), block assembly (`blockSize`), Solo/Mute/Dim/Master controls, `HeadTrackedSpeakerRemapper`, `PartitionedStereoConvolver`, prefill (`prefillBlocks`), and **hot-swapping IR banks (`updateIRBank`) with brief crossfade and zero audio interruption**.
  - Constructor:
    ```cpp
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
        std::function<void(const RealtimeDiagnostics&)> diagnosticsCallback
    );
    ```
  - `void start();`
  - `void stop();`
  - `bool isRunning() const;`
  - `bool updateIRBank(const std::vector<StereoIR>& newIRBank, int newActiveChannels, float outputGain, std::string* outError = nullptr);` (Builds a new `PartitionedStereoConvolver` off the audio thread, then atomically swaps it in and crossfades 1 block so switching IR sources while running is seamless and click-free).

### 3.7 `windows/include/OscReceiver.h` (`sonnet-audio`)
Under `namespace ir16`:
- `struct HeadTrackerPose`:
  - `std::optional<double> yaw;`
  - `std::optional<double> pitch;`
  - `std::optional<double> roll;`
  - `std::string address;`
  - `std::string debugSummary;`
- `class HeadTrackerOSCReceiver`:
  - `using Handler = std::function<void(const HeadTrackerPose&)>;`
  - `HeadTrackerOSCReceiver(uint16_t port = 8000, Handler handler = nullptr);`
  - `~HeadTrackerOSCReceiver();`
  - `void start();` (throws `std::runtime_error` if UDP bind fails)
  - `void stop();`
  - `bool isRunning() const;`
  - `static std::optional<HeadTrackerPose> parsePose(const uint8_t* data, size_t length);` (exposed as static method for unit testing!)

### 3.8 `windows/include/AppController.h` (`sonnet-ui`)
Under `namespace ir16`:
- Thread-safe application state & command controller matching all features of `ViewModel.swift` plus Windows enhancements:
  - Device loading, session scanning, IR source selection with hot-swap & rollback on missing built-in IR (preserving active playback and reverting `selectedIRSource` if loading fails).
  - Allowing built-in IR playback/offline render even when `availableSessions` is empty.
  - Measurement session generation, measurement playback+recording with clipping detection warning, and re-extraction.
  - Offline binaural rendering with sample rate validation (and optional resampling or clear error message) and playback.
  - Solo/Mute per channel, Reset Channels, Master Mute/Dim, Solo Groups A/B/C and membership editing.
  - Head tracking enable/disable, OSC start/stop, manual Yaw/Pitch/Roll editing, Zero button.
  - Automatic persistence via `loadAppSettings` / `saveAppSettings`.

### 3.9 `windows/include/MainWindow.h` (`sonnet-ui`)
Under `namespace ir16`:
- Native Win32 + Direct2D + DirectWrite GUI with:
  - Main window (`980x740` min size) with scrollable vertical layout of 5 collapsible equal-width cards:
    1. **实时渲染 (Realtime Rendering)**: IR library path + Choose Dir + Refresh + IR Test button + Global Settings button; Segmented IR Source picker (`当前IR会话`, `Apple Music参考IR`, `Dolby Renderer参考IR`); Session dropdown; Input/Output driver dropdowns; Block field + Status label; Start/Stop buttons; Route hint.
    2. **输入 / 输出检测 (Audio Monitor)**: 4 rows × 5 columns `Top View / 9.1.6` grid (`L . C . R` / `Lw Ltf LFE Rtf Rw` / `Ls Ltm . Rtm Rs` / `Lrs Ltr [Reset Channels] Rtr Rrs`), each tile with vertical meter, channel number & name, dB value (no duplicate `dB` suffix), `S` (yellow when active) and `M` (red when active) buttons; right panel with status, stereo `L`/`R` vertical meters, `Master <val>`, `Mute` & `Dim` toggles, `Solo Groups` `A` `B` `C` buttons and `设置...` button. (No "Mute All" button, per spec).
    3. **头部追踪 / 声场旋转 (Head Tracking)**: Left `500x300` interactive 3D viewport rendering the 3D semi-transparent room box + wireframe edges + 3D head (sphere head, box jaw, cylinder neck, orange cone nose, spheres+torus ears) locked at the room center rotating with `(yaw, pitch, roll)` and mouse-drag camera orbit; Right panel with Enable toggle, Start/Stop OSC 8000 button, Zero button, `默认布局: 9.1.6 Mixing Room`, status text, and collapsible `手动 / OSC 调试` (`Yaw`, `Pitch`, `Roll` input fields).
    4. **离线渲染 (Offline Rendering)** (default collapsed): Source path + Choose Source button, Render Out path, Render Binaural + Play Rendered buttons, Progress bar + Status text.
    5. **日志 (Log)** (default collapsed): Monospaced log view.
  - 3 independent popup windows:
    - **IR 测量 (`MeasurementWindow`)**
    - **Solo Group 设置 (`SoloGroupWindow`)**
    - **全局设置 (`GlobalSettingsWindow`)**
