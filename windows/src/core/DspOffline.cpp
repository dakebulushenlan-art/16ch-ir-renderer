// DspOffline.cpp - Offline DSP, RAII partitioned convolver wrapper, and 9.1.6 head-tracking remapper.
// Mirrors Sources/DSP.swift and PartitionedStereoConvolver / HeadTrackedSpeakerRemapper from Sources/RealTimeAudio.swift.

#include "DspOffline.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ir16 {

namespace {

constexpr double kPi = 3.14159265358979323846;

struct DirectionVector {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;

    double dot(const DirectionVector& other) const {
        return x * other.x + y * other.y + z * other.z;
    }
};

DirectionVector vectorFromAzEl(double azimuthDeg, double elevationDeg) {
    const double az = azimuthDeg * kPi / 180.0;
    const double el = elevationDeg * kPi / 180.0;
    const double horiz = std::cos(el);
    return {std::sin(az) * horiz, std::sin(el), std::cos(az) * horiz};
}

DirectionVector rotateX(const DirectionVector& v, double degrees) {
    const double r = degrees * kPi / 180.0;
    const double c = std::cos(r);
    const double s = std::sin(r);
    return {v.x, v.y * c - v.z * s, v.y * s + v.z * c};
}

DirectionVector rotateY(const DirectionVector& v, double degrees) {
    const double r = degrees * kPi / 180.0;
    const double c = std::cos(r);
    const double s = std::sin(r);
    return {v.x * c + v.z * s, v.y, -v.x * s + v.z * c};
}

DirectionVector rotateZ(const DirectionVector& v, double degrees) {
    const double r = degrees * kPi / 180.0;
    const double c = std::cos(r);
    const double s = std::sin(r);
    return {v.x * c - v.y * s, v.x * s + v.y * c, v.z};
}

DirectionVector rotateInverseHead(const DirectionVector& v, double yawDeg, double pitchDeg, double rollDeg) {
    DirectionVector out = v;
    out = rotateY(out, -yawDeg);
    out = rotateX(out, -pitchDeg);
    out = rotateZ(out, -rollDeg);
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// FFTPlan
// ---------------------------------------------------------------------------
FFTPlan::FFTPlan(int fftSize) : fftSize_(fftSize) {
    if (fftSize <= 0 || (fftSize & (fftSize - 1)) != 0) {
        throw std::invalid_argument("FFT size must be a power of two >= 1.");
    }
    int log2n = 0;
    while ((1 << log2n) < fftSize_) {
        ++log2n;
    }
    log2n_ = log2n;

    bitReverse_.resize(static_cast<size_t>(fftSize_));
    for (int i = 0; i < fftSize_; ++i) {
        int rev = 0;
        int x = i;
        for (int b = 0; b < log2n_; ++b) {
            rev = (rev << 1) | (x & 1);
            x >>= 1;
        }
        bitReverse_[static_cast<size_t>(i)] = rev;
    }

    const int half = fftSize_ / 2;
    cosTable_.resize(static_cast<size_t>(half));
    sinTable_.resize(static_cast<size_t>(half));
    for (int k = 0; k < half; ++k) {
        const double angle = 2.0 * kPi * static_cast<double>(k) / static_cast<double>(fftSize_);
        cosTable_[static_cast<size_t>(k)] = static_cast<float>(std::cos(angle));
        sinTable_[static_cast<size_t>(k)] = static_cast<float>(std::sin(angle));
    }
}

void FFTPlan::transform(float* real, float* imag, bool inverse) const {
    if (fftSize_ <= 1) {
        return;
    }
    for (int i = 0; i < fftSize_; ++i) {
        const int j = bitReverse_[static_cast<size_t>(i)];
        if (i < j) {
            std::swap(real[i], real[j]);
            std::swap(imag[i], imag[j]);
        }
    }

    const float dirSign = inverse ? 1.0f : -1.0f;
    for (int len = 2; len <= fftSize_; len <<= 1) {
        const int half = len >> 1;
        const int step = fftSize_ / len;
        for (int base = 0; base < fftSize_; base += len) {
            for (int k = 0; k < half; ++k) {
                const int twiddleIdx = k * step;
                const float wr = cosTable_[static_cast<size_t>(twiddleIdx)];
                const float wi = dirSign * sinTable_[static_cast<size_t>(twiddleIdx)];

                const int i0 = base + k;
                const int i1 = i0 + half;
                const float tr = wr * real[i1] - wi * imag[i1];
                const float ti = wr * imag[i1] + wi * real[i1];

                real[i1] = real[i0] - tr;
                imag[i1] = imag[i0] - ti;
                real[i0] += tr;
                imag[i0] += ti;
            }
        }
    }
}

ComplexSpectrum FFTPlan::fftReal(const std::vector<float>& samples) const {
    if (static_cast<int>(samples.size()) > fftSize_) {
        throw std::invalid_argument("Input sample count exceeds FFT size.");
    }
    ComplexSpectrum spectrum;
    spectrum.real.assign(static_cast<size_t>(fftSize_), 0.0f);
    spectrum.imag.assign(static_cast<size_t>(fftSize_), 0.0f);
    if (!samples.empty()) {
        std::memcpy(spectrum.real.data(), samples.data(), samples.size() * sizeof(float));
    }
    transform(spectrum.real.data(), spectrum.imag.data(), false);
    return spectrum;
}

std::vector<float> FFTPlan::ifftReal(const ComplexSpectrum& spectrum) const {
    if (static_cast<int>(spectrum.real.size()) != fftSize_ ||
        static_cast<int>(spectrum.imag.size()) != fftSize_) {
        throw std::invalid_argument("Spectrum size does not match FFT size.");
    }
    std::vector<float> real = spectrum.real;
    std::vector<float> imag = spectrum.imag;
    transform(real.data(), imag.data(), true);
    const float scale = 1.0f / static_cast<float>(fftSize_);
    for (float& v : real) {
        v *= scale;
    }
    return real;
}

// ---------------------------------------------------------------------------
// DSP namespace
// ---------------------------------------------------------------------------
namespace DSP {

int nextPowerOfTwo(int value) {
    if (value <= 1) {
        return 1;
    }
    int power = 1;
    while (power < value) {
        if (power > (std::numeric_limits<int>::max() >> 1)) {
            throw std::runtime_error("FFT size overflow.");
        }
        power <<= 1;
    }
    return power;
}

float peakMagnitude(const std::vector<float>& samples) {
    float peak = 0.0f;
    for (float s : samples) {
        const float a = std::abs(s);
        if (a > peak) {
            peak = a;
        }
    }
    return peak;
}

std::vector<float> makeLogSweep(double sampleRate, double seconds, double startFrequency, double endFrequency) {
    if (sampleRate <= 0.0 || seconds <= 0.0 || startFrequency <= 0.0 || endFrequency <= startFrequency) {
        throw std::invalid_argument("Invalid sweep parameters.");
    }
    const int count = std::max(1, static_cast<int>(sampleRate * seconds));
    const double t = seconds / std::log(endFrequency / startFrequency);
    const double omega = 2.0 * kPi * startFrequency * t;

    std::vector<float> out(static_cast<size_t>(count));
    for (int index = 0; index < count; ++index) {
        const double time = static_cast<double>(index) / sampleRate;
        const double phase = omega * (std::exp(time / t) - 1.0);
        out[static_cast<size_t>(index)] = static_cast<float>(std::sin(phase));
    }
    return out;
}

std::vector<float> makeInverseSweep(const std::vector<float>& sweep, double sampleRate, double startFrequency,
                                    double endFrequency) {
    if (sweep.empty() || sampleRate <= 0.0 || startFrequency <= 0.0 || endFrequency <= startFrequency) {
        throw std::invalid_argument("Invalid inverse sweep parameters.");
    }
    const double seconds = static_cast<double>(sweep.size()) / sampleRate;
    const double ratio = std::log(endFrequency / startFrequency);
    const size_t n = sweep.size();
    std::vector<float> out(n);
    for (size_t index = 0; index < n; ++index) {
        const double time = static_cast<double>(index) / sampleRate;
        const float gain = static_cast<float>(std::exp(-time * ratio / seconds));
        out[index] = sweep[n - 1 - index] * gain;
    }
    return out;
}

std::vector<float> normalize(const std::vector<float>& samples, float peak) {
    const float maxAmp = peakMagnitude(samples);
    if (maxAmp <= 0.0f) {
        return samples;
    }
    const float scale = peak / maxAmp;
    std::vector<float> out(samples.size());
    for (size_t i = 0; i < samples.size(); ++i) {
        out[i] = samples[i] * scale;
    }
    return out;
}

std::vector<float> convolve(const std::vector<float>& signal, const std::vector<float>& kernel) {
    if (signal.empty() || kernel.empty()) {
        return {};
    }
    const size_t resultCount = signal.size() + kernel.size() - 1;

    // For very long offline signals with relatively short kernels (e.g., > 262k frames with 4096-sample IR),
    // use FFT overlap-add to avoid allocating multi-million-point FFT buffers while staying mathematically equivalent.
    if (signal.size() > 262144 && kernel.size() <= 65536) {
        const int blockSize = std::max(1024, nextPowerOfTwo(static_cast<int>(kernel.size())));
        const int fftSize = nextPowerOfTwo(blockSize + static_cast<int>(kernel.size()) - 1);
        FFTPlan plan(fftSize);
        const ComplexSpectrum kernelSpec = plan.fftReal(kernel);

        std::vector<float> out(resultCount, 0.0f);
        std::vector<float> blockReal(static_cast<size_t>(fftSize), 0.0f);
        std::vector<float> blockImag(static_cast<size_t>(fftSize), 0.0f);
        const float scale = 1.0f / static_cast<float>(fftSize);

        for (size_t pos = 0; pos < signal.size(); pos += static_cast<size_t>(blockSize)) {
            const size_t chunkLen = std::min<size_t>(static_cast<size_t>(blockSize), signal.size() - pos);
            std::fill(blockReal.begin(), blockReal.end(), 0.0f);
            std::fill(blockImag.begin(), blockImag.end(), 0.0f);
            std::memcpy(blockReal.data(), signal.data() + pos, chunkLen * sizeof(float));

            plan.forward(blockReal.data(), blockImag.data());
            for (int k = 0; k < fftSize; ++k) {
                const float ar = blockReal[static_cast<size_t>(k)];
                const float ai = blockImag[static_cast<size_t>(k)];
                const float br = kernelSpec.real[static_cast<size_t>(k)];
                const float bi = kernelSpec.imag[static_cast<size_t>(k)];
                blockReal[static_cast<size_t>(k)] = ar * br - ai * bi;
                blockImag[static_cast<size_t>(k)] = ar * bi + ai * br;
            }
            plan.inverse(blockReal.data(), blockImag.data());

            const size_t validOut = std::min(static_cast<size_t>(fftSize), resultCount - pos);
            for (size_t j = 0; j < validOut; ++j) {
                out[pos + j] += blockReal[j] * scale;
            }
        }
        return out;
    }

    const int fftSize = nextPowerOfTwo(static_cast<int>(resultCount));
    FFTPlan plan(fftSize);
    ComplexSpectrum specA = plan.fftReal(signal);
    const ComplexSpectrum specB = plan.fftReal(kernel);

    for (int i = 0; i < fftSize; ++i) {
        const float ar = specA.real[static_cast<size_t>(i)];
        const float ai = specA.imag[static_cast<size_t>(i)];
        const float br = specB.real[static_cast<size_t>(i)];
        const float bi = specB.imag[static_cast<size_t>(i)];
        specA.real[static_cast<size_t>(i)] = ar * br - ai * bi;
        specA.imag[static_cast<size_t>(i)] = ar * bi + ai * br;
    }

    std::vector<float> full = plan.ifftReal(specA);
    full.resize(resultCount);
    return full;
}

int argMaxMagnitude(const std::vector<float>& left, const std::vector<float>& right, int lowerBound, int upperBound) {
    const int minSize = static_cast<int>(std::min(left.size(), right.size()));
    const int lo = std::max(0, lowerBound);
    const int hi = std::min(upperBound, minSize);
    if (lo >= hi) {
        return 0;
    }

    int bestIndex = lo;
    float bestValue = -std::numeric_limits<float>::max();
    for (int i = lo; i < hi; ++i) {
        const float value = std::abs(left[static_cast<size_t>(i)]) + std::abs(right[static_cast<size_t>(i)]);
        if (value > bestValue) {
            bestValue = value;
            bestIndex = i;
        }
    }
    return bestIndex;
}

std::vector<float> resampleLinear(const std::vector<float>& input, double sourceRate, double targetRate) {
    if (input.empty() || sourceRate <= 0.0 || targetRate <= 0.0) {
        return {};
    }
    if (std::abs(sourceRate - targetRate) < 1e-6) {
        return input;
    }
    const double ratio = sourceRate / targetRate;
    const size_t outCount = std::max<size_t>(1, static_cast<size_t>(std::llround(static_cast<double>(input.size()) * targetRate / sourceRate)));
    std::vector<float> out(outCount, 0.0f);
    const size_t lastIdx = input.size() - 1;
    for (size_t i = 0; i < outCount; ++i) {
        const double srcPos = static_cast<double>(i) * ratio;
        const size_t idx0 = static_cast<size_t>(srcPos);
        if (idx0 >= lastIdx) {
            out[i] = input[lastIdx];
        } else {
            const float frac = static_cast<float>(srcPos - static_cast<double>(idx0));
            out[i] = input[idx0] + (input[idx0 + 1] - input[idx0]) * frac;
        }
    }
    return out;
}

std::vector<std::vector<float>> renderBinauralOffline(const AudioFileData& source, const std::vector<StereoIR>& irs,
                                                      std::function<void(double)> progress) {
    const int usedChannels = std::min(source.channelCount(), static_cast<int>(irs.size()));
    if (usedChannels <= 0 || source.frameCount() <= 0) {
        throw std::runtime_error("源文件没有可用于渲染的声道，或当前会话没有可用 IR。");
    }

    size_t maxIR = 0;
    for (int ch = 0; ch < usedChannels; ++ch) {
        maxIR = std::max(maxIR, std::max(irs[static_cast<size_t>(ch)].left.size(),
                                         irs[static_cast<size_t>(ch)].right.size()));
    }
    if (maxIR == 0) {
        throw std::runtime_error("IR 数据为空。");
    }

    const size_t outputFrames = static_cast<size_t>(source.frameCount()) + maxIR - 1;
    std::vector<float> left(outputFrames, 0.0f);
    std::vector<float> right(outputFrames, 0.0f);

    for (int ch = 0; ch < usedChannels; ++ch) {
        const std::vector<float> convL = convolve(source.channels[static_cast<size_t>(ch)], irs[static_cast<size_t>(ch)].left);
        const std::vector<float> convR = convolve(source.channels[static_cast<size_t>(ch)], irs[static_cast<size_t>(ch)].right);
        const size_t lenL = std::min(outputFrames, convL.size());
        const size_t lenR = std::min(outputFrames, convR.size());
        for (size_t i = 0; i < lenL; ++i) {
            left[i] += convL[i];
        }
        for (size_t i = 0; i < lenR; ++i) {
            right[i] += convR[i];
        }
        if (progress) {
            progress(static_cast<double>(ch + 1) / static_cast<double>(usedChannels));
        }
    }

    const float renderPeak = std::max(peakMagnitude(left), peakMagnitude(right));
    if (renderPeak > 0.0f) {
        const float scale = 0.98f / renderPeak;
        for (float& s : left) {
            s *= scale;
        }
        for (float& s : right) {
            s *= scale;
        }
    }

    return {std::move(left), std::move(right)};
}

}  // namespace DSP

// ---------------------------------------------------------------------------
// PartitionedStereoConvolver
// ---------------------------------------------------------------------------
PartitionedStereoConvolver::PartitionedStereoConvolver(const std::vector<StereoIR>& irBank, int inputChannels,
                                                       int blockSize, float outputGain)
    : inputChannels_(inputChannels),
      activeChannels_(std::min(inputChannels, static_cast<int>(irBank.size()))),
      blockSize_(blockSize) {
    if (inputChannels_ <= 0 || activeChannels_ <= 0) {
        throw std::runtime_error("无效的卷积通道数。");
    }
    int maxIR = blockSize_;
    for (int ch = 0; ch < activeChannels_; ++ch) {
        const auto& ir = irBank[static_cast<size_t>(ch)];
        maxIR = std::max(maxIR, static_cast<int>(std::max(ir.left.size(), ir.right.size())));
    }
    irLength_ = maxIR;
    outputBuffer_.assign(static_cast<size_t>(blockSize_) * 2, 0.0f);

    std::vector<float> leftIR(static_cast<size_t>(activeChannels_) * maxIR, 0.0f);
    std::vector<float> rightIR(static_cast<size_t>(activeChannels_) * maxIR, 0.0f);
    for (int ch = 0; ch < activeChannels_; ++ch) {
        const auto& ir = irBank[static_cast<size_t>(ch)];
        if (!ir.left.empty()) {
            std::memcpy(leftIR.data() + static_cast<size_t>(ch) * maxIR, ir.left.data(),
                        ir.left.size() * sizeof(float));
        }
        if (!ir.right.empty()) {
            std::memcpy(rightIR.data() + static_cast<size_t>(ch) * maxIR, ir.right.data(),
                        ir.right.size() * sizeof(float));
        }
    }

    char errorBuffer[512] = {0};
    handle_ = RTConvolverCreate(inputChannels_, activeChannels_, blockSize_, leftIR.data(), rightIR.data(), maxIR,
                                outputGain, errorBuffer, static_cast<int>(sizeof(errorBuffer)));
    if (handle_ == nullptr) {
        throw std::runtime_error(errorBuffer[0] != '\0' ? errorBuffer : "未知实时卷积初始化错误。");
    }
}

PartitionedStereoConvolver::~PartitionedStereoConvolver() {
    if (handle_ != nullptr) {
        RTConvolverDestroy(handle_);
        handle_ = nullptr;
    }
}

PartitionedStereoConvolver::PartitionedStereoConvolver(PartitionedStereoConvolver&& other) noexcept
    : handle_(other.handle_),
      inputChannels_(other.inputChannels_),
      activeChannels_(other.activeChannels_),
      blockSize_(other.blockSize_),
      irLength_(other.irLength_),
      outputBuffer_(std::move(other.outputBuffer_)) {
    other.handle_ = nullptr;
    other.inputChannels_ = 0;
    other.activeChannels_ = 0;
    other.blockSize_ = 0;
    other.irLength_ = 0;
}

PartitionedStereoConvolver& PartitionedStereoConvolver::operator=(PartitionedStereoConvolver&& other) noexcept {
    if (this != &other) {
        if (handle_ != nullptr) {
            RTConvolverDestroy(handle_);
        }
        handle_ = other.handle_;
        inputChannels_ = other.inputChannels_;
        activeChannels_ = other.activeChannels_;
        blockSize_ = other.blockSize_;
        irLength_ = other.irLength_;
        outputBuffer_ = std::move(other.outputBuffer_);
        other.handle_ = nullptr;
        other.inputChannels_ = 0;
        other.activeChannels_ = 0;
        other.blockSize_ = 0;
        other.irLength_ = 0;
    }
    return *this;
}

std::vector<float> PartitionedStereoConvolver::process(const std::vector<float>& interleavedInput, int frames) {
    if (frames != blockSize_ || static_cast<int>(interleavedInput.size()) != frames * inputChannels_) {
        throw std::runtime_error("实时卷积块尺寸与输入不匹配。");
    }
    processInPlace(interleavedInput.data(), frames, outputBuffer_.data());
    return outputBuffer_;
}

void PartitionedStereoConvolver::processInPlace(const float* interleavedInput, int frames, float* interleavedOutput) {
    if (handle_ == nullptr) {
        throw std::runtime_error("卷积器未初始化。");
    }
    if (frames != blockSize_ || interleavedInput == nullptr || interleavedOutput == nullptr) {
        throw std::runtime_error("实时卷积块尺寸与输入不匹配。");
    }
    char errorBuffer[512] = {0};
    if (!RTConvolverProcess(handle_, interleavedInput, frames, interleavedOutput, errorBuffer,
                            static_cast<int>(sizeof(errorBuffer)))) {
        throw std::runtime_error(errorBuffer[0] != '\0' ? errorBuffer : "未知实时卷积错误。");
    }
}

// ---------------------------------------------------------------------------
// HeadTrackedSpeakerRemapper
// ---------------------------------------------------------------------------
HeadTrackedSpeakerRemapper::HeadTrackedSpeakerRemapper(int inputChannels)
    : inputChannels_(std::max(0, inputChannels)),
      smoothed_(static_cast<size_t>(inputChannels_ * inputChannels_), 0.0f),
      target_(static_cast<size_t>(inputChannels_ * inputChannels_), 0.0f),
      scratch_(static_cast<size_t>(inputChannels_), 0.0f) {
    resetIdentity();
}

void HeadTrackedSpeakerRemapper::resetIdentity() {
    std::fill(smoothed_.begin(), smoothed_.end(), 0.0f);
    for (int i = 0; i < inputChannels_; ++i) {
        smoothed_[static_cast<size_t>(i * inputChannels_ + i)] = 1.0f;
    }
}

void HeadTrackedSpeakerRemapper::computeTarget(const HeadTrackingState& state, float* matrixOut) const {
    const int count = inputChannels_;
    std::fill(matrixOut, matrixOut + static_cast<size_t>(count * count), 0.0f);
    if (count <= 0) {
        return;
    }

    const auto defaults = SpeakerDirection::defaultStudio916();
    std::vector<SpeakerDirection> layout(static_cast<size_t>(count));
    std::vector<DirectionVector> vectors(static_cast<size_t>(count));

    for (int idx = 0; idx < count; ++idx) {
        bool found = false;
        for (const auto& entry : state.layout) {
            if (entry.channel == idx) {
                layout[static_cast<size_t>(idx)] = entry;
                found = true;
                break;
            }
        }
        if (!found) {
            if (idx < static_cast<int>(defaults.size())) {
                layout[static_cast<size_t>(idx)] = defaults[static_cast<size_t>(idx)];
            } else {
                layout[static_cast<size_t>(idx)] = {idx, "Ch" + std::to_string(idx + 1), 0.0, 0.0, true};
            }
        }
        vectors[static_cast<size_t>(idx)] =
            vectorFromAzEl(layout[static_cast<size_t>(idx)].azimuth, layout[static_cast<size_t>(idx)].elevation);
    }

    struct Candidate {
        int channel;
        double distance;
    };
    std::vector<Candidate> ranked;
    ranked.reserve(static_cast<size_t>(count));

    for (int source = 0; source < count; ++source) {
        if (!layout[static_cast<size_t>(source)].participatesInHeadTracking) {
            matrixOut[static_cast<size_t>(source * count + source)] = 1.0f;
            continue;
        }
        const DirectionVector rotated =
            rotateInverseHead(vectors[static_cast<size_t>(source)], state.yaw, state.pitch, state.roll);

        ranked.clear();
        for (int dst = 0; dst < count; ++dst) {
            if (!layout[static_cast<size_t>(dst)].participatesInHeadTracking) {
                continue;
            }
            const double dot = std::max(-1.0, std::min(1.0, rotated.dot(vectors[static_cast<size_t>(dst)])));
            ranked.push_back({dst, std::acos(dot)});
        }
        std::sort(ranked.begin(), ranked.end(),
                  [](const Candidate& a, const Candidate& b) { return a.distance < b.distance; });

        if (ranked.empty()) {
            matrixOut[static_cast<size_t>(source * count + source)] = 1.0f;
            continue;
        }
        if (ranked.front().distance < 0.0001) {
            matrixOut[static_cast<size_t>(source * count + ranked.front().channel)] = 1.0f;
            continue;
        }

        const size_t k = std::min<size_t>(4, ranked.size());
        double weights[4] = {0.0, 0.0, 0.0, 0.0};
        double sumSq = 0.0;
        for (size_t i = 0; i < k; ++i) {
            const double safeDist = std::max(ranked[i].distance, 0.0001);
            const double w = 1.0 / (safeDist * safeDist);
            weights[i] = w;
            sumSq += w * w;
        }
        const double energy = std::sqrt(sumSq);
        if (energy <= 0.0) {
            matrixOut[static_cast<size_t>(source * count + source)] = 1.0f;
        } else {
            for (size_t i = 0; i < k; ++i) {
                matrixOut[static_cast<size_t>(source * count + ranked[i].channel)] =
                    static_cast<float>(weights[i] / energy);
            }
        }
    }
}

std::vector<float> HeadTrackedSpeakerRemapper::targetMatrix(const HeadTrackingState& state) const {
    std::vector<float> mat(static_cast<size_t>(inputChannels_ * inputChannels_), 0.0f);
    if (!state.enabled) {
        for (int i = 0; i < inputChannels_; ++i) {
            mat[static_cast<size_t>(i * inputChannels_ + i)] = 1.0f;
        }
        return mat;
    }
    computeTarget(state, mat.data());
    return mat;
}

std::vector<float> HeadTrackedSpeakerRemapper::process(const std::vector<float>& block, const HeadTrackingState& state) {
    if (inputChannels_ <= 0 || block.empty()) {
        return block;
    }
    const int frames = static_cast<int>(block.size()) / inputChannels_;
    std::vector<float> out(block.size());
    process(block.data(), out.data(), frames, state);
    return out;
}

void HeadTrackedSpeakerRemapper::process(const float* inputBlock, float* outputBlock, int frames,
                                         const HeadTrackingState& state) {
    if (inputChannels_ <= 0 || frames <= 0 || inputBlock == nullptr || outputBlock == nullptr) {
        return;
    }
    if (!state.enabled) {
        resetIdentity();
        if (outputBlock != inputBlock) {
            std::memcpy(outputBlock, inputBlock, static_cast<size_t>(frames * inputChannels_) * sizeof(float));
        }
        return;
    }

    computeTarget(state, target_.data());
    constexpr float kSmoothCoeff = 0.18f;
    const size_t totalEntries = smoothed_.size();
    for (size_t idx = 0; idx < totalEntries; ++idx) {
        smoothed_[idx] += (target_[idx] - smoothed_[idx]) * kSmoothCoeff;
    }

    for (int frame = 0; frame < frames; ++frame) {
        const float* srcFrame = inputBlock + static_cast<size_t>(frame) * inputChannels_;
        std::fill(scratch_.begin(), scratch_.end(), 0.0f);
        for (int src = 0; src < inputChannels_; ++src) {
            const float sample = srcFrame[src];
            if (sample == 0.0f) {
                continue;
            }
            const float* row = smoothed_.data() + static_cast<size_t>(src) * inputChannels_;
            for (int dst = 0; dst < inputChannels_; ++dst) {
                scratch_[static_cast<size_t>(dst)] += sample * row[dst];
            }
        }
        float* dstFrame = outputBlock + static_cast<size_t>(frame) * inputChannels_;
        std::memcpy(dstFrame, scratch_.data(), static_cast<size_t>(inputChannels_) * sizeof(float));
    }
}

}  // namespace ir16
