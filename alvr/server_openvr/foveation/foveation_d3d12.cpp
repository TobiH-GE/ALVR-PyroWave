// D3D12 part of alvr_foveation.dll: variable rate shading through D3D12 itself (tier 2, a shading
// rate image per command list).
//
// A D3D12 game names its render targets by descriptor handles, so the render target views it
// creates are recorded (handle -> texture, as it was described then), and copies of them. The
// device's functions are hooked as soon as d3d12.dll is in and the game creates its device, before
// it creates any views. Then:
// - OMSetRenderTargets / BeginRenderPass on an eye target: the pattern as the shading rate image,
//   combined so that the coarser of the game's own rate and the pattern's wins; anything else gets
//   no image;
// - the patterns a frame asked for are uploaded at its end (OpenVR's Submit or xrEndFrame), on the
//   queue the game hands over, and used from the frame after.

#include "foveation_internal.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <unordered_map>

#include "MinHook.h"

using Microsoft::WRL::ComPtr;

namespace fov {
namespace {

// What the D3D12 runtime's vtables hold where (Windows SDK, computed from the C interfaces).
constexpr int kDeviceCreateRenderTargetView = 20;
constexpr int kDeviceCopyDescriptors = 23;
constexpr int kDeviceCopyDescriptorsSimple = 24;
constexpr int kListOMSetRenderTargets = 46;
constexpr int kListBeginRenderPass = 68;
constexpr int kListRSSetShadingRate = 77;
constexpr int kListRSSetShadingRateImage = 78;

// Index (AlvrFoveationRate) -> D3D12 rate.
const uint8_t kD3d12Rates[7] = { D3D12_SHADING_RATE_1X1, D3D12_SHADING_RATE_2X1, D3D12_SHADING_RATE_1X2, D3D12_SHADING_RATE_2X2,
                                 D3D12_SHADING_RATE_4X2, D3D12_SHADING_RATE_2X4, D3D12_SHADING_RATE_4X4 };

std::atomic<bool> g_ready { false }; // hooks in place, the GPU has tier 2
UINT g_tile = 16;
UINT g_rtvIncrement = 0;

// --- Render target views ---

struct Rtv {
    ID3D12Resource* resource; // compared only, never used: it may be gone by now
    UINT width, height, arraySize, samples;
};
std::mutex g_rtvMutex;
std::unordered_map<SIZE_T, Rtv> g_rtvs;

using CreateRenderTargetViewFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*,
                                                          D3D12_CPU_DESCRIPTOR_HANDLE);
using CopyDescriptorsFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT,
                                                   const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);
using CopyDescriptorsSimpleFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
                                                         D3D12_DESCRIPTOR_HEAP_TYPE);
using OMSetRenderTargetsFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
                                                      const D3D12_CPU_DESCRIPTOR_HANDLE*);
using BeginRenderPassFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList4*, UINT, const D3D12_RENDER_PASS_RENDER_TARGET_DESC*,
                                                   const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC*, D3D12_RENDER_PASS_FLAGS);
using CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);

CreateRenderTargetViewFn o_createRenderTargetView = nullptr;
CopyDescriptorsFn o_copyDescriptors = nullptr;
CopyDescriptorsSimpleFn o_copyDescriptorsSimple = nullptr;
OMSetRenderTargetsFn o_omSetRenderTargets = nullptr;
BeginRenderPassFn o_beginRenderPass = nullptr;
CreateDeviceFn o_createDevice = nullptr;

void STDMETHODCALLTYPE Hook_CreateRenderTargetView(ID3D12Device* self, ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                                   D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    o_createRenderTargetView(self, resource, desc, handle);
    std::lock_guard<std::mutex> lock(g_rtvMutex);
    if (resource == nullptr) {
        g_rtvs.erase(handle.ptr);
        return;
    }
    const D3D12_RESOURCE_DESC rd = resource->GetDesc();
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        g_rtvs.erase(handle.ptr);
        return;
    }
    g_rtvs[handle.ptr] = { resource, UINT(rd.Width), rd.Height, rd.DepthOrArraySize, rd.SampleDesc.Count };
}

