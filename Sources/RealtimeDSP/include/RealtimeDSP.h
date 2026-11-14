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
