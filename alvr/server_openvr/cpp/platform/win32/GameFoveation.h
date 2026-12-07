#pragma once

#include <cstdint>

// Foveated rendering in the game (dashboard tab Rendering): alvr_foveation.dll
// (server_openvr/foveation), loaded into each D3D11 game as it starts, shades coarser towards the
// edges (NVIDIA variable rate shading). The driver tells it where through a shared memory block
// (alvr_server/FoveatedRenderingShared.h), from rendering.json next to session.json, which the
// dashboard rewrites on every change and the driver reads again while the game runs.
namespace GameFoveation {
// Creates the shared block and reads the settings. Once, when the driver loads.
void Init();
// The foveated encoding may have changed (a new connection): the block written again.
void Update();
// The eyes' fields of view (tangents left, right, up, down, all positive): the view axis, the
// center of the radial area.
void SetViewTangents(const float left[4], const float right[4]);
// A new scene application (VREvent_SceneApplicationChanged): its settings, and the DLL loaded
// into it when on.
void OnSceneApplication(uint32_t pid);
// From the driver's frame loop: rendering.json read again when the dashboard changed it.
void Poll();
// The driver unloads: the OpenXR layer no longer listed for new games.
void Shutdown();
// For 2 s after the zones' values changed (the dashboard, a profile being edited): true, with the
// rate grid of both eyes (rates[eye][y][x], AlvrFoveationRate), so that the frame render darkens
// the coarser zones in the stream and they can be seen in the headset.
bool Preview(uint8_t (&rates)[2][128][128]);
// Upscaling (after vrperfkit): the game renders smaller (the DLL lowers its render size, or
// SteamVR's per-application resolution does), and the frame render scales its eyes back up.
enum UpscaleMethod { UpscaleFsr = 0, UpscaleNis = 1, UpscaleCas = 2 };
struct Upscaling {
    bool enabled = false;
    int method = UpscaleFsr;
    float renderScale = 1.f; // per axis, what the DLL gives the game
    float sharpness = 0.7f;  // 0..1
    float radius = 0.6f;     // the area upscaled with the method, the rest bilinear: of the eye's height
};
// The scene application's.
Upscaling CurrentUpscaling();
}
