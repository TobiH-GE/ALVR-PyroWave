#include "FsrConstants.h"

#include <cmath>

#define A_CPU
#include "ffx_a.h"
#include "ffx_fsr1.h"

void AlvrFsrEasuConstants(uint32_t con[16], float inputX, float inputY, float inputWidth, float inputHeight,
                          float textureWidth, float textureHeight, float outputWidth, float outputHeight) {
    FsrEasuConOffset(con, con + 4, con + 8, con + 12, inputWidth, inputHeight, textureWidth, textureHeight, outputWidth,
                     outputHeight, inputX, inputY);
}

void AlvrFsrRcasConstants(uint32_t con[4], float sharpness) {
    // RCAS counts in stops of reduction, 0 the sharpest (vrperfkit: 2 - 2 * sharpness).
    FsrRcasCon(con, 2.f - 2.f * sharpness);
}
