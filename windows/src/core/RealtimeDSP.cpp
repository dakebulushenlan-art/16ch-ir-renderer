// RealtimeDSP.cpp - Self-contained pure C++17 uniform partitioned stereo FFT convolver.
// Replaces Apple Accelerate vDSP with a built-in radix-2 Cooley-Tukey FFT while
// preserving the exact C ABI and numerical scaling (1/N on IFFT, overlap-add, [-1, 1] clamp)
// of Sources/RealtimeDSP/RealtimeDSP.cpp.

#include "RealtimeDSP.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

constexpr double kPi = 3.14159265358979323846;

void writeError(char* destination, int capacity, const std::string& message) {
    if (destination == nullptr || capacity <= 0) {
        return;
    }
    const int count = std::min<int>(capacity - 1, static_cast<int>(message.size()));
    if (count > 0) {
        std::memcpy(destination, message.data(), static_cast<size_t>(count));
    }
    destination[count] = '\0';
}

int checkedLog2(int value) {
    if (value <= 0 || (value & (value - 1)) != 0) {
        throw std::runtime_error("FFT size must be a power of two.");
    }
    int result = 0;
    while ((1 << result) < value) {
        result += 1;
    }
    return result;
}

struct Spectrum {
    std::vector<float> real;
    std::vector<float> imag;

    Spectrum() = default;
    explicit Spectrum(int size)
        : real(static_cast<size_t>(size), 0.0f),
          imag(static_cast<size_t>(size), 0.0f) {}

    void clear() {
        std::fill(real.begin(), real.end(), 0.0f);
        std::fill(imag.begin(), imag.end(), 0.0f);
    }
};

class Radix2FFTPlan {
public:
    explicit Radix2FFTPlan(int fftSize)
        : fftSize_(fftSize),
          log2n_(checkedLog2(fftSize)),
          bitReverse_(static_cast<size_t>(fftSize), 0),
          cosTable_(static_cast<size_t>(fftSize / 2), 0.0f),
          sinTable_(static_cast<size_t>(fftSize / 2), 0.0f) {
        for (int i = 0; i < fftSize_; ++i) {
            int rev = 0;
            int x = i;
            for (int bit = 0; bit < log2n_; ++bit) {
                rev = (rev << 1) | (x & 1);
                x >>= 1;
            }
            bitReverse_[static_cast<size_t>(i)] = rev;
        }
        const int half = fftSize_ / 2;
        for (int k = 0; k < half; ++k) {
            const double angle = 2.0 * kPi * static_cast<double>(k) / static_cast<double>(fftSize_);
            cosTable_[static_cast<size_t>(k)] = static_cast<float>(std::cos(angle));
            sinTable_[static_cast<size_t>(k)] = static_cast<float>(std::sin(angle));
        }
    }

    void fftReal(const float* input, int inputCount, Spectrum& output) const {
        if (inputCount > fftSize_) {
            throw std::runtime_error("Input block is larger than FFT size.");
        }
        output.clear();
        if (input != nullptr && inputCount > 0) {
            std::memcpy(output.real.data(), input, static_cast<size_t>(inputCount) * sizeof(float));
        }
        transform(output.real.data(), output.imag.data(), false);
    }

    void ifftToReal(Spectrum& spectrum, std::vector<float>& output) const {
        transform(spectrum.real.data(), spectrum.imag.data(), true);
        const float scale = 1.0f / static_cast<float>(fftSize_);
        output.resize(static_cast<size_t>(fftSize_));
        const float* src = spectrum.real.data();
        float* dst = output.data();
        for (int i = 0; i < fftSize_; ++i) {
            dst[i] = src[i] * scale;
        }
    }

private:
    void transform(float* real, float* imag, bool inverse) const {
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

    int fftSize_;
    int log2n_;
    std::vector<int> bitReverse_;
    std::vector<float> cosTable_;
    std::vector<float> sinTable_;
};

inline float clampSample(float value) {
    return std::min(1.0f, std::max(-1.0f, value));
}

void accumulateMultiply(const Spectrum& input, const Spectrum& kernel, Spectrum& output) {
    const size_t count = output.real.size();
    const float* ar = input.real.data();
    const float* ai = input.imag.data();
    const float* br = kernel.real.data();
    const float* bi = kernel.imag.data();
    float* orv = output.real.data();
    float* oiv = output.imag.data();

    for (size_t index = 0; index < count; ++index) {
        const float rr = ar[index] * br[index] - ai[index] * bi[index];
        const float ii = ar[index] * bi[index] + ai[index] * br[index];
        orv[index] += rr;
        oiv[index] += ii;
    }
}

}  // namespace