// Copies of render target views carry what is known of their source along.
void CopyRtvs(SIZE_T dest, SIZE_T source, UINT count) {
    for (UINT i = 0; i < count; i++) {
        auto it = g_rtvs.find(source + SIZE_T(i) * g_rtvIncrement);
        if (it != g_rtvs.end()) {
            g_rtvs[dest + SIZE_T(i) * g_rtvIncrement] = it->second;
        } else {
            g_rtvs.erase(dest + SIZE_T(i) * g_rtvIncrement);
        }
    }
}

void STDMETHODCALLTYPE Hook_CopyDescriptorsSimple(ID3D12Device* self, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE source, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    o_copyDescriptorsSimple(self, count, dest, source, type);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV) {
        std::lock_guard<std::mutex> lock(g_rtvMutex);
        CopyRtvs(dest.ptr, source.ptr, count);
    }
}

void STDMETHODCALLTYPE Hook_CopyDescriptors(ID3D12Device* self, UINT destRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* destStarts,
                                            const UINT* destSizes, UINT sourceRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* sourceStarts,
                                            const UINT* sourceSizes, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    o_copyDescriptors(self, destRanges, destStarts, destSizes, sourceRanges, sourceStarts, sourceSizes, type);
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV) {
        return;
    }
    // Both lists of ranges walk the same descriptors in the same order.
    std::lock_guard<std::mutex> lock(g_rtvMutex);
    UINT d = 0, s = 0, dOffset = 0, sOffset = 0;
    while (d < destRanges && s < sourceRanges) {
        const UINT dSize = destSizes != nullptr ? destSizes[d] : 1, sSize = sourceSizes != nullptr ? sourceSizes[s] : 1;
        const UINT n = std::min(dSize - dOffset, sSize - sOffset);
        CopyRtvs(destStarts[d].ptr + SIZE_T(dOffset) * g_rtvIncrement, sourceStarts[s].ptr + SIZE_T(sOffset) * g_rtvIncrement, n);
        dOffset += n;
        sOffset += n;
        if (dOffset == dSize) {
            d++;
            dOffset = 0;
        }
        if (sOffset == sSize) {
            s++;
            sOffset = 0;
        }
    }
}

// --- The patterns (under g_mutex) ---

struct D3d12Pattern {
    ID3D12Device* device = nullptr;
    int kind = -1;
    UINT width = 0, height = 0;
    uint32_t sequence = 0;
    uint64_t eyes = 0, lastUsed = 0, retiredAt = 0;
    ComPtr<ID3D12Resource> texture;
};
std::vector<D3d12Pattern> g_patterns12;
std::vector<D3d12Pattern> g_retired12;
struct Wanted12 {
    int kind;
    UINT width, height;
};
std::vector<Wanted12> g_wanted12;
uint64_t g_frames12 = 0;
ID3D12Device* g_eyeDevice = nullptr; // the device of the eye textures (the game's)

struct Counts12 {
    uint32_t eye = 0, waiting = 0, other = 0, unknown = 0, depthOnly = 0;
    // The game's own shading rate calls: rate (with our pattern kept), image cleared (ours put
    // back), an image of its own.
    uint32_t gameRate = 0, gameImageCleared = 0, gameImageOwn = 0;
} g_counts12;

// Per command list, our pattern for the target it renders into (null: none). Engines with shading
// rates of their own (Unity 6) reset the rate and the image at their passes, after the targets.
std::mutex g_listMutex;
std::unordered_map<ID3D12GraphicsCommandList*, ID3D12Resource*> g_listPatterns;

ID3D12Resource* ListPattern(ID3D12GraphicsCommandList* list) {
    std::lock_guard<std::mutex> lock(g_listMutex);
    auto it = g_listPatterns.find(list);
    return it != g_listPatterns.end() ? it->second : nullptr;
}

bool Current(const D3d12Pattern& p) {
    return p.device == g_eyeDevice && p.sequence == g_params.sequence && p.eyes == EyesKey();
}

ID3D12Resource* PatternFor(int kind, UINT width, UINT height) {
    for (auto& p : g_patterns12) {
        if (p.kind == kind && p.width == width && p.height == height && Current(p)) {
            p.lastUsed = g_frames12;
            return p.texture.Get();
        }
    }
    if (g_wanted12.size() < 8
        && std::none_of(g_wanted12.begin(), g_wanted12.end(),
                        [&](const Wanted12& w) { return w.kind == kind && w.width == width && w.height == height; })) {
        g_wanted12.push_back({ kind, width, height });
    }
    return nullptr;
}

