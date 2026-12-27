// alvr_foveation.dll: foveated rendering in SteamVR games, through NVIDIA's variable rate shading
// (NVAPI on D3D11, VK_NV_shading_rate_image on Vulkan), loaded into the game by the ALVR driver
// (GameFoveation.cpp) while it runs. The driver says per cell of each eye's view how coarse the
// game may shade (FoveatedRenderingShared.h).
//
// After the approach of vrperfkit (Holger Frydrych, MIT): the game's IVRCompositor::Submit tells
// which textures are the eyes (size, layout, the game's device), and a hook where the game starts
// rendering into a target (D3D11: ID3D11DeviceContext::OMSetRenderTargets; Vulkan: the start of a
// render pass, foveation_vulkan.cpp) sets the shading rate pattern whenever the target is an eye's.
// Unlike vrperfkit, which a proxy DLL loads with the game, this DLL comes in after the game has
// started: it finds the compositor interfaces the game already has through vrclient_x64.dll and
// hooks their Submit.

#include "foveation_internal.h"

#include <psapi.h>
#include <d3d11.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <unordered_map>

#include "MinHook.h"
#include "nvapi.h"

using Microsoft::WRL::ComPtr;

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace fov {

std::mutex g_logMutex;

void Log(const char* format, ...) {
    char message[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    OutputDebugStringA(message);
    std::lock_guard<std::mutex> lock(g_logMutex);
    char path[MAX_PATH];
    const DWORD n = GetTempPathA(MAX_PATH, path);
    if (n == 0 || n > MAX_PATH - 32) {
        return;
    }
    strcat_s(path, "alvr_foveation.log");
    FILE* file = nullptr;
    if (fopen_s(&file, path, "a") != 0 || file == nullptr) {
        return;
    }
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(file, "%02d:%02d:%02d.%03d [%lu] %s", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentProcessId(), message);
    fclose(file);
}

const std::string& TempDir() {
    static const std::string dir = [] {
        char path[MAX_PATH];
        const DWORD n = GetTempPathA(MAX_PATH, path);
        return n == 0 || n >= MAX_PATH ? std::string() : std::string(path, n);
    }();
    return dir;
}

bool TakeTrigger(const char* name) {
    static std::mutex mutex;
    static std::unordered_map<std::string, ULONGLONG> lastLook;
    const ULONGLONG now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(mutex);
        ULONGLONG& last = lastLook[name];
        if (now - last < 250) {
            return false;
        }
        last = now;
    }
    if (TempDir().empty()) {
        return false;
    }
    const std::string path = TempDir() + name;
    if (GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    DeleteFileA(path.c_str());
    return true;
}

std::mutex g_mutex;
EyeSubmit g_eyes[2];
Layout g_layout = Layout::None;
AlvrFoveationShared g_params {};
std::set<void*> g_eyeImages[2];
std::atomic<bool> g_openXr { false };
std::atomic<bool> g_openVrGame { false };

namespace {

// Render targets matching an eye between two Submits of the same frame, for the eye order a game's
// profile may give.
int g_separateTargetsThisFrame = 0;
int g_separateTargetsLastFrame = 0;

bool Matches(UINT actual, UINT wanted) {
    return actual >= wanted && actual <= wanted + 2;
}

// The rate index for a tile spanning u0..u1 x v0..v1 of an eye's view (eye UV, 0..1 across its
// field of view): per axis the finest rate of the driver's grid cells the tile touches, so no
// pixel is shaded coarser than the driver asks.
uint8_t RateAt(const AlvrFoveationShared& p, int eye, float u0, float u1, float v0, float v1) {
    const int n = ALVR_FOVEATION_GRID;
    auto cell = [&](float t) { return std::clamp(int(std::floor(t * n)), 0, n - 1); };
    const int x0 = cell(u0), x1 = cell(u1 - 1e-6f), y0 = cell(v0), y1 = cell(v1 - 1e-6f);
    // 8: not rendered (ALVR_RATE_CULL), only where every cell the tile touches is.
    int rx = 8, ry = 8;
    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            const uint8_t r = p.rate[eye][y][x];
            rx = std::min(rx, AlvrFoveationRateX(r));
            ry = std::min(ry, AlvrFoveationRateY(r));
        }
    }
    return AlvrFoveationRateIndex(rx, ry);
}

// Eye UV of a point of a texture holding the eye inside `b` (OpenVR texture bounds, possibly flipped).
void EyeUv(const vr::VRTextureBounds_t& b, float tu, float tv, float& u, float& v) {
    u = (tu - b.uMin) / (b.uMax - b.uMin);
    v = (tv - b.vMin) / (b.vMax - b.vMin);
}

} // namespace

int TargetKind(void* texture, UINT width, UINT height, UINT arraySize, bool count) {
    if (!g_params.enabled || g_layout == Layout::None) {
        return -1;
    }
    const EyeSubmit& e = g_eyes[0];
    // The size of the submitted texture, or a scaled one: engines render the scene at a lower
    // resolution (Unreal's screen percentage) and scale it up into the submitted texture last. The
    // same proportions above 50 %: at half size and below are effect buffers (DOOM VFR's half-size
    // targets), bloom and blur chains.
    auto fits = [&](UINT wantedWidth, UINT wantedHeight) {
        if (Matches(width, wantedWidth) && Matches(height, wantedHeight)) {
            return true;
        }
        const float sx = float(width) / float(wantedWidth), sy = float(height) / float(wantedHeight);
        return sx > 0.51f && sx < 1.f && std::fabs(sx - sy) < 0.01f;
    };
    if (g_layout == Layout::Array && arraySize >= 2 && fits(e.width, e.height)) {
        return 3;
    }
    if (g_layout == Layout::Combined && arraySize == 1 && fits(e.width, e.height)) {
        return 2;
    }
    if (g_layout == Layout::Separate && arraySize == 1 && fits(2 * e.width, e.height)) {
        return 2;
    }
    if (g_layout == Layout::Separate && arraySize == 1 && fits(e.width, e.height)) {
        // Which eye: the submitted texture itself, else the eye order from the settings, else either
        // eye (as fine as either needs, kind 5). Engines render both eyes one after the other into
        // targets they share, and which eye a pass draws does not show: halving the frame's targets,
        // the target starting each eye and targets owned by one eye all put one eye's pattern on
        // the other eye's passes somewhere (Subnautica's menu one way, its game the other,
        // 2026-10-22).
        if (texture == g_eyes[0].texture || texture == g_eyes[1].texture || g_eyeImages[0].count(texture) || g_eyeImages[1].count(texture)) {
            // Rendered into directly: no need to count.
            return texture == g_eyes[0].texture || g_eyeImages[0].count(texture) ? 0 : 1;
        }
        const size_t orderLength = strnlen(g_params.eyeOrder, sizeof(g_params.eyeOrder));
        if (orderLength == 0) {
            return 5;
        }
        if (!count) {
            return -1;
        }
        const int i = g_separateTargetsThisFrame++;
        const char c = i < int(orderLength) ? char(toupper(g_params.eyeOrder[i])) : 'S';
        return c == 'L' ? 0 : c == 'R' ? 1 : -1;
    }
    return -1;
}

int SizeKind(UINT width, UINT height) {
    if (g_layout == Layout::Array) {
        return TargetKind(nullptr, width, height, 2, false) == 3 ? 5 : -1;
    }
    if (TargetKind(nullptr, width, height, 1, false) == 2) {
        return 2;
    }
    // One eye's size, of separate eye targets: twice the width fits both eyes then.
    return g_layout == Layout::Separate && TargetKind(nullptr, 2 * width, height, 1, false) == 2 ? 5 : -1;
}

std::vector<uint8_t> PatternData(int kind, UINT width, UINT height, UINT tileWidth, UINT tileHeight, UINT& tilesX, UINT& tilesY,
                                 UINT& slices) {
    tilesX = (width + tileWidth - 1) / tileWidth;
    tilesY = (height + tileHeight - 1) / tileHeight;
    slices = kind == 3 ? 2 : 1;
    std::vector<uint8_t> data(size_t(tilesX) * tilesY * slices);
    // 2 while the 4x4 check tries 2x2, and in a game drawing nothing at 4x4.
    const int coarsest = CoarsestRate();
    for (UINT s = 0; s < slices; s++) {
        for (UINT y = 0; y < tilesY; y++) {
            for (UINT x = 0; x < tilesX; x++) {
                // The tile's corners and center in the target, 0..1.
                const float tu0 = float(x * tileWidth) / width;
                const float tu1 = float((x + 1) * tileWidth) / width;
                const float tv0 = float(y * tileHeight) / height;
                const float tv1 = float((y + 1) * tileHeight) / height;
                const float tu = (tu0 + tu1) / 2.f, tv = (tv0 + tv1) / 2.f;
                int eye;
                // Target UV -> the eye's target UV (the eye's own texture or its half).
                float scale = 1.f, offset = 0.f;
                if (kind == 0 || kind == 1) {
                    eye = kind;
                } else if (kind == 5) {
                    eye = 0; // and the other, below
                } else if (kind == 3) {
                    eye = int(s);
                } else if (g_layout == Layout::Combined) {
                    // (Kind 4 as 2, see below.)
                    // Both eyes in one texture, side by side or one above the other (Aces of Thunder):
                    // the eye whose bounds hold the point.
                    const auto& b0 = g_eyes[0].bounds;
                    const bool inLeft = tu >= std::min(b0.uMin, b0.uMax) && tu <= std::max(b0.uMin, b0.uMax)
                        && tv >= std::min(b0.vMin, b0.vMax) && tv <= std::max(b0.vMin, b0.vMax);
                    eye = inLeft ? 0 : 1;
                } else {
                    // Twice the width of the separate eye targets: left half left eye.
                    eye = tu < 0.5f ? 0 : 1;
                    scale = 2.f;
                    offset = eye == 0 ? 0.f : -1.f;
                }
                float ua, va, ub, vb;
                EyeUv(g_eyes[eye].bounds, tu0 * scale + offset, tv0, ua, va);
                EyeUv(g_eyes[eye].bounds, tu1 * scale + offset, tv1, ub, vb);
                const float u0 = std::min(ua, ub), u1 = std::max(ua, ub), v0 = std::min(va, vb), v1 = std::max(va, vb);
                const uint8_t rate = RateAt(g_params, eye, u0, u1, v0, v1);
                int rx = AlvrFoveationRateX(rate), ry = AlvrFoveationRateY(rate);
                if ((kind == 4 && eye == 0) || kind == 5) {
                    // A place drawn into for either eye: as fine as either needs.
                    const uint8_t other = RateAt(g_params, 1, u0, u1, v0, v1);
                    rx = std::min(rx, AlvrFoveationRateX(other));
                    ry = std::min(ry, AlvrFoveationRateY(other));
                }
                // (Not rendered stays so: the 2x2 limit is about what is drawn.)
                data[(size_t(s) * tilesY + y) * tilesX + x] = rx >= 8 && ry >= 8
                    ? uint8_t(ALVR_RATE_CULL)
                    : AlvrFoveationRateIndex(std::min(rx, coarsest), std::min(ry, coarsest));
            }
        }
    }
    return data;
}

