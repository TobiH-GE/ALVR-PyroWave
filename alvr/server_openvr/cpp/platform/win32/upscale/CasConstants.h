#pragma once

#include <cstdint>

// The constants of AMD FidelityFX CAS (cas/ffx_cas.h) for cas/cas.hlsl, in a file of their own as
// FsrConstants: CAS comes with its own, older ffx_a.h.

// From an input of inputWidth x inputHeight to outputWidth x outputHeight (the same for sharpening
// alone); sharpness 0..1 (1 the sharpest).
void AlvrCasConstants(uint32_t const0[4], uint32_t const1[4], float sharpness, float inputWidth, float inputHeight, float outputWidth,
                      float outputHeight);
