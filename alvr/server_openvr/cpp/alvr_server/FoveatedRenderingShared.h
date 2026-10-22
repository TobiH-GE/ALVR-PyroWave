#pragma once

// Foveated rendering in the game (alvr_foveation.dll, loaded into it by the driver): what the
// driver tells the DLL, through a named file mapping both open. The driver writes it whenever the
// settings or the game change, the DLL checks it on every frame.

#include <stdint.h>

#define ALVR_FOVEATION_MAPPING_NAME L"Local\\ALVR_FoveatedRendering"
#define ALVR_FOVEATION_MAGIC 0x31524641u // "AFR1"
#define ALVR_FOVEATION_VERSION 4u
#define ALVR_FOVEATION_GRID 128
#define ALVR_FOVEATION_EXCLUDED 16

// Shading rate indices, as the DLL hands them to NVIDIA's rate table: pixels per shade, x by y.
enum AlvrFoveationRate : uint8_t {
    ALVR_RATE_1X1 = 0,
    ALVR_RATE_2X1 = 1, // 2 wide: half the horizontal resolution
    ALVR_RATE_1X2 = 2, // 2 high: half the vertical resolution
    ALVR_RATE_2X2 = 3,
    ALVR_RATE_4X2 = 4,
    ALVR_RATE_2X4 = 5,
    ALVR_RATE_4X4 = 6,
};

inline uint8_t AlvrFoveationRateIndex(int rx, int ry) {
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
    static const uint8_t x[7] = { 1, 2, 1, 2, 4, 2, 4 };
    return index < 7 ? x[index] : 1;
}

inline int AlvrFoveationRateY(uint8_t index) {
    static const uint8_t y[7] = { 1, 1, 2, 2, 2, 4, 4 };
    return index < 7 ? y[index] : 1;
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
    // rendering off: the DLL, which the OpenXR loader brings into every OpenXR game, stays out of
    // them entirely (no hooks), for games with an anti-cheat the DLL does not recognize.
    char excluded[ALVR_FOVEATION_EXCLUDED][64];
};