uint64_t EyesKey() {
    // FNV-1a over what PatternData reads besides the parameters.
    uint64_t hash = 1469598103934665603ull;
    auto add = [&](const void* data, size_t size) {
        for (size_t i = 0; i < size; i++) {
            hash = (hash ^ static_cast<const uint8_t*>(data)[i]) * 1099511628211ull;
        }
    };
    add(&g_layout, sizeof(g_layout));
    const int coarsest = CoarsestRate();
    add(&coarsest, sizeof(coarsest));
    for (const auto& e : g_eyes) {
        add(&e.width, sizeof(e.width));
        add(&e.height, sizeof(e.height));
        add(&e.arraySize, sizeof(e.arraySize));
        add(&e.bounds, sizeof(e.bounds));
    }
    return hash;
}

double FullRatePercent(const std::vector<uint8_t>& data) {
    size_t full = 0;
    for (uint8_t r : data) full += r == ALVR_RATE_1X1;
    return data.empty() ? 0.0 : 100.0 * double(full) / double(data.size());
}

} // namespace fov

using namespace fov;

namespace {

// --- What the driver says (FoveatedRenderingShared.h) ---

const AlvrFoveationShared* g_shared = nullptr;
uint32_t g_paramsSequence = ~0u;

// A consistent copy, when the driver has written something since sequence `last`.
bool ReadShared(AlvrFoveationShared& out, uint32_t last) {
    if (g_shared == nullptr) {
        return false;
    }
    const uint32_t before = g_shared->sequence;
    if (before == last || (before & 1) != 0) {
        return false;
    }
    MemoryBarrier();
    std::memcpy(&out, (const void*)g_shared, sizeof(out));
    MemoryBarrier();
    return g_shared->sequence == before && out.magic == ALVR_FOVEATION_MAGIC && out.version == ALVR_FOVEATION_VERSION;
}

// --- D3D11: NVAPI variable rate shading ---

ComPtr<ID3D11Device> g_device;
ComPtr<ID3D11DeviceContext> g_context;
bool g_vrsAvailable = false;
bool g_d3dFailed = false;

// Table index (AlvrFoveationRate) -> NVIDIA shading rate. The pattern stores the index per 16x16 tile.
const NV_PIXEL_SHADING_RATE kRates[8] = {
    NV_PIXEL_X1_PER_RASTER_PIXEL,      // 0: 1x1
    NV_PIXEL_X1_PER_2X1_RASTER_PIXELS, // 1: 2 wide
    NV_PIXEL_X1_PER_1X2_RASTER_PIXELS, // 2: 2 high
    NV_PIXEL_X1_PER_2X2_RASTER_PIXELS, // 3
    NV_PIXEL_X1_PER_4X2_RASTER_PIXELS, // 4
    NV_PIXEL_X1_PER_2X4_RASTER_PIXELS, // 5
    NV_PIXEL_X1_PER_4X4_RASTER_PIXELS, // 6
    NV_PIXEL_X0_CULL_RASTER_PIXELS,    // 7: not rendered (the edges the lenses do not show)
};

// The patterns made so far, per target, driver parameters and eyes (EyesKey): a game with dynamic
// resolution switches between a few eye bounds, each of which keeps its pattern.
struct Pattern {
    int kind = -1;
    UINT width = 0, height = 0; // of the target
    uint32_t sequence = 0;
    uint64_t eyes = 0;
    uint64_t lastUsed = 0;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11NvShadingRateResourceView> view;
};
std::vector<Pattern> g_patterns;
uint64_t g_patternUses = 0;
int g_patternLogs = 0;
constexpr size_t kMaxPatterns = 16;

bool BuildPattern(Pattern& pat, int kind, UINT targetWidth, UINT targetHeight) {
    UINT tw, th, slices;
    const std::vector<uint8_t> data = PatternData(kind, targetWidth, targetHeight, NV_VARIABLE_PIXEL_SHADING_TILE_WIDTH,
                                                  NV_VARIABLE_PIXEL_SHADING_TILE_HEIGHT, tw, th, slices);
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = tw;
    td.Height = th;
    td.MipLevels = 1;
    td.ArraySize = slices;
    td.Format = DXGI_FORMAT_R8_UINT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<D3D11_SUBRESOURCE_DATA> init(slices);
    for (UINT s = 0; s < slices; s++) {
        init[s] = { data.data() + size_t(s) * tw * th, tw, 0 };
    }
    if (FAILED(g_device->CreateTexture2D(&td, init.data(), &pat.texture))) {
        Log("Cannot create the shading rate pattern (%ux%u tiles)\n", tw, th);
        return false;
    }
    NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC vd = {};
    vd.version = NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC_VER;
    vd.Format = td.Format;
    if (slices > 1) {
        vd.ViewDimension = NV_SRRV_DIMENSION_TEXTURE2DARRAY;
        vd.Texture2DArray.MipSlice = 0;
        vd.Texture2DArray.FirstArraySlice = 0;
        vd.Texture2DArray.ArraySize = slices;
    } else {
        vd.ViewDimension = NV_SRRV_DIMENSION_TEXTURE2D;
        vd.Texture2D.MipSlice = 0;
    }
    const NvAPI_Status status = NvAPI_D3D11_CreateShadingRateResourceView(g_device.Get(), pat.texture.Get(), &vd, &pat.view);
    if (status != NVAPI_OK) {
        Log("Cannot create the shading rate view (%d)\n", int(status));
        return false;
    }
    // The driver does not order the pattern's upload before the shading rate hardware reads it:
    // without a flush, draws in this command buffer see an all-zero pattern (full rate). Seen on
    // an RTX 5090; patterns are kept, so this happens only for a new one.
    g_context->Flush();
    pat.kind = kind;
    pat.width = targetWidth;
    pat.height = targetHeight;
    pat.sequence = g_params.sequence;
    pat.eyes = EyesKey();
    if (g_patternLogs++ < 24) {
        Log("Shading rate pattern for target %ux%u (kind %d): %ux%u tiles, %.0f %% at full rate\n", targetWidth, targetHeight, kind, tw,
            th, FullRatePercent(data));
    }
    return true;
}

// Patterns a deferred context asked for: made on the immediate context's thread (the next Submit),
// since a new pattern needs a flush of the immediate context.
struct WantedPattern {
    int kind;
    UINT width, height;
};
std::vector<WantedPattern> g_d3dWanted;

// The pattern for a target, made if there is none yet and `build` (on the immediate context's
// thread); otherwise asked for. Null when there is none (yet).
ID3D11NvShadingRateResourceView* PatternFor(int kind, UINT width, UINT height, bool build) {
    const uint64_t eyes = EyesKey();
    for (auto& p : g_patterns) {
        if (p.kind == kind && p.width == width && p.height == height && p.sequence == g_params.sequence && p.eyes == eyes) {
            p.lastUsed = ++g_patternUses;
            return p.view.Get();
        }
    }
    if (!build) {
        if (g_d3dWanted.size() < 8
            && std::none_of(g_d3dWanted.begin(), g_d3dWanted.end(),
                            [&](const WantedPattern& w) { return w.kind == kind && w.width == width && w.height == height; })) {
            g_d3dWanted.push_back({ kind, width, height });
        }
        return nullptr;
    }
    // Patterns of earlier parameters are of no more use; beyond that the least recently used goes.
    g_patterns.erase(std::remove_if(g_patterns.begin(), g_patterns.end(), [](const Pattern& p) { return p.sequence != g_params.sequence; }),
                     g_patterns.end());
    if (g_patterns.size() >= kMaxPatterns) {
        g_patterns.erase(std::min_element(g_patterns.begin(), g_patterns.end(),
                                          [](const Pattern& a, const Pattern& b) { return a.lastUsed < b.lastUsed; }));
    }
    Pattern pat;
    if (!BuildPattern(pat, kind, width, height)) {
        g_d3dFailed = true;
        return nullptr;
    }
    pat.lastUsed = ++g_patternUses;
    g_patterns.push_back(pat);
    return g_patterns.back().view.Get();
}

bool SetRates(ID3D11DeviceContext* context, bool on) {
    NV_D3D11_VIEWPORT_SHADING_RATE_DESC viewports[2] = {};
    for (auto& vp : viewports) {
        vp.enableVariablePixelShadingRate = on;
        for (int i = 0; i < NV_MAX_PIXEL_SHADING_RATES; i++) {
            vp.shadingRateTable[i] = on && i < 8 ? kRates[i] : NV_PIXEL_X1_PER_RASTER_PIXEL;
        }
    }
    NV_D3D11_VIEWPORTS_SHADING_RATE_DESC desc = {};
    desc.version = NV_D3D11_VIEWPORTS_SHADING_RATE_DESC_VER;
    desc.numViewports = 2;
    desc.pViewports = viewports;
    const NvAPI_Status status = NvAPI_D3D11_RSSetViewportsPixelShadingRates(context, &desc);
    if (status != NVAPI_OK) {
        Log("Setting the shading rates failed (%d) on a%s context\n", int(status), context == g_context.Get() ? "n immediate" : " deferred");
        return false;
    }
    return true;
}

// Render target changes counted for the log, per context kind.
struct D3dCounts {
    uint32_t immediateEye = 0, immediateOther = 0, deferredEye = 0, deferredOther = 0, deferredWaiting = 0;
    // Switches to the pattern for either eye in the left half (OnViewports), and back.
    uint32_t leftHalfEither = 0, leftHalfBack = 0;
} g_d3dCounts;

// Behind OMSetRenderTargets, on the immediate context and on deferred ones (which games record
// on worker threads): the pattern for an eye target, rates off for anything else. Set every time:
// a deferred context loses its state with each command list, and executing one may change the
// immediate context's.
// Per context, the target it renders into (its kind, -1 for no eye target): for the viewport log.
struct BoundTarget {
    int kind;
    UINT width, height;
    int bound = -1; // the kind of the pattern bound now (4 while the viewport is the left half of 2)
};
std::unordered_map<ID3D11DeviceContext*, BoundTarget> g_boundTargets;

// Diagnosis: a frame's render targets and viewports, all of them, in the log (D3D11, the immediate
// context), from the Submit after %TEMP%\alvr_foveation_trace appears to the next one.
bool g_tracing = false;

// Diagnosis: the viewports a game sets while rendering into an eye target, each set once. Tells
// where in the target it draws each eye (an engine drawing a part of a frame with the views placed
// otherwise than in the texture it hands over gets the pattern in the wrong place there).
// Per context, the viewports last set (the first one, and how many): they hold across a change of
// targets.
struct LastViewports {
    UINT count = 0;
    D3D11_VIEWPORT first {};
};
std::unordered_map<ID3D11DeviceContext*, LastViewports> g_lastViewports;

// The viewports set on a target of both eyes: one eye-sized viewport in the left half may be either
// eye (Unreal's post-processing renders the right eye there too, and moves it after), so the left
// half gets the pattern as fine as either eye needs it then (kind 4); otherwise the pattern of the
// target (2). Under g_mutex.
void OnViewports(ID3D11DeviceContext* context, BoundTarget& target, UINT count, const D3D11_VIEWPORT* viewports) {
    if (target.kind != 2 || target.bound < 0 || count == 0 || viewports == nullptr) {
        return;
    }
    const D3D11_VIEWPORT& v = viewports[0];
    const bool sideBySide = g_layout == Layout::Separate
        || (g_layout == Layout::Combined && std::max(g_eyes[0].bounds.uMin, g_eyes[0].bounds.uMax) <= 0.51f);
    const bool leftHalf = sideBySide && count == 1 && std::fabs(v.TopLeftX) < 1.f && std::fabs(v.TopLeftY) < 1.f
        && std::fabs(v.Width - target.width / 2.f) <= 2.f && std::fabs(v.Height - float(target.height)) <= 2.f;
    const int want = leftHalf ? 4 : 2;
    if (want == target.bound) {
        return;
    }
    const bool immediate = context == g_context.Get();
    ID3D11NvShadingRateResourceView* view = PatternFor(want, target.width, target.height, immediate);
    if (view == nullptr) {
        return; // asked for, from a later frame on
    }
    if (NvAPI_D3D11_RSSetShadingRateResourceView(context, view) == NVAPI_OK) {
        target.bound = want;
        (want == 4 ? g_d3dCounts.leftHalfEither : g_d3dCounts.leftHalfBack)++;
    }
}

void LogViewports(ID3D11DeviceContext* context, UINT count, const D3D11_VIEWPORT* viewports) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (viewports != nullptr && count > 0) {
        g_lastViewports[context] = { count, viewports[0] };
    }
    auto it = g_boundTargets.find(context);
    if (it != g_boundTargets.end() && g_vrsAvailable && !g_d3dFailed) {
        OnViewports(context, it->second, count, viewports);
    }
    const bool trace = g_tracing && context == g_context.Get();
    if (it == g_boundTargets.end() || (it->second.kind < 0 && !trace) || count == 0 || viewports == nullptr || !g_params.enabled) {
        return;
    }
    // Each combination once, told apart by its numbers before any text is made: this runs for
    // every RSSetViewports on an eye target, many times per frame.
    static std::set<uint64_t> logged;
    if (!trace) {
        if (logged.size() >= 64) {
            return;
        }
        uint64_t key = 1469598103934665603ull; // FNV-1a
        auto mix = [&key](uint64_t v) { key = (key ^ v) * 1099511628211ull; };
        mix(it->second.width);
        mix(count);
        for (UINT i = 0; i < std::min(count, 4u); i++) {
            mix(uint64_t(int64_t(viewports[i].TopLeftX)) << 32 | uint32_t(int32_t(viewports[i].TopLeftY)));
            mix(uint64_t(int64_t(viewports[i].Width)) << 32 | uint32_t(int32_t(viewports[i].Height)));
        }
        if (!logged.insert(key).second) {
            return;
        }
    }
    std::string text;
    for (UINT i = 0; i < std::min(count, 4u); i++) {
        char vp[64];
        snprintf(vp, sizeof(vp), " [%.0f %.0f %.0fx%.0f]", viewports[i].TopLeftX, viewports[i].TopLeftY, viewports[i].Width, viewports[i].Height);
        text += vp;
    }
    if (trace) {
        Log("trace   viewports %u:%s\n", count, text.c_str());
    } else {
        Log("Viewports on eye target %ux%u (kind %d): %u:%s\n", it->second.width, it->second.height, it->second.kind, count, text.c_str());
    }
}

