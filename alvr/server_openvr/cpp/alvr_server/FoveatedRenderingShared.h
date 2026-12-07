#pragma once

// Foveated rendering in the game (alvr_foveation.dll, loaded into it by the driver): what the
// driver tells the DLL, through a named file mapping both open. The driver writes it whenever the
// settings or the game change, the DLL checks it on every frame.

#include <stdint.h>

#define ALVR_FOVEATION_MAPPING_NAME L"Local\\ALVR_FoveatedRendering"
#define ALVR_FOVEATION_MAGIC 0x31524641u // "AFR1"
#define ALVR_FOVEATION_VERSION 7u
#define ALVR_FOVEATION_GRID 128
#define ALVR_FOVEATION_EXCLUDED 16
#define ALVR_FOVEATION_SCALED 16

// Shading rate indices, as the DLL hands them to NVIDIA's rate table: pixels per shade, x by y.
enum AlvrFoveationRate : uint8_t {
    ALVR_RATE_1X1 = 0,
    ALVR_RATE_2X1 = 1, // 2 wide: half the horizontal resolution
    ALVR_RATE_1X2 = 2, // 2 high: half the vertical resolution
    ALVR_RATE_2X2 = 3,
    ALVR_RATE_4X2 = 4,
    ALVR_RATE_2X4 = 5,
    ALVR_RATE_4X4 = 6,
    // Not rendered at all: the edges the lenses do not show (setting "Hide the edges the lenses
    // do not show"). NVIDIA culls these tiles (D3D11, Vulkan NV); elsewhere they are 4x4.
    ALVR_RATE_CULL = 7,
};

// Per axis 8 stands for "not rendered" (ALVR_RATE_CULL): coarser than any rate, so a tile that
// touches a rendered cell is rendered.
inline uint8_t AlvrFoveationRateIndex(int rx, int ry) {
    if (rx >= 8 && ry >= 8) return ALVR_RATE_CULL;
    // Rates NVIDIA does not offer (4x1, 1x4) fall back to the next finer one.
    if (rx >= 4 && ry >= 4) return ALVR_RATE_4X4;
    if (rx >= 4 && ry >= 2) return ALVR_RATE_4X2;
    if (rx >= 2 && ry >= 4) return ALVR_RATE_2X4;
    if (rx >= 2 && ry >= 2) return ALVR_RATE_2X2;
    if (rx >= 2) return ALVR_RATE_2X1;
    if (ry >= 2) return ALVR_RATE_1X2;
    return ALVR_RATE_1X1;
}

inline int AlvrFoveationRateX(uint8_t index) {
    static const uint8_t x[8] = { 1, 2, 1, 2, 4, 2, 4, 8 };
    return index < 8 ? x[index] : 1;
}

inline int AlvrFoveationRateY(uint8_t index) {
    static const uint8_t y[8] = { 1, 1, 2, 2, 2, 4, 4, 8 };
    return index < 8 ? y[index] : 1;
}

struct AlvrFoveationShared {
    uint32_t magic;
    uint32_t version;
    // Odd while the driver writes; the DLL takes a copy only between two equal even values.
    volatile uint32_t sequence;
    // 0: the DLL leaves the game's shading as it is.
    uint32_t enabled;
    // For games rendering each eye into a target of its own that is not the submitted texture:
    // per frame, the order of those targets, 'L', 'R' or 'S' (skip). Empty: first half left,
    // second half right.
    char eyeOrder[32];
    // Per eye (0 left, 1 right), the rate index (AlvrFoveationRate) for each cell of the eye's
    // view as the game renders it: 0..1 across the eye's field of view, x to the right, y down.
    uint8_t rate[2][ALVR_FOVEATION_GRID][ALVR_FOVEATION_GRID];
    // Programs (file names in lower case, empty when unused) whose game profile turns foveated
    // rendering and upscaling off: the DLL, which the OpenXR loader brings into every OpenXR game,
    // stays out of them entirely (no hooks), for games with an anti-cheat the DLL does not
    // recognize.
    char excluded[ALVR_FOVEATION_EXCLUDED][64];
    // Upscaling (vrperfkit's renderScale): the DLL lowers the render size the game is told by
    // this factor per axis, and the driver scales the eyes back up when it composes the frame.
    // Per program (lower case file names, empty when unused) whose profile upscales, and for
    // programs without a profile; 0 or 1: unchanged. Read when the game asks, before it is the
    // scene application.
    char scaledExe[ALVR_FOVEATION_SCALED][64];
    float scaledRenderScale[ALVR_FOVEATION_SCALED];
    float defaultRenderScale;
    // The MIP bias for those programs (and the default): log2 of the render scale times the
    // profile's strength (negative, 0 none), so textures keep the detail they would have at the
    // full render size. The DLL gives it to the game's samplers with anisotropic filtering and no
    // bias of their own (D3D11 when the game binds them, so changes show at once; Vulkan and D3D12
    // when it creates them).
    float scaledMipBias[ALVR_FOVEATION_SCALED];
    float defaultMipBias;
};
