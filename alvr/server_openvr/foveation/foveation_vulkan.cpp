// Vulkan part of alvr_foveation.dll: NVIDIA's shading rate image (VK_NV_shading_rate_image).
//
// The extension has to be enabled when the game creates its device, so vkCreateDevice is hooked
// as soon as the DLL is loaded: the driver loads it when the game calls VR_Init, which a Vulkan
// game does before it creates its device (it asks OpenVR which extensions the device needs).
// Then, for that device:
// - every graphics pipeline gets the shading rate image enabled, its palette as dynamic state;
// - at the start of each render pass (and of dynamic rendering) the pattern for an eye target is
//   bound, anything else gets no image (index 0 everywhere, which the palette maps to full rate);
//   the palette is set every time, since the pipelines now expect it;
// - secondary command buffers continuing a render pass get the same at their start, since they
//   inherit no state;
// - the patterns a frame asked for are uploaded at the next Submit, on the queue the game hands
//   OpenVR (which Submit may use itself), and used from the frame after.
// The device's functions are hooked where vkGetDeviceProcAddr points (the driver, or the first
// layer), which every way the game may call them goes through.
//
// A game that enables VK_KHR_fragment_shading_rate itself (HL2 VR's DXVK, No Man's Sky) cannot have
// NVIDIA's shading rate image as well. Its device gets the KHR shading rate attachment instead:
// - the same patterns, the rates in KHR's encoding (an image of the same layout and usage);
// - attached at the start of dynamic rendering, unless the game attaches one itself; render pass
//   objects would need the attachment in the render pass, so they stay at full rate;
// - every graphics pipeline combines the attachment's rate with its own (MAX, or REPLACE where the
//   GPU has no other combiners); a game setting the rate as dynamic state gets the same combiner.

#define VK_NO_PROTOTYPES
#include "vulkan/vulkan.h"

#include "foveation_internal.h"
#include "foveation_passes.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <set>
#include <unordered_map>

#include "MinHook.h"