void OnRenderTargets(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* views) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_d3dFailed || !g_vrsAvailable) {
        return;
    }
    const bool immediate = context == g_context.Get();
    if (!immediate) {
        ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        if (device.Get() != g_device.Get()) {
            return;
        }
    }
    int kind = -1;
    UINT width = 0, height = 0;
    if (count > 0 && views != nullptr && views[0] != nullptr) {
        D3D11_RENDER_TARGET_VIEW_DESC rtv;
        views[0]->GetDesc(&rtv);
        ComPtr<ID3D11Resource> resource;
        views[0]->GetResource(&resource);
        ComPtr<ID3D11Texture2D> texture;
        if ((rtv.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D || rtv.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMS
             || rtv.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY || rtv.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY)
            && SUCCEEDED(resource.As(&texture))) {
            D3D11_TEXTURE2D_DESC td;
            texture->GetDesc(&td);
            width = td.Width;
            height = td.Height;
            // Deferred contexts record in any order: no counting of per-eye targets there.
            kind = TargetKind(texture.Get(), td.Width, td.Height, td.ArraySize, immediate);
            const UINT mip = rtv.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D        ? rtv.Texture2D.MipSlice
                : rtv.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY ? rtv.Texture2DArray.MipSlice
                                                                          : 0;
            if (g_tracing && immediate) {
                void* t = texture.Get();
                const bool submitted = t == g_eyes[0].texture || t == g_eyes[1].texture || g_eyeImages[0].count(t) || g_eyeImages[1].count(t);
                Log("trace RT %ux%u format %u (view %u), %u slices, %u samples, mip %u, %u targets, texture %p: %s%s\n", td.Width,
                    td.Height, unsigned(td.Format), unsigned(rtv.Format), td.ArraySize, td.SampleDesc.Count, mip, count, t,
                    kind < 0 ? "full rate" : kind == 2 ? "both eyes" : kind == 3 ? "eye array" : kind == 5 ? "either eye" : kind == 0 ? "left eye" : "right eye",
                    submitted ? " (submitted texture)" : "");
            }
            // Which targets the game renders into, once each: tells why a game shows no effect.
            static std::set<uint64_t> logged;
            const uint64_t key = (uint64_t(td.Width) << 40) ^ (uint64_t(td.Height) << 20) ^ (uint64_t(td.ArraySize) << 12)
                ^ (uint64_t(td.SampleDesc.Count) << 8) ^ (uint64_t(immediate) << 4) ^ uint64_t(kind + 1);
            if (g_params.enabled && logged.size() < 48 && logged.insert(key).second) {
                Log("Render target %ux%u, %u slices, %u samples, format %u, %s context: %s\n", td.Width, td.Height, td.ArraySize,
                    td.SampleDesc.Count, unsigned(td.Format), immediate ? "immediate" : "deferred",
                    kind < 0 ? "full rate" : kind == 2 ? "both eyes" : kind == 3 ? "eye array" : kind == 5 ? "either eye" : kind == 0 ? "left eye" : "right eye");
            }
        }
    }
    if (g_tracing && immediate && width == 0) {
        Log("trace RT none (%u targets)\n", count);
    }
    BoundTarget& bound = g_boundTargets[context];
    bound = { kind, width, height, -1 };
    ID3D11NvShadingRateResourceView* view = kind >= 0 ? PatternFor(kind, width, height, immediate) : nullptr;
    if (kind >= 0 && view == nullptr && !immediate) {
        g_d3dCounts.deferredWaiting++;
    }
    if (view == nullptr) {
        (immediate ? g_d3dCounts.immediateOther : g_d3dCounts.deferredOther)++;
        SetRates(context, false);
        return;
    }
    (immediate ? g_d3dCounts.immediateEye : g_d3dCounts.deferredEye)++;
    const NvAPI_Status status = NvAPI_D3D11_RSSetShadingRateResourceView(context, view);
    if (status != NVAPI_OK) {
        Log("Binding the shading rate pattern failed (%d) on a%s context\n", int(status), immediate ? "n immediate" : " deferred");
        return;
    }
    bound.bound = kind;
    SetRates(context, true);
    // Viewports set before the targets still hold.
    auto last = g_lastViewports.find(context);
    if (last != g_lastViewports.end()) {
        OnViewports(context, bound, last->second.count, &last->second.first);
    }
}

// On the immediate context's thread (Submit): the patterns deferred contexts asked for, and the
// counts for the log every 10 s.
void D3dOnSubmit() {
    for (const WantedPattern& w : std::vector<WantedPattern>(g_d3dWanted)) {
        PatternFor(w.kind, w.width, w.height, true);
    }
    g_d3dWanted.clear();
    static ULONGLONG last = GetTickCount64();
    if (GetTickCount64() - last >= 10000) {
        last = GetTickCount64();
        const D3dCounts c = g_d3dCounts;
        g_d3dCounts = {};
        Log("Last 10 s, render targets set: immediate context %u eye (with the pattern), %u other; deferred contexts %u eye, %u other "
            "(%u of them eye targets waiting for their pattern); left half drawn for either eye %u times (back %u)\n",
            c.immediateEye, c.immediateOther, c.deferredEye, c.deferredOther, c.deferredWaiting, c.leftHalfEither, c.leftHalfBack);
    }
}

using OMSetRenderTargetsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
using OMSetRenderTargetsAndUAVsFn = void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*
);
OMSetRenderTargetsFn g_omSetRenderTargets = nullptr;
OMSetRenderTargetsAndUAVsFn g_omSetRenderTargetsAndUavs = nullptr;
thread_local bool g_inContextHook = false;

