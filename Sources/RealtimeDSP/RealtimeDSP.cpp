#include "RealtimeDSP.h"

#include <Accelerate/Accelerate.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void writeError(char *destination, int capacity, const std::string &message) {
    if (destination == nullptr || capacity <= 0) {
        return;
    }
    const auto count = std::min<int>(capacity - 1, static_cast<int>(message.size()));
    std::memcpy(destination, message.data(), static_cast<size_t>(count));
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

    explicit Spectrum(int size) : real(static_cast<size_t>(size), 0.0f), imag(static_cast<size_t>(size), 0.0f) {}

    void clear() {
        std::fill(real.begin(), real.end(), 0.0f);
        std::fill(imag.begin(), imag.end(), 0.0f);
    }
};

class FFTPlan {
public:
    explicit FFTPlan(int fftSize) : fftSize_(fftSize), log2n_(checkedLog2(fftSize)) {
        setup_ = vDSP_create_fftsetup(static_cast<vDSP_Length>(log2n_), kFFTRadix2);
        if (setup_ == nullptr) {
            throw std::runtime_error("Unable to create FFT setup.");
        }
    }

    FFTPlan(const FFTPlan &) = delete;
    FFTPlan &operator=(const FFTPlan &) = delete;

    ~FFTPlan() {
        if (setup_ != nullptr) {
            vDSP_destroy_fftsetup(setup_);
        }
    }

    void fftReal(const float *input, int inputCount, Spectrum &output) const {
        if (inputCount > fftSize_) {
            throw std::runtime_error("Input block is larger than FFT size.");
        }
        output.clear();
        if (input != nullptr && inputCount > 0) {
            std::memcpy(output.real.data(), input, static_cast<size_t>(inputCount) * sizeof(float));
        }
        transform(output, true);
    }

    void ifftToReal(Spectrum &spectrum, std::vector<float> &output) const {
        transform(spectrum, false);
        const float scale = 1.0f / static_cast<float>(fftSize_);
        output.resize(static_cast<size_t>(fftSize_));
        vDSP_vsmul(
            spectrum.real.data(),
            1,
            &scale,
            output.data(),
            1,
            static_cast<vDSP_Length>(fftSize_)
        );
    }

private:
    void transform(Spectrum &spectrum, bool forward) const {
        DSPSplitComplex split {
            spectrum.real.data(),
            spectrum.imag.data()
        };
        vDSP_fft_zip(
            setup_,
            &split,
            1,
            static_cast<vDSP_Length>(log2n_),
            forward ? FFT_FORWARD : FFT_INVERSE
        );
    }

    int fftSize_;
    int log2n_;
    FFTSetup setup_ = nullptr;
};

inline float clampSample(float value) {
    return std::min(1.0f, std::max(-1.0f, value));
}

void accumulateMultiply(const Spectrum &input, const Spectrum &kernel, Spectrum &output) {
    const auto count = output.real.size();
    const float *ar = input.real.data();
    const float *ai = input.imag.data();
    const float *br = kernel.real.data();
    const float *bi = kernel.imag.data();
    float *orv = output.real.data();
    float *oiv = output.imag.data();

    for (size_t index = 0; index < count; ++index) {
        const float rr = ar[index] * br[index] - ai[index] * bi[index];
        const float ii = ar[index] * bi[index] + ai[index] * br[index];
        orv[index] += rr;
        oiv[index] += ii;
    }
}

} // namespace

struct RTConvolver {
    int inputChannels = 0;
    int activeChannels = 0;
    int blockSize = 0;
    int fftSize = 0;
    int partitionCount = 0;
    int ringIndex = 0;
    float outputGain = 1.0f;

    FFTPlan fftPlan;
    std::vector<std::vector<Spectrum>> leftPartitions;
    std::vector<std::vector<Spectrum>> rightPartitions;
    std::vector<std::vector<Spectrum>> history;

    Spectrum accumLeft;
    Spectrum accumRight;
    Spectrum inputSpectrumScratch;
    std::vector<float> channelBlock;
    std::vector<float> timeLeft;
    std::vector<float> timeRight;
    std::vector<float> overlapLeft;
    std::vector<float> overlapRight;