namespace fov {
namespace {

// --- The loader's exports ---

PFN_vkGetDeviceProcAddr g_getDeviceProcAddr = nullptr;
PFN_vkEnumerateDeviceExtensionProperties g_enumerateDeviceExtensions = nullptr;
PFN_vkGetPhysicalDeviceFeatures2 g_getFeatures2 = nullptr;
PFN_vkGetPhysicalDeviceProperties2 g_getProperties2 = nullptr;
PFN_vkGetPhysicalDeviceMemoryProperties g_getMemoryProperties = nullptr;
PFN_vkCreateDevice g_createDevice = nullptr;
PFN_vkCreateInstance g_createInstance = nullptr;
PFN_vkGetInstanceProcAddr g_getInstanceProcAddr = nullptr;

// The game's instances: a Vulkan 1.0 one has the ...2 queries only through
// VK_KHR_get_physical_device_properties2, which the shading rate image needs there too.
struct Instance {
    void* key; // the dispatch key, the same for the instance and its physical devices
    uint32_t apiVersion;
    PFN_vkGetPhysicalDeviceFeatures2 features2;
    PFN_vkGetPhysicalDeviceProperties2 properties2;
};
std::mutex g_instanceMutex;
std::vector<Instance> g_instances;

// The queries for a physical device: its instance's, or Vulkan 1.1's from the loader when the
// instance came before the hooks.
void Queries(VkPhysicalDevice physical, PFN_vkGetPhysicalDeviceFeatures2& features2, PFN_vkGetPhysicalDeviceProperties2& properties2);
PFN_vkDestroyDevice g_destroyDevice = nullptr;

// The loader's dispatch table pointer, the first word of every dispatchable handle: the same for
// a device and everything made from it (its queues and command buffers).
void* DispatchKey(const void* handle) {
    return handle != nullptr ? *static_cast<void* const*>(handle) : nullptr;
}

// --- The game's devices that have the shading rate image ---

struct Device {
    std::atomic<void*> key { nullptr };
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory {};
    VkExtent2D texel { 16, 16 };
    uint32_t viewports = 1;
    // The KHR shading rate attachment instead of NVIDIA's shading rate image, and how pipelines
    // combine it with their own rate.
    bool khr = false;
    VkFragmentShadingRateCombinerOpKHR combine = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_MAX_KHR;
    // KHR: the game's render pass objects get the attachment too (vkCreateRenderPass2 there).
    bool khrPasses = false;
    PFN_vkCmdBindShadingRateImageNV bindRateImage = nullptr;
    PFN_vkCmdSetViewportShadingRatePaletteNV setPalette = nullptr;
    // For the uploads (under g_mutex).
    PFN_vkCreateImage createImage = nullptr;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkCreateImageView createImageView = nullptr;
    PFN_vkDestroyImageView destroyImageView = nullptr;
    PFN_vkCreateBuffer createBuffer = nullptr;
    PFN_vkDestroyBuffer destroyBuffer = nullptr;
    PFN_vkGetImageMemoryRequirements imageRequirements = nullptr;
    PFN_vkGetBufferMemoryRequirements bufferRequirements = nullptr;
    PFN_vkAllocateMemory allocateMemory = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
    PFN_vkBindImageMemory bindImageMemory = nullptr;
    PFN_vkBindBufferMemory bindBufferMemory = nullptr;
    PFN_vkMapMemory mapMemory = nullptr;
    PFN_vkUnmapMemory unmapMemory = nullptr;
    PFN_vkCreateCommandPool createCommandPool = nullptr;
    PFN_vkDestroyCommandPool destroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers allocateCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer beginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer endCommandBuffer = nullptr;
    PFN_vkResetCommandBuffer resetCommandBuffer = nullptr;
    PFN_vkCmdPipelineBarrier pipelineBarrier = nullptr;
    PFN_vkCmdCopyBufferToImage copyBufferToImage = nullptr;
    PFN_vkCmdCopyImageToBuffer copyImageToBuffer = nullptr;
    PFN_vkQueueSubmit queueSubmit = nullptr;
    PFN_vkCreateFence createFence = nullptr;
    PFN_vkDestroyFence destroyFence = nullptr;
    PFN_vkWaitForFences waitForFences = nullptr;
    PFN_vkResetFences resetFences = nullptr;
    VkCommandPool pool = VK_NULL_HANDLE;
    uint32_t poolFamily = ~0u;
    VkCommandBuffer upload = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
};

constexpr int kMaxDevices = 4;
Device g_devices[kMaxDevices];
std::atomic<int> g_deviceCount { 0 };

Device* FindDevice(const void* handle) {
    void* key = DispatchKey(handle);
    if (key == nullptr) {
        return nullptr;
    }
    const int n = g_deviceCount.load();
    for (int i = 0; i < n; i++) {
        if (g_devices[i].key.load() == key) {
            return &g_devices[i];
        }
    }
    return nullptr;
}

// Index -> NVIDIA rate, the same table as AlvrFoveationRate.
const VkShadingRatePaletteEntryNV kPaletteEntries[8] = {
    VK_SHADING_RATE_PALETTE_ENTRY_1_INVOCATION_PER_PIXEL_NV,       VK_SHADING_RATE_PALETTE_ENTRY_1_INVOCATION_PER_2X1_PIXELS_NV,
    VK_SHADING_RATE_PALETTE_ENTRY_1_INVOCATION_PER_1X2_PIXELS_NV,  VK_SHADING_RATE_PALETTE_ENTRY_1_INVOCATION_PER_2X2_PIXELS_NV,
    VK_SHADING_RATE_PALETTE_ENTRY_1_INVOCATION_PER_4X2_PIXELS_NV,  VK_SHADING_RATE_PALETTE_ENTRY_1_INVOCATION_PER_2X4_PIXELS_NV,
    VK_SHADING_RATE_PALETTE_ENTRY_1_INVOCATION_PER_4X4_PIXELS_NV,
    VK_SHADING_RATE_PALETTE_ENTRY_NO_INVOCATIONS_NV, // 7: not rendered (ALVR_RATE_CULL)
};
constexpr uint32_t kMaxViewports = 16;
VkShadingRatePaletteNV g_palettes[kMaxViewports];
// Index -> KHR rate, log2(width) << 2 | log2(height). Sizes the GPU lacks it clamps to one it has.
const uint8_t kKhrRates[7] = { 0, 1 << 2, 1, 1 << 2 | 1, 2 << 2 | 1, 1 << 2 | 2, 2 << 2 | 2 };

// --- What the game creates: images, views, framebuffers (under g_vkMutex) ---

std::mutex g_vkMutex;
struct ImageInfo {
    uint32_t width, height, layers, samples;
};
std::unordered_map<uint64_t, ImageInfo> g_images;
struct ViewInfo {
    uint64_t image;
};
std::unordered_map<uint64_t, ViewInfo> g_views;
struct FramebufferInfo {
    uint32_t width, height, layers;
    uint64_t image; // the first attachment's, 0 when imageless
    int slot = -1;  // KHR: its shading rate attachment (g_slots)
    bool imageless = false;
};
std::unordered_map<uint64_t, FramebufferInfo> g_framebuffers;

// --- The patterns (under g_mutex) ---

struct VkPattern {
    Device* device = nullptr;
    int kind = -1;
    uint32_t width = 0, height = 0; // of the target
    uint32_t sequence = 0;
    uint64_t eyes = 0; // EyesKey()
    uint64_t lastUsed = 0;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint64_t retiredAt = 0;
};
std::vector<VkPattern> g_vkPatterns;
std::vector<VkPattern> g_retired;
struct Wanted {
    Device* device;
    int kind;
    uint32_t width, height;
};
std::vector<Wanted> g_wanted;
uint64_t g_frames = 0;
std::set<uint64_t> g_loggedTargets;

bool Current(const VkPattern& p) {
    return p.sequence == g_params.sequence && p.eyes == EyesKey();
}

// The pattern for a target, when uploaded; otherwise asked for at the next Submit.
VkImageView PatternView(Device* d, int kind, uint32_t width, uint32_t height) {
    for (auto& p : g_vkPatterns) {
        if (p.device == d && p.kind == kind && p.width == width && p.height == height && Current(p)) {
            p.lastUsed = g_frames;
            return p.view;
        }
    }
    for (const auto& w : g_wanted) {
        if (w.device == d && w.kind == kind && w.width == width && w.height == height) {
            return VK_NULL_HANDLE;
        }
    }
    if (g_wanted.size() < 8) {
        g_wanted.push_back({ d, kind, width, height });
    }
    return VK_NULL_HANDLE;
}

// The pattern for a target the command buffer starts rendering into, null when it gets none; `kind`
// the kind of target (TargetKind).
VkImageView PatternFor(Device* d, uint64_t image, uint32_t width, uint32_t height, uint32_t layers, bool count, int& kind) {
    VkImageView view = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        kind = width > 0 ? TargetKind(reinterpret_cast<void*>(uintptr_t(image)), width, height, layers, count) : -1;
        if (kind >= 0) {
            view = PatternView(d, kind, width, height);
        }
        const uint64_t logKey = (uint64_t(width) << 40) ^ (uint64_t(height) << 20) ^ (uint64_t(layers) << 8) ^ uint64_t(kind + 1);
        if (g_params.enabled && g_loggedTargets.size() < 48 && g_loggedTargets.insert(logKey).second) {
            uint32_t samples = 0;
            {
                std::lock_guard<std::mutex> imagesLock(g_vkMutex);
                auto it = g_images.find(image);
                samples = it != g_images.end() ? it->second.samples : 0;
            }
            Log("Render target %ux%u, %u layers, %u samples%s: %s\n", width, height, layers, samples, image == 0 ? " (image unknown)" : "",
                kind < 0 ? "full rate" : kind == 2 ? "both eyes" : kind == 3 ? "eye array" : kind == 0 ? "left eye" : "right eye");
        }
    }
    return view;
}

// NVIDIA's shading rate state for a target the command buffer starts rendering into. Returns the
// kind of target (TargetKind), -1 without a pattern.
int Apply(Device* d, VkCommandBuffer cmd, uint64_t image, uint32_t width, uint32_t height, uint32_t layers, bool count) {
    int kind;
    const VkImageView view = PatternFor(d, image, width, height, layers, count, kind);
    d->bindRateImage(cmd, view, VK_IMAGE_LAYOUT_SHADING_RATE_OPTIMAL_NV);
    d->setPalette(cmd, 0, d->viewports, g_palettes);
    return view != VK_NULL_HANDLE ? kind : -1;
}

uint32_t ImageLayers(uint64_t image, uint32_t fallback) {
    auto it = g_images.find(image);
    return it != g_images.end() ? it->second.layers : fallback;
}

// --- Hooks on the device's functions ---

PFN_vkCreateImage o_createImage = nullptr;
PFN_vkDestroyImage o_destroyImage = nullptr;
PFN_vkCreateImageView o_createImageView = nullptr;
PFN_vkDestroyImageView o_destroyImageView = nullptr;
PFN_vkCreateFramebuffer o_createFramebuffer = nullptr;
PFN_vkDestroyFramebuffer o_destroyFramebuffer = nullptr;
PFN_vkCreateGraphicsPipelines o_createGraphicsPipelines = nullptr;
PFN_vkBeginCommandBuffer o_beginCommandBuffer = nullptr;
PFN_vkCmdBeginRenderPass o_cmdBeginRenderPass = nullptr;
PFN_vkCmdBeginRenderPass2 o_cmdBeginRenderPass2 = nullptr;
PFN_vkCmdBeginRenderPass2 o_cmdBeginRenderPass2Khr = nullptr;
PFN_vkCmdBeginRendering o_cmdBeginRendering = nullptr;
PFN_vkCmdBeginRendering o_cmdBeginRenderingKhr = nullptr;
PFN_vkCmdSetFragmentShadingRateKHR o_cmdSetFragmentShadingRate = nullptr;

VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateImage(VkDevice device, const VkImageCreateInfo* info, const VkAllocationCallbacks* alloc,
                                               VkImage* image) {
    VkImageCreateInfo copyable;
    const VkResult result = o_createImage(device, PassesImageInfo(info, copyable), alloc, image);
    if (result == VK_SUCCESS && info->sType == VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO) {
        PassesImage(*image, PassesImageInfo(info, copyable));
    }
    if (result == VK_SUCCESS && info->sType == VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO && info->imageType == VK_IMAGE_TYPE_2D
        && (info->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) && FindDevice(device)) {
        std::lock_guard<std::mutex> lock(g_vkMutex);
        g_images[(uint64_t)*image] = { info->extent.width, info->extent.height, info->arrayLayers, uint32_t(info->samples) };
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL Hook_DestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* alloc) {
    if (image != VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> lock(g_vkMutex);
        g_images.erase((uint64_t)image);
    }
    o_destroyImage(device, image, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateImageView(VkDevice device, const VkImageViewCreateInfo* info, const VkAllocationCallbacks* alloc,
                                                   VkImageView* view) {
    const VkResult result = o_createImageView(device, info, alloc, view);
    if (result == VK_SUCCESS && info->sType == VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO && FindDevice(device)) {
        std::lock_guard<std::mutex> lock(g_vkMutex);
        g_views[(uint64_t)*view] = { (uint64_t)info->image };
        PassesView(*view, info);
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL Hook_DestroyImageView(VkDevice device, VkImageView view, const VkAllocationCallbacks* alloc) {
    if (view != VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> lock(g_vkMutex);
        g_views.erase((uint64_t)view);
    }
    o_destroyImageView(device, view, alloc);
}

uint64_t ViewImage(VkImageView view) {
    auto it = g_views.find((uint64_t)view);
    return it != g_views.end() ? it->second.image : 0;
}

const VkBaseInStructure* FindInChain(const void* next, VkStructureType type) {
    for (auto* s = static_cast<const VkBaseInStructure*>(next); s != nullptr; s = s->pNext) {
        if (s->sType == type) {
            return s;
        }
    }
    return nullptr;
}

// --- KHR: the game's render pass objects with the shading rate attachment ---
//
// A render pass object uses a shading rate attachment only if it was created with one, and its
// framebuffers have to hold it. So on a KHR device every render pass is created with one more
// attachment (the last one), and every framebuffer gets an image for it: one image per framebuffer
// size, shared, holding the pattern a target of that size needs (SizeKind), else full rate. The
// images are written at the Submit, on the game's queue, after the frames that read them before.
// The pipelines are created with these render passes, so all stays compatible.

int MemoryType(const Device& d, uint32_t bits, VkMemoryPropertyFlags flags);

PFN_vkCreateRenderPass o_createRenderPass = nullptr;
PFN_vkCreateRenderPass2 o_createRenderPass2 = nullptr;
PFN_vkCreateRenderPass2 o_createRenderPass2Khr = nullptr;
PFN_vkDestroyRenderPass o_destroyRenderPass = nullptr;

// The render passes created with the attachment, and its index there. Under g_vkMutex.
std::unordered_map<uint64_t, uint32_t> g_khrPasses;

// A shading rate image for framebuffers of a size. Under g_mutex.
struct RateSlot {
    Device* device = nullptr;
    uint32_t width = 0, height = 0; // of the framebuffers
    uint32_t tilesX = 0, tilesY = 0;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint64_t content = ~0ull; // SlotContent() it was written with
    bool initialized = false; // in the attachment's layout
};
std::vector<RateSlot> g_slots;

// What a slot is to hold now: 0 full rate, else a key of the pattern.
uint64_t SlotContent(const RateSlot& s) {
    const int kind = SizeKind(s.width, s.height);
    return kind < 0 ? 0 : (EyesKey() ^ (uint64_t(g_params.sequence) << 32) ^ uint64_t(kind)) | 1;
}

// The slot for framebuffers of a size, made if there is none. -1 if it cannot be made.
int Slot(Device* d, uint32_t width, uint32_t height) {
    for (size_t i = 0; i < g_slots.size(); i++) {
        if (g_slots[i].device == d && g_slots[i].width == width && g_slots[i].height == height) {
            return int(i);
        }
    }
    RateSlot s;
    s.device = d;
    s.width = width;
    s.height = height;
    s.tilesX = (width + d->texel.width - 1) / d->texel.width;
    s.tilesY = (height + d->texel.height - 1) / d->texel.height;
    VkImageCreateInfo imageInfo = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = VK_FORMAT_R8_UINT;
    imageInfo.extent = { s.tilesX, s.tilesY, 1 };
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (d->createImage(d->device, &imageInfo, nullptr, &s.image) != VK_SUCCESS) {
        return -1;
    }
    VkMemoryRequirements needs;
    d->imageRequirements(d->device, s.image, &needs);
    const int type = MemoryType(*d, needs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo alloc = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size, uint32_t(type) };
    if (type < 0 || d->allocateMemory(d->device, &alloc, nullptr, &s.memory) != VK_SUCCESS) {
        d->destroyImage(d->device, s.image, nullptr);
        return -1;
    }
    d->bindImageMemory(d->device, s.image, s.memory, 0);
    VkImageViewCreateInfo viewInfo = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    viewInfo.image = s.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = VK_FORMAT_R8_UINT;
    viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    if (d->createImageView(d->device, &viewInfo, nullptr, &s.view) != VK_SUCCESS) {
        d->freeMemory(d->device, s.memory, nullptr);
        d->destroyImage(d->device, s.image, nullptr);
        return -1;
    }
    g_slots.push_back(s);
    return int(g_slots.size() - 1);
}

VkImageAspectFlags AspectOf(VkFormat format) {
    switch (format) {
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
    case VK_FORMAT_D32_SFLOAT:
        return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_S8_UINT:
        return VK_IMAGE_ASPECT_STENCIL_BIT;
    case VK_FORMAT_D16_UNORM_S8_UINT:
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    default:
        return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

// A render pass as vkCreateRenderPass2 takes it, with the shading rate attachment added.
struct RenderPass2 {
    VkRenderPassCreateInfo2 info = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2 };
    std::vector<VkAttachmentDescription2> attachments;
    std::vector<VkSubpassDescription2> subpasses;
    std::vector<VkAttachmentReference2> references;
    std::vector<VkSubpassDependency2> dependencies;
    std::vector<VkFragmentShadingRateAttachmentInfoKHR> rates;
    std::vector<VkAttachmentReference2> rateReferences;
};

// vkCreateRenderPass's description as vkCreateRenderPass2 takes it. False for one with extensions
// it does not convert.
bool Convert(const VkRenderPassCreateInfo* info, RenderPass2& out) {
    const VkRenderPassMultiviewCreateInfo* multiview = nullptr;
    const VkRenderPassInputAttachmentAspectCreateInfo* aspects = nullptr;
    for (auto* s = static_cast<const VkBaseInStructure*>(info->pNext); s != nullptr; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO) {
            multiview = reinterpret_cast<const VkRenderPassMultiviewCreateInfo*>(s);
        } else if (s->sType == VK_STRUCTURE_TYPE_RENDER_PASS_INPUT_ATTACHMENT_ASPECT_CREATE_INFO) {
            aspects = reinterpret_cast<const VkRenderPassInputAttachmentAspectCreateInfo*>(s);
        } else {
            return false;
        }
    }
    for (uint32_t i = 0; i < info->attachmentCount; i++) {
        const VkAttachmentDescription& a = info->pAttachments[i];
        out.attachments.push_back({ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, nullptr, a.flags, a.format, a.samples, a.loadOp, a.storeOp,
                                    a.stencilLoadOp, a.stencilStoreOp, a.initialLayout, a.finalLayout });
    }
    size_t references = 0;
    for (uint32_t i = 0; i < info->subpassCount; i++) {
        const VkSubpassDescription& s = info->pSubpasses[i];
        references += s.inputAttachmentCount + s.colorAttachmentCount * 2 + 1;
    }
    out.references.reserve(references); // pointers into it are kept
    auto add = [&](const VkAttachmentReference* refs, uint32_t count, auto aspectOf) -> const VkAttachmentReference2* {
        if (refs == nullptr || count == 0) {
            return nullptr;
        }
        const size_t first = out.references.size();
        for (uint32_t j = 0; j < count; j++) {
            out.references.push_back({ VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, refs[j].attachment, refs[j].layout, aspectOf(j, refs[j]) });
        }
        return &out.references[first];
    };
    auto none = [](uint32_t, const VkAttachmentReference&) { return VkImageAspectFlags(0); };
    for (uint32_t i = 0; i < info->subpassCount; i++) {
        const VkSubpassDescription& s = info->pSubpasses[i];
        VkSubpassDescription2 d = { VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2 };
        d.flags = s.flags;
        d.pipelineBindPoint = s.pipelineBindPoint;
        d.viewMask = multiview != nullptr && i < multiview->subpassCount ? multiview->pViewMasks[i] : 0;
        d.inputAttachmentCount = s.inputAttachmentCount;
        d.pInputAttachments = add(s.pInputAttachments, s.inputAttachmentCount, [&](uint32_t j, const VkAttachmentReference& r) {
            if (aspects != nullptr) {
                for (uint32_t k = 0; k < aspects->aspectReferenceCount; k++) {
                    const VkInputAttachmentAspectReference& a = aspects->pAspectReferences[k];
                    if (a.subpass == i && a.inputAttachmentIndex == j) {
                        return a.aspectMask;
                    }
                }
            }
            return r.attachment != VK_ATTACHMENT_UNUSED && r.attachment < info->attachmentCount ? AspectOf(info->pAttachments[r.attachment].format)
                                                                                                : VkImageAspectFlags(0);
        });
        d.colorAttachmentCount = s.colorAttachmentCount;
        d.pColorAttachments = add(s.pColorAttachments, s.colorAttachmentCount, none);
        d.pResolveAttachments = add(s.pResolveAttachments, s.colorAttachmentCount, none);
        d.pDepthStencilAttachment = add(s.pDepthStencilAttachment, 1, none);
        d.preserveAttachmentCount = s.preserveAttachmentCount;
        d.pPreserveAttachments = s.pPreserveAttachments;
        out.subpasses.push_back(d);
    }
    for (uint32_t i = 0; i < info->dependencyCount; i++) {
        const VkSubpassDependency& d = info->pDependencies[i];
        const int32_t offset = multiview != nullptr && i < multiview->dependencyCount ? multiview->pViewOffsets[i] : 0;
        out.dependencies.push_back({ VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2, nullptr, d.srcSubpass, d.dstSubpass, d.srcStageMask, d.dstStageMask,
                                     d.srcAccessMask, d.dstAccessMask, d.dependencyFlags, offset });
    }
    out.info.flags = info->flags;
    out.info.dependencyCount = uint32_t(out.dependencies.size());
    out.info.pDependencies = out.dependencies.data();
    if (multiview != nullptr) {
        out.info.correlatedViewMaskCount = multiview->correlationMaskCount;
        out.info.pCorrelatedViewMasks = multiview->pCorrelationMasks;
    }
    return true;
}

// vkCreateRenderPass2's description, to add to. False for one with a shading rate attachment of
// its own.
bool Copy(const VkRenderPassCreateInfo2* info, RenderPass2& out) {
    out.info = *info;
    out.attachments.assign(info->pAttachments, info->pAttachments + info->attachmentCount);
    out.subpasses.assign(info->pSubpasses, info->pSubpasses + info->subpassCount);
    for (const auto& s : out.subpasses) {
        if (FindInChain(s.pNext, VK_STRUCTURE_TYPE_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR) != nullptr) {
            return false;
        }
    }
    return true;
}

// The shading rate attachment, last, in every subpass. Returns its index.
uint32_t AddRateAttachment(RenderPass2& pass, const Device& d) {
    const uint32_t index = uint32_t(pass.attachments.size());
    // Only read: loaded and stored as it is, in its layout all along.
    pass.attachments.push_back({ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, nullptr, 0, VK_FORMAT_R8_UINT, VK_SAMPLE_COUNT_1_BIT,
                                 VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                 VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR,
                                 VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR });
    pass.rateReferences.resize(pass.subpasses.size());
    pass.rates.resize(pass.subpasses.size());
    for (size_t i = 0; i < pass.subpasses.size(); i++) {
        pass.rateReferences[i] = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, index,
                                   VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR, 0 };
        pass.rates[i] = { VK_STRUCTURE_TYPE_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR, pass.subpasses[i].pNext, &pass.rateReferences[i], d.texel };
        pass.subpasses[i].pNext = &pass.rates[i];
    }
    pass.info.attachmentCount = uint32_t(pass.attachments.size());
    pass.info.pAttachments = pass.attachments.data();
    pass.info.subpassCount = uint32_t(pass.subpasses.size());
    pass.info.pSubpasses = pass.subpasses.data();
    return index;
}

struct PassCounts {
    std::atomic<uint32_t> withRate { 0 }, refused { 0 }, notConverted { 0 };
} g_passCounts;

// Creates the render pass with the attachment. False if the driver refuses it.
bool CreateWithRate(Device* d, VkDevice device, RenderPass2& pass, const VkAllocationCallbacks* alloc, VkRenderPass* renderPass) {
    const uint32_t index = AddRateAttachment(pass, *d);
    auto create = o_createRenderPass2 != nullptr ? o_createRenderPass2 : o_createRenderPass2Khr;
    if (create == nullptr || create(device, &pass.info, alloc, renderPass) != VK_SUCCESS) {
        if (g_passCounts.refused++ < 4) {
            Log("Vulkan: a render pass with the shading rate attachment was refused, created as the game asked\n");
        }
        return false;
    }
    g_passCounts.withRate++;
    std::lock_guard<std::mutex> lock(g_vkMutex);
    g_khrPasses[(uint64_t)*renderPass] = index;
    return true;
}

VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateRenderPass(VkDevice device, const VkRenderPassCreateInfo* info, const VkAllocationCallbacks* alloc,
                                                    VkRenderPass* renderPass) {
    Device* d = FindDevice(device);
    if (d != nullptr && d->khrPasses && info != nullptr && info->sType == VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO) {
        RenderPass2 pass;
        if (!Convert(info, pass)) {
            g_passCounts.notConverted++;
        } else if (CreateWithRate(d, device, pass, alloc, renderPass)) {
            PassesRenderPass(*renderPass, info);
            return VK_SUCCESS;
        }
    }
    const VkResult result = o_createRenderPass(device, info, alloc, renderPass);
    if (result == VK_SUCCESS && d != nullptr && info != nullptr && info->sType == VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO) {
        PassesRenderPass(*renderPass, info);
    }
    return result;
}

VkResult CreateRenderPass2(PFN_vkCreateRenderPass2 original, VkDevice device, const VkRenderPassCreateInfo2* info,
                           const VkAllocationCallbacks* alloc, VkRenderPass* renderPass) {
    Device* d = FindDevice(device);
    if (d != nullptr && d->khrPasses && info != nullptr && info->sType == VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2) {
        RenderPass2 pass;
        if (Copy(info, pass) && CreateWithRate(d, device, pass, alloc, renderPass)) {
            PassesRenderPass2(*renderPass, info);
            return VK_SUCCESS;
        }
    }
    const VkResult result = original(device, info, alloc, renderPass);
    if (result == VK_SUCCESS && d != nullptr && info != nullptr && info->sType == VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2) {
        PassesRenderPass2(*renderPass, info);
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateRenderPass2(VkDevice device, const VkRenderPassCreateInfo2* info, const VkAllocationCallbacks* alloc,
                                                     VkRenderPass* renderPass) {
    return CreateRenderPass2(o_createRenderPass2, device, info, alloc, renderPass);
}

VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateRenderPass2Khr(VkDevice device, const VkRenderPassCreateInfo2* info,
                                                        const VkAllocationCallbacks* alloc, VkRenderPass* renderPass) {
    return CreateRenderPass2(o_createRenderPass2Khr, device, info, alloc, renderPass);
}

VKAPI_ATTR void VKAPI_CALL Hook_DestroyRenderPass(VkDevice device, VkRenderPass renderPass, const VkAllocationCallbacks* alloc) {
    if (renderPass != VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> lock(g_vkMutex);
        g_khrPasses.erase((uint64_t)renderPass);
        g_framebuffers.erase((uint64_t)renderPass); // as in Hook_DestroyFramebuffer
    }
    o_destroyRenderPass(device, renderPass, alloc);
}

// A framebuffer for a render pass with the attachment: the slot's image added, last.
struct FramebufferPatch {
    VkFramebufferCreateInfo info;
    std::vector<VkImageView> views;
    VkFramebufferAttachmentsCreateInfo attachments;
    std::vector<VkFramebufferAttachmentImageInfo> images;
    VkFormat format = VK_FORMAT_R8_UINT;
    int slot = -1;
};

const VkFramebufferCreateInfo* KhrFramebuffer(Device* d, const VkFramebufferCreateInfo* info, FramebufferPatch& p) {
    uint32_t index;
    {
        std::lock_guard<std::mutex> lock(g_vkMutex);
        auto it = g_khrPasses.find((uint64_t)info->renderPass);
        if (it == g_khrPasses.end()) {
            return info;
        }
        index = it->second;
    }
    if (info->attachmentCount != index) {
        return info;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        p.slot = Slot(d, info->width, info->height);
    }
    if (p.slot < 0) {
        Log("Vulkan: no shading rate image for a framebuffer of %ux%u\n", info->width, info->height);
        return info;
    }
    p.info = *info;
    p.info.attachmentCount = index + 1;
    if (info->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) {
        // The images described instead: ours too, in the struct that describes them (first in the
        // chain, as games give it).
        auto* given = reinterpret_cast<const VkFramebufferAttachmentsCreateInfo*>(info->pNext);
        if (given == nullptr || given->sType != VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENTS_CREATE_INFO || given->attachmentImageInfoCount != index) {
            p.slot = -1;
            return info;
        }
        RateSlot s;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            s = g_slots[p.slot];
        }
        p.images.assign(given->pAttachmentImageInfos, given->pAttachmentImageInfos + index);
        p.images.push_back({ VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENT_IMAGE_INFO, nullptr, 0,
                             VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT, s.tilesX, s.tilesY, 1,
                             1, &p.format });
        p.attachments = *given;
        p.attachments.attachmentImageInfoCount = index + 1;
        p.attachments.pAttachmentImageInfos = p.images.data();
        p.info.pNext = &p.attachments;
        return &p.info;
    }
    p.views.assign(info->pAttachments, info->pAttachments + index);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        p.views.push_back(g_slots[p.slot].view);
    }
    p.info.pAttachments = p.views.data();
    return &p.info;
}

VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo* info, const VkAllocationCallbacks* alloc,
                                                     VkFramebuffer* framebuffer) {
    Device* d = FindDevice(device);
    FramebufferPatch patch;
    // (Drivers may share one function for several of the same form: only a framebuffer's own.)
    const bool own = info != nullptr && info->sType == VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    const VkFramebufferCreateInfo* used = d != nullptr && d->khrPasses && own ? KhrFramebuffer(d, info, patch) : info;
    const VkResult result = o_createFramebuffer(device, used, alloc, framebuffer);
    if (result == VK_SUCCESS && d != nullptr && own) {
        std::lock_guard<std::mutex> lock(g_vkMutex);
        const bool imageless = (info->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) != 0;
        const uint64_t image = !imageless && info->attachmentCount > 0 ? ViewImage(info->pAttachments[0]) : 0;
        g_framebuffers[(uint64_t)*framebuffer] = { info->width, info->height, info->layers, image, patch.slot, imageless };
        PassesFramebuffer(*framebuffer, info);
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL Hook_DestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks* alloc) {
    if (framebuffer != VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> lock(g_vkMutex);
        g_framebuffers.erase((uint64_t)framebuffer);
        // The 32-bit driver has one function for destroying framebuffers and render passes.
        g_khrPasses.erase((uint64_t)framebuffer);
    }
    o_destroyFramebuffer(device, framebuffer, alloc);
}

// Graphics pipelines as the hook found them, for the log.
struct PipelineCounts {
    std::atomic<uint32_t> changed { 0 }, changedLibraries { 0 }, changedDynamicCount { 0 }, suppliedViewport { 0 };
    std::atomic<uint32_t> noViewport { 0 }, discard { 0 }, libraryPiece { 0 }, linked { 0 }, ownShadingRate { 0 };
} g_pipelines;

bool HasDynamicState(const VkGraphicsPipelineCreateInfo& c, VkDynamicState s) {
    return c.pDynamicState != nullptr
        && std::find(c.pDynamicState->pDynamicStates, c.pDynamicState->pDynamicStates + c.pDynamicState->dynamicStateCount, s)
        != c.pDynamicState->pDynamicStates + c.pDynamicState->dynamicStateCount;
}

// Whether a struct of the game's can be changed for a call: not one in read-only memory.
bool Writable(const void* p) {
    MEMORY_BASIC_INFORMATION mbi;
    return VirtualQuery(p, &mbi, sizeof(mbi)) != 0 && mbi.State == MEM_COMMIT
        && (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

// KHR: every pipeline combines the attachment's rate with its own, and may be used with an
// attachment in dynamic rendering.
VkResult CreateKhrPipelines(Device* d, VkDevice device, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo* infos,
                            const VkAllocationCallbacks* alloc, VkPipeline* pipelines) {
    std::vector<VkGraphicsPipelineCreateInfo> copies(infos, infos + count);
    std::vector<VkPipelineFragmentShadingRateStateCreateInfoKHR> rates(count);
    // The game's own structs, changed for the call and as they were after.
    std::vector<std::pair<VkFragmentShadingRateCombinerOpKHR*, VkFragmentShadingRateCombinerOpKHR>> combiners;
    std::vector<std::pair<VkPipelineCreateFlags2KHR*, VkPipelineCreateFlags2KHR>> flags2;
    for (uint32_t i = 0; i < count; i++) {
        VkGraphicsPipelineCreateInfo& c = copies[i];
        if (c.renderPass == VK_NULL_HANDLE) {
            // For dynamic rendering, a pipeline used with an attachment says so (in the flags of
            // VK_KHR_maintenance5 when the game gives those).
            c.flags |= VK_PIPELINE_CREATE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
            auto* f = const_cast<VkPipelineCreateFlags2CreateInfoKHR*>(reinterpret_cast<const VkPipelineCreateFlags2CreateInfoKHR*>(
                FindInChain(c.pNext, VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR)
            ));
            if (f != nullptr && Writable(f)) {
                flags2.push_back({ &f->flags, f->flags });
                f->flags |= VK_PIPELINE_CREATE_2_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
            }
        }
        // The rate belongs to the pre-rasterization and the fragment shader state: in a pipeline
        // built from libraries, to those libraries (changed when they were created).
        auto* library = reinterpret_cast<const VkGraphicsPipelineLibraryCreateInfoEXT*>(
            FindInChain(c.pNext, VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT)
        );
        const bool linked = FindInChain(c.pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) != nullptr;
        const VkGraphicsPipelineLibraryFlagsEXT rateParts
            = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;
        if (library != nullptr ? !(library->flags & rateParts) : linked) {
            (library != nullptr ? g_pipelines.libraryPiece : g_pipelines.linked)++;
            continue;
        }
        if (HasDynamicState(c, VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR)) {
            // Set when drawing: Hook_CmdSetFragmentShadingRate.
            g_pipelines.ownShadingRate++;
            continue;
        }
        auto* own = const_cast<VkPipelineFragmentShadingRateStateCreateInfoKHR*>(
            reinterpret_cast<const VkPipelineFragmentShadingRateStateCreateInfoKHR*>(
                FindInChain(c.pNext, VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR)
            )
        );
        if (own != nullptr) {
            if (own->combinerOps[1] == VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR && Writable(own)) {
                combiners.push_back({ &own->combinerOps[1], own->combinerOps[1] });
                own->combinerOps[1] = d->combine;
            }
            g_pipelines.ownShadingRate++;
            continue;
        }
        rates[i] = { VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR, c.pNext, { 1, 1 },
                     { VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR, d->combine } };
        c.pNext = &rates[i];
        g_pipelines.changed++;
        if (c.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) {
            g_pipelines.changedLibraries++;
        }
    }
    const VkResult result = o_createGraphicsPipelines(device, cache, count, copies.data(), alloc, pipelines);
    for (auto& [op, value] : combiners) *op = value;
    for (auto& [flags, value] : flags2) *flags = value;
    if (result < VK_SUCCESS) {
        static int logs = 0;
        if (logs++ < 8) {
            Log("Vulkan: %u graphics pipelines with the shading rate attachment refused (%d), created as the game asked\n", count, int(result));
        }
        return o_createGraphicsPipelines(device, cache, count, infos, alloc, pipelines);
    }
    return result;
}

VkResult CreatePipelines(VkDevice device, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo* infos,
                         const VkAllocationCallbacks* alloc, VkPipeline* pipelines) {
    Device* d = FindDevice(device);
    if (d == nullptr || count == 0 || infos == nullptr || infos[0].sType != VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO) {
        return o_createGraphicsPipelines(device, cache, count, infos, alloc, pipelines);
    }
    if (d->khr) {
        return CreateKhrPipelines(d, device, cache, count, infos, alloc, pipelines);
    }
    std::vector<VkGraphicsPipelineCreateInfo> copies(infos, infos + count);
    std::vector<VkPipelineViewportStateCreateInfo> viewports(count);
    std::vector<VkPipelineViewportShadingRateImageStateCreateInfoNV> rates(count);
    std::vector<VkPipelineDynamicStateCreateInfo> dynamics(count);
    std::vector<std::vector<VkDynamicState>> states(count);
    for (uint32_t i = 0; i < count; i++) {
        VkGraphicsPipelineCreateInfo& c = copies[i];
        auto dynamic = [&](VkDynamicState s) { return HasDynamicState(c, s); };
        // The viewport state belongs to the pipeline's pre-rasterization state: in a pipeline built
        // from libraries, to the library that has it (changed when that was created).
        auto* library = reinterpret_cast<const VkGraphicsPipelineLibraryCreateInfoEXT*>(
            FindInChain(c.pNext, VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT)
        );
        const bool linked = FindInChain(c.pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) != nullptr;
        if (library != nullptr ? !(library->flags & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT) : linked) {
            (library != nullptr ? g_pipelines.libraryPiece : g_pipelines.linked)++;
            continue;
        }
        if (c.pViewportState == nullptr) {
            if (c.pRasterizationState != nullptr && c.pRasterizationState->rasterizerDiscardEnable
                && !dynamic(VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE)) {
                g_pipelines.discard++;
                continue;
            }
            if (!dynamic(VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT) || !dynamic(VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT)) {
                g_pipelines.noViewport++;
                continue;
            }
            // Viewports and scissors set when drawing, so the game passes no viewport state
            // (VK_EXT_extended_dynamic_state3): one without any, to carry the shading rate image.
            viewports[i] = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
            g_pipelines.suppliedViewport++;
        } else if (FindInChain(c.pViewportState->pNext, VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_SHADING_RATE_IMAGE_STATE_CREATE_INFO_NV)) {
            g_pipelines.ownShadingRate++;
            continue;
        } else {
            viewports[i] = *c.pViewportState;
        }
        // The same viewport count as the pipeline's: none when it is set when drawing
        // (VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT), which the palette, set when drawing too, does not need.
        rates[i] = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_SHADING_RATE_IMAGE_STATE_CREATE_INFO_NV, viewports[i].pNext, VK_TRUE,
                     viewports[i].viewportCount, nullptr };
        g_pipelines.changed++;
        if (c.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) {
            g_pipelines.changedLibraries++;
        }
        if (viewports[i].viewportCount == 0) {
            g_pipelines.changedDynamicCount++;
        }
        viewports[i].pNext = &rates[i];
        c.pViewportState = &viewports[i];
        if (c.pDynamicState != nullptr) {
            dynamics[i] = *c.pDynamicState;
            states[i].assign(c.pDynamicState->pDynamicStates, c.pDynamicState->pDynamicStates + c.pDynamicState->dynamicStateCount);
        } else {
            dynamics[i] = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
        }
        if (std::find(states[i].begin(), states[i].end(), VK_DYNAMIC_STATE_VIEWPORT_SHADING_RATE_PALETTE_NV) == states[i].end()) {
            states[i].push_back(VK_DYNAMIC_STATE_VIEWPORT_SHADING_RATE_PALETTE_NV);
        }
        dynamics[i].dynamicStateCount = uint32_t(states[i].size());
        dynamics[i].pDynamicStates = states[i].data();
        c.pDynamicState = &dynamics[i];
    }
    const VkResult result = o_createGraphicsPipelines(device, cache, count, copies.data(), alloc, pipelines);
    if (result < VK_SUCCESS) {
        // The driver refused a pipeline with the shading rate image: the game's own, then.
        static int logs = 0;
        if (logs++ < 8) {
            Log("Vulkan: %u graphics pipelines with the shading rate image refused (%d), created as the game asked\n", count, int(result));
        }
        return o_createGraphicsPipelines(device, cache, count, infos, alloc, pipelines);
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
                                                           const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks* alloc,
                                                           VkPipeline* pipelines) {
    const VkResult result = CreatePipelines(device, cache, count, infos, alloc, pipelines);
    if (result == VK_SUCCESS && infos != nullptr) {
        PassesPipelines(count, infos, pipelines);
    }
    return result;
}

// What the game renders into, counted for the log: render pass starts on eye targets (drawing
// inline, or in secondary command buffers), secondary command buffers by how their target was
// found.
struct Counts {
    std::atomic<uint32_t> eyeInline { 0 }, eyeSecondary { 0 }, other { 0 };
    std::atomic<uint32_t> secondaryByFramebuffer { 0 }, secondaryByRenderPass { 0 }, secondaryUnknown { 0 }, secondaryEye { 0 };
    std::atomic<uint32_t> renderingEye { 0 }, renderingOther { 0 };
    std::atomic<uint32_t> khrRenderPass { 0 }, renderingOwnAttachment { 0 }, khrRenderPassEye { 0 }, khrRenderPassFull { 0 };
} g_counts;

// Per render pass object, the target it was last begun on with its drawing in secondary command
// buffers: those often name no framebuffer, and are recorded while (or before) the primary one
// begins the pass, so the last frame's target stands in.
struct PassTarget {
    uint64_t image;
    uint32_t width, height, layers;
};
std::unordered_map<uint64_t, PassTarget> g_passTargets;

VKAPI_ATTR VkResult VKAPI_CALL Hook_BeginCommandBuffer(VkCommandBuffer cmd, const VkCommandBufferBeginInfo* info) {
    const VkResult result = o_beginCommandBuffer(cmd, info);
    PassesBeginCommandBuffer(cmd);
    // A secondary command buffer inside a render pass inherits no state from the primary one.
    if (result == VK_SUCCESS && info != nullptr && (info->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT)
        && info->pInheritanceInfo != nullptr) {
        // (KHR: no attachment in render pass objects, so nothing to continue.)
        if (Device* d = FindDevice(cmd); d != nullptr && !d->khr) {
            uint64_t image = 0;
            uint32_t width = 0, height = 0, layers = 1;
            {
                std::lock_guard<std::mutex> lock(g_vkMutex);
                auto it = g_framebuffers.find((uint64_t)info->pInheritanceInfo->framebuffer);
                if (it != g_framebuffers.end()) {
                    image = it->second.image;
                    width = it->second.width;
                    height = it->second.height;
                    layers = ImageLayers(image, it->second.layers);
                    g_counts.secondaryByFramebuffer++;
                } else if (auto pass = g_passTargets.find((uint64_t)info->pInheritanceInfo->renderPass); pass != g_passTargets.end()) {
                    image = pass->second.image;
                    width = pass->second.width;
                    height = pass->second.height;
                    layers = pass->second.layers;
                    g_counts.secondaryByRenderPass++;
                } else {
                    g_counts.secondaryUnknown++;
                }
            }
            if (Apply(d, cmd, image, width, height, layers, false) >= 0) {
                g_counts.secondaryEye++;
            }
        }
    }
    return result;
}

// Frames' uses of a pattern, for the 4x4 check (which tests nothing in a frame without).
std::atomic<uint32_t> g_patternUses { 0 };

// KHR, imageless framebuffer: the views of a render pass's start with the shading rate image.
struct RenderPassPatch {
    VkRenderPassBeginInfo begin;
    VkRenderPassAttachmentBeginInfo attachments;
    std::vector<VkImageView> views;
};

// KHR: the render pass object carries the attachment; its framebuffer's slot holds the pattern (or
// full rate). An imageless framebuffer gets the slot's view with the game's.
const VkRenderPassBeginInfo* OnBeginKhrRenderPass(const VkRenderPassBeginInfo* begin, RenderPassPatch& patch) {
    int slot = -1;
    bool imageless = false;
    {
        std::lock_guard<std::mutex> lock(g_vkMutex);
        auto it = g_framebuffers.find((uint64_t)begin->framebuffer);
        if (it != g_framebuffers.end()) {
            slot = it->second.slot;
            imageless = it->second.imageless;
        }
    }
    if (slot < 0) {
        g_counts.khrRenderPass++;
        return begin;
    }
    VkImageView view;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const RateSlot& s = g_slots[slot];
        const bool pattern = s.content != 0 && s.content == SlotContent(s);
        (pattern ? g_counts.khrRenderPassEye : g_counts.khrRenderPassFull)++;
        if (pattern) {
            g_patternUses++;
        }
        view = s.view;
    }
    if (!imageless) {
        return begin;
    }
    auto* given = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(begin->pNext);
    if (given == nullptr || given->sType != VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
        return begin;
    }
    patch.views.assign(given->pAttachments, given->pAttachments + given->attachmentCount);
    patch.views.push_back(view);
    patch.attachments = *given;
    patch.attachments.attachmentCount = uint32_t(patch.views.size());
    patch.attachments.pAttachments = patch.views.data();
    patch.begin = *begin;
    patch.begin.pNext = &patch.attachments;
    return &patch.begin;
}

const VkRenderPassBeginInfo* OnBeginRenderPass(VkCommandBuffer cmd, const VkRenderPassBeginInfo* begin, VkSubpassContents contents,
                                               RenderPassPatch& patch) {
    Device* d = FindDevice(cmd);
    if (d == nullptr || begin == nullptr) {
        return begin;
    }
    if (d->khr) {
        if (!d->khrPasses) {
            g_counts.khrRenderPass++; // the attachment would have to be in the render pass object
            return begin;
        }
        return OnBeginKhrRenderPass(begin, patch);
    }
    uint64_t image = 0;
    uint32_t width = 0, height = 0, layers = 1;
    {
        std::lock_guard<std::mutex> lock(g_vkMutex);
        auto it = g_framebuffers.find((uint64_t)begin->framebuffer);
        if (it != g_framebuffers.end()) {
            width = it->second.width;
            height = it->second.height;
            image = it->second.image;
            if (image == 0) {
                // Imageless: the views come with the render pass.
                auto* attachments = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(
                    FindInChain(begin->pNext, VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO)
                );
                if (attachments != nullptr && attachments->attachmentCount > 0) {
                    image = ViewImage(attachments->pAttachments[0]);
                }
            }
            layers = ImageLayers(image, it->second.layers);
        }
    }
    const int kind = Apply(d, cmd, image, width, height, layers, true);
    const bool secondary = contents != VK_SUBPASS_CONTENTS_INLINE;
    (kind < 0 ? g_counts.other : secondary ? g_counts.eyeSecondary : g_counts.eyeInline)++;
    if (kind >= 0) {
        g_patternUses++;
    }
    if (secondary && width > 0) {
        std::lock_guard<std::mutex> lock(g_vkMutex);
        g_passTargets[(uint64_t)begin->renderPass] = { image, width, height, layers };
    }
    return begin;
}

VKAPI_ATTR void VKAPI_CALL Hook_CmdBeginRenderPass(VkCommandBuffer cmd, const VkRenderPassBeginInfo* begin, VkSubpassContents contents) {
    RenderPassPatch patch;
    PassesBeginRenderPass(cmd, begin);
    o_cmdBeginRenderPass(cmd, OnBeginRenderPass(cmd, begin, contents, patch), contents);
}

VKAPI_ATTR void VKAPI_CALL Hook_CmdBeginRenderPass2(VkCommandBuffer cmd, const VkRenderPassBeginInfo* begin, const VkSubpassBeginInfo* subpass) {
    RenderPassPatch patch;
    PassesBeginRenderPass(cmd, begin);
    o_cmdBeginRenderPass2(cmd, OnBeginRenderPass(cmd, begin, subpass != nullptr ? subpass->contents : VK_SUBPASS_CONTENTS_INLINE, patch),
                          subpass);
}

VKAPI_ATTR void VKAPI_CALL Hook_CmdBeginRenderPass2Khr(VkCommandBuffer cmd, const VkRenderPassBeginInfo* begin,
                                                     const VkSubpassBeginInfo* subpass) {
    RenderPassPatch patch;
    PassesBeginRenderPass(cmd, begin);
    o_cmdBeginRenderPass2Khr(cmd, OnBeginRenderPass(cmd, begin, subpass != nullptr ? subpass->contents : VK_SUBPASS_CONTENTS_INLINE, patch),
                             subpass);
}

// KHR: what carries the pattern into a dynamic rendering, for the call. The game's own attachment
// struct without a view is filled in instead (a chain must not hold two), and restored after.
struct RenderingPatch {
    VkRenderingInfo copy;
    VkRenderingFragmentShadingRateAttachmentInfoKHR rate;
    VkRenderingFragmentShadingRateAttachmentInfoKHR* game = nullptr;
    VkRenderingFragmentShadingRateAttachmentInfoKHR saved;
    ~RenderingPatch() {
        if (game != nullptr) {
            *game = saved;
        }
    }
};

// The rendering info to begin with: the game's, or (KHR) one carrying the pattern.
const VkRenderingInfo* OnBeginRendering(VkCommandBuffer cmd, const VkRenderingInfo* info, RenderingPatch& patch) {
    Device* d = FindDevice(cmd);
    if (d == nullptr || info == nullptr) {
        return info;
    }
    VkRenderingFragmentShadingRateAttachmentInfoKHR* own = nullptr;
    if (d->khr) {
        own = const_cast<VkRenderingFragmentShadingRateAttachmentInfoKHR*>(
            reinterpret_cast<const VkRenderingFragmentShadingRateAttachmentInfoKHR*>(
                FindInChain(info->pNext, VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR)
            )
        );
        if (own != nullptr && (own->imageView != VK_NULL_HANDLE || !Writable(own))) {
            // The game's own foveated rendering (HL2 VR's, switched on there).
            g_counts.renderingOwnAttachment++;
            return info;
        }
    }
    uint64_t image = 0;
    uint32_t width = info->renderArea.offset.x + info->renderArea.extent.width;
    uint32_t height = info->renderArea.offset.y + info->renderArea.extent.height;
    uint32_t layers = info->layerCount;
    {
        std::lock_guard<std::mutex> lock(g_vkMutex);
        if (info->colorAttachmentCount > 0 && info->pColorAttachments != nullptr) {
            image = ViewImage(info->pColorAttachments[0].imageView);
        } else if (info->pDepthAttachment != nullptr) {
            image = ViewImage(info->pDepthAttachment->imageView);
        }
        auto it = g_images.find(image);
        if (it != g_images.end()) {
            width = it->second.width;
            height = it->second.height;
            layers = it->second.layers;
        }
    }
    if (!d->khr) {
        const bool eye = Apply(d, cmd, image, width, height, layers, true) >= 0;
        (eye ? g_counts.renderingEye : g_counts.renderingOther)++;
        if (eye) {
            g_patternUses++;
        }
        return info;
    }
    int kind;
    const VkImageView view = PatternFor(d, image, width, height, layers, true, kind);
    if (view == VK_NULL_HANDLE) {
        g_counts.renderingOther++;
        return info;
    }
    g_counts.renderingEye++;
    g_patternUses++;
    if (own != nullptr) {
        patch.game = own;
        patch.saved = *own;
        own->imageView = view;
        own->imageLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR;
        own->shadingRateAttachmentTexelSize = d->texel;
        return info;
    }
    patch.rate = { VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR, info->pNext, view,
                   VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR, d->texel };
    patch.copy = *info;
    patch.copy.pNext = &patch.rate;
    return &patch.copy;
}

VKAPI_ATTR void VKAPI_CALL Hook_CmdBeginRendering(VkCommandBuffer cmd, const VkRenderingInfo* info) {
    RenderingPatch patch;
    PassesBeginRendering(cmd, info);
    o_cmdBeginRendering(cmd, OnBeginRendering(cmd, info, patch));
}

VKAPI_ATTR void VKAPI_CALL Hook_CmdBeginRenderingKhr(VkCommandBuffer cmd, const VkRenderingInfo* info) {
    RenderingPatch patch;
    PassesBeginRendering(cmd, info);
    o_cmdBeginRenderingKhr(cmd, OnBeginRendering(cmd, info, patch));
}

// KHR: a game setting the rate when drawing keeps its own, combined with the attachment's.
VKAPI_ATTR void VKAPI_CALL Hook_CmdSetFragmentShadingRate(VkCommandBuffer cmd, const VkExtent2D* size,
                                                         const VkFragmentShadingRateCombinerOpKHR ops[2]) {
    Device* d = FindDevice(cmd);
    if (d != nullptr && d->khr && ops[1] == VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR) {
        const VkFragmentShadingRateCombinerOpKHR combined[2] = { ops[0], d->combine };
        o_cmdSetFragmentShadingRate(cmd, size, combined);
        return;
    }
    o_cmdSetFragmentShadingRate(cmd, size, ops);
}

// Hooks a device function where vkGetDeviceProcAddr points. Several names may share one function
// (an extension's and the core one), and a later device the same functions: hooked once.
void HookDeviceFunction(VkDevice device, const char* name, void* detour, void** original) {
    void* target = reinterpret_cast<void*>(g_getDeviceProcAddr(device, name));
    if (target == nullptr) {
        return;
    }
    const MH_STATUS created = MH_CreateHook(target, detour, original);
    if (created == MH_ERROR_ALREADY_CREATED) {
        return;
    }
    if (created != MH_OK || MH_EnableHook(target) != MH_OK) {
        Log("Vulkan: cannot hook %s (%d)\n", name, int(created));
    }
}

template <typename T>
void Load(VkDevice device, T& function, const char* name) {
    function = reinterpret_cast<T>(g_getDeviceProcAddr(device, name));
}

// The KHR attachment's texel size: 16x16 (NVIDIA's shading rate image's) where the GPU allows it,
// else the nearest it allows.
VkExtent2D KhrTexel(const VkPhysicalDeviceFragmentShadingRatePropertiesKHR& p) {
    auto pick = [](uint32_t lo, uint32_t hi) {
        uint32_t t = 16;
        while (t < lo) t *= 2;
        while (t > hi && t > 1) t /= 2;
        return t;
    };
    VkExtent2D texel = { pick(p.minFragmentShadingRateAttachmentTexelSize.width, p.maxFragmentShadingRateAttachmentTexelSize.width),
                         pick(p.minFragmentShadingRateAttachmentTexelSize.height, p.maxFragmentShadingRateAttachmentTexelSize.height) };
    return texel;
}

// After the game's device came up with the shading rate image (or, `khr`, with the KHR shading
// rate attachment): its functions and the hooks.
void SetUpDevice(VkPhysicalDevice physical, VkDevice device, bool multiViewport, bool khr) {
    const int index = g_deviceCount.load();
    if (index >= kMaxDevices) {
        Log("Vulkan: too many devices, foveated rendering off for this one\n");
        return;
    }
    Device& d = g_devices[index];
    d.device = device;
    d.khr = khr;
    g_getMemoryProperties(physical, &d.memory);
    VkPhysicalDeviceShadingRateImagePropertiesNV rateProperties = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADING_RATE_IMAGE_PROPERTIES_NV };
    VkPhysicalDeviceFragmentShadingRatePropertiesKHR khrProperties = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_PROPERTIES_KHR };
    VkPhysicalDeviceProperties2 properties = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
    properties.pNext = khr ? static_cast<void*>(&khrProperties) : static_cast<void*>(&rateProperties);
    PFN_vkGetPhysicalDeviceFeatures2 features2;
    PFN_vkGetPhysicalDeviceProperties2 properties2;
    Queries(physical, features2, properties2);
    properties2(physical, &properties);
    if (khr) {
        d.texel = KhrTexel(khrProperties);
        d.combine = khrProperties.fragmentShadingRateNonTrivialCombinerOps ? VK_FRAGMENT_SHADING_RATE_COMBINER_OP_MAX_KHR
                                                                           : VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR;
    } else {
        d.texel = rateProperties.shadingRateTexelSize;
        // A palette per viewport the game can use: one unless it enabled multiViewport.
        d.viewports = multiViewport ? std::min(kMaxViewports, properties.properties.limits.maxViewports) : 1;
        if (rateProperties.shadingRatePaletteSize < 7 || d.texel.width == 0 || d.texel.height == 0) {
            Log("Vulkan: shading rate palette of %u entries, texel %ux%u: not enough, foveated rendering off\n",
                rateProperties.shadingRatePaletteSize, d.texel.width, d.texel.height);
            return;
        }
    }
    Load(device, d.bindRateImage, "vkCmdBindShadingRateImageNV");
    Load(device, d.setPalette, "vkCmdSetViewportShadingRatePaletteNV");
    Load(device, d.createImage, "vkCreateImage");
    Load(device, d.destroyImage, "vkDestroyImage");
    Load(device, d.createImageView, "vkCreateImageView");
    Load(device, d.destroyImageView, "vkDestroyImageView");
    Load(device, d.createBuffer, "vkCreateBuffer");
    Load(device, d.destroyBuffer, "vkDestroyBuffer");
    Load(device, d.imageRequirements, "vkGetImageMemoryRequirements");
    Load(device, d.bufferRequirements, "vkGetBufferMemoryRequirements");
    Load(device, d.allocateMemory, "vkAllocateMemory");
    Load(device, d.freeMemory, "vkFreeMemory");
    Load(device, d.bindImageMemory, "vkBindImageMemory");
    Load(device, d.bindBufferMemory, "vkBindBufferMemory");
    Load(device, d.mapMemory, "vkMapMemory");
    Load(device, d.unmapMemory, "vkUnmapMemory");
    Load(device, d.createCommandPool, "vkCreateCommandPool");
    Load(device, d.destroyCommandPool, "vkDestroyCommandPool");
    Load(device, d.allocateCommandBuffers, "vkAllocateCommandBuffers");
    Load(device, d.beginCommandBuffer, "vkBeginCommandBuffer");
    Load(device, d.endCommandBuffer, "vkEndCommandBuffer");
    Load(device, d.resetCommandBuffer, "vkResetCommandBuffer");
    Load(device, d.pipelineBarrier, "vkCmdPipelineBarrier");
    Load(device, d.copyBufferToImage, "vkCmdCopyBufferToImage");
    Load(device, d.copyImageToBuffer, "vkCmdCopyImageToBuffer");
    Load(device, d.queueSubmit, "vkQueueSubmit");
    Load(device, d.createFence, "vkCreateFence");
    Load(device, d.destroyFence, "vkDestroyFence");
    Load(device, d.waitForFences, "vkWaitForFences");
    Load(device, d.resetFences, "vkResetFences");
    if (!khr && (d.bindRateImage == nullptr || d.setPalette == nullptr)) {
        Log("Vulkan: the shading rate image functions are missing, foveated rendering off\n");
        return;
    }
    if (khr && g_getDeviceProcAddr(device, "vkCmdBeginRendering") == nullptr && g_getDeviceProcAddr(device, "vkCmdBeginRenderingKHR") == nullptr) {
        Log("Vulkan: the game's device has no dynamic rendering, which the shading rate attachment needs here: foveated rendering "
            "off\n");
        return;
    }
    HookDeviceFunction(device, "vkCreateImage", (void*)&Hook_CreateImage, (void**)&o_createImage);
    HookDeviceFunction(device, "vkDestroyImage", (void*)&Hook_DestroyImage, (void**)&o_destroyImage);
    HookDeviceFunction(device, "vkCreateImageView", (void*)&Hook_CreateImageView, (void**)&o_createImageView);
    HookDeviceFunction(device, "vkDestroyImageView", (void*)&Hook_DestroyImageView, (void**)&o_destroyImageView);
    HookDeviceFunction(device, "vkCreateFramebuffer", (void*)&Hook_CreateFramebuffer, (void**)&o_createFramebuffer);
    HookDeviceFunction(device, "vkDestroyFramebuffer", (void*)&Hook_DestroyFramebuffer, (void**)&o_destroyFramebuffer);
    HookDeviceFunction(device, "vkCreateGraphicsPipelines", (void*)&Hook_CreateGraphicsPipelines, (void**)&o_createGraphicsPipelines);
    HookDeviceFunction(device, "vkBeginCommandBuffer", (void*)&Hook_BeginCommandBuffer, (void**)&o_beginCommandBuffer);
    HookDeviceFunction(device, "vkCmdBeginRenderPass", (void*)&Hook_CmdBeginRenderPass, (void**)&o_cmdBeginRenderPass);
    HookDeviceFunction(device, "vkCmdBeginRenderPass2", (void*)&Hook_CmdBeginRenderPass2, (void**)&o_cmdBeginRenderPass2);
    HookDeviceFunction(device, "vkCmdBeginRenderPass2KHR", (void*)&Hook_CmdBeginRenderPass2Khr, (void**)&o_cmdBeginRenderPass2Khr);
    HookDeviceFunction(device, "vkCmdBeginRendering", (void*)&Hook_CmdBeginRendering, (void**)&o_cmdBeginRendering);
    HookDeviceFunction(device, "vkCmdBeginRenderingKHR", (void*)&Hook_CmdBeginRenderingKhr, (void**)&o_cmdBeginRenderingKhr);
    if (khr) {
        HookDeviceFunction(device, "vkCmdSetFragmentShadingRateKHR", (void*)&Hook_CmdSetFragmentShadingRate, (void**)&o_cmdSetFragmentShadingRate);
        // Render pass objects too, created through vkCreateRenderPass2 (which the extension needs).
        HookDeviceFunction(device, "vkCreateRenderPass2", (void*)&Hook_CreateRenderPass2, (void**)&o_createRenderPass2);
        HookDeviceFunction(device, "vkCreateRenderPass2KHR", (void*)&Hook_CreateRenderPass2Khr, (void**)&o_createRenderPass2Khr);
        if (o_createRenderPass2 != nullptr || o_createRenderPass2Khr != nullptr) {
            HookDeviceFunction(device, "vkCreateRenderPass", (void*)&Hook_CreateRenderPass, (void**)&o_createRenderPass);
            HookDeviceFunction(device, "vkDestroyRenderPass", (void*)&Hook_DestroyRenderPass, (void**)&o_destroyRenderPass);
            d.khrPasses = true;
        }
    }
    for (auto& p : g_palettes) {
        p = { 8, kPaletteEntries };
    }
    PassesDevice(device, d.memory, g_getDeviceProcAddr);
    d.key = DispatchKey(device);
    g_deviceCount = index + 1;
    if (khr) {
        Log("Vulkan device of the game uses VK_KHR_fragment_shading_rate: shading rate attachment instead (texel %ux%u, combiner %s, "
            "render pass objects %s), hooked\n",
            d.texel.width, d.texel.height, d.combine == VK_FRAGMENT_SHADING_RATE_COMBINER_OP_MAX_KHR ? "max" : "replace",
            d.khrPasses ? "too" : "left alone");
    } else {
        Log("Vulkan device of the game created with the shading rate image (texel %ux%u, %u viewports), hooked\n", d.texel.width,
            d.texel.height, d.viewports);
    }
}

void Queries(VkPhysicalDevice physical, PFN_vkGetPhysicalDeviceFeatures2& features2, PFN_vkGetPhysicalDeviceProperties2& properties2) {
    {
        std::lock_guard<std::mutex> lock(g_instanceMutex);
        for (const Instance& i : g_instances) {
            if (i.key == DispatchKey(physical)) {
                features2 = i.features2;
                properties2 = i.properties2;
                return;
            }
        }
    }
    features2 = g_getFeatures2;
    properties2 = g_getProperties2;
}

VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks* alloc, VkInstance* instance) {
    if (info == nullptr) {
        return g_createInstance(info, alloc, instance);
    }
    uint32_t apiVersion = info->pApplicationInfo != nullptr ? info->pApplicationInfo->apiVersion : 0;
    if (apiVersion == 0) {
        apiVersion = VK_API_VERSION_1_0;
    }
    std::vector<const char*> extensions(info->ppEnabledExtensionNames, info->ppEnabledExtensionNames + info->enabledExtensionCount);
    const bool hasProperties2 = std::any_of(extensions.begin(), extensions.end(), [](const char* e) {
        return strcmp(e, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME) == 0;
    });
    VkInstanceCreateInfo copy = *info;
    const bool added = apiVersion < VK_API_VERSION_1_1 && !hasProperties2;
    if (added) {
        // Vulkan 1.0: the extension the shading rate image depends on, and its queries.
        extensions.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
        copy.enabledExtensionCount = uint32_t(extensions.size());
        copy.ppEnabledExtensionNames = extensions.data();
    }
    VkResult result = g_createInstance(&copy, alloc, instance);
    if (result != VK_SUCCESS && added) {
        result = g_createInstance(info, alloc, instance);
    }
    if (result != VK_SUCCESS) {
        return result;
    }
    const bool core = apiVersion >= VK_API_VERSION_1_1;
    const bool usable = core || hasProperties2 || added;
    Instance i = { DispatchKey(*instance), apiVersion, nullptr, nullptr };
    if (usable) {
        i.features2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
            g_getInstanceProcAddr(*instance, core ? "vkGetPhysicalDeviceFeatures2" : "vkGetPhysicalDeviceFeatures2KHR")
        );
        i.properties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
            g_getInstanceProcAddr(*instance, core ? "vkGetPhysicalDeviceProperties2" : "vkGetPhysicalDeviceProperties2KHR")
        );
    }
    {
        std::lock_guard<std::mutex> lock(g_instanceMutex);
        g_instances.push_back(i);
    }
    Log("Vulkan instance of the game: API %u.%u%s\n", VK_API_VERSION_MAJOR(apiVersion), VK_API_VERSION_MINOR(apiVersion),
        added ? ", VK_KHR_get_physical_device_properties2 added" : "");
    return result;
}

// Whether the physical device offers the shading rate image.
bool Supported(VkPhysicalDevice physical) {
    uint32_t count = 0;
    g_enumerateDeviceExtensions(physical, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> extensions(count);
    g_enumerateDeviceExtensions(physical, nullptr, &count, extensions.data());
    bool found = false;
    for (const auto& e : extensions) {
        found |= strcmp(e.extensionName, VK_NV_SHADING_RATE_IMAGE_EXTENSION_NAME) == 0;
    }
    if (!found) {
        return false;
    }
    VkPhysicalDeviceShadingRateImageFeaturesNV rate = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADING_RATE_IMAGE_FEATURES_NV };
    VkPhysicalDeviceFeatures2 features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &rate };
    PFN_vkGetPhysicalDeviceFeatures2 features2;
    PFN_vkGetPhysicalDeviceProperties2 properties2;
    Queries(physical, features2, properties2);
    if (features2 == nullptr) {
        return false;
    }
    features2(physical, &features);
    return rate.shadingRateImage == VK_TRUE;
}