void STDMETHODCALLTYPE Hook_OMSetRenderTargets(ID3D11DeviceContext* self, UINT count, ID3D11RenderTargetView* const* views,
                                               ID3D11DepthStencilView* depth) {
    g_omSetRenderTargets(self, count, views, depth);
    if (!g_inContextHook) {
        g_inContextHook = true;
        OnRenderTargets(self, count, views);
        g_inContextHook = false;
    }
}

void STDMETHODCALLTYPE Hook_OMSetRenderTargetsAndUavs(ID3D11DeviceContext* self, UINT count, ID3D11RenderTargetView* const* views,
                                                      ID3D11DepthStencilView* depth, UINT uavStart, UINT uavCount,
                                                      ID3D11UnorderedAccessView* const* uavs, const UINT* counts) {
    g_omSetRenderTargetsAndUavs(self, count, views, depth, uavStart, uavCount, uavs, counts);
    // D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL: the targets stay as they were.
    if (!g_inContextHook && count != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
        g_inContextHook = true;
        OnRenderTargets(self, count, views);
        g_inContextHook = false;
    }
}

// Deferred contexts have methods of their own in the D3D11 runtime: hooked separately.
OMSetRenderTargetsFn g_omSetRenderTargetsDeferred = nullptr;
OMSetRenderTargetsAndUAVsFn g_omSetRenderTargetsAndUavsDeferred = nullptr;

void STDMETHODCALLTYPE Hook_OMSetRenderTargetsDeferred(ID3D11DeviceContext* self, UINT count, ID3D11RenderTargetView* const* views,
                                                       ID3D11DepthStencilView* depth) {
    g_omSetRenderTargetsDeferred(self, count, views, depth);
    if (!g_inContextHook) {
        g_inContextHook = true;
        OnRenderTargets(self, count, views);
        g_inContextHook = false;
    }
}

void STDMETHODCALLTYPE Hook_OMSetRenderTargetsAndUavsDeferred(ID3D11DeviceContext* self, UINT count, ID3D11RenderTargetView* const* views,
                                                              ID3D11DepthStencilView* depth, UINT uavStart, UINT uavCount,
                                                              ID3D11UnorderedAccessView* const* uavs, const UINT* counts) {
    g_omSetRenderTargetsAndUavsDeferred(self, count, views, depth, uavStart, uavCount, uavs, counts);
    if (!g_inContextHook && count != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
        g_inContextHook = true;
        OnRenderTargets(self, count, views);
        g_inContextHook = false;
    }
}

using RSSetViewportsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
RSSetViewportsFn g_rsSetViewports = nullptr;
RSSetViewportsFn g_rsSetViewportsDeferred = nullptr;

void STDMETHODCALLTYPE Hook_RSSetViewports(ID3D11DeviceContext* self, UINT count, const D3D11_VIEWPORT* viewports) {
    g_rsSetViewports(self, count, viewports);
    if (!g_inContextHook) {
        LogViewports(self, count, viewports);
    }
}

void STDMETHODCALLTYPE Hook_RSSetViewportsDeferred(ID3D11DeviceContext* self, UINT count, const D3D11_VIEWPORT* viewports) {
    g_rsSetViewportsDeferred(self, count, viewports);
    if (!g_inContextHook) {
        LogViewports(self, count, viewports);
    }
}

bool HookVirtual(void* instance, int index, void* detour, void** original, const char* name) {
    void* target = (*reinterpret_cast<void***>(instance))[index];
    const MH_STATUS created = MH_CreateHook(target, detour, original);
    if (created == MH_ERROR_ALREADY_CREATED) {
        // The same function as one hooked already (a deferred context sharing the immediate one's).
        return true;
    }
    if (created != MH_OK || MH_EnableHook(target) != MH_OK) {
        Log("Cannot hook %s (%d)\n", name, int(created));
        return false;
    }
    return true;
}

// The game's device, from its first eye texture: NVAPI's shading rate support and the context hooks.

void InitD3D11(ID3D11Texture2D* texture) {
    if (!InitMinHook()) {
        Log("MinHook does not initialize\n");
        g_d3dFailed = true;
        return;
    }
    texture->GetDevice(&g_device);
    g_device->GetImmediateContext(&g_context);
    // Upscaling's MIP bias needs no NVIDIA GPU: in place before the checks below.
    D3d11MipBiasInstall(g_device.Get());
    if (NvAPI_Initialize() != NVAPI_OK) {
        Log("NVAPI is not available (no NVIDIA GPU?), foveated rendering off\n");
        g_d3dFailed = true;
        return;
    }
    NV_D3D1x_GRAPHICS_CAPS caps = {};
    if (NvAPI_D3D1x_GetGraphicsCapabilities(g_device.Get(), NV_D3D1x_GRAPHICS_CAPS_VER, &caps) != NVAPI_OK
        || !caps.bVariablePixelRateShadingSupported) {
        Log("The GPU has no variable rate shading, foveated rendering off\n");
        g_d3dFailed = true;
        return;
    }
    if (!HookVirtual(g_context.Get(), 33, (void*)&Hook_OMSetRenderTargets, (void**)&g_omSetRenderTargets, "OMSetRenderTargets")
        || !HookVirtual(g_context.Get(), 34, (void*)&Hook_OMSetRenderTargetsAndUavs, (void**)&g_omSetRenderTargetsAndUavs,
                        "OMSetRenderTargetsAndUnorderedAccessViews")) {
        g_d3dFailed = true;
        return;
    }
    HookVirtual(g_context.Get(), 44, (void*)&Hook_RSSetViewports, (void**)&g_rsSetViewports, "RSSetViewports");
    // A deferred context of our own, only to find its methods: games record on deferred contexts
    // on worker threads (Source 2 does).
    ComPtr<ID3D11DeviceContext> deferred;
    bool deferredHooked = false;
    if (SUCCEEDED(g_device->CreateDeferredContext(0, &deferred))) {
        deferredHooked = HookVirtual(deferred.Get(), 33, (void*)&Hook_OMSetRenderTargetsDeferred, (void**)&g_omSetRenderTargetsDeferred,
                                     "OMSetRenderTargets (deferred)")
            && HookVirtual(deferred.Get(), 34, (void*)&Hook_OMSetRenderTargetsAndUavsDeferred,
                           (void**)&g_omSetRenderTargetsAndUavsDeferred, "OMSetRenderTargetsAndUnorderedAccessViews (deferred)");
        HookVirtual(deferred.Get(), 44, (void*)&Hook_RSSetViewportsDeferred, (void**)&g_rsSetViewportsDeferred, "RSSetViewports (deferred)");
    }
    g_vrsAvailable = true;
    Log("D3D11 device of the game found, variable rate shading available, immediate context hooked, deferred contexts %s\n",
        deferredHooked ? "hooked" : "NOT hooked");
}

// Diagnosis, as foveation_vulkan.cpp's DumpEye: a D3D11 eye texture as the game hands it over (the
// whole of it: a texture holding both eyes with both), written to %TEMP%\alvr_foveation_eye.raw
// when %TEMP%\alvr_foveation_dump exists (which it then removes). Converted to 8-bit RGB: header
// width, height, 3, 0; then the pixels. Next to it alvr_foveation_pattern.raw, the pattern the DLL
// makes for a target of the texture's size: header tiles x, tiles y, slices, kind; the rate indices.
void DumpEyeD3D11(ID3D11Texture2D* texture, const vr::VRTextureBounds_t& bounds, const char* suffix) {
    if (!TakeTrigger((std::string("alvr_foveation_dump") + suffix).c_str())) {
        return;
    }
    const std::string& temp = TempDir();
    D3D11_TEXTURE2D_DESC td;
    texture->GetDesc(&td);
    const bool whole = g_layout == Layout::Combined;
    const UINT x0 = whole ? 0 : UINT(std::min(bounds.uMin, bounds.uMax) * td.Width);
    const UINT x1 = whole ? td.Width : UINT(std::max(bounds.uMin, bounds.uMax) * td.Width);
    const UINT y0 = whole ? 0 : UINT(std::min(bounds.vMin, bounds.vMax) * td.Height);
    const UINT y1 = whole ? td.Height : UINT(std::max(bounds.vMin, bounds.vMax) * td.Height);
    const int kind = TargetKind(texture, td.Width, td.Height, td.ArraySize, false);
    if (kind >= 0) {
        UINT tilesX, tilesY, slices;
        const std::vector<uint8_t> pattern = PatternData(kind, td.Width, td.Height, NV_VARIABLE_PIXEL_SHADING_TILE_WIDTH,
                                                         NV_VARIABLE_PIXEL_SHADING_TILE_HEIGHT, tilesX, tilesY, slices);
        FILE* file = nullptr;
        if (fopen_s(&file, (std::string(temp) + "alvr_foveation_pattern" + suffix + ".raw").c_str(), "wb") == 0 && file != nullptr) {
            const uint32_t header[4] = { tilesX, tilesY, slices, uint32_t(kind) };
            fwrite(header, sizeof(header), 1, file);
            fwrite(pattern.data(), 1, pattern.size(), file);
            fclose(file);
        }
    }
    if (x1 <= x0 || y1 <= y0 || td.SampleDesc.Count != 1) {
        Log("Eye texture not written: empty bounds or multisampled\n");
        return;
    }
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Width = x1 - x0;
    sd.Height = y1 - y0;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(g_device->CreateTexture2D(&sd, nullptr, &staging))) {
        Log("Eye texture not written: no staging texture (format %u)\n", unsigned(td.Format));
        return;
    }
    const D3D11_BOX box = { x0, y0, 0, x1, y1, 1 };
    g_context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, texture, 0, &box);
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (FAILED(g_context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return;
    }
    std::vector<uint8_t> rgb(size_t(sd.Width) * sd.Height * 3);
    bool known = true;
    for (UINT y = 0; y < sd.Height && known; y++) {
        const uint8_t* row = static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch;
        for (UINT x = 0; x < sd.Width; x++) {
            uint8_t* out = &rgb[(size_t(y) * sd.Width + x) * 3];
            switch (td.Format) {
            case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            case DXGI_FORMAT_R8G8B8A8_UNORM:
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
                out[0] = row[x * 4], out[1] = row[x * 4 + 1], out[2] = row[x * 4 + 2];
                break;
            case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            case DXGI_FORMAT_B8G8R8A8_UNORM:
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
                out[0] = row[x * 4 + 2], out[1] = row[x * 4 + 1], out[2] = row[x * 4];
                break;
            case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            case DXGI_FORMAT_R10G10B10A2_UNORM: {
                uint32_t v;
                std::memcpy(&v, row + x * 4, 4);
                out[0] = uint8_t((v & 1023) >> 2), out[1] = uint8_t(((v >> 10) & 1023) >> 2), out[2] = uint8_t(((v >> 20) & 1023) >> 2);
                break;
            }
            default:
                known = false;
            }
            if (!known) {
                break;
            }
        }
    }
    g_context->Unmap(staging.Get(), 0);
    if (!known) {
        Log("Eye texture not written: format %u not converted\n", unsigned(td.Format));
        return;
    }
    const std::string path = std::string(temp) + "alvr_foveation_eye" + suffix + ".raw";
    FILE* file = nullptr;
    if (fopen_s(&file, path.c_str(), "wb") == 0 && file != nullptr) {
        const uint32_t header[4] = { sd.Width, sd.Height, 3, 0 };
        fwrite(header, sizeof(header), 1, file);
        fwrite(rgb.data(), 1, rgb.size(), file);
        fclose(file);
        Log("Eye texture written to %s (%ux%u at %u,%u of %ux%u, format %u; pattern kind %d)\n", path.c_str(), sd.Width, sd.Height, x0, y0,
            td.Width, td.Height, unsigned(td.Format), kind);
    }
}

