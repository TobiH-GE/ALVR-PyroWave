#pragma once

// ALVR-Host <-> ALVR's OpenXR runtime (alvr-openxr-runtime: VDXR with an ALVR backend in place of
// LibOVR, in the game's process). The same file is in both repositories; ALVR_XR_VERSION tells
// them apart when one changes.
//
// The host makes the mapping and the two events and writes `host`: what the headset is (eye size,
// field of view, eye positions, display rate, the GPU), its pose as the driver reports it, and the
// last vsync (set after each PostPresent). The runtime writes `frame` after each xrEndFrame: per
// eye the shared texture (a legacy D3D11 shared handle of its swapchain image), the rectangle the
// eye covers, the pose it was rendered with, and a fence value that tells the host when the GPU is
// done with it (a shared D3D11 fence, its handle duplicated into the host's process).
//
// Writing `host` or `frame`: sequence + 1 (odd), the fields, sequence + 1 (even). A reader copies
// and keeps the copy only if sequence was even and unchanged.

#include <stdint.h>

#define ALVR_XR_MAPPING_NAME L"Local\\ALVR_OpenXR"
#define ALVR_XR_VSYNC_EVENT_NAME L"Local\\ALVR_OpenXR_Vsync" // auto-reset, set by the host
#define ALVR_XR_FRAME_EVENT_NAME L"Local\\ALVR_OpenXR_Frame" // auto-reset, set by the runtime
#define ALVR_XR_MAGIC 0x52584c41u                          // "ALXR"
#define ALVR_XR_VERSION 6u

struct AlvrXrPose {
    float orientation[4]; // x, y, z, w
    float position[3];    // meters
    float linearVelocity[3];
    float angularVelocity[3];
};

// AlvrXrController::buttons and ::touches (per hand: A/B are X/Y on the left controller).
#define ALVR_XR_INPUT_A 0x1u
#define ALVR_XR_INPUT_B 0x2u
#define ALVR_XR_INPUT_THUMBSTICK 0x4u
#define ALVR_XR_INPUT_MENU 0x8u      // the system / application menu button (buttons only)
#define ALVR_XR_INPUT_TRIGGER 0x10u  // touches only
#define ALVR_XR_INPUT_THUMBREST 0x20u // touches only

// A controller as the driver reports it (Quest 2 Touch emulation: its raw pose).
struct AlvrXrController {
    uint32_t active; // tracked now
    uint32_t buttons;
    uint32_t touches;
    float trigger; // 0..1
    float grip;    // 0..1
    float thumbstick[2];
    AlvrXrPose pose; // tracking space, like the head's
};

// Vibration the app asks for, until it changes (the runtime ends it after the app's duration).
struct AlvrXrHaptics {
    volatile uint32_t sequence; // + 1 on each change
    float frequency;            // Hz
    float amplitude;            // 0..1, 0: stop
};

struct AlvrXrHost {
    volatile uint32_t sequence;
    uint32_t processId;
    uint32_t headsetActive; // the HMD is activated: the fields below are the headset's
    uint32_t havePose;      // a pose has come since
    int64_t adapterLuid;    // the GPU the driver encodes on (the runtime's swapchains must be there)
    uint32_t eyeWidth, eyeHeight; // the driver's recommended render size per eye
    float displayRate;            // Hz
    float fov[2][4];              // per eye tangents, all positive: left, right, up, down
    float eyePosition[2][3];      // eye in head space, meters
    AlvrXrPose head;
    double headTime;      // QPC seconds when the driver reported it
    double vsyncTime;     // QPC seconds of the last vsync (after the driver's PostPresent)
    double vsyncPeriod;   // seconds
    uint64_t vsyncCount;
    AlvrXrController controllers[2]; // left, right
    float renderScale;               // factor on eyeWidth/eyeHeight the runtime recommends (the game's resolution override, up to 4), 0: 1
    // The lens mask the runtime gives the game (its visibility mask / FOV stencil): on, and the
    // visible circle's radius around each eye's view axis (1 is half the eye's width).
    uint32_t lensMask;
    float lensRadius;
};

struct AlvrXrEye {
    uint64_t texture;        // legacy D3D11 shared handle, 0: no image for this eye
    uint32_t viewFormat;     // DXGI format to read it with
    uint32_t textureWidth, textureHeight;
    int32_t x, y, width, height; // the eye's rectangle in the texture
    AlvrXrPose pose;         // the eye's pose the app rendered with (head space of the tracking origin)
    float fov[4];            // the tangents it rendered with: left, right, up, down
};

// A flat or curved picture the app puts over its scene (an OpenXR quad or cylinder layer: menus,
// loading screens, subtitles). Its texture is premultiplied unless it is the frame's first layer.
#define ALVR_XR_LAYER_QUAD 1u
#define ALVR_XR_LAYER_CYLINDER 2u
#define ALVR_XR_LAYER_HEAD_LOCKED 0x1u // pose relative to the head (else tracking space)
#define ALVR_XR_LAYER_LEFT_ONLY 0x2u
#define ALVR_XR_LAYER_RIGHT_ONLY 0x4u
#define ALVR_XR_LAYER_OPAQUE 0x8u      // the frame's first layer: no blending
#define ALVR_XR_MAX_LAYERS 8u

struct AlvrXrLayer {
    uint32_t type;
    uint32_t flags;
    uint64_t texture; // legacy D3D11 shared handle
    uint32_t viewFormat;
    uint32_t textureWidth, textureHeight;
    int32_t x, y, width, height; // the picture's rectangle in the texture
    AlvrXrPose pose;             // quad: its centre; cylinder: its axis' centre
    float size[2];               // quad: width, height (metres); cylinder: radius, central angle (radians)
    float aspectRatio;           // cylinder: arc length / height
};

struct AlvrXrFrame {
    volatile uint32_t sequence;
    uint32_t processId;
    uint64_t frameIndex;
    uint64_t fence;      // shared ID3D11Fence handle, valid in the host's process
    uint64_t fenceValue; // the GPU is done with the images once the fence reaches this
    AlvrXrEye eyes[2];   // without a projection layer: texture 0, pose and fov the head's now (for the layers)
    uint32_t hasProjection;
    uint32_t layerCount;                    // layers over the projection, in the app's order
    AlvrXrLayer layers[ALVR_XR_MAX_LAYERS];
    // v6 (2026-12-11): the frame's HUD key, alvr_foveation.dll's number of the game's Submit, read
    // from its mapping in the game's process (GameHudShared.h, ALVR_HUD_KEY_MAPPING_PREFIX); 0: none.
    uint64_t hudKey;
};

struct AlvrXrShared {
    uint32_t magic;
    uint32_t version;
    AlvrXrHost host;
    AlvrXrFrame frame;
    volatile uint32_t runtimeConnected; // a runtime has a session open (it sets and clears this)
    uint32_t runtimeProcessId;
    AlvrXrHaptics haptics[2]; // left, right; written by the runtime
};
