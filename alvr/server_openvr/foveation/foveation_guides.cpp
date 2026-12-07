// What a game could tell the streamer about its picture besides the picture: depth and motion
// vectors, which frame generation needs most where optical flow guesses (text on surfaces, grids,
// thin objects, what is in front at an edge). This only LOOKS and writes what it finds to
// alvr_foveation.log, in lines starting with "Guides:", once per finding; nothing in the game or
// the picture is changed. It answers, per game, whether taking these over is worth building:
//   - a depth layer with the projection layers of an OpenXR game (XR_KHR_composition_layer_depth),
//     or motion vectors and depth for Meta's space warp (XR_FB_space_warp);
//   - the libraries of DLSS, FSR and XeSS in the game's process: a game that upscales with them
//     hands them depth and motion vectors per pixel every frame (what OFXR-Bridge takes, by its
//     README). An upscaler built into the game itself (FSR 2 often is) does not show here.

#include "foveation_internal.h"

#include <atomic>
#include <mutex>
#include <set>
#include <string>

namespace fov {
namespace {

struct Library {
    const char* file;
    const char* what;
};
const Library kLibraries[] = {
    { "nvngx_dlss.dll", "DLSS Super Resolution" },
    { "nvngx_dlssd.dll", "DLSS Ray Reconstruction" },
    { "nvngx_dlssg.dll", "DLSS Frame Generation" },
    { "_nvngx.dll", "NVIDIA NGX, which runs DLSS" },
    { "nvngx.dll", "NVIDIA NGX, which runs DLSS (or a tool's stand-in for it)" },
    { "sl.interposer.dll", "NVIDIA Streamline" },
    { "sl.dlss.dll", "NVIDIA Streamline with DLSS" },
    { "ffx_fsr2_api_x64.dll", "FSR 2" },
    { "ffx_fsr2_api_dx12_x64.dll", "FSR 2 for Direct3D 12" },
    { "ffx_fsr2_api_dx11_x64.dll", "FSR 2 for Direct3D 11" },
    { "ffx_fsr2_api_vk_x64.dll", "FSR 2 for Vulkan" },
    { "ffx_fsr3upscaler_x64.dll", "FSR 3 upscaler" },
    { "amd_fidelityfx_dx12.dll", "FidelityFX (FSR 3.1) for Direct3D 12" },
    { "amd_fidelityfx_vk.dll", "FidelityFX (FSR 3.1) for Vulkan" },
    { "amd_fidelityfx_upscaler_dx12.dll", "FidelityFX upscaler (FSR 4)" },
    { "libxess.dll", "XeSS" },
    { "libxess_dx11.dll", "XeSS for Direct3D 11" },
};

std::mutex g_guidesMutex;
std::set<std::string> g_reported;
std::atomic<ULONGLONG> g_nextLook { 0 };
ULONGLONG g_firstLook = 0;
bool g_noneReported = false;
int g_framesWithoutDepth = 0;

// Under g_guidesMutex: true the first time for this key.
bool Once(const std::string& key) {
    return g_reported.insert(key).second;
}

} // namespace

bool GuidesOnly() {
    // Parked (2026-11-17) with the game's own motion vectors: never the look-only mode in this build.
    const bool parked = true;
    if (parked) {
        return false;
    }
    static const bool only = [] {
        const std::string& temp = TempDir();
        return !temp.empty() && GetFileAttributesA((temp + "alvr_guides_probe").c_str()) != INVALID_FILE_ATTRIBUTES;
    }();
    return only;
}

// Every frame (cheap): looks every five seconds, since games load an upscaler when it is turned
// on in their settings.
void GuidesTick() {
    const ULONGLONG now = GetTickCount64();
    if (now < g_nextLook.load()) {
        return;
    }
    g_nextLook = now + 5000;
    if (GuidesOnly()) {
        GuidesStreamlineTick();
    }
    std::lock_guard<std::mutex> lock(g_guidesMutex);
    if (g_firstLook == 0) {
        g_firstLook = now;
        Log("Guides: looking for depth and motion vectors this game could hand over (only looking, nothing is changed)\n");
    }
    bool any = false;
    for (const Library& library : kLibraries) {
        if (GetModuleHandleA(library.file) == nullptr) {
            continue;
        }
        any = true;
        if (Once(library.file)) {
            Log("Guides: %s is loaded (%s): while it upscales, the game hands it depth and motion vectors per pixel\n",
                library.file, library.what);
        }
    }
    if (!any && !g_noneReported && now - g_firstLook > 60000) {
        g_noneReported = true;
        Log("Guides: after a minute no DLSS, FSR or XeSS library is loaded (one built into the game itself would not show; "
            "it is looked for again when the game's settings change)\n");
    }
}

// An OpenXR game's instance: the extensions it asked for.
void GuidesOpenXrExtensions(const char* const* names, uint32_t count) {
    std::string list;
    bool depth = false, warp = false;
    for (uint32_t i = 0; i < count && names != nullptr; i++) {
        if (names[i] == nullptr) {
            continue;
        }
        list += list.empty() ? "" : ", ";
        list += names[i];
        depth = depth || strcmp(names[i], "XR_KHR_composition_layer_depth") == 0;
        warp = warp || strcmp(names[i], "XR_FB_space_warp") == 0;
    }
    std::lock_guard<std::mutex> lock(g_guidesMutex);
    if (Once("xr extensions " + list)) {
        Log("Guides: OpenXR game; it asked for %s%s (extensions: %.700s)\n",
            depth ? "the depth layer extension" : "no depth layer extension",
            warp ? " and for space warp (motion vectors)" : "", list.c_str());
    }
}

// A frame of an OpenXR game: the depth layer with its projection layer, if any.
void GuidesOpenXrFrame(bool hasDepth, uint32_t width, uint32_t height, float nearZ, float farZ, float minDepth, float maxDepth,
                       bool hasSpaceWarp, uint32_t warpWidth, uint32_t warpHeight) {
    std::lock_guard<std::mutex> lock(g_guidesMutex);
    if (hasDepth) {
        g_framesWithoutDepth = 0;
        char key[160];
        snprintf(key, sizeof(key), "xr depth %ux%u %g %g %g %g", width, height, nearZ, farZ, minDepth, maxDepth);
        if (Once(key)) {
            Log("Guides: OpenXR depth layer with the picture: %ux%u per eye, near %g, far %g, depth range %g to %g\n",
                width, height, nearZ, farZ, minDepth, maxDepth);
        }
    } else if (g_framesWithoutDepth >= 0 && ++g_framesWithoutDepth == 300) {
        g_framesWithoutDepth = -1;
        Log("Guides: OpenXR game, 300 frames without a depth layer: it does not hand its depth to OpenXR\n");
    }
    if (hasSpaceWarp) {
        char key[64];
        snprintf(key, sizeof(key), "xr warp %ux%u", warpWidth, warpHeight);
        if (Once(key)) {
            Log("Guides: OpenXR space warp with the picture: motion vectors and depth, %ux%u per eye\n", warpWidth, warpHeight);
        }
    }
}

} // namespace fov