// --- OpenVR: Submit ---

void OnSubmit(vr::EVREye eye, const vr::Texture_t* texture, const vr::VRTextureBounds_t* bounds, vr::EVRSubmitFlags flags) {
    if (texture == nullptr || texture->handle == nullptr || (eye != vr::Eye_Left && eye != vr::Eye_Right)) {
        return;
    }
    // The HUD capture for the streamer's frame interpolation, while it wants it, and the frame's
    // HUD key for the runtime.
    HudSubmit(eye, texture, bounds);
    if (GuidesOnly()) {
        GuidesSubmit(eye, texture);
        return;
    }
    if (eye == vr::Eye_Right) {
        D3d11MipBiasRefresh();
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    void* handle = nullptr;
    UINT width = 0, height = 0, arraySize = 1;
    const vr::VRVulkanTextureData_t* vulkan = nullptr;
    const vr::D3D12TextureData_t* d3d12 = nullptr;
    if (texture->eType == vr::TextureType_DirectX) {
        if (g_d3dFailed) {
            return;
        }
        auto* d3d = reinterpret_cast<ID3D11Texture2D*>(texture->handle);
        if (!g_device) {
            InitD3D11(d3d);
            if (g_d3dFailed) {
                return;
            }
        }
        D3D11_TEXTURE2D_DESC td;
        d3d->GetDesc(&td);
        // %TEMP%lvr_foveation_dump for the left eye, ..._dump_right for the right one.
        DumpEyeD3D11(d3d, bounds != nullptr ? *bounds : vr::VRTextureBounds_t { 0, 0, 1, 1 }, eye == vr::Eye_Left ? "" : "_right");
        if (eye == vr::Eye_Right) {
            // The frame trace: from this Submit to the next.
            if (g_tracing) {
                g_tracing = false;
                Log("trace end\n");
            } else if (TakeTrigger("alvr_foveation_trace")) {
                g_tracing = true;
                Log("trace of one frame:\n");
            }
        }
        handle = d3d;
        width = td.Width;
        height = td.Height;
        arraySize = td.ArraySize;
    } else if (texture->eType == vr::TextureType_Vulkan) {
        vulkan = static_cast<const vr::VRVulkanTextureData_t*>(texture->handle);
        handle = reinterpret_cast<void*>(uintptr_t(vulkan->m_nImage));
        width = vulkan->m_nWidth;
        height = vulkan->m_nHeight;
        if (flags & vr::Submit_VulkanTextureWithArrayData) {
            arraySize = static_cast<const vr::VRVulkanTextureArrayData_t*>(texture->handle)->m_unArraySize;
        }
    } else if (texture->eType == vr::TextureType_DirectX12) {
        d3d12 = static_cast<const vr::D3D12TextureData_t*>(texture->handle);
        if (d3d12->m_pResource == nullptr) {
            return;
        }
        const D3D12_RESOURCE_DESC rd = d3d12->m_pResource->GetDesc();
        handle = d3d12->m_pResource;
        width = UINT(rd.Width);
        height = rd.Height;
        arraySize = rd.DepthOrArraySize;
    } else {
        static bool reported = false;
        if (!reported) {
            reported = true;
            Log("The game submits texture type %d, not D3D11, D3D12 or Vulkan: foveated rendering off\n", int(texture->eType));
        }
        return;
    }
    // The eyes of a frame take effect together, with its right eye: a game cycling through several
    // textures (one for both eyes, say) would otherwise pair this frame's left eye with the last
    // frame's right one.
    static EyeSubmit pending[2];
    EyeSubmit& p = pending[eye];
    // Every texture submitted for an eye stays known as that eye's: a game cycling through several
    // per eye renders into the next one before submitting it, and without this the targets it was
    // not known by were counted to an eye by their order (Subnautica in the game, 2026-10-22).
    if (arraySize == 1 && g_eyeImages[eye].count(handle) == 0) {
        g_eyeImages[1 - eye].erase(handle);
        if (g_eyeImages[eye].size() >= 8) {
            g_eyeImages[eye].clear();
        }
        g_eyeImages[eye].insert(handle);
    }
    if (g_tracing) {
        Log("trace submit %s eye, texture %p\n", eye == vr::Eye_Left ? "left" : "right", handle);
    }
    p.texture = handle;
    p.width = width;
    p.height = height;
    p.arraySize = arraySize;
    p.bounds = bounds != nullptr ? *bounds : vr::VRTextureBounds_t { 0, 0, 1, 1 };
    p.valid = true;
    if (eye == vr::Eye_Right && pending[0].valid) {
        // Not the texture itself: games may cycle through several per eye.
        bool changed = false;
        for (int i = 0; i < 2; i++) {
            const EyeSubmit& e = g_eyes[i];
            changed |= !e.valid || e.width != pending[i].width || e.height != pending[i].height || e.arraySize != pending[i].arraySize
                || std::memcmp(&e.bounds, &pending[i].bounds, sizeof(e.bounds)) != 0;
            g_eyes[i] = pending[i];
        }
        const Layout layout = g_eyes[0].arraySize >= 2 ? Layout::Array
            : g_eyes[0].texture == g_eyes[1].texture   ? Layout::Combined
                                                        : Layout::Separate;
        if (layout != g_layout || changed) {
            if (layout != g_layout) {
                Log("Eye textures (%s): %ux%u, %u slices, %s; bounds left u %.3f-%.3f v %.3f-%.3f, right u %.3f-%.3f v %.3f-%.3f\n",
                    vulkan ? "Vulkan" : d3d12 ? "D3D12" : "D3D11", width, height, arraySize,
                    layout == Layout::Array ? "array" : layout == Layout::Combined ? "both eyes in one" : "one per eye",
                    g_eyes[0].bounds.uMin, g_eyes[0].bounds.uMax, g_eyes[0].bounds.vMin, g_eyes[0].bounds.vMax, g_eyes[1].bounds.uMin,
                    g_eyes[1].bounds.uMax, g_eyes[1].bounds.vMin, g_eyes[1].bounds.vMax);
            }
            if (layout == g_layout) {
                static int boundsLogs = 0;
                if (boundsLogs++ < 20) {
                    Log("Eye bounds now left u %.3f-%.3f v %.3f-%.3f, right u %.3f-%.3f v %.3f-%.3f\n", g_eyes[0].bounds.uMin,
                        g_eyes[0].bounds.uMax, g_eyes[0].bounds.vMin, g_eyes[0].bounds.vMax, g_eyes[1].bounds.uMin, g_eyes[1].bounds.uMax,
                        g_eyes[1].bounds.vMin, g_eyes[1].bounds.vMax);
                }
            }
            g_layout = layout;
        }
    }
    if (eye == vr::Eye_Right) {
        // A frame ends with the right eye.
        g_separateTargetsLastFrame = g_separateTargetsThisFrame;
        g_separateTargetsThisFrame = 0;
        static AlvrFoveationShared params;
        if (ReadShared(params, g_paramsSequence)) {
            g_paramsSequence = params.sequence;
            g_params = params;
            int count[8] = {};
            for (int y = 0; y < ALVR_FOVEATION_GRID; y++) {
                for (int x = 0; x < ALVR_FOVEATION_GRID; x++) {
                    count[std::min<int>(params.rate[0][y][x], 7)]++;
                }
            }
            const double cells = ALVR_FOVEATION_GRID * ALVR_FOVEATION_GRID / 100.0;
            Log("Foveation from the driver: %s, eye order \"%.*s\"; left eye 1x1 %.0f %%, 2x1/1x2 %.0f %%, 2x2 %.0f %%, 4x2/2x4 %.0f %%, "
                "4x4 %.0f %%, not rendered %.0f %%\n",
                params.enabled ? "on" : "off", int(sizeof(params.eyeOrder)), params.eyeOrder, count[0] / cells, (count[1] + count[2]) / cells,
                count[3] / cells, (count[4] + count[5]) / cells, count[6] / cells, count[7] / cells);
        }
    }
    if (vulkan != nullptr) {
        VulkanOnSubmit(*vulkan, eye == vr::Eye_Right);
    } else if (d3d12 != nullptr) {
        D3d12OnSubmit(d3d12->m_pResource, d3d12->m_pCommandQueue, eye == vr::Eye_Right);
    } else if (eye == vr::Eye_Right) {
        D3dOnSubmit();
    }
}

// OpenVR's C++ methods as plain functions. In a 32-bit game they are __thiscall (the object in ECX,
// the method pops the arguments): __fastcall with an unused second register argument is the same.
#ifdef _WIN64
#define ALVR_METHOD
#define ALVR_SELF void* self
#define ALVR_PASS(self) self
#else
#define ALVR_METHOD __fastcall
#define ALVR_SELF void* self, void* /* EDX */
#define ALVR_PASS(self) self, nullptr
#endif

using CppSubmitFn = vr::EVRCompositorError(ALVR_METHOD*)(ALVR_SELF, vr::EVREye, const vr::Texture_t*, const vr::VRTextureBounds_t*,
                                                         vr::EVRSubmitFlags);
using FnSubmitFn = vr::EVRCompositorError(__stdcall*)(vr::EVREye, const vr::Texture_t*, const vr::VRTextureBounds_t*, vr::EVRSubmitFlags);

// One detour per hooked function: the games may use several interface versions (and both the C++
// interface and the C function table, whose entries call the C++ methods).
constexpr int kSlots = 8;
CppSubmitFn g_cppSubmit[kSlots] = {};
FnSubmitFn g_fnSubmit[kSlots] = {};
thread_local int g_submitDepth = 0;

template <int N>
vr::EVRCompositorError ALVR_METHOD CppSubmit(ALVR_SELF, vr::EVREye eye, const vr::Texture_t* texture, const vr::VRTextureBounds_t* bounds,
                                             vr::EVRSubmitFlags flags) {
    if (g_submitDepth++ == 0 && (!g_openXr || g_openVrGame)) {
        OnSubmit(eye, texture, bounds, flags);
    }
    const auto result = g_cppSubmit[N](ALVR_PASS(self), eye, texture, bounds, flags);
    g_submitDepth--;
    return result;
}

template <int N>
vr::EVRCompositorError __stdcall FnSubmit(vr::EVREye eye, const vr::Texture_t* texture, const vr::VRTextureBounds_t* bounds,
                                          vr::EVRSubmitFlags flags) {
    if (g_submitDepth++ == 0 && (!g_openXr || g_openVrGame)) {
        OnSubmit(eye, texture, bounds, flags);
    }
    const auto result = g_fnSubmit[N](eye, texture, bounds, flags);
    g_submitDepth--;
    return result;
}

void* const kCppSubmitDetours[kSlots] = { (void*)&CppSubmit<0>, (void*)&CppSubmit<1>, (void*)&CppSubmit<2>, (void*)&CppSubmit<3>,
                                          (void*)&CppSubmit<4>, (void*)&CppSubmit<5>, (void*)&CppSubmit<6>, (void*)&CppSubmit<7> };
void* const kFnSubmitDetours[kSlots] = { (void*)&FnSubmit<0>, (void*)&FnSubmit<1>, (void*)&FnSubmit<2>, (void*)&FnSubmit<3>,
                                         (void*)&FnSubmit<4>, (void*)&FnSubmit<5>, (void*)&FnSubmit<6>, (void*)&FnSubmit<7> };
int g_cppSlots = 0, g_fnSlots = 0;

// Where Submit sits in IVRCompositor (and in its C function table, same order): _028 added a
// method after it, _029 one before it (vrperfkit's openvr_hooks.cpp).
int SubmitIndex(int version) {
    return version >= 29 ? 6 : 5;
}

std::mutex g_submitHookMutex;

bool HookSubmit(void* target, bool table) {
    std::lock_guard<std::mutex> lock(g_submitHookMutex);
    int& used = table ? g_fnSlots : g_cppSlots;
    if (used >= kSlots) {
        return false;
    }
    void** original = table ? (void**)&g_fnSubmit[used] : (void**)&g_cppSubmit[used];
    void* detour = table ? kFnSubmitDetours[used] : kCppSubmitDetours[used];
    MH_STATUS created = MH_CreateHook(target, detour, original);
    if (created == MH_ERROR_ALREADY_CREATED) {
        // Another version shares this function: already caught. Unless vrclient was unloaded and
        // loaded again at the same place (a game checking for a headset before VR_Init): then the
        // jump MinHook wrote is gone, and the hook is made anew.
        const uint8_t first = *static_cast<const uint8_t*>(target);
        if (first == 0xE9 || first == 0xEB) {
            return true;
        }
        MH_RemoveHook(target);
        created = MH_CreateHook(target, detour, original);
    }
    if (created != MH_OK || MH_EnableHook(target) != MH_OK) {
        return false;
    }
    used++;
    return true;
}

// The Submit of a compositor interface the game got by its version name ("IVRCompositor_0NN", or
// "FnTable:IVRCompositor_0NN" for the C function table).
void HookCompositor(const char* name, void* compositor) {
    const bool table = strncmp(name, "FnTable:", 8) == 0;
    int version = 0;
    if (sscanf_s(table ? name + 8 : name, "IVRCompositor_%d", &version) != 1 || version < 9) {
        return; // Submit had another signature before _009
    }
    void* target = table ? reinterpret_cast<void**>(compositor)[SubmitIndex(version)]
                         : (*reinterpret_cast<void***>(compositor))[SubmitIndex(version)];
    const bool hooked = HookSubmit(target, table);
    static std::set<std::string> logged;
    std::lock_guard<std::mutex> lock(g_submitHookMutex);
    if (logged.insert(name).second) {
        Log("The game asked for %s: Submit %s\n", name, hooked ? "hooked, waiting for the game's eye textures" : "NOT hooked");
    }
}

// The game's openvr_api.dll hands out every interface (openvr.h's VRCompositor() and the like ask
// it): a game the DLL came into as it started gets its compositor caught here, without the DLL
// asking vrclient itself, which crashes before VR_Init is done (Unreal checks for a headset first).
using VrGetGenericInterfaceFn = void*(__cdecl*)(const char*, vr::EVRInitError*);
VrGetGenericInterfaceFn g_vrGetGenericInterface = nullptr;

// IVRSystem::GetRecommendedRenderTargetSize (the first method of every version, and of its C
// function table): the render size lowered for upscaling (fov::ScaleRenderSize).
using CppRenderSizeFn = void(ALVR_METHOD*)(ALVR_SELF, uint32_t*, uint32_t*);
using FnRenderSizeFn = void(__stdcall*)(uint32_t*, uint32_t*);
CppRenderSizeFn g_cppRenderSize = nullptr;
FnRenderSizeFn g_fnRenderSize = nullptr;

void ALVR_METHOD CppRenderSize(ALVR_SELF, uint32_t* width, uint32_t* height) {
    g_cppRenderSize(ALVR_PASS(self), width, height);
    if (width != nullptr && height != nullptr) {
        ScaleRenderSize(*width, *height, "OpenVR GetRecommendedRenderTargetSize");
    }
}

void __stdcall FnRenderSize(uint32_t* width, uint32_t* height) {
    g_fnRenderSize(width, height);
    if (width != nullptr && height != nullptr) {
        ScaleRenderSize(*width, *height, "OpenVR GetRecommendedRenderTargetSize");
    }
}

void HookSystem(const char* name, void* system) {
    const bool table = strncmp(name, "FnTable:", 8) == 0;
    void* target = table ? reinterpret_cast<void**>(system)[0] : (*reinterpret_cast<void***>(system))[0];
    std::lock_guard<std::mutex> lock(g_submitHookMutex);
    void** original = table ? (void**)&g_fnRenderSize : (void**)&g_cppRenderSize;
    if (*original != nullptr) {
        return; // one per kind: the versions share the function
    }
    void* detour = table ? (void*)&FnRenderSize : (void*)&CppRenderSize;
    if (MH_CreateHook(target, detour, original) != MH_OK || MH_EnableHook(target) != MH_OK) {
        *original = nullptr;
        Log("The game asked for %s: render size NOT hooked\n", name);
    }
}

void* __cdecl Hook_VrGetGenericInterface(const char* name, vr::EVRInitError* error) {
    void* result = g_vrGetGenericInterface(name, error);
    if (result != nullptr && name != nullptr && strncmp(name, "IVR", 3) == 0 && !g_openVrGame.exchange(true) && g_openXr) {
        Log("An OpenVR game through an OpenXR runtime (OpenComposite): the eyes come from its Submit\n");
    }
    if (result != nullptr && name != nullptr && strstr(name, "IVRCompositor_") != nullptr) {
        HookCompositor(name, result);
    }
    if (result != nullptr && name != nullptr && strstr(name, "IVRSystem_") != nullptr) {
        HookSystem(name, result);
    }
    return result;
}

// The compositor versions the game's modules name ("IVRCompositor_0NN"), so only those are
// hooked: vrclient itself names all of them.
std::set<int> CompositorVersionsInGame() {
    std::set<int> versions;
    HMODULE modules[1024];
    DWORD bytes = 0;
    if (!EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes)) {
        return versions;
    }
    char windows[MAX_PATH];
    GetWindowsDirectoryA(windows, MAX_PATH);
    const std::string windowsDir = windows;
    const char needle[] = "IVRCompositor_0";
    for (DWORD i = 0; i < bytes / sizeof(HMODULE); i++) {
        char path[MAX_PATH];
        if (!GetModuleFileNameA(modules[i], path, MAX_PATH)) {
            continue;
        }
        std::string p = path;
        if (_strnicmp(p.c_str(), windowsDir.c_str(), windowsDir.size()) == 0 || p.find("vrclient") != std::string::npos
            || modules[i] == reinterpret_cast<HMODULE>(&__ImageBase)) {
            continue;
        }
        MODULEINFO info;
        if (!GetModuleInformation(GetCurrentProcess(), modules[i], &info, sizeof(info))) {
            continue;
        }
        auto* base = static_cast<const uint8_t*>(info.lpBaseOfDll);
        const uint8_t* end = base + info.SizeOfImage;
        for (const uint8_t* region = base; region < end;) {
            MEMORY_BASIC_INFORMATION mbi;
            if (!VirtualQuery(region, &mbi, sizeof(mbi))) {
                break;
            }
            const uint8_t* regionEnd = std::min(static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize, end);
            const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE;
            if (mbi.State == MEM_COMMIT && (mbi.Protect & readable) && !(mbi.Protect & PAGE_GUARD)) {
                for (const uint8_t* q = region; q + sizeof(needle) + 2 < regionEnd; q++) {
                    if (*q == 'I' && std::memcmp(q, needle, sizeof(needle) - 1) == 0) {
                        const uint8_t* d = q + sizeof(needle) - 1;
                        if (isdigit(d[0]) && isdigit(d[1])) {
                            versions.insert((d[0] - '0') * 10 + (d[1] - '0'));
                        }
                    }
                }
            }
            region = regionEnd;
        }
    }
    return versions;
}

} // namespace

