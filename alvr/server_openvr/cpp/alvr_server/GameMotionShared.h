#pragma once

// A game's own motion vectors, from alvr_foveation.dll in the game to the streamer, through a
// named file mapping either side may create first (the same name and size on both).
//
// The DLL takes them where the game hands them to its upscaler (NVIDIA Streamline: the motion
// vector texture of each DLSS call), averages them over cells of cellPixels x cellPixels render
// pixels on the game's GPU, adds the change of the upscaler's camera jitter, and writes them here
// per frame. Measured offline on No Man's Sky (2026-11-17, four scenes): as 16 px cells they map
// the frame before onto the next one 20-27 % better than the streamer's optical flow on foot, and
// as well as it in the cockpit.
//
// Writing a slot: sequence odd, the fields, sequence even again, then `latest`. A reader copies a
// slot and keeps it only if its sequence was even and unchanged across the copy.

#include <stdint.h>

#define ALVR_GAME_MOTION_MAPPING_NAME L"Local\\ALVR_GameMotion"
#define ALVR_GAME_MOTION_MAGIC 0x564d4741u // "AGMV"
#define ALVR_GAME_MOTION_VERSION 1u
#define ALVR_GAME_MOTION_SLOTS 4
#define ALVR_GAME_MOTION_MAX_CELLS (512 * 256)

// The vectors include the camera's own motion (head and player), as Streamline's
// cameraMotionIncluded says; without it they are the scene's motion alone.
#define ALVR_GAME_MOTION_CAMERA_INCLUDED 1u

struct AlvrGameMotionSlot {
    volatile uint32_t sequence;
    uint32_t flags;          // ALVR_GAME_MOTION_*
    uint64_t frame;          // the game's upscaler calls so far, this one included (1 the first)
    int64_t qpc;             // QueryPerformanceCounter when the game recorded the call (render thread)
    uint64_t submits;        // right eye submits the DLL had seen by then (OpenVR or OpenXR)
    uint32_t processId;
    uint32_t renderWidth;    // the vectors' texture, both eyes side by side when the game renders so
    uint32_t renderHeight;
    uint32_t cellPixels;
    uint32_t cellsX;         // ceil(renderWidth / cellPixels)
    uint32_t cellsY;
    float jitter[2];         // the upscaler's camera jitter of this frame and of the one before, in
    float jitterBefore[2];   // render pixels; their difference is added to the vectors already
    // Per cell, row by row: where its content was in the frame before, relative to the cell, in
    // render pixels (x right, y down): before = here + vector.
    float vectors[ALVR_GAME_MOTION_MAX_CELLS * 2];
};

struct AlvrGameMotionShared {
    uint32_t magic;
    uint32_t version;
    volatile uint32_t latest; // the slot written last, plus 1; 0 while none is
    uint32_t reserved;
    AlvrGameMotionSlot slots[ALVR_GAME_MOTION_SLOTS];
};