    RTConvolver(
        int inputChannelsIn,
        int activeChannelsIn,
        int blockSizeIn,
        const float *leftIR,
        const float *rightIR,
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
          inputSpectrumScratch(blockSizeIn * 2),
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
                const float *leftBase = leftIR + channel * irLength + start;
                const float *rightBase = rightIR + channel * irLength + start;
                fftPlan.fftReal(count > 0 ? leftBase : nullptr, count, leftPart);
                fftPlan.fftReal(count > 0 ? rightBase : nullptr, count, rightPart);
                leftPartitions[static_cast<size_t>(channel)].push_back(std::move(leftPart));
                rightPartitions[static_cast<size_t>(channel)].push_back(std::move(rightPart));
                history[static_cast<size_t>(channel)].emplace_back(fftSize);
            }
        }
    }

    void process(const float *interleavedInput, int frames, float *interleavedOutput) {
        if (interleavedInput == nullptr || interleavedOutput == nullptr) {
            throw std::runtime_error("Null audio buffer.");
        }
        if (frames != blockSize) {
            throw std::runtime_error("Realtime block size mismatch.");
        }

        for (int channel = 0; channel < activeChannels; ++channel) {
            for (int frame = 0; frame < blockSize; ++frame) {
                channelBlock[static_cast<size_t>(frame)] = interleavedInput[frame * inputChannels + channel];
            }
            fftPlan.fftReal(channelBlock.data(), blockSize, history[static_cast<size_t>(channel)][static_cast<size_t>(ringIndex)]);
        }

        accumLeft.clear();
        accumRight.clear();

        for (int channel = 0; channel < activeChannels; ++channel) {
            for (int partition = 0; partition < partitionCount; ++partition) {
                const int historyIndex = (ringIndex - partition + partitionCount) % partitionCount;
                const Spectrum &input = history[static_cast<size_t>(channel)][static_cast<size_t>(historyIndex)];
                accumulateMultiply(input, leftPartitions[static_cast<size_t>(channel)][static_cast<size_t>(partition)], accumLeft);
                accumulateMultiply(input, rightPartitions[static_cast<size_t>(channel)][static_cast<size_t>(partition)], accumRight);
            }
        }

        fftPlan.ifftToReal(accumLeft, timeLeft);
        fftPlan.ifftToReal(accumRight, timeRight);

        for (int frame = 0; frame < blockSize; ++frame) {
            interleavedOutput[frame * 2] = clampSample((timeLeft[static_cast<size_t>(frame)] + overlapLeft[static_cast<size_t>(frame)]) * outputGain);
            interleavedOutput[frame * 2 + 1] = clampSample((timeRight[static_cast<size_t>(frame)] + overlapRight[static_cast<size_t>(frame)]) * outputGain);
        }

        std::memcpy(overlapLeft.data(), timeLeft.data() + blockSize, static_cast<size_t>(blockSize) * sizeof(float));
        std::memcpy(overlapRight.data(), timeRight.data() + blockSize, static_cast<size_t>(blockSize) * sizeof(float));
        ringIndex = (ringIndex + 1) % partitionCount;
    }
};

extern "C" RTConvolver *RTConvolverCreate(
    int inputChannels,
    int activeChannels,
    int blockSize,
    const float *leftIR,
    const float *rightIR,
    int irLength,
    float outputGain,
    char *errorMessage,
    int errorMessageCapacity
) {
    try {
        return new RTConvolver(inputChannels, activeChannels, blockSize, leftIR, rightIR, irLength, outputGain);
    } catch (const std::exception &error) {
        writeError(errorMessage, errorMessageCapacity, error.what());
        return nullptr;
    } catch (...) {
        writeError(errorMessage, errorMessageCapacity, "Unknown C++ convolver creation failure.");
        return nullptr;
    }
}

extern "C" void RTConvolverDestroy(RTConvolver *convolver) {
    delete convolver;
}

extern "C" bool RTConvolverProcess(
    RTConvolver *convolver,
    const float *interleavedInput,
    int frames,
    float *interleavedOutput,
    char *errorMessage,
    int errorMessageCapacity
) {
    try {
        if (convolver == nullptr) {
            throw std::runtime_error("Convolver is not initialized.");
        }
        convolver->process(interleavedInput, frames, interleavedOutput);
        return true;
    } catch (const std::exception &error) {
        writeError(errorMessage, errorMessageCapacity, error.what());
        return false;
    } catch (...) {
        writeError(errorMessage, errorMessageCapacity, "Unknown C++ convolver processing failure.");
        return false;
    }
}