bool fov::DriverPresent() {
    static std::once_flag once;
    std::call_once(once, [] {
        // The tests name a block of their own, so they leave a running driver's alone.
        wchar_t mappingName[128] = ALVR_FOVEATION_MAPPING_NAME;
        GetEnvironmentVariableW(L"ALVR_FOVEATION_MAPPING", mappingName, 128);
        if (HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, mappingName)) {
            g_shared = static_cast<const AlvrFoveationShared*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(AlvrFoveationShared)));
        }
    });
    return g_shared != nullptr;
}

bool fov::InitMinHook() {
    static std::atomic<bool> ready { false };
    static std::once_flag once;
    std::call_once(once, [] { ready = MH_Initialize() == MH_OK; });
    return ready;
}

void fov::SubmitEye(vr::EVREye eye, const vr::Texture_t* texture, const vr::VRTextureBounds_t* bounds, vr::EVRSubmitFlags flags) {
    OnSubmit(eye, texture, bounds, flags);
    if (eye == vr::Eye_Right) {
        GuidesTick();
    }
}

namespace {

DWORD WINAPI InitThread(void*) {
    Log("Loaded into the game\n");
    if (GuidesOnly()) {
        Log("alvr_guides_probe is in the temp directory: only looking for depth and motion vectors; of the game only "
            "Streamline's calls and OpenVR's Submit are read along\n");
        // OpenVR's Submit, for the HUD experiment (GuidesSubmit): caught as the game asks
        // openvr_api.dll for its compositor, as below.
        if (HANDLE watcher = CreateThread(nullptr, 0, [](void*) -> DWORD {
                if (!InitMinHook()) {
                    return 0;
                }
                for (int i = 0; i < 300000; i++) {
                    if (HMODULE openvr = GetModuleHandleW(L"openvr_api.dll")) {
                        void* target = reinterpret_cast<void*>(GetProcAddress(openvr, "VR_GetGenericInterface"));
                        const bool hooked = target != nullptr
                            && MH_CreateHook(target, (void*)&Hook_VrGetGenericInterface, (void**)&g_vrGetGenericInterface) == MH_OK
                            && MH_EnableHook(target) == MH_OK;
                        Log("Guides: %s\n", hooked ? "VR_GetGenericInterface hooked, for the game's Submit" : "cannot hook VR_GetGenericInterface");
                        return 0;
                    }
                    Sleep(2);
                }
                return 0;
            }, nullptr, 0, nullptr)) {
            CloseHandle(watcher);
        }
        GuidesLoop();
    }
    if (!DriverPresent()) {
        Log("No foveation parameters from the driver, staying idle\n");
        return 0;
    }
    if (!InitMinHook()) {
        Log("MinHook does not initialize\n");
        return 0;
    }
    // The driver loads the DLL as the game starts (or, for a game running before, when it becomes
    // the scene application). Watch for Vulkan and D3D12 meanwhile, on a thread of its own: a game
    // may load them before or after it calls VR_Init, and then create its device right away;
    // Vulkan's shading rate image has to be asked for then, and D3D12's render target views are
    // to be known from the start.
    if (!VulkanInstallHooks() || !D3d12InstallHooks()) {
        if (HANDLE watcher = CreateThread(nullptr, 0, [](void*) -> DWORD {
                bool vulkan = false, d3d12 = false;
                for (int i = 0; i < 300000 && !(vulkan && d3d12); i++) { // up to 10 minutes
                    vulkan = vulkan || VulkanInstallHooks();
                    d3d12 = d3d12 || D3d12InstallHooks();
                    Sleep(2);
                }
                return 0;
            }, nullptr, 0, nullptr)) {
            CloseHandle(watcher);
        }
    }
#ifdef _WIN64
    const wchar_t* const vrclientName = L"vrclient_x64.dll";
#else
    const wchar_t* const vrclientName = L"vrclient.dll";
#endif
    if (GetModuleHandleW(vrclientName) == nullptr) {
        // In as the game started, before its VR_Init: its compositor is caught as it asks
        // openvr_api.dll for it (Hook_VrGetGenericInterface), once that is loaded.
        for (int i = 0; i < 300000 && !g_openXr; i++) { // up to 10 minutes
            if (HMODULE openvr = GetModuleHandleW(L"openvr_api.dll")) {
                void* target = reinterpret_cast<void*>(GetProcAddress(openvr, "VR_GetGenericInterface"));
                if (target == nullptr || MH_CreateHook(target, (void*)&Hook_VrGetGenericInterface, (void**)&g_vrGetGenericInterface) != MH_OK
                    || MH_EnableHook(target) != MH_OK) {
                    Log("Cannot hook VR_GetGenericInterface of openvr_api.dll: foveated rendering off\n");
                    return 0;
                }
                Log("openvr_api.dll loaded in the game: VR_GetGenericInterface hooked, waiting for the game's compositor\n");
                return 0;
            }
            Sleep(2);
        }
        if (g_openXr) {
            Log("An OpenXR game: the eyes come from xrEndFrame\n");
        } else {
            Log("openvr_api.dll was not loaded: not an OpenVR game\n");
        }
        return 0;
    }
    // In after the game started VR (the driver loads the DLL when a running game becomes the scene
    // application): its compositor is asked for here.
    HMODULE vrclient = nullptr;
    for (int i = 0; i < 6000 && vrclient == nullptr; i++) { // up to 10 minutes
        vrclient = GetModuleHandleW(vrclientName);
        if (vrclient == nullptr) {
            Sleep(100);
        }
    }
    if (g_openXr) {
        Log("An OpenXR game: the eyes come from xrEndFrame\n");
        return 0;
    }
    if (vrclient == nullptr) {
        Log("%ls is not loaded: not an OpenVR game\n", vrclientName);
        return 0;
    }
    using FactoryFn = void* (*)(const char*, int*);
    auto factory = reinterpret_cast<FactoryFn>(GetProcAddress(vrclient, "VRClientCoreFactory"));
    int code = 0;
    void* core = nullptr;
    for (const char* name : { "IVRClientCore_003", "IVRClientCore_002" }) {
        if (factory != nullptr && (core = factory(name, &code)) != nullptr) {
            break;
        }
    }
    if (core == nullptr) {
        Log("No IVRClientCore from %ls\n", vrclientName);
        return 0;
    }
    // IVRClientCore: Init, Cleanup, IsInterfaceVersionValid, GetGenericInterface, ...
    using GetGenericFn = void*(ALVR_METHOD*)(ALVR_SELF, const char*, vr::EVRInitError*);
    auto getGeneric = reinterpret_cast<GetGenericFn>((*reinterpret_cast<void***>(core))[3]);

    std::set<int> versions = CompositorVersionsInGame();
    std::string named;
    for (int v : versions) named += " " + std::to_string(v);
    Log("Compositor versions named in the game:%s\n", named.empty() ? " none, trying 26-29" : named.c_str());
    if (versions.empty()) {
        versions = { 26, 27, 28, 29 };
    }
    // vrclient comes in with VR_Init, which may still be running: a moment not to ask it while it
    // initializes, then the compositor answers once it is done.
    Sleep(1000);
    for (int i = 0; i < 600; i++) {
        bool ready = false;
        for (int v : versions) {
            char name[64];
            snprintf(name, sizeof(name), "IVRCompositor_%03d", v);
            vr::EVRInitError error = vr::VRInitError_None;
            ready |= v >= 9 && getGeneric(ALVR_PASS(core), name, &error) != nullptr;
        }
        if (ready) {
            break;
        }
        Sleep(100);
    }
    int hooked = 0;
    for (int v : versions) {
        if (v < 9) {
            continue; // Submit had another signature then
        }
        char name[64];
        snprintf(name, sizeof(name), "IVRCompositor_%03d", v);
        vr::EVRInitError error = vr::VRInitError_None;
        if (void* compositor = getGeneric(ALVR_PASS(core), name, &error)) {
            void* target = (*reinterpret_cast<void***>(compositor))[SubmitIndex(v)];
            hooked += HookSubmit(target, false) ? 1 : 0;
        }
        char tableName[80];
        snprintf(tableName, sizeof(tableName), "FnTable:%s", name);
        error = vr::VRInitError_None;
        if (void* table = getGeneric(ALVR_PASS(core), tableName, &error)) {
            void* target = reinterpret_cast<void**>(table)[SubmitIndex(v)];
            hooked += HookSubmit(target, true) ? 1 : 0;
        }
    }
    Log("Submit hooked (%d functions); waiting for the game's eye textures\n", hooked);
    return 0;
}

} // namespace