// The game's VK_KHR_fragment_shading_rate features, when it enables any: the shading rate image
// must not be enabled with them, the KHR attachment takes its place.
VkPhysicalDeviceFragmentShadingRateFeaturesKHR* KhrFeatures(const VkDeviceCreateInfo* info) {
    auto* fsr = const_cast<VkPhysicalDeviceFragmentShadingRateFeaturesKHR*>(reinterpret_cast<const VkPhysicalDeviceFragmentShadingRateFeaturesKHR*>(
        FindInChain(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR)
    ));
    return fsr != nullptr && (fsr->pipelineFragmentShadingRate || fsr->primitiveFragmentShadingRate || fsr->attachmentFragmentShadingRate)
        ? fsr
        : nullptr;
}

// Features no shading rate pattern can be used with.
const char* Conflict(const VkDeviceCreateInfo* info) {
    if (auto* fdm = reinterpret_cast<const VkPhysicalDeviceFragmentDensityMapFeaturesEXT*>(
            FindInChain(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT)
        )) {
        if (fdm->fragmentDensityMap) {
            return "the game uses a fragment density map";
        }
    }
    return nullptr;
}

// Upscaling's MIP bias (foveation_mipbias.cpp): the game's samplers created with it, where they
// filter anisotropically and have no bias of their own.
PFN_vkCreateSampler o_createSampler = nullptr;
std::atomic<int> g_biasedSamplers { 0 };

VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateSampler(VkDevice device, const VkSamplerCreateInfo* info, const VkAllocationCallbacks* alloc,
                                                 VkSampler* sampler) {
    const float bias = info != nullptr ? MipBias() : 0.f;
    if (bias != 0.f && !info->unnormalizedCoordinates) {
        const auto* reduction = reinterpret_cast<const VkSamplerReductionModeCreateInfo*>(
            FindInChain(info->pNext, VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO)
        );
        const bool reduces = reduction != nullptr && reduction->reductionMode != VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE;
        if (MipBiasWanted(info->anisotropyEnable == VK_TRUE, info->maxAnisotropy, info->mipLodBias, info->minLod, info->maxLod,
                          info->compareEnable == VK_TRUE || reduces)) {
            VkSamplerCreateInfo copy = *info;
            copy.mipLodBias = bias;
            const int n = ++g_biasedSamplers;
            if (n <= 4 || n % 64 == 0) {
                Log("MIP bias: Vulkan sampler (anisotropic %.0fx) created with bias %.2f (%d so far)\n", info->maxAnisotropy, bias, n);
            }
            return o_createSampler(device, &copy, alloc, sampler);
        }
    }
    return o_createSampler(device, info, alloc, sampler);
}

VkResult CreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* info, const VkAllocationCallbacks* alloc, VkDevice* device);

VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* info, const VkAllocationCallbacks* alloc,
                                                VkDevice* device) {
    const VkResult result = CreateDevice(physical, info, alloc, device);
    // The MIP bias for every device of the game, whether it gets a shading rate pattern or not.
    if (result == VK_SUCCESS && device != nullptr && *device != VK_NULL_HANDLE) {
        HookDeviceFunction(*device, "vkCreateSampler", (void*)&Hook_CreateSampler, (void**)&o_createSampler);
    }
    return result;
}

// The game's device, with NVIDIA's shading rate image or the KHR attachment where it can have one.
VkResult CreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* info, const VkAllocationCallbacks* alloc, VkDevice* device) {
    if (info == nullptr) {
        return g_createDevice(physical, info, alloc, device);
    }
    bool multiViewport = info->pEnabledFeatures != nullptr && info->pEnabledFeatures->multiViewport;
    if (auto* features2 = reinterpret_cast<const VkPhysicalDeviceFeatures2*>(FindInChain(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2))) {
        multiViewport |= features2->features.multiViewport == VK_TRUE;
    }
    const char* conflict = Conflict(info);
    if (conflict != nullptr) {
        Log("Vulkan device of the game without a shading rate pattern: %s\n", conflict);
        return g_createDevice(physical, info, alloc, device);
    }
    if (VkPhysicalDeviceFragmentShadingRateFeaturesKHR* khr = KhrFeatures(info)) {
        // The game's own VK_KHR_fragment_shading_rate: its attachment, which it may not have
        // asked for (switched on for the call, as it was after).
        const VkBool32 asked = khr->attachmentFragmentShadingRate;
        if (!asked) {
            VkPhysicalDeviceFragmentShadingRateFeaturesKHR offered = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR };
            VkPhysicalDeviceFeatures2 features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &offered };
            PFN_vkGetPhysicalDeviceFeatures2 features2;
            PFN_vkGetPhysicalDeviceProperties2 properties2;
            Queries(physical, features2, properties2);
            if (features2 != nullptr) {
                features2(physical, &features);
            }
            if (!offered.attachmentFragmentShadingRate || !Writable(khr)) {
                Log("Vulkan device of the game without a shading rate pattern: it uses VK_KHR_fragment_shading_rate without the "
                    "attachment, which the GPU does not offer\n");
                return g_createDevice(physical, info, alloc, device);
            }
            khr->attachmentFragmentShadingRate = VK_TRUE;
        }
        VkResult result = g_createDevice(physical, info, alloc, device);
        khr->attachmentFragmentShadingRate = asked;
        if (result != VK_SUCCESS && !asked) {
            Log("Vulkan device with the shading rate attachment failed (%d), created as the game asked\n", int(result));
            return g_createDevice(physical, info, alloc, device);
        }
        if (result == VK_SUCCESS) {
            SetUpDevice(physical, *device, multiViewport, true);
        }
        return result;
    }
    if (!Supported(physical)) {
        Log("Vulkan device of the game without the shading rate image: the GPU does not offer it\n");
        return g_createDevice(physical, info, alloc, device);
    }
    VkDeviceCreateInfo copy = *info;
    std::vector<const char*> extensions(info->ppEnabledExtensionNames, info->ppEnabledExtensionNames + info->enabledExtensionCount);
    if (std::none_of(extensions.begin(), extensions.end(), [](const char* e) { return strcmp(e, VK_NV_SHADING_RATE_IMAGE_EXTENSION_NAME) == 0; })) {
        extensions.push_back(VK_NV_SHADING_RATE_IMAGE_EXTENSION_NAME);
    }
    copy.enabledExtensionCount = uint32_t(extensions.size());
    copy.ppEnabledExtensionNames = extensions.data();
    VkPhysicalDeviceShadingRateImageFeaturesNV rate = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADING_RATE_IMAGE_FEATURES_NV, nullptr, VK_TRUE,
                                                        VK_FALSE };
    auto* existing = const_cast<VkPhysicalDeviceShadingRateImageFeaturesNV*>(reinterpret_cast<const VkPhysicalDeviceShadingRateImageFeaturesNV*>(
        FindInChain(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADING_RATE_IMAGE_FEATURES_NV)
    ));
    VkBool32 existingValue = VK_FALSE;
    if (existing != nullptr) {
        // The game asks for the feature struct itself: switched on for the call, as it was after.
        existingValue = existing->shadingRateImage;
        existing->shadingRateImage = VK_TRUE;
    } else {
        rate.pNext = const_cast<void*>(copy.pNext);
        copy.pNext = &rate;
    }
    VkResult result = g_createDevice(physical, &copy, alloc, device);
    if (existing != nullptr) {
        existing->shadingRateImage = existingValue;
    }
    if (result != VK_SUCCESS) {
        Log("Vulkan device with the shading rate image failed (%d), created as the game asked\n", int(result));
        return g_createDevice(physical, info, alloc, device);
    }
    SetUpDevice(physical, *device, multiViewport, false);
    return result;
}

