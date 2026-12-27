#pragma once

// A DLSS game's HUD, for the headset's frame interpolation: what alvr_foveation.dll in the game
// hands the streamer, through a named file mapping (tools/choicetest/hud_reference/HudAnalysis.h says what it means).
//
// The STREAMER makes the mapping while it wants the HUD (frame interpolation with its motion
// choice); the DLL only opens it, and works only while it exists and `wanted` is 1. Per frame the
// game submits, the DLL takes at its Submit the eye texture (the picture with the HUD) and the
// color DLSS made for the same frame (NVIDIA Streamline's upscaled output, the picture before the
// HUD was drawn), halves both twice by linear blits on the game's queue and analyses them there
// right away (foveation/hud_analysis.hlsl, about 1.6 ms of GPU): the HUD mask and, against the
// frame before, the HUD's motion per tile. Only those come here.
//
// Version 1 (2026-12-05, a few hours) handed over the quarter pictures themselves and the streamer
// analysed them: the 23 MB a frame and the wait behind the game's GPU work made the result ~23 ms
// late, after the motion choice had gone out.
//
// Writing a slot: sequence odd, the fields, sequence even again, then `latest`. A reader copies a
// slot and keeps it only if its sequence was even and unchanged across the copy.

#include <stdint.h>

#define ALVR_GAME_HUD_MAPPING_NAME L"Local\\ALVR_GameHud"
// The frame's HUD key (v4, 2026-12-11), the DLL's number of the game's Submit (AlvrGameHudSlot::frame):
// the DLL writes it at every right eye Submit into a mapping of its own process (this prefix plus the
// process ID in decimal, one uint64_t), where the OpenXR runtime in the same process reads it at the
// game's xrEndFrame and hands it with the frame (AlvrXrFrame::hudKey) to ALVR-Host, which puts it
// into ALVR_HOST_HUD_KEY_NAME right before it submits the frame to the driver. The driver so knows
// for every stream frame exactly which game frame's mask belongs to it.
#define ALVR_HUD_KEY_MAPPING_PREFIX L"Local\\ALVR_HudKey_"
#define ALVR_HOST_HUD_KEY_NAME L"Local\\ALVR_HostFrameHudKey"
// An auto-reset event (made by the streamer with the mapping) the DLL sets after each capture it
// published, so the streamer starts its analysis at once instead of polling.
#define ALVR_GAME_HUD_EVENT_NAME L"Local\\ALVR_GameHudPublished"
#define ALVR_GAME_HUD_MAGIC 0x44554841u // "AHUD"
#define ALVR_GAME_HUD_VERSION 4u
// Six (v4, 2026-12-11): a stream frame comes ~25-35 ms after its Submit, and its mask is looked up
// by the frame's key then (two to three Submits later at 3x).
#define ALVR_GAME_HUD_SLOTS 6
// The analysed picture (a quarter of the eye texture, both eyes side by side) at most: 3072 x 1280.
#define ALVR_GAME_HUD_MAX_MASK (1536u * 640u)  // its 2x2 blocks
#define ALVR_GAME_HUD_TILE 32u                 // pixels of the quarter per motion tile
#define ALVR_GAME_HUD_MAX_TILES (96u * 40u)

// The tiles hold the motion from the frame before (frame - 1); without, only the mask is valid.
#define ALVR_GAME_HUD_TILES_VALID 1u

struct AlvrGameHudSlot {
    volatile uint32_t sequence;
    uint32_t flags;          // ALVR_GAME_HUD_*
    uint64_t frame;          // the game's Submits so far (OpenVR right eye), this one included
    int64_t qpc;             // QueryPerformanceCounter at that Submit
    uint32_t processId;
    uint32_t width;          // the analysed picture (quarter of the eye texture), both eyes (even)
    uint32_t height;
    uint32_t textureWidth;   // the eye texture(s) as submitted, both eyes side by side
    uint32_t textureHeight;
    // Per eye (0 left, 1 right): the part of the analysed picture it fills, 0..1.
    float bounds[2][4];      // uMin, vMin, uMax, vMax
    uint32_t tilesX;         // ceil(width / ALVR_GAME_HUD_TILE)
    uint32_t tilesY;
    uint32_t reserved;
    // QueryPerformanceCounter when the GPU was through with the frame (the DLL's analysis runs
    // right after the game's own work on its queue). The streamer pairs its frames by it: a stream
    // frame shows the game frame finished last before it arrived (No Man's Sky 2026-12-05: a frame
    // reaches the streamer ~24 ms after its Submit, after the NEXT frame's Submit, so pairing by the
    // Submit took the wrong one, and the HUD moved a frame ahead).
    int64_t gpuDoneQpc;
    // Per 2x2 block of the analysed picture, (height / 2) rows of (width / 2): 1 where HUD.
    uint8_t mask[ALVR_GAME_HUD_MAX_MASK];
    // Per tile, tilesY rows of tilesX: x, y, where the HUD content of the frame before is now,
    // relative (pixels of the analysed picture); NaN where the tile has no HUD motion of its own
    // (its blocks keep the scene's motion). The mask then holds only HUD the motion explains.
    float tiles[ALVR_GAME_HUD_MAX_TILES * 2];
};

struct AlvrGameHudShared {
    uint32_t magic;
    uint32_t version;
    volatile uint32_t latest; // the slot written last, plus 1; 0 while none is
    // Set by the streamer: the DLL works while it is 1.
    volatile uint32_t wanted;
    AlvrGameHudSlot slots[ALVR_GAME_HUD_SLOTS];
};