// For foveation_test.cpp: hands the DLL two eye textures as a Submit would, without OpenVR.
extern "C" __declspec(dllexport) void AlvrFoveationTestSubmit(void* left, void* right) {
    const vr::Texture_t textures[2] = { { left, vr::TextureType_DirectX, vr::ColorSpace_Auto },
                                        { right, vr::TextureType_DirectX, vr::ColorSpace_Auto } };
    OnSubmit(vr::Eye_Left, &textures[0], nullptr, vr::Submit_Default);
    OnSubmit(vr::Eye_Right, &textures[1], nullptr, vr::Submit_Default);
}

// The same with one texture holding both eyes side by side, as Unreal hands them over.
extern "C" __declspec(dllexport) void AlvrFoveationTestSubmitCombined(void* texture) {
    const vr::Texture_t eyeTexture = { texture, vr::TextureType_DirectX, vr::ColorSpace_Auto };
    const vr::VRTextureBounds_t left = { 0, 0, 0.5f, 1 }, right = { 0.5f, 0, 1, 1 };
    OnSubmit(vr::Eye_Left, &eyeTexture, &left, vr::Submit_Default);
    OnSubmit(vr::Eye_Right, &eyeTexture, &right, vr::Submit_Default);
}

// For foveation_vulkan_test.cpp: the Vulkan hooks at once (the test creates its device right
// after), and two Vulkan eye textures as a Submit would.
extern "C" __declspec(dllexport) bool AlvrFoveationTestInstallVulkanHooks() {
    return InitMinHook() && VulkanInstallHooks();
}

extern "C" __declspec(dllexport) void AlvrFoveationTestSubmitVulkan(const vr::VRVulkanTextureData_t* left,
                                                                    const vr::VRVulkanTextureData_t* right) {
    const vr::Texture_t textures[2] = { { (void*)left, vr::TextureType_Vulkan, vr::ColorSpace_Auto },
                                        { (void*)right, vr::TextureType_Vulkan, vr::ColorSpace_Auto } };
    OnSubmit(vr::Eye_Left, &textures[0], nullptr, vr::Submit_Default);
    OnSubmit(vr::Eye_Right, &textures[1], nullptr, vr::Submit_Default);
}

