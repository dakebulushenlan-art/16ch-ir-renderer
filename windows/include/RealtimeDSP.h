// RealtimeDSP.h - C ABI for the uniform partitioned stereo FFT convolver.
// Identical to Sources/RealtimeDSP/include/RealtimeDSP.h. Implemented in
// windows/src/core/RealtimeDSP.cpp with a self-contained radix-2 FFT.
//
// Layout contract:
//   leftIR / rightIR : activeChannels * irLength floats, index = channel * irLength + sample
//   interleavedInput : frames * inputChannels floats (frame-interleaved)
//   interleavedOutput: frames * 2 floats (L, R interleaved), hard-clipped to [-1, 1] after outputGain
//   frames must equal blockSize (power of two). One handle is stateful and not thread-safe.
#ifndef REALTIME_DSP_H
#define REALTIME_DSP_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RTConvolver RTConvolver;

RTConvolver *RTConvolverCreate(
    int inputChannels,
    int activeChannels,
    int blockSize,
    const float *leftIR,
    const float *rightIR,
    int irLength,
    float outputGain,
    char *errorMessage,
    int errorMessageCapacity
);

void RTConvolverDestroy(RTConvolver *convolver);

bool RTConvolverProcess(
    RTConvolver *convolver,
    const float *interleavedInput,
    int frames,
    float *interleavedOutput,
    char *errorMessage,
    int errorMessageCapacity
);

#ifdef __cplusplus
}
#endif

#endif