// The shading rate state for a target the command list starts rendering into.
void Apply(ID3D12GraphicsCommandList* list, SIZE_T rtv) {
    if (!g_ready || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return;
    }
    Rtv target {};
    bool known = false;
    {
        std::lock_guard<std::mutex> lock(g_rtvMutex);
        auto it = g_rtvs.find(rtv);
        if (it != g_rtvs.end()) {
            target = it->second;
            known = true;
        }
    }
    ID3D12Resource* pattern = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        // Command lists are recorded on many threads in any order: no counting of per-eye targets.
        const int kind = known ? TargetKind(target.resource, target.width, target.height, target.arraySize, false) : -1;
        if (kind >= 0) {
            pattern = PatternFor(kind, target.width, target.height);
        }
        (pattern != nullptr ? g_counts12.eye
         : kind >= 0        ? g_counts12.waiting
         : known            ? g_counts12.other
         : rtv == 0         ? g_counts12.depthOnly
                            : g_counts12.unknown)++;
        static std::set<uint64_t> logged;
        const uint64_t key = (uint64_t(target.width) << 40) ^ (uint64_t(target.height) << 20) ^ (uint64_t(target.arraySize) << 12)
            ^ (uint64_t(target.samples) << 8) ^ uint64_t(kind + 1);
        if (known && g_params.enabled && logged.size() < 48 && logged.insert(key).second) {
            Log("D3D12 render target %ux%u, %u slices, %u samples: %s\n", target.width, target.height, target.arraySize, target.samples,
                kind < 0 ? "full rate" : kind == 2 ? "both eyes" : kind == 3 ? "eye array" : kind == 0 ? "left eye" : "right eye");
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_listMutex);
        g_listPatterns[list] = pattern;
    }
    // The command list implements the newest interface of the runtime (checked once in Init).
    auto* list5 = static_cast<ID3D12GraphicsCommandList5*>(list);
    if (pattern != nullptr) {
        // The coarser of the game's own rate, per draw or per primitive, and the pattern's.
        static const D3D12_SHADING_RATE_COMBINER combiners[D3D12_RS_SET_SHADING_RATE_COMBINER_COUNT] = { D3D12_SHADING_RATE_COMBINER_MAX,
                                                                                                         D3D12_SHADING_RATE_COMBINER_MAX };
        list5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, combiners);
        list5->RSSetShadingRateImage(pattern);
    } else {
        list5->RSSetShadingRateImage(nullptr);
        list5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, nullptr);
    }
}

thread_local bool g_inListHook = false;

void STDMETHODCALLTYPE Hook_OMSetRenderTargets(ID3D12GraphicsCommandList* self, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,
                                               BOOL singleRange, const D3D12_CPU_DESCRIPTOR_HANDLE* depth) {
    o_omSetRenderTargets(self, count, rtvs, singleRange, depth);
    if (!g_inListHook) {
        g_inListHook = true;
        Apply(self, count > 0 && rtvs != nullptr ? rtvs[0].ptr : 0);
        g_inListHook = false;
    }
}

void STDMETHODCALLTYPE Hook_BeginRenderPass(ID3D12GraphicsCommandList4* self, UINT count, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts,
                                            const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* depth, D3D12_RENDER_PASS_FLAGS flags) {
    if (!g_inListHook) {
        g_inListHook = true;
        Apply(self, count > 0 && rts != nullptr ? rts[0].cpuDescriptor.ptr : 0);
        g_inListHook = false;
    }
    o_beginRenderPass(self, count, rts, depth, flags);
}

using RSSetShadingRateFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList5*, D3D12_SHADING_RATE, const D3D12_SHADING_RATE_COMBINER*);
using RSSetShadingRateImageFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList5*, ID3D12Resource*);
RSSetShadingRateFn o_rsSetShadingRate = nullptr;
RSSetShadingRateImageFn o_rsSetShadingRateImage = nullptr;