// Anti-cheat systems take a DLL from outside for a cheat: their files next to the game's executable
// or up to three directories above it (the driver checks the same before it loads the DLL; as an
// OpenXR layer the OpenXR loader loads it into every game).
bool fov::AntiCheatProcess() {
    static const bool found = [] {
        wchar_t exe[MAX_PATH];
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) {
            return false;
        }
        std::wstring dir(exe, n);
        static const wchar_t* const kSigns[] = { L"EasyAntiCheat*", L"start_protected_game.exe", L"BattlEye", L"BEService*", L"*_BE.exe" };
        for (int level = 0; level < 4; level++) {
            const size_t slash = dir.find_last_of(L"\\/");
            if (slash == std::wstring::npos) {
                break;
            }
            dir.resize(slash);
            for (const wchar_t* sign : kSigns) {
                WIN32_FIND_DATAW data;
                HANDLE find = FindFirstFileW((dir + L"\\" + sign).c_str(), &data);
                if (find != INVALID_HANDLE_VALUE) {
                    FindClose(find);
                    return true;
                }
            }
        }
        return false;
    }();
    return found;
}

// Access violations and the like, logged with the module they happen in before the game's own
// handling (which may end it silently): tells whether the DLL is at fault when a game quits.
// The first values on the stack that point into a loaded module, as module+offset: the callers of
// code that is gone (a fault at an address in no module, i.e. a call into an unloaded DLL).
void LogStackCallers(const CONTEXT* context, int scan = 64, int wanted = 6) {
#ifdef _WIN64
    const uintptr_t* stack = reinterpret_cast<const uintptr_t*>(context->Rsp);
#else
    const uintptr_t* stack = reinterpret_cast<const uintptr_t*>(context->Esp);
#endif
    char line[2048] = "Fault: callers on the stack:";
    int found = 0;
    for (int i = 0; i < scan && found < wanted; i++) {
        uintptr_t value = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), stack + i, &value, sizeof(value), nullptr)) {
            break;
        }
        HMODULE module = nullptr;
        if (value == 0 || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                              reinterpret_cast<LPCSTR>(value), &module)) {
            continue;
        }
        char name[MAX_PATH] = "?";
        GetModuleFileNameA(module, name, MAX_PATH);
        const char* file = strrchr(name, '\\');
        char part[96];
        snprintf(part, sizeof(part), " %s+0x%llx", file != nullptr ? file + 1 : name,
                 (unsigned long long)(value - reinterpret_cast<uintptr_t>(module)));
        strncat_s(line, part, _TRUNCATE);
        found++;
    }
    Log("%s\n", line);
}

LONG CALLBACK LogFaults(EXCEPTION_POINTERS* info) {
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_STACK_OVERFLOW
        && code != 0xC0000374 /* heap corruption */) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    static std::atomic<int> logged { 0 };
    if (logged++ >= 8) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    void* address = info->ExceptionRecord->ExceptionAddress;
    HMODULE module = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCSTR>(address), &module)) {
        GetModuleFileNameA(module, name, MAX_PATH);
    }
    const char* file = strrchr(name, '\\');
    Log("Fault 0x%08lx at %s+0x%llx (accessing 0x%llx), thread %lu\n", code, file != nullptr ? file + 1 : name,
        (unsigned long long)(static_cast<uint8_t*>(address) - reinterpret_cast<uint8_t*>(module)),
        (unsigned long long)(info->ExceptionRecord->NumberParameters >= 2 ? info->ExceptionRecord->ExceptionInformation[1] : 0),
        GetCurrentThreadId());
    // ALVR_FOVEATION_FAULT_STACK=1: the registers and many more callers, for a fault in a game's own code.
    static const bool fullStack = [] {
        char value[8] = {};
        return GetEnvironmentVariableA("ALVR_FOVEATION_FAULT_STACK", value, sizeof(value)) > 0 && value[0] == '1';
    }();
    if (info->ContextRecord != nullptr && fullStack) {
#ifdef _WIN64
        const CONTEXT& c = *info->ContextRecord;
        Log("Fault registers: rax %llx rbx %llx rcx %llx rdx %llx rsi %llx rdi %llx rbp %llx rsp %llx r8 %llx r9 %llx r10 %llx r11 %llx "
            "r12 %llx r13 %llx r14 %llx r15 %llx\n",
            c.Rax, c.Rbx, c.Rcx, c.Rdx, c.Rsi, c.Rdi, c.Rbp, c.Rsp, c.R8, c.R9, c.R10, c.R11, c.R12, c.R13, c.R14, c.R15);
        // The bytes at the fault (the code is decrypted by now).
        uint8_t bytes[32] = {};
        if (ReadProcessMemory(GetCurrentProcess(), static_cast<uint8_t*>(address) - 16, bytes, sizeof(bytes), nullptr)) {
            char hex[128] = "Fault code bytes (-16..+16):";
            for (uint8_t b : bytes) {
                char part[4];
                snprintf(part, sizeof(part), " %02x", b);
                strncat_s(hex, part, _TRUNCATE);
            }
            Log("%s\n", hex);
        }
#endif
        LogStackCallers(info->ContextRecord, 1024, 24);
#ifdef _WIN64
        // Text the stack points to (a game's own fatal error puts its message there).
        const uintptr_t* stack = reinterpret_cast<const uintptr_t*>(info->ContextRecord->Rsp);
        int strings = 0;
        for (int i = 0; i < 512 && strings < 16; i++) {
            uintptr_t value = 0;
            if (!ReadProcessMemory(GetCurrentProcess(), stack + i, &value, sizeof(value), nullptr) || value < 0x10000) {
                continue;
            }
            char text[240] = {};
            SIZE_T got = 0;
            if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(value), text, sizeof(text) - 1, &got) || got < 8) {
                continue;
            }
            int n = 0;
            while (n < int(sizeof(text)) - 1 && text[n] != 0 && (text[n] == '\n' || text[n] == '\t' || (text[n] >= 0x20 && text[n] < 0x7f))) {
                n++;
            }
            if (n >= 8 && text[n] == 0) {
                for (int k = 0; k < n; k++) {
                    if (text[k] == '\n' || text[k] == '\t') {
                        text[k] = ' ';
                    }
                }
                Log("Fault: stack [%d] -> \"%s\"\n", i, text);
                strings++;
            }
        }
#endif
    } else if (module == nullptr && info->ContextRecord != nullptr) {
        LogStackCallers(info->ContextRecord);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

bool fov::ExcludedProcess() {
    static const bool excluded = [] {
        if (!DriverPresent() || g_shared->magic != ALVR_FOVEATION_MAGIC || g_shared->version != ALVR_FOVEATION_VERSION) {
            return false;
        }
        wchar_t exe[MAX_PATH];
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) {
            return false;
        }
        std::wstring name(exe, n);
        name = name.substr(name.find_last_of(L"\\/") + 1);
        char narrow[MAX_PATH] = {};
        WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, narrow, MAX_PATH, nullptr, nullptr);
        for (char* c = narrow; *c != 0; c++) {
            *c = char(tolower((unsigned char)*c));
        }
        for (const auto& entry : g_shared->excluded) {
            if (entry[0] != 0 && strncmp(entry, narrow, sizeof(entry)) == 0) {
                return true;
            }
        }
        return false;
    }();
    return excluded;
}

namespace {

// The game's entry in the block's upscaling lists, else the one for games without a profile: its
// render scale and MIP bias (a copy taken between two equal even sequence numbers, as ReadShared).
// False when the driver's block cannot be read.
bool UpscalingEntry(float& scale, float& mipBias) {
    if (!DriverPresent() || ExcludedProcess()) {
        return false;
    }
    static const std::string exeName = [] {
        wchar_t exe[MAX_PATH];
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) {
            return std::string();
        }
        std::wstring name(exe, n);
        name = name.substr(name.find_last_of(L"\\/") + 1);
        char narrow[MAX_PATH] = {};
        WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, narrow, MAX_PATH, nullptr, nullptr);
        for (char* c = narrow; *c != 0; c++) {
            *c = char(tolower((unsigned char)*c));
        }
        return std::string(narrow);
    }();
    for (int attempt = 0; attempt < 100; attempt++) {
        const uint32_t before = g_shared->sequence;
        if ((before & 1) != 0 || g_shared->magic != ALVR_FOVEATION_MAGIC || g_shared->version != ALVR_FOVEATION_VERSION) {
            Sleep(0);
            continue;
        }
        MemoryBarrier();
        float foundScale = g_shared->defaultRenderScale, foundBias = g_shared->defaultMipBias;
        for (int i = 0; i < ALVR_FOVEATION_SCALED; i++) {
            if (g_shared->scaledExe[i][0] != 0 && strncmp(g_shared->scaledExe[i], exeName.c_str(), sizeof(g_shared->scaledExe[i])) == 0) {
                foundScale = g_shared->scaledRenderScale[i];
                foundBias = g_shared->scaledMipBias[i];
                break;
            }
        }
        MemoryBarrier();
        if (g_shared->sequence == before) {
            scale = foundScale;
            mipBias = foundBias;
            return true;
        }
    }
    return false;
}

} // namespace

float fov::MipBias() {
    float scale = 1.f, bias = 0.f;
    if (!UpscalingEntry(scale, bias) || !(bias < 0.f && bias > -4.f)) {
        return 0.f;
    }
    return bias;
}

void fov::ScaleRenderSize(uint32_t& width, uint32_t& height, const char* api) {
    float scale = 1.f, bias = 0.f;
    if (width == 0 || height == 0 || !UpscalingEntry(scale, bias)) {
        return;
    }
    if (!(scale > 0.f && scale < 1.f)) {
        return;
    }
    const uint32_t oldWidth = width, oldHeight = height;
    // Even sizes, as vrperfkit (some runtimes and resolve passes prefer them).
    width = (std::max)(2u, (uint32_t(std::lround(width * scale)) + 1) & ~1u);
    height = (std::max)(2u, (uint32_t(std::lround(height * scale)) + 1) & ~1u);
    static std::set<std::string> logged;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (logged.size() < 8 && logged.insert(std::string(api) + std::to_string(oldWidth)).second) {
        Log("Upscaling: %s %ux%u -> %ux%u for the game (render scale %.2f), scaled back up by the driver\n", api, oldWidth,
            oldHeight, width, height, scale);
    }
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        if (AntiCheatProcess() || ExcludedProcess()) {
            // Loaded as an OpenXR layer into a game with an anti-cheat, or one its game profile
            // leaves out: passes calls on, nothing else.
            return TRUE;
        }
        AddVectoredExceptionHandler(1, LogFaults);
        // Stays loaded: the hooks point into it.
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&DllMain), &pinned);
        if (HANDLE thread = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr)) {
            CloseHandle(thread);
        }
    }
    return TRUE;
}
