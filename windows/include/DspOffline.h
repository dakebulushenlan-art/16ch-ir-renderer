// DspOffline.h - offline DSP (sweeps, FFT convolution), the C++ RAII wrapper
// around the realtime partitioned convolver, and the head-tracked speaker remapper.
// Mirrors Sources/DSP.swift and the helper classes in Sources/RealTimeAudio.swift.
#pragma once

#include "CoreTypes.h"
#include "RealtimeDSP.h"

#include <functional>
#include <vector>

namespace ir16 {

struct ComplexSpectrum {
    std::vector<float> real;
    std::vector<float> imag;
};

// Self-contained radix-2 Cooley-Tukey complex FFT (replaces vDSP_fft_zip).
// Forward transform uses exp(-i*2*pi*k*n/N) and is unscaled; inverse uses
// exp(+i...) and is unscaled at the raw level. ifftReal() applies 1/N once,
// exactly like the Swift/Accelerate implementation.
class FFTPlan {
public:
    explicit FFTPlan(int fftSize);  // throws std::invalid_argument unless power of two >= 1

    int size() const { return fftSize_; }

    // Zero-pads samples to fftSize (throws if samples.size() > fftSize).
    ComplexSpectrum fftReal(const std::vector<float>& samples) const;
    // Inverse transform, returns real part scaled by 1/N (size == fftSize).
    std::vector<float> ifftReal(const ComplexSpectrum& spectrum) const;

    // Raw in-place transforms on split arrays of length fftSize (no scaling). Allocation-free.
    void forward(float* real, float* imag) const { transform(real, imag, false); }
    void inverse(float* real, float* imag) const { transform(real, imag, true); }

private:
    void transform(float* real, float* imag, bool inverse) const;

    int fftSize_ = 1;
    int log2n_ = 0;
    std::vector<int> bitReverse_;
    std::vector<float> cosTable_;  // cos(2*pi*k/N), k < N/2
    std::vector<float> sinTable_;  // sin(2*pi*k/N), k < N/2
};

namespace DSP {

// Exponential sine sweep, count = max(1, int(sampleRate * seconds)). Peak 1.0 (apply level gain separately).
std::vector<float> makeLogSweep(double sampleRate, double seconds, double startFrequency, double endFrequency);
// Time-reversed sweep with exponential amplitude envelope exp(-t*ln(f2/f1)/T).
std::vector<float> makeInverseSweep(const std::vector<float>& sweep, double sampleRate, double startFrequency,
                                    double endFrequency);
// Scales so that max |x| == peak (returns input unchanged if silent).
std::vector<float> normalize(const std::vector<float>& samples, float peak = 0.98f);
// Full linear convolution, result size = signal.size() + kernel.size() - 1 (empty if either is empty).
// Uses a single nextPowerOfTwo FFT, or FFT overlap-add for very long signals with short kernels
// (numerically equivalent within float rounding, far less memory).
std::vector<float> convolve(const std::vector<float>& signal, const std::vector<float>& kernel);
// Index in [lowerBound, upperBound) maximizing |left[i]| + |right[i]| (bounds clamped). Returns 0 if empty range.
int argMaxMagnitude(const std::vector<float>& left, const std::vector<float>& right, int lowerBound, int upperBound);
// Linear-interpolation resampler. Output length = round(input.size() * targetRate / sourceRate).
// Returns a copy when the rates match (|diff| < 1e-6).
std::vector<float> resampleLinear(const std::vector<float>& input, double sourceRate, double targetRate);

// --- extras (not in the macOS code, provided for convenience) ---
int nextPowerOfTwo(int value);
float peakMagnitude(const std::vector<float>& samples);

// Offline binaural render matching ViewModel.renderBinaural(): for the first
// min(source.channelCount, irs.size()) channels, full-length FFT convolution with left/right IR,
// summed, tail preserved (length = frames + maxIRLength - 1), then ONE common scale so that the
// global stereo peak equals 0.98. Returns {left, right}. Throws std::runtime_error if there is
// nothing to render. progress(0..1) is called after each channel (may be nullptr).
// Does NOT check sample rates - callers must validate/resample source vs IR rate first.
std::vector<std::vector<float>> renderBinauralOffline(const AudioFileData& source, const std::vector<StereoIR>& irs,
                                                      std::function<void(double)> progress = nullptr);

}  // namespace DSP

// RAII wrapper over RTConvolver* (same semantics as the Swift PartitionedStereoConvolver):
// activeChannels = min(inputChannels, irBank.size()); IRs zero-padded to the longest IR.
// Non-copyable, movable. Not thread-safe; one audio/processing thread at a time.
class PartitionedStereoConvolver {
public:
    // Throws std::runtime_error (message from RTConvolverCreate) on failure.
    PartitionedStereoConvolver(const std::vector<StereoIR>& irBank, int inputChannels, int blockSize,
                               float outputGain);
    ~PartitionedStereoConvolver();