VKAPI_ATTR void VKAPI_CALL Hook_DestroyDevice(VkDevice device, const VkAllocationCallbacks* alloc) {
    PassesDeviceGone(device);
    if (Device* d = FindDevice(device)) {
        std::lock_guard<std::mutex> lock(g_mutex);
        // Its patterns go with it (the game waits for the device to be idle before).
        for (auto* list : { &g_vkPatterns, &g_retired }) {
            for (auto it = list->begin(); it != list->end();) {
                if (it->device == d) {
                    d->destroyImageView(device, it->view, nullptr);
                    d->destroyImage(device, it->image, nullptr);
                    d->freeMemory(device, it->memory, nullptr);
                    it = list->erase(it);
                } else {
                    ++it;
                }
            }
        }
        // Its slots too (left in the list empty: framebuffers name them by index).
        for (auto& s : g_slots) {
            if (s.device == d) {
                d->destroyImageView(device, s.view, nullptr);
                d->destroyImage(device, s.image, nullptr);
                d->freeMemory(device, s.memory, nullptr);
                s = RateSlot();
            }
        }
        if (d->pool != VK_NULL_HANDLE) {
            d->destroyFence(device, d->fence, nullptr);
            d->destroyCommandPool(device, d->pool, nullptr);
            d->pool = VK_NULL_HANDLE;
        }
        d->key = nullptr;
        g_wanted.clear();
        Log("Vulkan device of the game destroyed\n");
    }
    g_destroyDevice(device, alloc);
}

int MemoryType(const Device& d, uint32_t bits, VkMemoryPropertyFlags flags) {
    for (uint32_t i = 0; i < d.memory.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (d.memory.memoryTypes[i].propertyFlags & flags) == flags) {
            return int(i);
        }
    }
    return -1;
}

void DestroyPattern(VkPattern& p) {
    Device& d = *p.device;
    if (d.key.load() == nullptr) {
        return;
    }
    d.destroyImageView(d.device, p.view, nullptr);
    d.destroyImage(d.device, p.image, nullptr);
    d.freeMemory(d.device, p.memory, nullptr);
}

// Our command buffer and fence on the game's queue family. Under g_mutex.
bool EnsurePool(Device& d, uint32_t family) {
    if (d.pool != VK_NULL_HANDLE && d.poolFamily == family) {
        return true;
    }
    if (d.pool != VK_NULL_HANDLE) {
        d.destroyFence(d.device, d.fence, nullptr);
        d.destroyCommandPool(d.device, d.pool, nullptr);
        d.pool = VK_NULL_HANDLE;
    }
    VkCommandPoolCreateInfo poolInfo = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                         VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family };
    VkFenceCreateInfo fenceInfo = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    if (d.createCommandPool(d.device, &poolInfo, nullptr, &d.pool) != VK_SUCCESS
        || d.createFence(d.device, &fenceInfo, nullptr, &d.fence) != VK_SUCCESS) {
        Log("Vulkan: cannot create the upload command pool\n");
        d.pool = VK_NULL_HANDLE;
        return false;
    }
    VkCommandBufferAllocateInfo allocInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, d.pool,
                                              VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    d.allocateCommandBuffers(d.device, &allocInfo, &d.upload);
    // A command buffer is dispatchable: it needs the device's loader pointer, as the loader's
    // own vkAllocateCommandBuffers would set it when called through vulkan-1.
    *reinterpret_cast<void**>(d.upload) = DispatchKey(d.device);
    d.poolFamily = family;
    return true;
}

