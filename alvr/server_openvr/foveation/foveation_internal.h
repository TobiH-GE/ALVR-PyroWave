#pragma once

// What the parts of alvr_foveation.dll share: the log, the eyes as the game submits them, the
// driver's parameters, and which shading rate pattern a render target needs. The graphics APIs
// (alvr_foveation.cpp for D3D11, foveation_vulkan.cpp for Vulkan) turn the pattern into their
// own shading rate images.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "openvr.h"

#include "../cpp/alvr_server/FoveatedRenderingShared.h"

struct ID3D11Device;
struct ID3D12Device;
struct ID3D12Resource;
struct ID3D12CommandQueue;

namespace fov {

// %TEMP%\alvr_foveation.log, shared by every game the DLL runs in.
void Log(const char* format, ...);
// foveation_guides.cpp: only looks for depth and motion vectors the game could hand over, and
// logs what it finds ("Guides:" lines).
// The file alvr_guides_probe is in the temp directory: the DLL only looks (GuidesTick every few
// seconds from its own thread) and hooks nothing, whatever the driver's settings say.
bool GuidesOnly();
// foveation_guides_streamline.cpp: in the look-only mode, reads along at NVIDIA Streamline's
// calls (which textures hold depth and motion vectors, with which camera).
void GuidesStreamlineTick();
// The look-only mode's thread; does not return.
void GuidesLoop();
// The look-only mode's Submit (the only thing it hooks): the HUD experiment's copies.
void GuidesSubmit(vr::EVREye eye, const vr::Texture_t* texture);
// The upscaled color last named to Streamline (type 4): false when none was.
bool GuidesUpscaled(uint64_t& image, uint32_t& layout, uint32_t& width, uint32_t& height, uint32_t& format);
// DLSS calls (Streamline's slEvaluateFeature for DLSS) since the game started.
uint64_t GuidesDlssCalls();
// foveation_hud_capture.cpp: the HUD capture for the streamer (GameHudShared.h), at every Submit
// of an OpenVR Vulkan game (OpenComposite's included) while the streamer wants it; numbers every
// frame for the runtime (the frame's HUD key, see ALVR_HUD_KEY_MAPPING_PREFIX).
void HudSubmit(vr::EVREye eye, const vr::Texture_t* texture, const vr::VRTextureBounds_t* bounds);
void GuidesTick();
void GuidesOpenXrExtensions(const char* const* names, uint32_t count);
void GuidesOpenXrFrame(bool hasDepth, uint32_t width, uint32_t height, float nearZ, float farZ, float minDepth, float maxDepth,
                       bool hasSpaceWarp, uint32_t warpWidth, uint32_t warpHeight);

// %TEMP%\ (with its backslash), found once; empty when there is none.
const std::string& TempDir();
// Whether the file %TEMP%\<name> exists, which a diagnosis started by hand puts there; it is
// removed then. Asked on every Submit, so looked for at most every 250 ms per name.
bool TakeTrigger(const char* name);

enum class Layout { None, Separate, Combined, Array };

struct EyeSubmit {
    // ID3D11Texture2D* or VkImage.
    void* texture = nullptr;
    UINT width = 0, height = 0, arraySize = 0;
    vr::VRTextureBounds_t bounds { 0, 0, 1, 1 };
    bool valid = false;
};

// Everything below under g_mutex.
extern std::mutex g_mutex;
extern EyeSubmit g_eyes[2];
extern Layout g_layout;
// The driver's parameters as last read (on the right eye's Submit).
extern AlvrFoveationShared g_params;
// Every image of each eye's swapchain (OpenXR): a game renders into the one it acquired, while the
// last submitted one is another.
extern std::set<void*> g_eyeImages[2];

// Set when the DLL came in as an OpenXR API layer (foveation_openxr.cpp): the eyes come from
// xrEndFrame, and the OpenVR Submit (which SteamVR's OpenXR runtime calls itself) is left alone.
extern std::atomic<bool> g_openXr;

// Set when the game itself asks openvr_api.dll for its interfaces: an OpenVR game. Through
// OpenComposite (OpenVR -> OpenXR) the layer is in it too, but the eyes still come from the
// game's own Submit, as under SteamVR: xrEndFrame only carries OpenComposite's copies of them,
// not the targets the game renders into.
extern std::atomic<bool> g_openVrGame;

// The eyes as a frame hands them over (OpenVR's Submit, or xrEndFrame made into one).
void SubmitEye(vr::EVREye eye, const vr::Texture_t* texture, const vr::VRTextureBounds_t* bounds, vr::EVRSubmitFlags flags);

bool InitMinHook();
// Whether the ALVR driver runs (its shared block opened, once): without it the DLL does nothing.
bool DriverPresent();
// Whether the game has an anti-cheat (its files near the executable): then the DLL does nothing.
bool AntiCheatProcess();
// Whether the game's profile turns foveated rendering and upscaling off: then the DLL does nothing
// either.
bool ExcludedProcess();
// Upscaling: the render size the game is told (OpenVR's recommended render target size, OpenXR's
// recommended image rectangle), lowered by the render scale of its profile; the driver scales the
// eyes back up. `api` names the call, for the log.
void ScaleRenderSize(uint32_t& width, uint32_t& height, const char* api);
// Upscaling's MIP bias for the game's texture samplers (negative, 0 none): the driver's value now.
float MipBias();

// --- MIP bias (foveation_mipbias.cpp): the game's textures as detailed as at the full render size ---

// Whether a sampler gets the bias: anisotropic filtering, mip levels to choose from, no bias of
// its own and no comparison (shadow maps). Post-processing never filters anisotropically, so the
// passes that read a texture at an exact level keep it.
bool MipBiasWanted(bool anisotropic, float maxAnisotropy, float bias, float minLod, float maxLod, bool comparison);
// D3D11: the samplers the game binds for pixel shaders, swapped for copies with the bias (on the
// immediate and the deferred contexts). Once per process.
void D3d11MipBiasInstall(ID3D11Device* device);
// The driver's value read again (on each Submit): D3D11's copies follow it at once.
void D3d11MipBiasRefresh();
// D3D12: samplers created in descriptor heaps and the static samplers of root signatures, from
// then on. Once per process.
void D3d12MipBiasInstall(ID3D12Device* device);
// What a pattern depends on besides its target and the driver's parameters: the eyes' layout,
// sizes and bounds. Games with dynamic resolution switch between a few bounds all the time, so
// patterns are kept per key rather than rebuilt.
uint64_t EyesKey();

// Which pattern a render target needs (`texture` as in EyeSubmit, its size and array layers):
// 0, 1 a target of the left or right eye alone; 2 one target holding both eyes (the submitted
// combined texture, or twice the width of the separate ones); 3 an array target, slice = eye;
// -1 none (not an eye target, or foveation off). PatternData also knows 4: as 2, the left eye's
// place as fine as either eye needs it, for passes drawing either eye there (Unreal's
// post-processing renders each eye into the left half of a target of both); and 5: a target of
// one eye's size, as fine as either eye needs it (one pattern for all targets of a size). With `count`, the per-eye targets of a frame are
// counted to tell the eyes apart by their order; without, such a target gets -1.
int TargetKind(void* texture, UINT width, UINT height, UINT arraySize, bool count = true);

// The pattern a target needs by its size alone (one pattern shared by every target of a size):
// 2 both eyes, 5 one eye's size (either eye), -1 none.
int SizeKind(UINT width, UINT height);

// The rate index (AlvrFoveationRate) of each tile of a target of `kind` and size, tiles of
// tileWidth x tileHeight pixels: slices x tilesY x tilesX bytes.
std::vector<uint8_t> PatternData(int kind, UINT width, UINT height, UINT tileWidth, UINT tileHeight, UINT& tilesX, UINT& tilesY,
                                 UINT& slices);

// Share of tiles at full rate in a pattern, in percent, for the log.
double FullRatePercent(const std::vector<uint8_t>& data);

// --- The 4x4 check (foveation_probe.cpp): games drawing nothing where the shading is 4x4 ---

// The coarsest shading per axis the patterns may use now: 4, or 2 while the check tries 2x2 and
// for the rest of the run in a game that failed it. Under g_mutex, as all below.
int CoarsestRate();
// At a frame's end (the right eye's Submit): the check goes on. `patternsUsed`: whether the frame
// rendered with a pattern at all (the check starts only once it does).
void ProbeFrameEnd(bool patternsUsed);
// Whether the check wants this frame's left eye sampled.
bool ProbeWanted();
// A 4x4 pixel block of the left eye's texture to sample: where the pattern has 4x4, or full rate.
struct ProbePoint {
    uint32_t x = 0, y = 0;
    bool coarse = false, fine = false;
};
// The blocks to sample in a left eye texture of this size.
void ProbePoints(uint32_t width, uint32_t height, std::vector<ProbePoint>& points);
// Their brightness (0..1, the mean of each block), in the same order.
void ProbeSampled(const std::vector<ProbePoint>& points, const std::vector<float>& luma);
// The texture cannot be sampled (its format): no check.
void ProbeUnavailable(const char* why);

// --- D3D12 (foveation_d3d12.cpp) ---

// Hooks D3D12CreateDevice, so the game's render target views are known from the start. False
// while the game has no D3D12 loaded.
bool D3d12InstallHooks();
// A device of the game (an OpenXR session's): the hooks, if they are not in place yet.
void D3d12InitDevice(ID3D12Device* device);
// From a frame's eye (OpenVR's Submit or xrEndFrame): its device, and at the frame's end the
// patterns it asked for, uploaded on the queue the game hands over. Called under g_mutex.
void D3d12OnSubmit(ID3D12Resource* eyeTexture, ID3D12CommandQueue* queue, bool frameEnd);

// --- Vulkan (foveation_vulkan.cpp) ---

// Hooks vkCreateDevice, so the game's device gets NVIDIA's shading rate image: as early as possible,
// before the game creates its device. False when the game has no Vulkan loaded.
bool VulkanInstallHooks();
// From a Submit of a Vulkan eye texture: the device and queue for building the patterns the frame
// asked for. Called under g_mutex.
void VulkanOnSubmit(const vr::VRVulkanTextureData_t& data, bool frameEnd);

} // namespace fov
