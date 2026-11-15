// VerificationTests.cpp - Automated verification suite for Windows port of 16ch IR Renderer.
// Covers all verification items in docs/WINDOWS_REQUIREMENTS.md.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "AppController.h"
#include "AsioAbi.h"
#include "CoreTypes.h"
#include "DspOffline.h"
#include "OscReceiver.h"
#include "VirtualAsioBridge.h"
#include "WasapiDeviceCatalog.h"
#include "WaveFileIo.h"

#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace ir16;

namespace {

#define CHECK(cond, msg)                                                                                          \
    do {                                                                                                          \
        if (!(cond)) {                                                                                            \
            std::ostringstream _oss;                                                                              \
            _oss << "FAILED [" << __FUNCTION__ << ":" << __LINE__ << "] " << (msg);                               \
            throw std::runtime_error(_oss.str());                                                                 \
        }                                                                                                         \
    } while (0)

fs::path tempRoot() {
#ifdef IR16_TEST_TEMP_ROOT
    return fs::path(IR16_TEST_TEMP_ROOT);
#else
    return fs::temp_directory_path() / "ir16_verification_tests";
#endif
}

void writeU32BE(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
}

void writeU64BE(std::vector<uint8_t>& buf, uint64_t v) {
    writeU32BE(buf, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
    writeU32BE(buf, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
}

void writePaddedOscString(std::vector<uint8_t>& buf, const std::string& s) {
    for (char c : s) buf.push_back(static_cast<uint8_t>(c));
    buf.push_back(0);
    while (buf.size() % 4 != 0) buf.push_back(0);
}

void testSynthetic16chRealtimeConvolution() {
    std::cout << "[Test 1] Synthetic 16ch IR mapping, ITD/ILD, cross-block tail, zero-input noise..." << std::endl;
    constexpr int kChannels = 16;
    constexpr int kBlockSize = 512;
    constexpr int kIRLength = 1600;  // spans 4 blocks (ceil(1600/512) = 4)

    std::vector<StereoIR> irBank(kChannels);
    std::vector<int> delays(kChannels);
    std::vector<float> gainL(kChannels);
    std::vector<float> gainR(kChannels);

    for (int ch = 0; ch < kChannels; ++ch) {
        irBank[ch].left.assign(kIRLength, 0.0f);
        irBank[ch].right.assign(kIRLength, 0.0f);
        delays[ch] = 10 + ch * 95;  // ch 15 is at sample 1435 (block 2!)
        gainL[ch] = 0.20f * (1.0f + 0.05f * static_cast<float>(ch));
        gainR[ch] = 0.05f + 0.01f * static_cast<float>(15 - ch);
        irBank[ch].left[delays[ch]] = gainL[ch];
        // Also offset right ear by +3 samples (ITD!)
        irBank[ch].right[delays[ch] + 3] = gainR[ch];
    }

    // 1. Zero input -> exact zero output across multiple blocks
    {
        PartitionedStereoConvolver conv(irBank, kChannels, kBlockSize, 1.0f);
        std::vector<float> zeroIn(kBlockSize * kChannels, 0.0f);
        for (int b = 0; b < 5; ++b) {
            auto out = conv.process(zeroIn, kBlockSize);
            CHECK(DSP::peakMagnitude(out) == 0.0f, "Zero input must produce exact zero output");
        }
    }

    // 2. Per-channel impulse verification across 4 blocks (2048 frames)
    for (int ch = 0; ch < kChannels; ++ch) {
        PartitionedStereoConvolver conv(irBank, kChannels, kBlockSize, 1.0f);
        std::vector<float> fullOutL;
        std::vector<float> fullOutR;

        for (int blk = 0; blk < 4; ++blk) {
            std::vector<float> in(kBlockSize * kChannels, 0.0f);
            if (blk == 0) {
                in[ch] = 1.0f;  // unit impulse at frame 0 of channel `ch`
            }
            const auto out = conv.process(in, kBlockSize);
            for (int f = 0; f < kBlockSize; ++f) {
                fullOutL.push_back(out[f * 2]);
                fullOutR.push_back(out[f * 2 + 1]);
            }
        }

        const int expectedL = delays[ch];
        const int expectedR = delays[ch] + 3;
        CHECK(std::abs(fullOutL[expectedL] - gainL[ch]) < 1e-5f,
              "Channel left IR amplitude/delay mismatch at ch=" + std::to_string(ch));
        CHECK(std::abs(fullOutR[expectedR] - gainR[ch]) < 1e-5f,
              "Channel right IR amplitude/delay mismatch at ch=" + std::to_string(ch));

        // Ensure no leakage at other indices
        float maxSpurious = 0.0f;
        for (size_t i = 0; i < fullOutL.size(); ++i) {
            if (static_cast<int>(i) != expectedL) maxSpurious = std::max(maxSpurious, std::abs(fullOutL[i]));
            if (static_cast<int>(i) != expectedR) maxSpurious = std::max(maxSpurious, std::abs(fullOutR[i]));
        }
        CHECK(maxSpurious < 1e-5f, "Spurious cross-talk/noise detected in impulse test");
    }
}

void testMeasurementAndDeconvolution() {
    std::cout << "[Test 2] Measurement stimulus (-18 dBFS), deconvolution ITD/ILD preservation, clipping..."
              << std::endl;
    const fs::path sessionDir = tempRoot() / "meas_session";
    std::error_code ec;
    fs::remove_all(sessionDir, ec);

    MeasurementManifest m;
    m.channels = 4;  // test 4ch serial sweep for fast exact verification
    m.sampleRate = 48000.0;
    m.sweepSeconds = 0.5;
    m.leadSilenceSeconds = 0.05;
    m.tailSilenceSeconds = 0.15;
    m.startFrequency = 20.0;
    m.endFrequency = 22000.0;
    m.irLength = 4096;
    m.prePeakSamples = 128;
    m.sweepLevelDB = -18.0;
    m.stimulusFilename = "stimulus_4ch.wav";
    m.recordedFilename = "recorded_stereo.wav";

    writeMeasurementSessionFiles(pathToUtf8(sessionDir), m);

    const AudioFileData stim = WaveIO::read(pathToUtf8(sessionDir / "stimulus_4ch.wav"));
    CHECK(stim.channelCount() == 4, "Stimulus channel count mismatch");
    const float expectedStimPeak = static_cast<float>(std::pow(10.0, -18.0 / 20.0));
    const float stimPeak = DSP::peakMagnitude(stim.channels[0]);
    CHECK(std::abs(stimPeak - expectedStimPeak) < 1e-3f, "Stimulus peak must match -18 dBFS");

    // Simulate acoustic room/binaural response with known delays and L/R ratios:
    // Ch 0: delay 40, L = 0.40, R = 0.10
    // Ch 1: delay 120, L = 0.15, R = 0.45
    // Ch 2: delay 75, L = 0.30, R = 0.30
    // Ch 3: delay 95, L = 0.25, R = 0.05
    const int simDelays[4] = {40, 120, 75, 95};
    const float simL[4] = {0.40f, 0.15f, 0.30f, 0.25f};
    const float simR[4] = {0.10f, 0.45f, 0.30f, 0.05f};

    const int totalRecFrames = stim.frameCount() + 500;
    AudioFileData rec;
    rec.sampleRate = 48000.0;
    rec.channels.assign(2, std::vector<float>(totalRecFrames, 0.0f));

    for (int ch = 0; ch < 4; ++ch) {
        const int d = simDelays[ch];
        for (int f = 0; f < stim.frameCount(); ++f) {
            const float s = stim.channels[ch][f];
            if (s != 0.0f && f + d < totalRecFrames) {
                rec.channels[0][f + d] += s * simL[ch];
                rec.channels[1][f + d] += s * simR[ch];
            }
        }
    }

    const ExtractionResult res = extractIRsToDisk(pathToUtf8(sessionDir), m, rec);
    CHECK(!res.recordingClipped, "Clean recording should not flag clipping");
    CHECK(res.appliedScale <= 1.0f, "Extraction must never amplify");

    double outRate = 0.0;
    const auto extracted = loadIRBankFiles(pathToUtf8(sessionDir), 4, &outRate);
    CHECK(std::abs(outRate - 48000.0) < 1.0, "Extracted IR sample rate mismatch");

    int peakIdx[4] = {0};
    float peakValL[4] = {0.0f};
    float peakValR[4] = {0.0f};
    for (int ch = 0; ch < 4; ++ch) {
        peakIdx[ch] = DSP::argMaxMagnitude(extracted[ch].left, extracted[ch].right, 0, m.irLength);
        peakValL[ch] = std::abs(extracted[ch].left[peakIdx[ch]]);
        peakValR[ch] = std::abs(extracted[ch].right[peakIdx[ch]]);
        CHECK(peakValL[ch] <= 0.2501f && peakValR[ch] <= 0.2501f, "Saved IR peak must be <= 0.25");
    }

    // Relative inter-channel delays must be preserved!
    CHECK(peakIdx[1] - peakIdx[0] == (simDelays[1] - simDelays[0]),
          "Relative inter-channel delay (ch1 - ch0) not preserved");
    CHECK(peakIdx[2] - peakIdx[0] == (simDelays[2] - simDelays[0]),
          "Relative inter-channel delay (ch2 - ch0) not preserved");

    // Relative L/R ratios must be preserved!
    const float ratio0 = peakValL[0] / peakValR[0];
    const float ratio1 = peakValL[1] / peakValR[1];
    CHECK(std::abs(ratio0 - (simL[0] / simR[0])) < 0.05f, "Ch 0 ILD ratio not preserved");
    CHECK(std::abs(ratio1 - (simL[1] / simR[1])) < 0.05f, "Ch 1 ILD ratio not preserved");

    // Verify recording clipping detection
    rec.channels[0][100] = 1.0f;
    const ExtractionResult clippedRes = extractIRsToDisk(pathToUtf8(sessionDir), m, rec);
    CHECK(clippedRes.recordingClipped, "Clipped recording (>= 0.999) must be detected");
}

void testRealtimeVsOfflineConsistency() {
    std::cout << "[Test 3] Realtime partitioned convolver vs Offline FFT convolution consistency..." << std::endl;
    constexpr int kChannels = 16;
    constexpr int kBlockSize = 512;
    constexpr int kInputFrames = 1536;  // 3 blocks
    constexpr int kIRLen = 1024;

    std::vector<StereoIR> irBank(kChannels);
    for (int ch = 0; ch < kChannels; ++ch) {
        irBank[ch].left.assign(kIRLen, 0.0f);
        irBank[ch].right.assign(kIRLen, 0.0f);
        irBank[ch].left[20 + ch * 17] = 0.08f;
        irBank[ch].left[400 + ch * 11] = -0.03f;
        irBank[ch].right[24 + ch * 19] = 0.06f;
        irBank[ch].right[500 + ch * 7] = 0.025f;
    }

    AudioFileData source;
    source.sampleRate = 48000.0;
    source.channels.assign(kChannels, std::vector<float>(kInputFrames, 0.0f));
    for (int ch = 0; ch < kChannels; ++ch) {
        for (int f = 0; f < kInputFrames; ++f) {
            source.channels[ch][f] = 0.15f * std::sin(0.03f * static_cast<float>((ch + 1) * f));
        }
    }

    // Realtime convolver over 5 blocks (3 signal + 2 zero-padded tail blocks)
    PartitionedStereoConvolver rt(irBank, kChannels, kBlockSize, 1.0f);
    const std::vector<float> interleaved = interleaveChannels(source.channels);
    std::vector<float> rtL, rtR;
    for (int blk = 0; blk < 5; ++blk) {
        std::vector<float> chunk(kBlockSize * kChannels, 0.0f);
        if (blk < 3) {
            std::memcpy(chunk.data(), interleaved.data() + blk * kBlockSize * kChannels,
                        kBlockSize * kChannels * sizeof(float));
        }
        const auto out = rt.process(chunk, kBlockSize);
        for (int f = 0; f < kBlockSize; ++f) {
            rtL.push_back(out[f * 2]);
            rtR.push_back(out[f * 2 + 1]);
        }
    }

    // Offline render (normalizes peak to 0.98)
    const auto offStereo = DSP::renderBinauralOffline(source, irBank);
    CHECK(offStereo.size() == 2, "Offline render must output stereo");
    CHECK(static_cast<int>(offStereo[0].size()) == kInputFrames + kIRLen - 1, "Offline tail length mismatch");

    const float rtPeak = std::max(DSP::peakMagnitude(rtL), DSP::peakMagnitude(rtR));
    const float offPeak = std::max(DSP::peakMagnitude(offStereo[0]), DSP::peakMagnitude(offStereo[1]));
    CHECK(rtPeak > 0.0f && std::abs(offPeak - 0.98f) < 1e-4f, "Offline peak must be normalized to 0.98");

    const float ratio = offPeak / rtPeak;
    float maxDiff = 0.0f;
    for (size_t i = 0; i < offStereo[0].size(); ++i) {
        maxDiff = std::max(maxDiff, std::abs(rtL[i] * ratio - offStereo[0][i]));
        maxDiff = std::max(maxDiff, std::abs(rtR[i] * ratio - offStereo[1][i]));
    }
    CHECK(maxDiff < 1e-4f, "Realtime and Offline normalized waveforms diverged: maxDiff=" + std::to_string(maxDiff));
}

void testHeadTrackingAndOSC() {
    std::cout << "[Test 4] 9.1.6 discrete head-tracking remapper & big-endian OSC parser..." << std::endl;
    HeadTrackedSpeakerRemapper remapper(16);

    // 1. Disabled -> identity
    HeadTrackingState st;
    st.enabled = false;
    std::vector<float> testBlock(16, 0.0f);
    testBlock[2] = 0.7f;  // C
    testBlock[3] = 0.5f;  // LFE
    auto outDisabled = remapper.process(testBlock, st);
    CHECK(std::abs(outDisabled[2] - 0.7f) < 1e-6f && std::abs(outDisabled[3] - 0.5f) < 1e-6f,
          "Disabled head tracking must pass through unchanged");

    // 2. Stationary enabled (0,0,0) -> identity
    st.enabled = true;
    const auto idMat = remapper.targetMatrix(st);
    for (int r = 0; r < 16; ++r) {
        for (int c = 0; c < 16; ++c) {
            const float expected = (r == c) ? 1.0f : 0.0f;
            CHECK(std::abs(idMat[r * 16 + c] - expected) < 1e-4f, "0/0/0 target matrix must be identity");
        }
    }

    // 3. Yaw +30 degrees (user turns head right 30 deg -> C (0 deg) rotates to -30 deg = L!)
    st.yaw = 30.0;
    const auto rotMat = remapper.targetMatrix(st);
    // Row 2 (source C) should hit column 0 (L at -30 deg) with weight ~1.0!
    CHECK(rotMat[2 * 16 + 0] > 0.99f, "Yaw +30 deg must remap C (0 deg) directly onto L (-30 deg)");
    // Row 3 (LFE) must strictly pass through to col 3
    CHECK(std::abs(rotMat[3 * 16 + 3] - 1.0f) < 1e-6f, "LFE must not participate in head tracking");

    // 4. Smoothing converges smoothly over blocks
    std::vector<float> prevOut = remapper.process(testBlock, st);
    CHECK(prevOut[0] > 0.0f && prevOut[0] < 0.5f, "First block should be smoothly interpolated (0.18 coeff)");
    for (int i = 0; i < 40; ++i) {
        prevOut = remapper.process(testBlock, st);
    }
    CHECK(std::abs(prevOut[0] - 0.7f) < 1e-2f, "Smoothed remapper should converge to L");

    // 5. OSC packet parsing (/ypr ,fff big-endian)
    std::vector<uint8_t> pkt;
    writePaddedOscString(pkt, "/ypr");
    writePaddedOscString(pkt, ",fff");
    auto pushFloatBE = [&](float f) {
        uint32_t bits = 0;
        std::memcpy(&bits, &f, 4);
        writeU32BE(pkt, bits);
    };
    pushFloatBE(12.5f);
    pushFloatBE(-4.25f);
    pushFloatBE(3.0f);

    const auto pose = HeadTrackerOSCReceiver::parsePose(pkt.data(), pkt.size());
    CHECK(pose.has_value(), "Valid /ypr ,fff OSC packet must parse");
    CHECK(pose->yaw.has_value() && std::abs(*pose->yaw - 12.5) < 1e-4, "OSC yaw mismatch");
    CHECK(pose->pitch.has_value() && std::abs(*pose->pitch - (-4.25)) < 1e-4, "OSC pitch mismatch");
    CHECK(pose->roll.has_value() && std::abs(*pose->roll - 3.0) < 1e-4, "OSC roll mismatch");

    // Single-axis double /head/yaw
    std::vector<uint8_t> yawPkt;
    writePaddedOscString(yawPkt, "/head/yaw");
    writePaddedOscString(yawPkt, ",d");
    uint64_t dbits = 0;
    double yval = -45.0;
    std::memcpy(&dbits, &yval, 8);
    writeU64BE(yawPkt, dbits);
    const auto yPose = HeadTrackerOSCReceiver::parsePose(yawPkt.data(), yawPkt.size());
    CHECK(yPose.has_value() && yPose->yaw.has_value() && !yPose->pitch.has_value() &&
              std::abs(*yPose->yaw - (-45.0)) < 1e-6,
          "Single-axis yaw OSC packet mismatch");

    // NaN rejection
    std::vector<uint8_t> nanPkt;
    writePaddedOscString(nanPkt, "/ypr");
    writePaddedOscString(nanPkt, ",fff");
    uint32_t nanBits = 0x7FC00000U;
    writeU32BE(nanPkt, nanBits);
    writeU32BE(nanPkt, 0);
    writeU32BE(nanPkt, 0);
    CHECK(!HeadTrackerOSCReceiver::parsePose(nanPkt.data(), nanPkt.size()).has_value(),
          "Non-finite OSC angle must be rejected");

    // End-to-end custom OSC UDP port selection, persistence, invalid-port rejection, and live loopback receive
    const fs::path oscSettingsPath = tempRoot() / "osc_port_settings.json";
    const fs::path oscLibDir = tempRoot() / "osc_empty_lib";
    {
        std::error_code ec;
        fs::remove(oscSettingsPath, ec);
        fs::create_directories(oscLibDir, ec);
    }
    {
        AppController ctrl(pathToUtf8(oscSettingsPath), pathToUtf8(oscLibDir));
        CHECK(ctrl.snapshot().headTrackingOSCPort == "8000", "Default OSC port must be 8000");
        CHECK(!ctrl.setHeadTrackingOSCPort("70000", true), "Port > 65535 must be rejected");
        CHECK(ctrl.setHeadTrackingOSCPort("18765", true), "Setting custom OSC port 18765 must succeed");
        CHECK(ctrl.startHeadTrackingOSC(), "Starting OSC on custom port 18765 must succeed");
        CHECK(ctrl.snapshot().headTrackingOSCEnabled && ctrl.snapshot().headTrackingOSCPort == "18765",
              "OSC enabled state & port 18765 mismatch");

        WSADATA wsa{};
        CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0, "WSAStartup failed in OSC test");
        SOCKET tx = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        CHECK(tx != INVALID_SOCKET, "UDP test socket creation failed");
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        dst.sin_port = htons(18765);
        const int sent = ::sendto(tx, reinterpret_cast<const char*>(pkt.data()), static_cast<int>(pkt.size()), 0,
                                  reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        CHECK(sent == static_cast<int>(pkt.size()), "UDP loopback sendto failed");
        ::closesocket(tx);
        WSACleanup();

        bool updated = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline) {
            const auto st = ctrl.snapshot();
            if (st.headTrackingYaw == "12.5" && st.headTrackingPitch == "-4.25" && st.headTrackingRoll == "3") {
                updated = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        CHECK(updated, "Custom UDP port 18765 failed to deliver OSC angles to AppController");

        // Live port switch while listening
        CHECK(ctrl.setHeadTrackingOSCPort("18766", true), "Switching active OSC listener to port 18766 failed");
        CHECK(ctrl.snapshot().headTrackingOSCEnabled && ctrl.snapshot().headTrackingOSCPort == "18766",
              "OSC port switch while active did not persist 18766");
        ctrl.stopHeadTrackingOSC();
    }
    {
        AppController reloaded(pathToUtf8(oscSettingsPath), pathToUtf8(oscLibDir));
        CHECK(reloaded.snapshot().headTrackingOSCPort == "18766", "OSC port 18766 must persist across restart");
    }
}

void testAppControllerBuiltInAndRollback() {
    std::cout << "[Test 5] AppController empty-session built-in IR support, rollback & settings persistence..."
              << std::endl;
    const fs::path root = tempRoot() / "ctrl_test";
    std::error_code ec;
    fs::remove_all(root, ec);

    const fs::path emptyLib = root / "EmptySessions";
    const fs::path resRoot = root / "Resources";
    const fs::path appleDir = resRoot / "BuiltInIR" / "AppleMusic";
    fs::create_directories(emptyLib, ec);
    fs::create_directories(appleDir, ec);

    // Populate 16 synthetic stereo IRs for AppleMusic ONLY; leave DolbyRenderer uninstalled
    for (int ch = 1; ch <= 16; ++ch) {
        char fname[32];
        std::snprintf(fname, sizeof(fname), "ir_ch%02d.wav", ch);
        std::vector<float> l(128, 0.0f);
        std::vector<float> r(128, 0.0f);
        l[ch] = 0.1f;
        r[ch] = 0.1f;
        WaveIO::writeFloat32(pathToUtf8(appleDir / fname), 48000.0, {l, r});
    }

    const std::string settingsPath = pathToUtf8(root / "settings.json");

    {
        AppController ctrl(settingsPath, pathToUtf8(resRoot));
        ctrl.setSessionLibraryDirectory(pathToUtf8(emptyLib));

        CHECK(!ctrl.canStartRealtime(), "CurrentSession with empty library should not be startable");

        std::string err;
        CHECK(ctrl.selectIRSource(IRRenderSource::AppleMusic, &err),
              "Selecting installed AppleMusic built-in IR should succeed: " + err);
        CHECK(ctrl.canStartRealtime(),
              "Built-in AppleMusic IR must allow starting realtime even when session list is empty");
        CHECK(ctrl.canRenderOffline(),
              "Built-in AppleMusic IR must allow offline rendering even when session list is empty");

        // Now select uninstalled DolbyRenderer -> must fail and roll back to AppleMusic!
        std::string dolbyErr;
        const bool ok = ctrl.selectIRSource(IRRenderSource::DolbyRenderer, &dolbyErr);
        CHECK(!ok && !dolbyErr.empty(), "Selecting uninstalled DolbyRenderer must report an error");
        CHECK(ctrl.snapshot().selectedIRSource == IRRenderSource::AppleMusic,
              "Failed IR source selection must roll back to AppleMusic");

        // Offline render test with built-in IR and empty session list
        const std::string srcWav = pathToUtf8(root / "src_16ch.wav");
        const std::string outWav = pathToUtf8(root / "out_binaural.wav");
        std::vector<std::vector<float>> srcChannels(16, std::vector<float>(512, 0.0f));
        srcChannels[0][10] = 0.5f;
        WaveIO::writeFloat32(srcWav, 48000.0, srcChannels);
        ctrl.setSourceFilePath(srcWav);
        ctrl.setRenderedFilePath(outWav);
        ctrl.renderBinaural();
        ctrl.waitForBackgroundTasks();
        CHECK(fs::exists(pathFromUtf8(outWav)), "Offline render output WAV was not created");

        // Toggle Solo Group A membership and verify persistence
        ctrl.toggleSoloGroupMembership(0, 15);
    }

    // Re-load settings from disk and verify persistence
    {
        AppController ctrl2(settingsPath, pathToUtf8(resRoot));
        const auto st = ctrl2.snapshot();
        CHECK(st.selectedIRSource == IRRenderSource::AppleMusic, "Persisted IR source mismatch");
        CHECK(st.monitorSoloGroups[0][15] == true, "Persisted Solo Group membership mismatch");
    }
}

void testWasapiDeviceEnumeration() {
    std::cout << "[Test 6] WASAPI audio endpoint enumeration..." << std::endl;
    const auto devices = WasapiDeviceCatalog::listDevices();
    int inCount = 0;
    int outCount = 0;
    for (const auto& d : devices) {
        CHECK(!d.id.empty() && !d.name.empty(), "Enumerated device must have non-empty id and name");
        CHECK(d.nominalSampleRate > 0.0, "Enumerated device must report positive sample rate");
        if (d.inputChannels > 0) {
            ++inCount;
        }
        if (d.outputChannels > 0) {
            ++outCount;
        }
    }
    std::cout << "  Enumerated WASAPI devices: total=" << devices.size() << " (inputs=" << inCount
              << ", outputs=" << outCount << ")" << std::endl;
}

struct MockAsioHostState {
    ir16::asio::IASIO* driver = nullptr;
    ir16::asio::ASIOBufferInfo bufInfos[16]{};
    int bufferSize = 256;
    int switchCount = 0;
    bool timeInfoObserved = false;
};

MockAsioHostState* g_mockAsioHost = nullptr;

void mockAsioBufferSwitch(long dbIdx, ir16::asio::ASIOBool /*directProcess*/) {
    auto* st = g_mockAsioHost;
    if (!st) return;
    ++st->switchCount;
    for (int ch = 0; ch < 16; ++ch) {
        float* dst = static_cast<float*>(st->bufInfos[ch].buffers[dbIdx]);
        if (!dst) continue;
        const float amp = static_cast<float>(ch + 1) * 0.05f;
        for (int f = 0; f < st->bufferSize; ++f) {
            dst[f] = amp;
        }
    }
    if (st->driver) st->driver->outputReady();
}

ir16::asio::ASIOTime* mockAsioBufferSwitchTimeInfo(ir16::asio::ASIOTime* params, long dbIdx,
                                                   ir16::asio::ASIOBool directProcess) {
    if (g_mockAsioHost && params && (params->timeInfo.flags & ir16::asio::kSampleRateValid) &&
        std::abs(params->timeInfo.sampleRate - 48000.0) < 1.0) {
        g_mockAsioHost->timeInfoObserved = true;
    }
    mockAsioBufferSwitch(dbIdx, directProcess);
    return params;
}

void mockAsioSampleRateChanged(ir16::asio::ASIOSampleRate /*sRate*/) {}

long mockAsioMessage(long selector, long value, void* /*message*/, double* /*opt*/) {
    using namespace ir16::asio;
    if (selector == kAsioSelectorSupported) {
        if (value == kAsioEngineVersion || value == kAsioSupportsTimeInfo) return 1L;
        return 0L;
    }
    if (selector == kAsioEngineVersion) return 2L;
    if (selector == kAsioSupportsTimeInfo) return 1L;
    return 0L;
}

void testVirtualAsioBridge() {
    std::cout << "[Test 7] User-mode 16ch Virtual ASIO COM DLL & shared-memory bridge..." << std::endl;
    // Isolate test IPC object names so tests never interfere with a live Dolby Atmos Renderer / GUI session.
    const std::wstring ipcSuffix = L"_test_" + std::to_wstring(GetCurrentProcessId());
    SetEnvironmentVariableW(L"IR16_VIRTUAL_ASIO_IPC_SUFFIX", ipcSuffix.c_str());
    struct EnvResetGuard {
        ~EnvResetGuard() { SetEnvironmentVariableW(L"IR16_VIRTUAL_ASIO_IPC_SUFFIX", nullptr); }
    } envGuard;

    wchar_t exePath[MAX_PATH] = {};
    CHECK(GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0, "GetModuleFileNameW failed");
    const fs::path dllPath = fs::path(exePath).parent_path() / L"ir16_virtual_asio.dll";
    CHECK(fs::exists(dllPath), "Missing compiled ir16_virtual_asio.dll next to test executable");

    HMODULE mod = LoadLibraryW(dllPath.c_str());
    CHECK(mod != nullptr, "LoadLibraryW(ir16_virtual_asio.dll) failed");

    using DllGetClassObjectFn = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, LPVOID*);
    auto getFactory = reinterpret_cast<DllGetClassObjectFn>(GetProcAddress(mod, "DllGetClassObject"));
    CHECK(getFactory != nullptr, "DllGetClassObject export missing");

    constexpr CLSID kDriverClsid = {0xD7F34A21, 0x6E8B, 0x4A9C, {0x9C, 0x12, 0x71, 0x06, 0x16, 0xC4, 0x80, 0x01}};
    IClassFactory* factory = nullptr;
    CHECK(SUCCEEDED(getFactory(kDriverClsid, IID_IClassFactory, reinterpret_cast<void**>(&factory))) && factory,
          "DllGetClassObject failed");

    ir16::asio::IASIO* drv = nullptr;
    CHECK(SUCCEEDED(factory->CreateInstance(nullptr, kDriverClsid, reinterpret_cast<void**>(&drv))) && drv,
          "IClassFactory::CreateInstance for IASIO failed");

    CHECK(drv->init(nullptr) == ir16::asio::ASIOTrue, "IASIO::init failed");

    char drvName[32] = {};
    drv->getDriverName(drvName);
    CHECK(std::string(drvName) == kVirtualAsioDriverName, std::string("Unexpected ASIO driver name: ") + drvName);

    long inCh = 0, outCh = 0;
    CHECK(drv->getChannels(&inCh, &outCh) == ir16::asio::ASE_OK && inCh == 16 && outCh == 16,
          "Virtual ASIO must report 16 inputs and 16 outputs");

    long minSz = 0, maxSz = 0, prefSz = 0, gran = 0;
    CHECK(drv->getBufferSize(&minSz, &maxSz, &prefSz, &gran) == ir16::asio::ASE_OK && prefSz == 512,
          "Unexpected ASIO buffer sizes");

    CHECK(drv->canSampleRate(48000.0) == ir16::asio::ASE_OK && drv->canSampleRate(96000.0) == ir16::asio::ASE_OK,
          "Virtual ASIO must support 48 kHz and 96 kHz");
    CHECK(drv->setSampleRate(48000.0) == ir16::asio::ASE_OK, "setSampleRate(48000) failed");

    ir16::asio::ASIOChannelInfo chInfo0{};
    chInfo0.channel = 0;
    chInfo0.isInput = ir16::asio::ASIOFalse;
    CHECK(drv->getChannelInfo(&chInfo0) == ir16::asio::ASE_OK &&
              chInfo0.type == ir16::asio::ASIOSTFloat32LSB && std::string(chInfo0.name) == "01: L",
          "Output channel 0 metadata mismatch");

    ir16::asio::ASIOChannelInfo chInfo15{};
    chInfo15.channel = 15;
    chInfo15.isInput = ir16::asio::ASIOFalse;
    CHECK(drv->getChannelInfo(&chInfo15) == ir16::asio::ASE_OK && std::string(chInfo15.name) == "16: Rtr",
          "Output channel 15 metadata mismatch");

    MockAsioHostState hostState;
    hostState.driver = drv;
    hostState.bufferSize = 256;
    for (int ch = 0; ch < 16; ++ch) {
        hostState.bufInfos[ch].isInput = ir16::asio::ASIOFalse;
        hostState.bufInfos[ch].channelNum = ch;
    }
    g_mockAsioHost = &hostState;

    ir16::asio::ASIOCallbacks cbs{};
    cbs.bufferSwitch = &mockAsioBufferSwitch;
    cbs.sampleRateDidChange = &mockAsioSampleRateChanged;
    cbs.asioMessage = &mockAsioMessage;
    cbs.bufferSwitchTimeInfo = &mockAsioBufferSwitchTimeInfo;

    CHECK(drv->createBuffers(hostState.bufInfos, 16, 256, &cbs) == ir16::asio::ASE_OK,
          "IASIO::createBuffers failed");

    VirtualAsioBridgeReader reader;
    CHECK(reader.ensureOpen(), "VirtualAsioBridgeReader::ensureOpen failed");

    CHECK(drv->start() == ir16::asio::ASE_OK, "IASIO::start failed");

    std::vector<float> receivedInterleaved;
    std::vector<float> chunk;
    VirtualAsioStatus lastSt{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (receivedInterleaved.size() < 512 * 16 && std::chrono::steady_clock::now() < deadline) {
        reader.waitForData(30);
        const int frames = reader.readAvailable(chunk, &lastSt);
        if (frames > 0) {
            receivedInterleaved.insert(receivedInterleaved.end(), chunk.begin(), chunk.end());
        }
    }

    CHECK(drv->stop() == ir16::asio::ASE_OK, "IASIO::stop failed");
    CHECK(drv->disposeBuffers() == ir16::asio::ASE_OK, "IASIO::disposeBuffers failed");
    g_mockAsioHost = nullptr;
    drv->Release();
    factory->Release();
    FreeLibrary(mod);

    CHECK(hostState.timeInfoObserved, "Virtual ASIO should negotiate and invoke bufferSwitchTimeInfo");
    CHECK(receivedInterleaved.size() >= 512 * 16,
          "Expected >= 512 16ch frames from Virtual ASIO bridge, got " +
              std::to_string(receivedInterleaved.size() / 16));

    // Skip any initial silence frames if first read caught pre-fill; verify active non-zero frames match exact channel values.
    int verifiedFrames = 0;
    const size_t totalFrames = receivedInterleaved.size() / 16;
    for (size_t f = 0; f < totalFrames; ++f) {
        const float* frame = receivedInterleaved.data() + f * 16;
        if (std::abs(frame[0]) < 1e-4f) continue;
        for (int ch = 0; ch < 16; ++ch) {
            const float expected = static_cast<float>(ch + 1) * 0.05f;
            CHECK(std::abs(frame[ch] - expected) < 1e-5f,
                  "Virtual ASIO channel " + std::to_string(ch) + " mismatch: got " + std::to_string(frame[ch]));
        }
        ++verifiedFrames;
    }
    CHECK(verifiedFrames >= 256, "Expected >= 256 verified active 16ch frames through shared memory");
    std::cout << "  Verified Virtual ASIO 16ch frames=" << verifiedFrames << std::endl;

    // Verify AppController lists the Virtual ASIO Bridge input device.
    AppController ctrl(pathToUtf8(tempRoot() / "asio_ctrl_settings.json"), pathToUtf8(tempRoot() / "empty_res"));
    ctrl.loadDevices();
    const auto snap = ctrl.snapshot();
    bool listedVirtualAsio = false;
    for (const auto& d : snap.inputDevices) {
        if (d.uid == kVirtualAsioInputUID && d.inputChannels == 16) {
            listedVirtualAsio = true;
            break;
        }
    }
    CHECK(listedVirtualAsio, "AppController::loadDevices must expose IR16 Virtual ASIO (16ch Bridge) input");
}

}  // namespace

int main() {
    try {
        std::error_code ec;
        fs::remove_all(tempRoot(), ec);
        fs::create_directories(tempRoot(), ec);

        testSynthetic16chRealtimeConvolution();
        testMeasurementAndDeconvolution();
        testRealtimeVsOfflineConsistency();
        testHeadTrackingAndOSC();
        testAppControllerBuiltInAndRollback();
        testWasapiDeviceEnumeration();
        testVirtualAsioBridge();

        std::cout << "\nALL 7 VERIFICATION SUITES PASSED." << std::endl;
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\nVERIFICATION FAILURE: " << e.what() << std::endl;
        return 1;
    }
}
