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
}