// Diagnosis: the eye texture as the game hands it over, written to %TEMP%\alvr_foveation_eye.raw
// (header: width, height, bytes per pixel, VkFormat; then the pixels) when
// %TEMP%\alvr_foveation_dump exists, which it then removes. OpenVR wants the texture in
// TRANSFER_SRC_OPTIMAL at Submit, so it is copied as it is. Under g_mutex.
void DumpEye(Device& d, VkQueue queue, uint32_t family, VkImage image, uint32_t width, uint32_t height, uint32_t format) {
    if (!TakeTrigger("alvr_foveation_dump")) {
        return;
    }
    const std::string& temp = TempDir();
    const bool wide = format == VK_FORMAT_R16G16B16A16_SFLOAT || format == VK_FORMAT_R16G16B16A16_UNORM;
    const uint32_t bytes = wide ? 8 : 4;
    if (d.copyImageToBuffer == nullptr || !EnsurePool(d, family)) {
        return;
    }
    VkBufferCreateInfo bufferInfo = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bufferInfo.size = VkDeviceSize(width) * height * bytes;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (d.createBuffer(d.device, &bufferInfo, nullptr, &buffer) != VK_SUCCESS) {
        return;
    }
    VkMemoryRequirements needs;
    d.bufferRequirements(d.device, buffer, &needs);
    const int type = MemoryType(d, needs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo alloc = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size, uint32_t(type) };
    if (type < 0 || d.allocateMemory(d.device, &alloc, nullptr, &memory) != VK_SUCCESS) {
        d.destroyBuffer(d.device, buffer, nullptr);
        return;
    }
    d.bindBufferMemory(d.device, buffer, memory, 0);
    d.resetCommandBuffer(d.upload, 0);
    VkCommandBufferBeginInfo beginInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    d.beginCommandBuffer(d.upload, &beginInfo);
    VkBufferImageCopy region = {};
    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.imageExtent = { width, height, 1 };
    d.copyImageToBuffer(d.upload, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
    d.endCommandBuffer(d.upload);
    VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &d.upload;
    d.resetFences(d.device, 1, &d.fence);
    void* mapped = nullptr;
    if (d.queueSubmit(queue, 1, &submit, d.fence) == VK_SUCCESS && d.waitForFences(d.device, 1, &d.fence, VK_TRUE, 2000000000ull) == VK_SUCCESS
        && d.mapMemory(d.device, memory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS) {
        const std::string path = std::string(temp) + "alvr_foveation_eye.raw";
        FILE* file = nullptr;
        if (fopen_s(&file, path.c_str(), "wb") == 0 && file != nullptr) {
            const uint32_t header[4] = { width, height, bytes, format };
            fwrite(header, sizeof(header), 1, file);
            fwrite(mapped, 1, size_t(bufferInfo.size), file);
            fclose(file);
            Log("Eye texture written to %s (%ux%u, format %u)\n", path.c_str(), width, height, format);
        }
        d.unmapMemory(d.device, memory);
    }
    d.destroyBuffer(d.device, buffer, nullptr);
    d.freeMemory(d.device, memory, nullptr);
}

float HalfToFloat(uint16_t h) {
    const uint32_t sign = uint32_t(h >> 15) << 31, exponent = (h >> 10) & 31, mantissa = h & 1023;
    uint32_t bits;
    if (exponent == 0) {
        bits = sign; // zero and the tiny ones
    } else if (exponent == 31) {
        bits = sign | 0x7f800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 112) << 23) | (mantissa << 13);
    }
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

// Brightness of a pixel (0..1, more for HDR), as stored: for comparing, not for showing. -1 for a
// format it does not know.
float Luma(uint32_t format, const uint8_t* p) {
    float r, g, b;
    uint32_t v;
    switch (format) {
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
        r = p[0] / 255.f, g = p[1] / 255.f, b = p[2] / 255.f;
        break;
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
        b = p[0] / 255.f, g = p[1] / 255.f, r = p[2] / 255.f;
        break;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        std::memcpy(&v, p, 4);
        r = (v & 1023) / 1023.f, g = ((v >> 10) & 1023) / 1023.f, b = ((v >> 20) & 1023) / 1023.f;
        break;
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        std::memcpy(&v, p, 4);
        b = (v & 1023) / 1023.f, g = ((v >> 10) & 1023) / 1023.f, r = ((v >> 20) & 1023) / 1023.f;
        break;
    case VK_FORMAT_R16G16B16A16_SFLOAT: {
        uint16_t h[3];
        std::memcpy(h, p, sizeof(h));
        r = std::clamp(HalfToFloat(h[0]), 0.f, 4.f), g = std::clamp(HalfToFloat(h[1]), 0.f, 4.f), b = std::clamp(HalfToFloat(h[2]), 0.f, 4.f);
        break;
    }
    default:
        return -1.f;
    }
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

// The 4x4 check's samples of the left eye texture as the game hands it over (OpenVR wants it in
// TRANSFER_SRC_OPTIMAL at Submit): 4x4 pixel blocks copied to a buffer, their mean brightness.
// Under g_mutex.
void ProbeEye(Device& d, VkQueue queue, uint32_t family, VkImage image, uint32_t width, uint32_t height, uint32_t format) {
    const uint32_t bytes = format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
    uint8_t zero[8] = {};
    if (Luma(format, zero) < 0.f) {
        char why[64];
        snprintf(why, sizeof(why), "eye texture format %u unknown", format);
        ProbeUnavailable(why);
        return;
    }
    std::vector<ProbePoint> points;
    ProbePoints(width, height, points);
    if (points.empty() || d.copyImageToBuffer == nullptr || !EnsurePool(d, family)) {
        ProbeSampled(points, {});
        return;
    }
    const VkDeviceSize blockBytes = 16 * bytes;
    VkBufferCreateInfo bufferInfo = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bufferInfo.size = blockBytes * points.size();
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (d.createBuffer(d.device, &bufferInfo, nullptr, &buffer) != VK_SUCCESS) {
        return;
    }
    VkMemoryRequirements needs;
    d.bufferRequirements(d.device, buffer, &needs);
    const int type = MemoryType(d, needs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo alloc = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size, uint32_t(type) };
    if (type < 0 || d.allocateMemory(d.device, &alloc, nullptr, &memory) != VK_SUCCESS) {
        d.destroyBuffer(d.device, buffer, nullptr);
        return;
    }
    d.bindBufferMemory(d.device, buffer, memory, 0);
    std::vector<VkBufferImageCopy> regions(points.size());
    for (size_t i = 0; i < points.size(); i++) {
        VkBufferImageCopy& r = regions[i];
        r = {};
        r.bufferOffset = blockBytes * i;
        r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        r.imageOffset = { int32_t(points[i].x), int32_t(points[i].y), 0 };
        r.imageExtent = { 4, 4, 1 };
    }
    d.resetCommandBuffer(d.upload, 0);
    VkCommandBufferBeginInfo beginInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    d.beginCommandBuffer(d.upload, &beginInfo);
    d.copyImageToBuffer(d.upload, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, uint32_t(regions.size()), regions.data());
    d.endCommandBuffer(d.upload);
    VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &d.upload;
    d.resetFences(d.device, 1, &d.fence);
    void* mapped = nullptr;
    if (d.queueSubmit(queue, 1, &submit, d.fence) == VK_SUCCESS && d.waitForFences(d.device, 1, &d.fence, VK_TRUE, 1000000000ull) == VK_SUCCESS
        && d.mapMemory(d.device, memory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS) {
        std::vector<float> luma(points.size());
        for (size_t i = 0; i < points.size(); i++) {
            const uint8_t* block = static_cast<const uint8_t*>(mapped) + blockBytes * i;
            float sum = 0;
            for (int px = 0; px < 16; px++) sum += Luma(format, block + px * bytes);
            luma[i] = sum / 16;
        }
        d.unmapMemory(d.device, memory);
        ProbeSampled(points, luma);
    }
    d.destroyBuffer(d.device, buffer, nullptr);
    d.freeMemory(d.device, memory, nullptr);
}

// KHR render passes: the slots whose content is not what they are to hold now, written on the
// game's queue (after the frames that read them, before the next). Under g_mutex.
void UpdateSlots(Device& d, VkQueue queue, uint32_t family) {
    std::vector<size_t> stale;
    for (size_t i = 0; i < g_slots.size(); i++) {
        if (g_slots[i].device == &d && (!g_slots[i].initialized || g_slots[i].content != SlotContent(g_slots[i]))) {
            stale.push_back(i);
        }
    }
    if (stale.empty() || !EnsurePool(d, family)) {
        return;
    }
    struct Staging {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
    };
    std::vector<Staging> staging;
    std::vector<std::pair<size_t, uint64_t>> written;
    d.resetCommandBuffer(d.upload, 0);
    VkCommandBufferBeginInfo beginInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    d.beginCommandBuffer(d.upload, &beginInfo);
    for (size_t i : stale) {
        RateSlot& s = g_slots[i];
        const uint64_t content = SlotContent(s);
        std::vector<uint8_t> data(size_t(s.tilesX) * s.tilesY, 0); // full rate
        if (content != 0) {
            UINT tilesX, tilesY, slices;
            const int kind = SizeKind(s.width, s.height);
            const std::vector<uint8_t> indices = PatternData(kind, s.width, s.height, d.texel.width, d.texel.height, tilesX, tilesY, slices);
            for (size_t t = 0; t < data.size() && t < indices.size(); t++) data[t] = kKhrRates[std::min<uint8_t>(indices[t], 6)];
            static int logs = 0;
            if (logs++ < 16) {
                Log("Vulkan shading rate attachment for render passes of %ux%u (kind %d): %ux%u tiles, %.0f %% at full rate\n", s.width, s.height,
                    kind, s.tilesX, s.tilesY, FullRatePercent(indices));
            }
        }
        Staging st;
        VkBufferCreateInfo bufferInfo = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bufferInfo.size = data.size();
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        if (d.createBuffer(d.device, &bufferInfo, nullptr, &st.buffer) != VK_SUCCESS) {
            continue;
        }
        VkMemoryRequirements needs;
        d.bufferRequirements(d.device, st.buffer, &needs);
        const int type = MemoryType(d, needs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkMemoryAllocateInfo alloc = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size, uint32_t(type) };
        if (type < 0 || d.allocateMemory(d.device, &alloc, nullptr, &st.memory) != VK_SUCCESS) {
            d.destroyBuffer(d.device, st.buffer, nullptr);
            continue;
        }
        d.bindBufferMemory(d.device, st.buffer, st.memory, 0);
        void* mapped = nullptr;
        d.mapMemory(d.device, st.memory, 0, VK_WHOLE_SIZE, 0, &mapped);
        std::memcpy(mapped, data.data(), data.size());
        d.unmapMemory(d.device, st.memory);
        staging.push_back(st);

        VkImageMemoryBarrier toCopy = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        toCopy.srcAccessMask = s.initialized ? VK_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR : 0;
        toCopy.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toCopy.oldLayout = s.initialized ? VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR : VK_IMAGE_LAYOUT_UNDEFINED;
        toCopy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toCopy.srcQueueFamilyIndex = toCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toCopy.image = s.image;
        toCopy.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        d.pipelineBarrier(d.upload, s.initialized ? VK_PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toCopy);
        VkBufferImageCopy region = {};
        region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.imageExtent = { s.tilesX, s.tilesY, 1 };
        d.copyBufferToImage(d.upload, st.buffer, s.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        VkImageMemoryBarrier toUse = toCopy;
        toUse.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toUse.dstAccessMask = VK_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR;
        toUse.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toUse.newLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR;
        d.pipelineBarrier(d.upload, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR, 0, 0, nullptr, 0,
                          nullptr, 1, &toUse);
        written.push_back({ i, content });
    }
    d.endCommandBuffer(d.upload);
    VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &d.upload;
    d.resetFences(d.device, 1, &d.fence);
    if (!written.empty() && d.queueSubmit(queue, 1, &submit, d.fence) == VK_SUCCESS) {
        d.waitForFences(d.device, 1, &d.fence, VK_TRUE, 1000000000ull);
        for (const auto& [i, content] : written) {
            g_slots[i].content = content;
            g_slots[i].initialized = true;
        }
    }
    for (const auto& st : staging) {
        d.destroyBuffer(d.device, st.buffer, nullptr);
        d.freeMemory(d.device, st.memory, nullptr);
    }
}

// Uploads the patterns the last frame asked for, on the game's queue. Under g_mutex.
void BuildWanted(Device& d, VkQueue queue, uint32_t family) {
    if (!EnsurePool(d, family)) {
        return;
    }
    struct Staging {
        VkBuffer buffer;
        VkDeviceMemory memory;
    };
    std::vector<Staging> staging;
    std::vector<VkPattern> built;
    d.resetCommandBuffer(d.upload, 0);
    VkCommandBufferBeginInfo beginInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                           VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    d.beginCommandBuffer(d.upload, &beginInfo);
    for (const Wanted& w : g_wanted) {
        if (w.device != &d) {
            continue;
        }
        UINT tilesX, tilesY, slices;
        const std::vector<uint8_t> indices = PatternData(w.kind, w.width, w.height, d.texel.width, d.texel.height, tilesX, tilesY, slices);
        // The shading rate image holds palette indices, the KHR attachment the rates themselves.
        // Both are R8_UINT images of the same usage and layout (NV's names are aliases of KHR's).
        std::vector<uint8_t> data = indices;
        if (d.khr) {
            for (uint8_t& r : data) r = kKhrRates[std::min<uint8_t>(r, 6)];
        }
        VkPattern p;
        p.device = &d;
        p.kind = w.kind;
        p.width = w.width;
        p.height = w.height;
        p.sequence = g_params.sequence;
        p.eyes = EyesKey();
        p.lastUsed = g_frames;
        VkImageCreateInfo imageInfo = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = VK_FORMAT_R8_UINT;
        imageInfo.extent = { tilesX, tilesY, 1 };
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = slices;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_SHADING_RATE_IMAGE_BIT_NV | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkMemoryRequirements imageNeeds;
        if (d.createImage(d.device, &imageInfo, nullptr, &p.image) != VK_SUCCESS) {
            Log("Vulkan: cannot create a shading rate image\n");
            continue;
        }
        d.imageRequirements(d.device, p.image, &imageNeeds);
        const int imageType = MemoryType(d, imageNeeds.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkMemoryAllocateInfo imageAlloc = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, imageNeeds.size, uint32_t(imageType) };
        if (imageType < 0 || d.allocateMemory(d.device, &imageAlloc, nullptr, &p.memory) != VK_SUCCESS) {
            d.destroyImage(d.device, p.image, nullptr);
            continue;
        }
        d.bindImageMemory(d.device, p.image, p.memory, 0);
        VkImageViewCreateInfo viewInfo = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        viewInfo.image = p.image;
        viewInfo.viewType = slices > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = VK_FORMAT_R8_UINT;
        viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, slices };
        d.createImageView(d.device, &viewInfo, nullptr, &p.view);

        Staging s {};
        VkBufferCreateInfo bufferInfo = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bufferInfo.size = data.size();
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        d.createBuffer(d.device, &bufferInfo, nullptr, &s.buffer);
        VkMemoryRequirements bufferNeeds;
        d.bufferRequirements(d.device, s.buffer, &bufferNeeds);
        const int bufferType = MemoryType(d, bufferNeeds.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkMemoryAllocateInfo bufferAlloc = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, bufferNeeds.size, uint32_t(bufferType) };
        d.allocateMemory(d.device, &bufferAlloc, nullptr, &s.memory);
        d.bindBufferMemory(d.device, s.buffer, s.memory, 0);
        void* mapped = nullptr;
        d.mapMemory(d.device, s.memory, 0, VK_WHOLE_SIZE, 0, &mapped);
        std::memcpy(mapped, data.data(), data.size());
        d.unmapMemory(d.device, s.memory);
        staging.push_back(s);

        VkImageMemoryBarrier toCopy = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        toCopy.srcAccessMask = 0;
        toCopy.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toCopy.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toCopy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toCopy.srcQueueFamilyIndex = toCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toCopy.image = p.image;
        toCopy.subresourceRange = viewInfo.subresourceRange;
        d.pipelineBarrier(d.upload, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toCopy);
        VkBufferImageCopy region = {};
        region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, slices };
        region.imageExtent = { tilesX, tilesY, 1 };
        d.copyBufferToImage(d.upload, s.buffer, p.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        VkImageMemoryBarrier toUse = toCopy;
        toUse.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toUse.dstAccessMask = VK_ACCESS_SHADING_RATE_IMAGE_READ_BIT_NV;
        toUse.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toUse.newLayout = VK_IMAGE_LAYOUT_SHADING_RATE_OPTIMAL_NV;
        d.pipelineBarrier(d.upload, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_SHADING_RATE_IMAGE_BIT_NV, 0, 0, nullptr, 0, nullptr, 1,
                          &toUse);
        static int logs = 0;
        if (logs++ < 24) {
            Log("Vulkan shading rate pattern for target %ux%u (kind %d): %ux%u tiles, %.0f %% at full rate\n", w.width, w.height, w.kind,
                tilesX, tilesY, FullRatePercent(indices));
        }
        built.push_back(p);
    }
    d.endCommandBuffer(d.upload);
    if (!built.empty()) {
        VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &d.upload;
        d.resetFences(d.device, 1, &d.fence);
        if (d.queueSubmit(queue, 1, &submit, d.fence) == VK_SUCCESS) {
            d.waitForFences(d.device, 1, &d.fence, VK_TRUE, 1000000000ull);
            g_vkPatterns.insert(g_vkPatterns.end(), built.begin(), built.end());
        } else {
            Log("Vulkan: the pattern upload failed\n");
            for (auto& p : built) {
                DestroyPattern(p);
            }
        }
    }
    for (const auto& s : staging) {
        d.destroyBuffer(d.device, s.buffer, nullptr);
        d.freeMemory(d.device, s.memory, nullptr);
    }
}

} // namespace

bool VulkanInstallHooks() {
    static std::mutex installMutex;
    static bool installed = false;
    std::lock_guard<std::mutex> lock(installMutex);
    if (installed) {
        return true;
    }
    HMODULE vulkan = GetModuleHandleW(L"vulkan-1.dll");
    if (vulkan == nullptr) {
        return false;
    }
    g_getDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetProcAddress(vulkan, "vkGetDeviceProcAddr"));
    g_enumerateDeviceExtensions
        = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(GetProcAddress(vulkan, "vkEnumerateDeviceExtensionProperties"));
    g_getFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(GetProcAddress(vulkan, "vkGetPhysicalDeviceFeatures2"));
    g_getProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(GetProcAddress(vulkan, "vkGetPhysicalDeviceProperties2"));
    g_getMemoryProperties
        = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(GetProcAddress(vulkan, "vkGetPhysicalDeviceMemoryProperties"));
    void* createDevice = reinterpret_cast<void*>(GetProcAddress(vulkan, "vkCreateDevice"));
    void* destroyDevice = reinterpret_cast<void*>(GetProcAddress(vulkan, "vkDestroyDevice"));
    void* createInstance = reinterpret_cast<void*>(GetProcAddress(vulkan, "vkCreateInstance"));
    g_getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vulkan, "vkGetInstanceProcAddr"));
    if (!g_getDeviceProcAddr || !g_enumerateDeviceExtensions || !g_getFeatures2 || !g_getProperties2 || !g_getMemoryProperties
        || !createDevice || !destroyDevice || !createInstance || !g_getInstanceProcAddr) {
        Log("Vulkan: the loader lacks functions (Vulkan 1.1 needed)\n");
        return false;
    }
    if (MH_CreateHook(createDevice, (void*)&Hook_CreateDevice, (void**)&g_createDevice) != MH_OK || MH_EnableHook(createDevice) != MH_OK
        || MH_CreateHook(destroyDevice, (void*)&Hook_DestroyDevice, (void**)&g_destroyDevice) != MH_OK
        || MH_EnableHook(destroyDevice) != MH_OK
        || MH_CreateHook(createInstance, (void*)&Hook_CreateInstance, (void**)&g_createInstance) != MH_OK
        || MH_EnableHook(createInstance) != MH_OK) {
        Log("Vulkan: cannot hook vkCreateInstance / vkCreateDevice / vkDestroyDevice\n");
        return false;
    }
    installed = true;
    Log("Vulkan loaded in the game: vkCreateInstance and vkCreateDevice hooked\n");
    return true;
}