// The game's own rate, while our pattern is in place: kept, combined with the pattern (the coarser
// wins) where the game would leave an image out.
void STDMETHODCALLTYPE Hook_RSSetShadingRate(ID3D12GraphicsCommandList5* self, D3D12_SHADING_RATE base,
                                            const D3D12_SHADING_RATE_COMBINER* combiners) {
    if (!g_inListHook && ListPattern(self) != nullptr) {
        g_counts12.gameRate++;
        const D3D12_SHADING_RATE_COMBINER primitive = combiners != nullptr ? combiners[0] : D3D12_SHADING_RATE_COMBINER_PASSTHROUGH;
        const D3D12_SHADING_RATE_COMBINER image = combiners != nullptr ? combiners[1] : D3D12_SHADING_RATE_COMBINER_PASSTHROUGH;
        const D3D12_SHADING_RATE_COMBINER ours[D3D12_RS_SET_SHADING_RATE_COMBINER_COUNT] = {
            primitive, image == D3D12_SHADING_RATE_COMBINER_PASSTHROUGH ? D3D12_SHADING_RATE_COMBINER_MAX : image
        };
        o_rsSetShadingRate(self, base, ours);
        return;
    }
    o_rsSetShadingRate(self, base, combiners);
}

// The game clearing the image while our pattern is in place: ours stays. An image of its own wins.
void STDMETHODCALLTYPE Hook_RSSetShadingRateImage(ID3D12GraphicsCommandList5* self, ID3D12Resource* image) {
    if (!g_inListHook) {
        if (image != nullptr) {
            g_counts12.gameImageOwn++;
        } else if (ID3D12Resource* pattern = ListPattern(self)) {
            g_counts12.gameImageCleared++;
            image = pattern;
        }
    }
    o_rsSetShadingRateImage(self, image);
}

bool Hook(void* target, void* detour, void** original, const char* name) {
    const MH_STATUS created = MH_CreateHook(target, detour, original);
    if (created == MH_ERROR_ALREADY_CREATED) {
        return true;
    }
    if (created != MH_OK || MH_EnableHook(target) != MH_OK) {
        Log("D3D12: cannot hook %s (%d)\n", name, int(created));
        return false;
    }
    return true;
}

void* VtableEntry(void* object, int index) {
    return (*reinterpret_cast<void***>(object))[index];
}

std::mutex g_initMutex;

// A D3D12 device of the game: variable rate shading tier 2, and the hooks (once; they hold for
// every device, the functions being the runtime's).
void InitDevice(ID3D12Device* device) {
    std::lock_guard<std::mutex> lock(g_initMutex);
    if (InitMinHook()) {
        // Upscaling's MIP bias, with or without variable rate shading.
        D3d12MipBiasInstall(device);
    }
    if (g_ready || !InitMinHook()) {
        return;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS6 options = {};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &options, sizeof(options)))
        || options.VariableShadingRateTier < D3D12_VARIABLE_SHADING_RATE_TIER_2 || options.ShadingRateImageTileSize == 0) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            Log("D3D12: no variable rate shading tier 2, foveated rendering off\n");
        }
        return;
    }
    g_tile = options.ShadingRateImageTileSize;
    g_rtvIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    // A command list of our own, only to find the runtime's command list methods.
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12GraphicsCommandList5> list5;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
        || FAILED(list.As(&list5))) {
        Log("D3D12: no command list with variable rate shading, foveated rendering off\n");
        return;
    }
    list->Close();
    const bool hooked = Hook(VtableEntry(device, kDeviceCreateRenderTargetView), (void*)&Hook_CreateRenderTargetView,
                             (void**)&o_createRenderTargetView, "CreateRenderTargetView")
        && Hook(VtableEntry(device, kDeviceCopyDescriptors), (void*)&Hook_CopyDescriptors, (void**)&o_copyDescriptors, "CopyDescriptors")
        && Hook(VtableEntry(device, kDeviceCopyDescriptorsSimple), (void*)&Hook_CopyDescriptorsSimple, (void**)&o_copyDescriptorsSimple,
                "CopyDescriptorsSimple")
        && Hook(VtableEntry(list.Get(), kListOMSetRenderTargets), (void*)&Hook_OMSetRenderTargets, (void**)&o_omSetRenderTargets,
                "OMSetRenderTargets")
        && Hook(VtableEntry(list.Get(), kListBeginRenderPass), (void*)&Hook_BeginRenderPass, (void**)&o_beginRenderPass, "BeginRenderPass")
        && Hook(VtableEntry(list.Get(), kListRSSetShadingRate), (void*)&Hook_RSSetShadingRate, (void**)&o_rsSetShadingRate, "RSSetShadingRate")
        && Hook(VtableEntry(list.Get(), kListRSSetShadingRateImage), (void*)&Hook_RSSetShadingRateImage, (void**)&o_rsSetShadingRateImage,
                "RSSetShadingRateImage");
    if (!hooked) {
        return;
    }
    g_ready = true;
    Log("D3D12 device of the game: variable rate shading tier 2 (tiles of %u pixels), hooked\n", g_tile);
}

