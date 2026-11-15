// WaveFileIo.h - WAV I/O, session/IR file protocol, manifest & settings JSON.
// Mirrors Sources/WaveIO.swift and Sources/SessionSupport.swift.
// All paths are UTF-8 std::string. All failures throw std::runtime_error with a
// human-readable (UTF-8, mostly Chinese, same wording as macOS) message.
#pragma once

#include "CoreTypes.h"

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace ir16 {

// ---------------------------------------------------------------------------
// UTF-8 helpers (Windows: MultiByteToWideChar / WideCharToMultiByte)
// ---------------------------------------------------------------------------
std::wstring utf8ToWide(const std::string& utf8);
std::string wideToUtf8(const std::wstring& wide);
std::filesystem::path pathFromUtf8(const std::string& utf8);
std::string pathToUtf8(const std::filesystem::path& path);
// Directory containing the running executable (UTF-8).
std::string executableDirectory();

// ---------------------------------------------------------------------------
// WAV
// ---------------------------------------------------------------------------
class WaveIO {
public:
    // RIFF/WAVE: PCM 8/16/24/32, IEEE Float 32/64, WAVE_FORMAT_EXTENSIBLE (0xFFFE) sub-formats.
    // Channels are returned in file order (no speaker-mask reordering).
    static AudioFileData read(const std::string& path);
    // Little-endian IEEE Float32 (format 3, 16-byte fmt chunk). All channels must be equal length.
    static void writeFloat32(const std::string& path, double sampleRate,
                             const std::vector<std::vector<float>>& channels);
    static void writeInterleavedFloat32(const std::string& path, double sampleRate, int channelCount,
                                        const std::vector<float>& interleavedSamples);
};

// ---------------------------------------------------------------------------
// Session & IR helpers
// ---------------------------------------------------------------------------
std::vector<float> interleaveChannels(const std::vector<std::vector<float>>& channels);
std::vector<std::vector<float>> deinterleaveSamples(const std::vector<float>& samples, int channels);
// Truncate or zero-pad to exactly `length` samples.
std::vector<float> padSamples(const std::vector<float>& samples, int length);

// <session>/manifest.json. Missing "sweepLevelDB" -> nullopt (interpreted as 0 dB, as on macOS).
MeasurementManifest loadManifestFile(const std::string& sessionDirPath);
// Pretty-printed, sorted keys (same layout as Swift JSONEncoder.pretty). Creates the directory.
void saveManifestFile(const std::string& sessionDirPath, const MeasurementManifest& manifest);

// Scans a library directory for sub-folders containing a readable manifest.json, sorted by name.
// Missing directory -> empty list (no throw). Unreadable sessions are skipped.
std::vector<SessionInfo> scanSessionLibrary(const std::string& libraryDirPath);

// Reads <session>/ir/ir_ch01.wav ... ir_chNN.wav (left = file ch 0, right = file ch 1).
// *outSampleRate receives the IR files' sample rate (throws if files disagree by > 1 Hz).
std::vector<StereoIR> loadIRBankFiles(const std::string& sessionDirPath, int channels,
                                      double* outSampleRate = nullptr);
// Single global scale: if global peak (all channels, both ears) > 0.25 multiply all by 0.25/peak.
// Never amplifies; preserves inter-channel delay/level and ITD/ILD.
IRBankForRendering prepareIRBankForRendering(const std::vector<StereoIR>& rawIRs);
IRBankForRendering loadIRBankForRendering(const std::string& sessionDirPath, int channels,
                                          double* outSampleRate = nullptr);

// Searches, in order (first folder that contains ir_ch01.wav wins):
//   <override>/BuiltInIR/<Preset>, <override>/<Preset>            (if override non-empty)
//   <exeDir>/Resources/BuiltInIR/<Preset>, <exeDir>/BuiltInIR/<Preset>,
//   <exeDir>/../Resources/BuiltInIR/<Preset>,
//   ancestors of exeDir (up to 5 levels): <dir>/Sources/Resources/BuiltInIR/<Preset>  (dev builds)
// Throws "<name> 尚未安装..." if not installed, "...尚未安装完整。缺少 ir_chNN.wav" if incomplete,
// or on inconsistent sample rates / non-stereo files.
RenderIRSelection loadBuiltInIRBankForRendering(BuiltInIRPreset preset, int channels = 16,
                                                const std::string& resourceRootOverride = "");

// Deconvolves `recorded` (>= 2 channels, ch0 = left ear, ch1 = right ear) section by section,
// finds each channel's peak of |L|+|R|, uses ONE common crop start
// commonIRStart = max(0, earliestPeakIndex - prePeakSamples) for all channels/ears, crops/pads to
// irLength, applies ONE global scale (peak <= 0.25, never amplifies) and writes
// <session>/ir/ir_chNN.wav as stereo Float32. Detects recording clipping (|x| >= 0.999).
// progress: 0..0.75 during deconvolution, 0.75..1.0 while writing (may be nullptr).
// Throws if the recording is too short, mono, or its sample rate differs from the manifest.
ExtractionResult extractIRsToDisk(const std::string& sessionDirPath, const MeasurementManifest& manifest,
                                  const AudioFileData& recorded, std::function<void(double)> progress = nullptr);

// Generates a measurement session (matches ViewModel.generateMeasurementSession):
// creates the directory, writes <stimulusFilename> (channels-channel serial sweeps at
// manifest.resolvedSweepLinearGain()), reference_sweep.wav (mono) and manifest.json.
void writeMeasurementSessionFiles(const std::string& sessionDirPath, const MeasurementManifest& manifest,
                                  std::function<void(double)> progress = nullptr);

// ---------------------------------------------------------------------------
// App settings
// ---------------------------------------------------------------------------
// %USERPROFILE%\Music\16ch IR Renderer\Sessions (falls back to Documents, then the profile dir).
std::string defaultSessionLibraryDirectory();
// %APPDATA%\16ch IR Renderer\settings.json
std::string defaultSettingsFilePath();
// Missing/corrupt file -> defaults (never throws). Empty path -> defaultSettingsFilePath().
// sessionLibraryDirectory is filled with defaultSessionLibraryDirectory() when empty.
AppSettings loadAppSettings(const std::string& path = "");
// Atomic write (temp file + rename). Creates parent directory. Throws std::runtime_error on failure.
void saveAppSettings(const AppSettings& settings, const std::string& path = "");

}  // namespace ir16