void VulkanOnSubmit(const vr::VRVulkanTextureData_t& data, bool frameEnd) {
    Device* d = FindDevice(data.m_pDevice);
    if (d == nullptr) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            Log("The game's Vulkan device has no shading rate image (created before the DLL came in, or refused): foveated rendering "
                "off\n");
        }
        return;
    }
    if (!frameEnd) {
        // The left eye: sampled when the 4x4 check asks.
        if (ProbeWanted()) {
            ProbeEye(*d, reinterpret_cast<VkQueue>(data.m_pQueue), data.m_nQueueFamilyIndex, (VkImage)data.m_nImage, data.m_nWidth,
                     data.m_nHeight, data.m_nFormat);
        }
        return;
    }
    PassesFrameEnd(reinterpret_cast<VkQueue>(data.m_pQueue), data.m_nWidth, data.m_nHeight, data.m_nImage);
    g_frames++;
    ProbeFrameEnd(g_patternUses.exchange(0) > 0);
    static ULONGLONG lastCounts = GetTickCount64();
    if (GetTickCount64() - lastCounts >= 10000) {
        lastCounts = GetTickCount64();
        static uint64_t lastFrames = 0;
        const uint64_t frames = g_frames - lastFrames;
        lastFrames = g_frames;
        // Read one by one: the order of a call's arguments is not defined.
        const uint32_t eyeInline = g_counts.eyeInline.exchange(0), eyeSecondary = g_counts.eyeSecondary.exchange(0);
        const uint32_t other = g_counts.other.exchange(0), secondaryEye = g_counts.secondaryEye.exchange(0);
        const uint32_t byFramebuffer = g_counts.secondaryByFramebuffer.exchange(0), byPass = g_counts.secondaryByRenderPass.exchange(0);
        const uint32_t unknown = g_counts.secondaryUnknown.exchange(0);
        const uint32_t renderingEye = g_counts.renderingEye.exchange(0), renderingOther = g_counts.renderingOther.exchange(0);
        const uint32_t khrRenderPass = g_counts.khrRenderPass.exchange(0), ownAttachment = g_counts.renderingOwnAttachment.exchange(0);
        const uint32_t khrPassEye = g_counts.khrRenderPassEye.exchange(0), khrPassFull = g_counts.khrRenderPassFull.exchange(0);
        Log("Last 10 s, %llu frames: render passes with the pattern %u (drawn inline %u, in secondary command buffers %u), without "
            "%u; secondary command buffers with the pattern %u, target from the framebuffer %u, from the render pass %u, unknown %u; "
            "dynamic rendering with the pattern %u, without %u, with the game's own attachment %u; KHR render passes with the pattern "
            "%u, at full rate %u, without the attachment %u\n",
            frames, eyeInline + eyeSecondary, eyeInline, eyeSecondary, other, secondaryEye, byFramebuffer, byPass, unknown, renderingEye,
            renderingOther, ownAttachment, khrPassEye, khrPassFull, khrRenderPass);
        if (d->khrPasses) {
            Log("KHR render passes created with the attachment %u, refused %u, not converted %u; %zu framebuffer sizes\n",
                g_passCounts.withRate.load(), g_passCounts.refused.load(), g_passCounts.notConverted.load(), g_slots.size());
        }
        const uint32_t changed = g_pipelines.changed.load(), libraries = g_pipelines.changedLibraries.load();
        const uint32_t dynamicCount = g_pipelines.changedDynamicCount.load(), supplied = g_pipelines.suppliedViewport.load();
        const uint32_t noViewport = g_pipelines.noViewport.load(), discard = g_pipelines.discard.load();
        const uint32_t pieces = g_pipelines.libraryPiece.load(), linked = g_pipelines.linked.load();
        const uint32_t own = g_pipelines.ownShadingRate.load();
        Log("Graphics pipelines so far: %u with the shading rate image (%u libraries, %u with the viewport count set when drawing, "
            "%u of those without a viewport state of their own); left alone: %u without rasterization, %u without a viewport state "
            "otherwise, %u library parts without one, %u linked from libraries, %u with their own shading rate image\n",
            changed, libraries, dynamicCount, supplied, discard, noViewport, pieces, linked, own);
    }
    // Patterns of earlier parameters, and beyond 16 the least recently used, wait a few frames in
    // case the GPU still uses them, then go. Others are kept: dynamic resolution comes back to
    // the same eye bounds.
    uint64_t oldestKept = 0;
    if (g_vkPatterns.size() > 16) {
        std::vector<uint64_t> uses;
        for (const auto& p : g_vkPatterns) uses.push_back(p.lastUsed);
        std::nth_element(uses.begin(), uses.begin() + (uses.size() - 16), uses.end());
        oldestKept = uses[uses.size() - 16];
    }
    for (auto it = g_vkPatterns.begin(); it != g_vkPatterns.end();) {
        if (it->sequence != g_params.sequence || it->lastUsed < oldestKept) {
            it->retiredAt = g_frames;
            g_retired.push_back(*it);
            it = g_vkPatterns.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = g_retired.begin(); it != g_retired.end();) {
        if (g_frames - it->retiredAt > 8) {
            DestroyPattern(*it);
            it = g_retired.erase(it);
        } else {
            ++it;
        }
    }
    if (!g_wanted.empty()) {
        BuildWanted(*d, reinterpret_cast<VkQueue>(data.m_pQueue), data.m_nQueueFamilyIndex);
        g_wanted.clear();
    }
    if (d->khrPasses) {
        UpdateSlots(*d, reinterpret_cast<VkQueue>(data.m_pQueue), data.m_nQueueFamilyIndex);
    }
    DumpEye(*d, reinterpret_cast<VkQueue>(data.m_pQueue), data.m_nQueueFamilyIndex, (VkImage)data.m_nImage,
            data.m_nWidth, data.m_nHeight, data.m_nFormat);
}

} // namespace fov