HRESULT WINAPI Hook_D3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID riid, void** device) {
    const HRESULT result = o_createDevice(adapter, level, riid, device);
    if (SUCCEEDED(result) && device != nullptr && *device != nullptr) {
        ComPtr<ID3D12Device> d;
        if (SUCCEEDED(static_cast<IUnknown*>(*device)->QueryInterface(IID_PPV_ARGS(&d)))) {
            InitDevice(d.Get());
        }
    }
    return result;
}

void DestroyPattern(D3d12Pattern& p) {
    p.texture.Reset();
}

// Uploads the patterns the last frame asked for, on the game's queue. Under g_mutex.
void BuildWanted(ID3D12Device* device, ID3D12CommandQueue* queue) {
    if (g_wanted12.empty()) {
        return;
    }
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
        || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        Log("D3D12: cannot create the upload command list\n");
        g_wanted12.clear();
        return;
    }
    std::vector<ComPtr<ID3D12Resource>> uploads;
    std::vector<D3d12Pattern> built;
    for (const Wanted12& w : g_wanted12) {
        UINT tilesX, tilesY, slices;
        std::vector<uint8_t> data = PatternData(w.kind, w.width, w.height, g_tile, g_tile, tilesX, tilesY, slices);
        // One image for all slices (D3D12 has no array shading rate images): per tile the finest
        // of the eyes'.
        std::vector<uint8_t> image(size_t(tilesX) * tilesY);
        for (size_t i = 0; i < image.size(); i++) {
            int rx = 4, ry = 4;
            for (UINT s = 0; s < slices; s++) {
                const uint8_t r = data[size_t(s) * image.size() + i];
                rx = std::min(rx, AlvrFoveationRateX(r));
                ry = std::min(ry, AlvrFoveationRateY(r));
            }
            image[i] = kD3d12Rates[AlvrFoveationRateIndex(rx, ry)];
        }
        D3D12_RESOURCE_DESC td = {};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = tilesX;
        td.Height = tilesY;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8_UINT;
        td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        D3D12_HEAP_PROPERTIES defaultHeap = { D3D12_HEAP_TYPE_DEFAULT };
        D3d12Pattern p;
        p.device = device;
        p.kind = w.kind;
        p.width = w.width;
        p.height = w.height;
        p.sequence = g_params.sequence;
        p.eyes = EyesKey();
        p.lastUsed = g_frames12;
        if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   IID_PPV_ARGS(&p.texture)))) {
            Log("D3D12: cannot create a shading rate image\n");
            continue;
        }
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
        UINT64 total = 0;
        device->GetCopyableFootprints(&td, 0, 1, 0, &footprint, nullptr, nullptr, &total);
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES uploadHeap = { D3D12_HEAP_TYPE_UPLOAD };
        ComPtr<ID3D12Resource> upload;
        void* mapped = nullptr;
        if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   IID_PPV_ARGS(&upload)))
            || FAILED(upload->Map(0, nullptr, &mapped))) {
            continue;
        }
        for (UINT y = 0; y < tilesY; y++) {
            memcpy(static_cast<uint8_t*>(mapped) + footprint.Offset + size_t(y) * footprint.Footprint.RowPitch, image.data() + size_t(y) * tilesX,
                   tilesX);
        }
        upload->Unmap(0, nullptr);
        D3D12_TEXTURE_COPY_LOCATION destination = {};
        destination.pResource = p.texture.Get();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION source = {};
        source.pResource = upload.Get();
        source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        source.PlacedFootprint = footprint;
        list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = p.texture.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE;
        list->ResourceBarrier(1, &barrier);
        uploads.push_back(upload);
        static int logs = 0;
        if (logs++ < 24) {
            Log("D3D12 shading rate pattern for target %ux%u (kind %d): %ux%u tiles, %.0f %% at full rate\n", w.width, w.height, w.kind,
                tilesX, tilesY, FullRatePercent(data));
        }
        built.push_back(p);
    }
    g_wanted12.clear();
    list->Close();
    if (built.empty()) {
        return;
    }
    ID3D12CommandList* lists[] = { list.Get() };
    queue->ExecuteCommandLists(1, lists);
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (SUCCEEDED(queue->Signal(fence.Get(), 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, event))) {
        WaitForSingleObject(event, 1000);
        g_patterns12.insert(g_patterns12.end(), built.begin(), built.end());
    }
    CloseHandle(event);
}

} // namespace