struct RTConvolver {
    int inputChannels = 0;
    int activeChannels = 0;
    int blockSize = 0;
    int fftSize = 0;
    int partitionCount = 0;
    int ringIndex = 0;
    float outputGain = 1.0f;

    Radix2FFTPlan fftPlan;
    std::vector<std::vector<Spectrum>> leftPartitions;
    std::vector<std::vector<Spectrum>> rightPartitions;
    std::vector<std::vector<Spectrum>> history;

    Spectrum accumLeft;
    Spectrum accumRight;
    std::vector<float> channelBlock;
    std::vector<float> timeLeft;
    std::vector<float> timeRight;
    std::vector<float> overlapLeft;
    std::vector<float> overlapRight;

    RTConvolver(
        int inputChannelsIn,
        int activeChannelsIn,
        int blockSizeIn,
        const float* leftIR,
        const float* rightIR,
        int irLength,
        float gain
    )
        : inputChannels(inputChannelsIn),
          activeChannels(activeChannelsIn),
          blockSize(blockSizeIn),
          fftSize(blockSizeIn * 2),
          partitionCount(std::max(1, static_cast<int>(std::ceil(static_cast<double>(irLength) / static_cast<double>(blockSizeIn))))),
          outputGain(gain),
          fftPlan(blockSizeIn * 2),
          accumLeft(blockSizeIn * 2),
          accumRight(blockSizeIn * 2),
          channelBlock(static_cast<size_t>(blockSizeIn), 0.0f),
          timeLeft(static_cast<size_t>(blockSizeIn * 2), 0.0f),
          timeRight(static_cast<size_t>(blockSizeIn * 2), 0.0f),
          overlapLeft(static_cast<size_t>(blockSizeIn), 0.0f),
          overlapRight(static_cast<size_t>(blockSizeIn), 0.0f) {
        if (inputChannels <= 0 || activeChannels <= 0 || activeChannels > inputChannels) {
            throw std::runtime_error("Invalid channel count.");
        }
        if (blockSize <= 0 || (blockSize & (blockSize - 1)) != 0) {
            throw std::runtime_error("Block size must be a power of two.");
        }
        if (leftIR == nullptr || rightIR == nullptr || irLength <= 0) {
            throw std::runtime_error("Invalid IR data.");
        }

        leftPartitions.resize(static_cast<size_t>(activeChannels));
        rightPartitions.resize(static_cast<size_t>(activeChannels));
        history.resize(static_cast<size_t>(activeChannels));

        for (int channel = 0; channel < activeChannels; ++channel) {
            leftPartitions[static_cast<size_t>(channel)].reserve(static_cast<size_t>(partitionCount));
            rightPartitions[static_cast<size_t>(channel)].reserve(static_cast<size_t>(partitionCount));
            history[static_cast<size_t>(channel)].reserve(static_cast<size_t>(partitionCount));

            for (int partition = 0; partition < partitionCount; ++partition) {
                const int start = partition * blockSize;
                const int count = std::max(0, std::min(blockSize, irLength - start));
                Spectrum leftPart(fftSize);
                Spectrum rightPart(fftSize);
                const float* leftBase = leftIR + static_cast<size_t>(channel) * irLength + start;
                const float* rightBase = rightIR + static_cast<size_t>(channel) * irLength + start;
                fftPlan.fftReal(count > 0 ? leftBase : nullptr, count, leftPart);
                fftPlan.fftReal(count > 0 ? rightBase : nullptr, count, rightPart);
                leftPartitions[static_cast<size_t>(channel)].push_back(std::move(leftPart));
                rightPartitions[static_cast<size_t>(channel)].push_back(std::move(rightPart));
                history[static_cast<size_t>(channel)].emplace_back(fftSize);
            }
        }
    }

