#include "CasConstants.h"

#include <cmath>

#define A_CPU 1
#include "cas/ffx_a.h"
#include "cas/ffx_cas.h"

void AlvrCasConstants(uint32_t const0[4], uint32_t const1[4], float sharpness, float inputWidth, float inputHeight, float outputWidth,
                      float outputHeight) {
    CasSetup(const0, const1, sharpness, inputWidth, inputHeight, outputWidth, outputHeight);
}