void D3d12InitDevice(ID3D12Device* device) {
    InitDevice(device);
}

bool D3d12InstallHooks() {
    static std::mutex installMutex;
    static bool installed = false;
    std::lock_guard<std::mutex> lock(installMutex);
    if (installed) {
        return true;
    }
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    if (d3d12 == nullptr || !InitMinHook()) {
        return false;
    }
    void* createDevice = reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice"));
    if (createDevice == nullptr || !Hook(createDevice, (void*)&Hook_D3D12CreateDevice, (void**)&o_createDevice, "D3D12CreateDevice")) {
        return false;
    }
    installed = true;
    Log("D3D12 loaded in the game: D3D12CreateDevice hooked\n");
    return true;
}

void D3d12OnSubmit(ID3D12Resource* eyeTexture, ID3D12CommandQueue* queue, bool frameEnd) {
    ComPtr<ID3D12Device> device;
    if (eyeTexture == nullptr || FAILED(eyeTexture->GetDevice(IID_PPV_ARGS(&device)))) {
        return;
    }
    if (!g_ready) {
        // The device was created before the DLL came in: views made before now are unknown.
        InitDevice(device.Get());
        if (!g_ready) {
            return;
        }
    }
    g_eyeDevice = device.Get();
    if (!frameEnd || queue == nullptr) {
        return;
    }
    g_frames12++;
    // Patterns of earlier parameters, and beyond 16 the least recently used, wait a few frames in
    // case the GPU still uses them, then go.
    uint64_t oldestKept = 0;
    if (g_patterns12.size() > 16) {
        std::vector<uint64_t> uses;
        for (const auto& p : g_patterns12) uses.push_back(p.lastUsed);
        std::nth_element(uses.begin(), uses.begin() + (uses.size() - 16), uses.end());
        oldestKept = uses[uses.size() - 16];
    }
    for (auto it = g_patterns12.begin(); it != g_patterns12.end();) {
        if (it->sequence != g_params.sequence || it->device != g_eyeDevice || it->lastUsed < oldestKept) {
            it->retiredAt = g_frames12;
            g_retired12.push_back(*it);
            it = g_patterns12.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = g_retired12.begin(); it != g_retired12.end();) {
        if (g_frames12 - it->retiredAt > 8) {
            DestroyPattern(*it);
            it = g_retired12.erase(it);
        } else {
            ++it;
        }
    }
    BuildWanted(device.Get(), queue);
    static ULONGLONG last = GetTickCount64();
    if (GetTickCount64() - last >= 10000) {
        last = GetTickCount64();
        const Counts12 c = g_counts12;
        g_counts12 = {};
        Log("Last 10 s, D3D12 render targets set: %u eye with the pattern, %u eye waiting for it, %u other, %u depth only, %u views "
            "unknown; the game's own shading rate calls on eye targets: rate %u (pattern kept), image cleared %u (pattern put back), "
            "own image %u\n",
            c.eye, c.waiting, c.other, c.depthOnly, c.unknown, c.gameRate, c.gameImageCleared, c.gameImageOwn);
    }
}

} // namespace fov