    void process(const float* interleavedInput, int frames, float* interleavedOutput) {
        if (interleavedInput == nullptr || interleavedOutput == nullptr) {
            throw std::runtime_error("Null audio buffer.");
        }
        if (frames != blockSize) {
            throw std::runtime_error("Realtime block size mismatch.");
        }

        for (int channel = 0; channel < activeChannels; ++channel) {
            for (int frame = 0; frame < blockSize; ++frame) {
                channelBlock[static_cast<size_t>(frame)] =
                    interleavedInput[static_cast<size_t>(frame) * inputChannels + channel];
            }
            fftPlan.fftReal(
                channelBlock.data(),
                blockSize,
                history[static_cast<size_t>(channel)][static_cast<size_t>(ringIndex)]
            );
        }

        accumLeft.clear();
        accumRight.clear();

        for (int channel = 0; channel < activeChannels; ++channel) {
            for (int partition = 0; partition < partitionCount; ++partition) {
                const int historyIndex = (ringIndex - partition + partitionCount) % partitionCount;
                const Spectrum& input = history[static_cast<size_t>(channel)][static_cast<size_t>(historyIndex)];
                accumulateMultiply(
                    input,
                    leftPartitions[static_cast<size_t>(channel)][static_cast<size_t>(partition)],
                    accumLeft
                );
                accumulateMultiply(
                    input,
                    rightPartitions[static_cast<size_t>(channel)][static_cast<size_t>(partition)],
                    accumRight
                );
            }
        }

        fftPlan.ifftToReal(accumLeft, timeLeft);
        fftPlan.ifftToReal(accumRight, timeRight);

        for (int frame = 0; frame < blockSize; ++frame) {
            interleavedOutput[frame * 2] =
                clampSample((timeLeft[static_cast<size_t>(frame)] + overlapLeft[static_cast<size_t>(frame)]) * outputGain);
            interleavedOutput[frame * 2 + 1] =
                clampSample((timeRight[static_cast<size_t>(frame)] + overlapRight[static_cast<size_t>(frame)]) * outputGain);
        }

        std::memcpy(overlapLeft.data(), timeLeft.data() + blockSize, static_cast<size_t>(blockSize) * sizeof(float));
        std::memcpy(overlapRight.data(), timeRight.data() + blockSize, static_cast<size_t>(blockSize) * sizeof(float));
        ringIndex = (ringIndex + 1) % partitionCount;
    }
};

extern "C" RTConvolver* RTConvolverCreate(
    int inputChannels,
    int activeChannels,
    int blockSize,
    const float* leftIR,
    const float* rightIR,
    int irLength,
    float outputGain,
    char* errorMessage,
    int errorMessageCapacity
) {
    try {
        return new RTConvolver(inputChannels, activeChannels, blockSize, leftIR, rightIR, irLength, outputGain);
    } catch (const std::exception& error) {
        writeError(errorMessage, errorMessageCapacity, error.what());
        return nullptr;
    } catch (...) {
        writeError(errorMessage, errorMessageCapacity, "Unknown C++ convolver creation failure.");
        return nullptr;
    }
}

extern "C" void RTConvolverDestroy(RTConvolver* convolver) {
    delete convolver;
}

extern "C" bool RTConvolverProcess(
    RTConvolver* convolver,
    const float* interleavedInput,
    int frames,
    float* interleavedOutput,
    char* errorMessage,
    int errorMessageCapacity
) {
    try {
        if (convolver == nullptr) {
            throw std::runtime_error("Convolver is not initialized.");
        }
        convolver->process(interleavedInput, frames, interleavedOutput);
        return true;
    } catch (const std::exception& error) {
        writeError(errorMessage, errorMessageCapacity, error.what());
        return false;
    } catch (...) {
        writeError(errorMessage, errorMessageCapacity, "Unknown C++ convolver processing failure.");
        return false;
    }
}