    PartitionedStereoConvolver(const PartitionedStereoConvolver&) = delete;
    PartitionedStereoConvolver& operator=(const PartitionedStereoConvolver&) = delete;
    PartitionedStereoConvolver(PartitionedStereoConvolver&& other) noexcept;
    PartitionedStereoConvolver& operator=(PartitionedStereoConvolver&& other) noexcept;

    int inputChannels() const { return inputChannels_; }
    int activeChannels() const { return activeChannels_; }
    int blockSize() const { return blockSize_; }
    int irLength() const { return irLength_; }

    // interleavedInput.size() must be frames * inputChannels and frames == blockSize.
    // Returns frames * 2 interleaved stereo samples. Throws std::runtime_error on mismatch.
    std::vector<float> process(const std::vector<float>& interleavedInput, int frames);
    // Allocation-free realtime path. interleavedOutput must hold frames * 2 floats.
    // Throws std::runtime_error on mismatch (frames != blockSize, null buffers).
    void processInPlace(const float* interleavedInput, int frames, float* interleavedOutput);

private:
    RTConvolver* handle_ = nullptr;
    int inputChannels_ = 0;
    int activeChannels_ = 0;
    int blockSize_ = 0;
    int irLength_ = 0;
    std::vector<float> outputBuffer_;
};

// Discrete-channel head-tracking remapper (no Ambisonics). Each participating source speaker
// direction is rotated by the inverse head pose Y(-yaw) -> X(-pitch) -> Z(-roll); the nearest 4
// participating speakers (angular distance) receive weights 1/d^2 normalized by sqrt(sum w^2)
// (an exact hit < 1e-4 rad uses that single speaker). Non-participating channels (LFE) pass
// through. The matrix is smoothed per block: m += (target - m) * 0.18. Disabled state -> identity
// (smoothing state reset) and input copied unchanged.
// Coordinates: x right, y up, z front; dir = (sin(az)cos(el), sin(el), cos(az)cos(el)).
class HeadTrackedSpeakerRemapper {
public:
    explicit HeadTrackedSpeakerRemapper(int inputChannels);

    int inputChannels() const { return inputChannels_; }

    // block: frames * inputChannels interleaved. Returns same size.
    std::vector<float> process(const std::vector<float>& block, const HeadTrackingState& state);
    // inputBlock/outputBlock: frames * inputChannels interleaved; may alias. No heap allocation
    // after construction (as long as state.layout has <= 64 entries).
    void process(const float* inputBlock, float* outputBlock, int frames, const HeadTrackingState& state);

    // Current smoothed matrix, row = source channel, column = destination channel (row-major,
    // inputChannels x inputChannels). For diagnostics/tests.
    const std::vector<float>& smoothedMatrix() const { return smoothed_; }
    // Computes the un-smoothed target matrix for a pose (row-major, same layout). For tests.
    std::vector<float> targetMatrix(const HeadTrackingState& state) const;

private:
    void computeTarget(const HeadTrackingState& state, float* matrixOut) const;
    void resetIdentity();

    int inputChannels_ = 0;
    std::vector<float> smoothed_;
    std::vector<float> target_;
    std::vector<float> scratch_;
};

}  // namespace ir16
