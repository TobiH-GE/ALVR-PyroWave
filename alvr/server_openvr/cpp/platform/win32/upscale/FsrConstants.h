#pragma once

#include <cstdint>

// The constants of AMD FidelityFX Super Resolution 1 (ffx_fsr1.h) for the shaders in this
// directory, computed in a file of their own: ffx_a.h's CPU half defines a great many macros.

// EASU (upscaling) from the input rectangle (x, y, width, height) of a texture of textureWidth x
// textureHeight to outputWidth x outputHeight: con0..con3, as FsrEasuConOffset.
void AlvrFsrEasuConstants(uint32_t con[16], float inputX, float inputY, float inputWidth, float inputHeight,
                          float textureWidth, float textureHeight, float outputWidth, float outputHeight);

// RCAS (sharpening): sharpness 0..1 (1 the sharpest), as vrperfkit maps it to stops.
void AlvrFsrRcasConstants(uint32_t con[4], float sharpness);
