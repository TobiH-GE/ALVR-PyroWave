// The HUD of a DLSS game for the streamer (../cpp/alvr_server/GameHudShared.h): while the streamer
// has made its mapping and wants it, at every frame an OpenVR Vulkan game submits (No Man's Sky,
// also through OpenComposite under ALVR-Host, which hands the DLL the game's own Submit), the eye
// texture and the color DLSS made for the frame (Streamline's upscaled output, noted by the hooks of
// foveation_guides_streamline.cpp, which this turns on) are halved twice by linear blits on the
// game's queue and analysed there right after (hud_vulkan_analysis.cpp: the HUD mask, and the HUD's
// motion from the frame before, ~1.6 ms of GPU). A thread of the DLL's own writes the results to
// the mapping once the GPU is done and tells the streamer by an event.
//
// The upscaled color must cover both eyes side by side, each eye's half the size of its part of
// the eye texture(s) (No Man's Sky: one 10816x4320 texture each); otherwise nothing is done (said
// once in the log). Three frames may be in flight; a frame finding none free is skipped.

#include "foveation_internal.h"

#if defined(_WIN64)

#include "hud_vulkan_analysis.h"
#include "../cpp/alvr_server/GameHudShared.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace fov {
namespace {

const int kInFlight = 3;

struct Functions {
    PFN_vkCreateImage createImage = nullptr;
    PFN_vkGetImageMemoryRequirements imageRequirements = nullptr;
    PFN_vkBindImageMemory bindImage = nullptr;
    PFN_vkAllocateMemory allocate = nullptr;
    PFN_vkCreateCommandPool createPool = nullptr;
    PFN_vkAllocateCommandBuffers allocateCommands = nullptr;
    PFN_vkCreateFence createFence = nullptr;
    PFN_vkResetFences resetFences = nullptr;
    PFN_vkWaitForFences waitFences = nullptr;
    PFN_vkBeginCommandBuffer begin = nullptr;
    PFN_vkEndCommandBuffer end = nullptr;
    PFN_vkCmdPipelineBarrier barrier = nullptr;
    PFN_vkCmdBlitImage blit = nullptr;
    PFN_vkQueueSubmit submit = nullptr;
};

struct Slot {
    VkCommandBuffer commands = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    // Under g_hudMutex: 0 free, 1 submitted (the worker publishes it once the fence is signalled).
    int state = 0;
    uint64_t frame = 0;   // the Submit it was made at
    int64_t qpc = 0;
    bool withTiles = false;
};

struct Capture {
    bool ready = false, failed = false;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    Functions f;
    VkCommandPool pool = VK_NULL_HANDLE;
    // The first halving's images (the second writes the analysis' own quarter images).
    VkImage eyeHalf = VK_NULL_HANDLE, upHalf = VK_NULL_HANDLE;
    VkFormat eyeFormat = VK_FORMAT_UNDEFINED, upFormat = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0;     // the analysed quarter
    uint32_t upWidth = 0, upHeight = 0; // the upscaled color it was made for
    HudVk* hud = nullptr;               // left to the game's end when made again (rare)
    Slot slots[kInFlight];
    uint64_t frames = 0;                // frames analysed
    uint64_t skipped = 0;
    uint64_t lastFrame = 0;             // the Submit of the frame analysed last
};

std::mutex g_hudMutex;
Capture g_capture;
std::atomic<AlvrGameHudShared*> g_shared { nullptr };
std::atomic<HANDLE> g_published { nullptr };
// Woken by HudSubmit after each frame submitted for analysis.
std::condition_variable g_submitted;
ULONGLONG g_nextLook = 0;
bool g_wanted = false;
bool g_workerStarted = false;
std::string g_said;
uint64_t g_submits = 0; // right eye Submits (the frames' HUD keys)
// ALVR_HUD_KEY_MAPPING_PREFIX + this process' ID: the key of the frame submitted last.
volatile uint64_t* g_key = nullptr;

// At every right eye Submit, wanted or not: the frame's number for the runtime (GameHudShared.h).
uint64_t PublishKey() {
    const uint64_t key = ++g_submits;
    if (g_key == nullptr) {
        static bool tried = false;
        if (!tried) {
            tried = true;
            const std::wstring name = std::wstring(ALVR_HUD_KEY_MAPPING_PREFIX) + std::to_wstring(GetCurrentProcessId());
            if (HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(uint64_t), name.c_str())) {
                // Kept for the game's lifetime: the runtime opens it by name.
                g_key = static_cast<volatile uint64_t*>(MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(uint64_t)));
            }
            Log("HUD capture: frame keys for the runtime %s\n", g_key != nullptr ? "published" : "cannot be published");
        }
    }
    if (g_key != nullptr) {
        *g_key = key;
    }
    return key;
}
uint64_t g_withoutDlss = 0; // of them without a DLSS call since the one before

// The left eye of the frame being submitted (its texture may be the right eye's as well).
struct Eye {
    VkImage image = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0, format = 0;
    vr::VRTextureBounds_t bounds = { 0, 0, 1, 1 };
};
Eye g_left;

void SayOnce(const std::string& what) {
    if (g_said != what) {
        g_said = what;
        Log("HUD capture: %s\n", what.c_str());
    }
}

// Every half second: is the streamer's mapping there, and does it want the HUD?
void Look() {
    const ULONGLONG now = GetTickCount64();
    if (now < g_nextLook) {
        return;
    }
    g_nextLook = now + 500;
    AlvrGameHudShared* shared = g_shared.load();
    if (shared == nullptr) {
        if (HANDLE mapping = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, ALVR_GAME_HUD_MAPPING_NAME)) {
            shared = static_cast<AlvrGameHudShared*>(MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(AlvrGameHudShared)));
            CloseHandle(mapping); // the view keeps it
            if (shared != nullptr && (shared->magic != ALVR_GAME_HUD_MAGIC || shared->version != ALVR_GAME_HUD_VERSION)) {
                UnmapViewOfFile(shared);
                shared = nullptr;
                SayOnce("the streamer's mapping is of another version; not working");
            }
            g_shared = shared;
            if (shared != nullptr) {
                g_published = OpenEventW(EVENT_MODIFY_STATE, FALSE, ALVR_GAME_HUD_EVENT_NAME);
            }
        }
    }
    const bool wanted = shared != nullptr && shared->wanted != 0;
    if (wanted != g_wanted) {
        g_wanted = wanted;
        Log("HUD capture: the streamer %s\n", wanted ? "wants the HUD now" : "does not want the HUD now");
    }
    if (wanted) {
        // Turns the Streamline hooks on (once), which note the upscaled color.
        GuidesStreamlineTick();
    }
}

uint32_t MemoryType(const VkPhysicalDeviceMemoryProperties& memory, uint32_t bits, VkMemoryPropertyFlags wanted) {
    for (uint32_t i = 0; i < memory.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & wanted) == wanted) {
            return i;
        }
    }
    return UINT32_MAX;
}

bool MakeImage(Capture& c, const VkPhysicalDeviceMemoryProperties& memory, VkFormat format, uint32_t width, uint32_t height,
               VkImage& image) {
    VkImageCreateInfo info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = { width, height, 1 };
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (c.f.createImage(c.device, &info, nullptr, &image) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements needed = {};
    c.f.imageRequirements(c.device, image, &needed);
    VkMemoryAllocateInfo allocation = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    allocation.allocationSize = needed.size;
    allocation.memoryTypeIndex = MemoryType(memory, needed.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkDeviceMemory mem = VK_NULL_HANDLE;
    return allocation.memoryTypeIndex != UINT32_MAX && c.f.allocate(c.device, &allocation, nullptr, &mem) == VK_SUCCESS
        && c.f.bindImage(c.device, image, mem, 0) == VK_SUCCESS;
}

bool BgraFormat(uint32_t format) {
    return format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB;
}
bool EightBitFormat(uint32_t format) {
    return BgraFormat(format) || format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_R8G8B8A8_SRGB;
}

// Everything for frames of this size (the first, or after the sizes changed: the old resources are
// then left to the game's end, which happens at most a few times).
bool Make(Capture& c, const vr::VRVulkanTextureData_t& data, uint32_t eyeFormat, uint32_t upWidth, uint32_t upHeight) {
    const HMODULE vulkan = GetModuleHandleW(L"vulkan-1.dll");
    if (vulkan == nullptr) {
        return false;
    }
    const auto getDeviceProc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetProcAddress(vulkan, "vkGetDeviceProcAddr"));
    const auto getMemoryProperties
        = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(GetProcAddress(vulkan, "vkGetPhysicalDeviceMemoryProperties"));
    const auto getFormatProperties
        = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(GetProcAddress(vulkan, "vkGetPhysicalDeviceFormatProperties"));
    if (!getDeviceProc || !getMemoryProperties || !getFormatProperties) {
        return false;
    }
    Capture n;
    n.device = reinterpret_cast<VkDevice>(data.m_pDevice);
    n.queue = reinterpret_cast<VkQueue>(data.m_pQueue);
    const VkPhysicalDevice physical = reinterpret_cast<VkPhysicalDevice>(data.m_pPhysicalDevice);
    Functions& f = n.f;
#define LOAD(name, field)                                                                                                    \
    f.field = reinterpret_cast<PFN_##name>(getDeviceProc(n.device, #name));                                               \
    if (!f.field)                                                                                                            \
        return false;
    LOAD(vkCreateImage, createImage)
    LOAD(vkGetImageMemoryRequirements, imageRequirements)
    LOAD(vkBindImageMemory, bindImage)
    LOAD(vkAllocateMemory, allocate)
    LOAD(vkCreateCommandPool, createPool)
    LOAD(vkAllocateCommandBuffers, allocateCommands)
    LOAD(vkCreateFence, createFence)
    LOAD(vkResetFences, resetFences)
    LOAD(vkWaitForFences, waitFences)
    LOAD(vkBeginCommandBuffer, begin)
    LOAD(vkEndCommandBuffer, end)
    LOAD(vkCmdPipelineBarrier, barrier)
    LOAD(vkCmdBlitImage, blit)
    LOAD(vkQueueSubmit, submit)
#undef LOAD
    // The halved upscaled color in its own packed format where the GPU blits into it, else half
    // floats (the analysis reads either).
    VkFormatProperties packed = {};
    getFormatProperties(physical, VK_FORMAT_B10G11R11_UFLOAT_PACK32, &packed);
    const VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    const bool usePacked = (packed.optimalTilingFeatures & needed) == needed;
    n.upFormat = usePacked ? VK_FORMAT_B10G11R11_UFLOAT_PACK32 : VK_FORMAT_R16G16B16A16_SFLOAT;
    n.eyeFormat = VkFormat(eyeFormat);
    n.upWidth = upWidth;
    n.upHeight = upHeight;
    n.width = upWidth / 4;
    n.height = upHeight / 4;
    VkPhysicalDeviceMemoryProperties memory = {};
    getMemoryProperties(physical, &memory);
    VkCommandPoolCreateInfo poolInfo = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = data.m_nQueueFamilyIndex;
    if (f.createPool(n.device, &poolInfo, nullptr, &n.pool) != VK_SUCCESS
        || !MakeImage(n, memory, n.eyeFormat, upWidth / 2, upHeight / 2, n.eyeHalf)
        || !MakeImage(n, memory, n.upFormat, upWidth / 2, upHeight / 2, n.upHalf)) {
        return false;
    }
    for (Slot& s : n.slots) {
        VkCommandBufferAllocateInfo commandInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        commandInfo.commandPool = n.pool;
        commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        commandInfo.commandBufferCount = 1;
        VkFenceCreateInfo fenceInfo = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        if (f.allocateCommands(n.device, &commandInfo, &s.commands) != VK_SUCCESS
            || f.createFence(n.device, &fenceInfo, nullptr, &s.fence) != VK_SUCCESS) {
            return false;
        }
    }
    n.hud = new HudVk();
    if (!n.hud->Init(n.device, getDeviceProc, memory, n.eyeFormat, n.upFormat, n.width, n.height, kInFlight)) {
        Log("HUD capture: the analysis cannot start: %s\n", n.hud->Error().c_str());
        return false;
    }
    n.ready = true;
    c = n;
    Log("HUD capture: ready, analysing %ux%u (upscaled color %ux%u, halved as %s; eye format %u)\n", n.width, n.height, upWidth,
        upHeight, usePacked ? "packed 11/11/10 bit" : "half floats", eyeFormat);
    return true;
}

void ImageBarrier(Capture& c, VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags srcAccess,
                  VkAccessFlags dstAccess, VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    c.f.barrier(cb, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

void Blit(Capture& c, VkCommandBuffer cb, VkImage from, int32_t x0, int32_t y0, int32_t x1, int32_t y1, VkImage to, int32_t tx0,
          int32_t ty0, int32_t tx1, int32_t ty1) {
    VkImageBlit region = {};
    region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.srcOffsets[0] = { x0, y0, 0 };
    region.srcOffsets[1] = { x1, y1, 1 };
    region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.dstOffsets[0] = { tx0, ty0, 0 };
    region.dstOffsets[1] = { tx1, ty1, 1 };
    c.f.blit(cb, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_LINEAR);
}

// The DLL's thread: publishes the results of every frame the GPU is through with, in order.
double QpcMs(int64_t ticks) {
    static const double perMs = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return double(f.QuadPart) / 1000.0;
    }();
    return double(ticks) / perMs;
}

void Worker() {
    uint64_t published = 0;
    // How long after the game's Submit the GPU was through with a frame, and it was published.
    double doneSum = 0.0, publishedSum = 0.0, doneMax = 0.0;
    int timed = 0;
    std::vector<float> tiles;
    for (;;) {
        int next = -1;
        Slot slot;
        Capture c;
        {
            // The oldest frame submitted, waited for without polling.
            std::unique_lock<std::mutex> lock(g_hudMutex);
            g_submitted.wait_for(lock, std::chrono::milliseconds(100), [&] {
                if (!g_capture.ready) {
                    return false;
                }
                next = -1;
                for (int i = 0; i < kInFlight; i++) {
                    const Slot& s = g_capture.slots[i];
                    if (s.state == 1 && (next < 0 || s.frame < g_capture.slots[next].frame)) {
                        next = i;
                    }
                }
                return next >= 0;
            });
            if (next < 0) {
                continue;
            }
            slot = g_capture.slots[next];
            c = g_capture;
        }
        // Its GPU work (the fence is only reset once the slot is free again, so not meanwhile).
        if (c.f.waitFences(c.device, 1, &slot.fence, VK_TRUE, 200000000ull) != VK_SUCCESS) {
            continue;
        }
        LARGE_INTEGER doneQpc;
        QueryPerformanceCounter(&doneQpc);
        AlvrGameHudShared* shared = g_shared.load();
        const uint32_t mw = c.width / 2, mh = c.height / 2;
        const int tilesX = c.hud->TilesX(), tilesY = c.hud->TilesY();
        if (shared != nullptr && shared->wanted && size_t(mw) * mh <= ALVR_GAME_HUD_MAX_MASK
            && size_t(tilesX) * tilesY <= ALVR_GAME_HUD_MAX_TILES) {
            const uint32_t index = uint32_t(published % ALVR_GAME_HUD_SLOTS);
            AlvrGameHudSlot& out = shared->slots[index];
            out.sequence++; // odd: being written
            MemoryBarrier();
            out.flags = slot.withTiles ? ALVR_GAME_HUD_TILES_VALID : 0u;
            out.frame = slot.frame;
            out.qpc = slot.qpc;
            out.gpuDoneQpc = doneQpc.QuadPart;
            out.processId = GetCurrentProcessId();
            out.width = c.width;
            out.height = c.height;
            out.textureWidth = c.upWidth;
            out.textureHeight = c.upHeight;
            const float bounds[2][4] = { { 0.0f, 0.0f, 0.5f, 1.0f }, { 0.5f, 0.0f, 1.0f, 1.0f } };
            memcpy(out.bounds, bounds, sizeof(bounds));
            out.tilesX = uint32_t(tilesX);
            out.tilesY = uint32_t(tilesY);
            const float* mask = c.hud->MaskOf(next);
            for (size_t i = 0; i < size_t(mw) * mh; i++) {
                out.mask[i] = mask[i] > 0.5f ? 1 : 0;
            }
            if (slot.withTiles) {
                HudVk::TilesForStreamer(c.hud->TilesOf(next), tilesX, tilesY, c.width, out.tiles);
            }
            MemoryBarrier();
            out.sequence++; // even: done
            MemoryBarrier();
            shared->latest = index + 1;
            published++;
            if (HANDLE event = g_published.load()) {
                SetEvent(event);
            }
            LARGE_INTEGER nowQpc;
            QueryPerformanceCounter(&nowQpc);
            const double done = QpcMs(doneQpc.QuadPart - slot.qpc);
            doneSum += done;
            doneMax = std::max(doneMax, done);
            publishedSum += QpcMs(nowQpc.QuadPart - slot.qpc);
            if (++timed == 450) {
                Log("HUD capture: the GPU was through with a frame %.1f ms after the game's Submit on average (max %.1f), "
                    "published %.1f ms after it\n", doneSum / timed, doneMax, publishedSum / timed);
                doneSum = publishedSum = doneMax = 0.0;
                timed = 0;
            }
        }
        std::lock_guard<std::mutex> lock(g_hudMutex);
        g_capture.slots[next].state = 0;
    }
}

} // namespace

void HudSubmit(vr::EVREye eye, const vr::Texture_t* texture, const vr::VRTextureBounds_t* bounds) {
    if (texture == nullptr || texture->eType != vr::TextureType_Vulkan || texture->handle == nullptr) {
        return;
    }
    // The key first, for every frame: the runtime hands it on with the frame, also while the streamer
    // does not want the HUD (it then finds no mask for it).
    const uint64_t submit = eye == vr::Eye_Right ? PublishKey() : 0;
    Look();
    if (!g_wanted) {
        return;
    }
    const auto& data = *static_cast<const vr::VRVulkanTextureData_t*>(texture->handle);
    Eye here;
    here.image = reinterpret_cast<VkImage>(data.m_nImage);
    here.width = data.m_nWidth;
    here.height = data.m_nHeight;
    here.format = data.m_nFormat;
    if (bounds != nullptr) {
        here.bounds = *bounds;
    }
    if (eye == vr::Eye_Left) {
        g_left = here;
        return;
    }
    const Eye left = g_left;
    g_left = Eye();
    if (left.image == VK_NULL_HANDLE || data.m_nSampleCount > 1) {
        return;
    }
    // Only frames DLSS made: in the logo, loading screens and menus without the 3D world the game
    // does not upscale, the upscaled color is an old one, and all the eye picture would look like
    // HUD (live NMS 2026-12-05: the "Hello Games" logo's edges flickered). Such frames give no HUD;
    // the streamer then keeps its own choice, and the next frame has no motion from them either.
    static uint64_t lastDlssCalls = 0;
    const uint64_t dlssCalls = GuidesDlssCalls();
    const bool dlssRan = dlssCalls != lastDlssCalls;
    lastDlssCalls = dlssCalls;
    if (!dlssRan) {
        g_withoutDlss++;
        return;
    }
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    uint64_t upImage = 0;
    uint32_t upLayout = 0, upWidth = 0, upHeight = 0, upFormat = 0;
    if (!GuidesUpscaled(upImage, upLayout, upWidth, upHeight, upFormat)) {
        SayOnce("no upscaled color named to Streamline (the game does not upscale with DLSS through Streamline?)");
        return;
    }
    if (upLayout == VK_IMAGE_LAYOUT_UNDEFINED || upLayout > VK_IMAGE_LAYOUT_PREINITIALIZED) {
        SayOnce("the upscaled color was named in layout " + std::to_string(upLayout) + ", which is not read");
        return;
    }
    if (!EightBitFormat(left.format) || left.format != here.format) {
        SayOnce("eye textures of format " + std::to_string(left.format) + " / " + std::to_string(here.format) + " are not read");
        return;
    }
    // Each eye's part of its texture, in pixels: the size of half the upscaled color.
    const Eye* eyes[2] = { &left, &here };
    int32_t rect[2][4];
    for (int e = 0; e < 2; e++) {
        const Eye& x = *eyes[e];
        rect[e][0] = int32_t(std::lround(x.bounds.uMin * x.width));
        rect[e][1] = int32_t(std::lround(x.bounds.vMin * x.height));
        rect[e][2] = int32_t(std::lround(x.bounds.uMax * x.width));
        rect[e][3] = int32_t(std::lround(x.bounds.vMax * x.height));
        if (rect[e][2] - rect[e][0] != int32_t(upWidth / 2) || rect[e][3] - rect[e][1] != int32_t(upHeight)) {
            SayOnce("the eyes (" + std::to_string(rect[e][2] - rect[e][0]) + "x" + std::to_string(rect[e][3] - rect[e][1])
                    + ") are not half the upscaled color (" + std::to_string(upWidth) + "x" + std::to_string(upHeight) + "): not read");
            return;
        }
    }
    if (upWidth % 8 != 0 || upHeight % 8 != 0 || size_t(upWidth / 8) * (upHeight / 8) > ALVR_GAME_HUD_MAX_MASK) {
        SayOnce("the upscaled color's size " + std::to_string(upWidth) + "x" + std::to_string(upHeight) + " is not read");
        return;
    }
    std::lock_guard<std::mutex> lock(g_hudMutex);
    Capture& c = g_capture;
    if (c.failed) {
        return;
    }
    if (!c.ready || c.upWidth != upWidth || c.upHeight != upHeight || c.eyeFormat != VkFormat(left.format)
        || c.device != reinterpret_cast<VkDevice>(data.m_pDevice)) {
        if (c.ready) {
            // Frames still in flight use the old resources: wait for them by skipping this one.
            for (const Slot& s : c.slots) {
                if (s.state != 0) {
                    return;
                }
            }
        }
        if (!Make(c, data, left.format, upWidth, upHeight)) {
            c.failed = true;
            Log("HUD capture: cannot make the images, analysis or command buffers; not working in this game\n");
            return;
        }
        if (!g_workerStarted) {
            g_workerStarted = true;
            std::thread(Worker).detach();
        }
    }
    int free = -1;
    for (int i = 0; i < kInFlight && free < 0; i++) {
        if (c.slots[i].state == 0) {
            free = i;
        }
    }
    if (free < 0) {
        c.skipped++;
        return;
    }
    Slot& s = c.slots[free];
    if (c.f.resetFences(c.device, 1, &s.fence) != VK_SUCCESS) {
        return;
    }
    const VkCommandBuffer cb = s.commands;
    VkCommandBufferBeginInfo beginInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    c.f.begin(cb, &beginInfo);
    const VkImage up = reinterpret_cast<VkImage>(upImage);
    const VkImageLayout upWas = VkImageLayout(upLayout);
    const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, transfer = VK_PIPELINE_STAGE_TRANSFER_BIT;
    // The game's: the eye textures are in TRANSFER_SRC_OPTIMAL at Submit (OpenVR's rule for
    // Vulkan), the upscaled color in the layout it was named to Streamline in, put back after.
    ImageBarrier(c, cb, left.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
                 VK_ACCESS_TRANSFER_READ_BIT, all, transfer);
    if (here.image != left.image) {
        ImageBarrier(c, cb, here.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
                     VK_ACCESS_TRANSFER_READ_BIT, all, transfer);
    }
    if (upWas != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
        ImageBarrier(c, cb, up, upWas, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, all,
                     transfer);
    }
    // Ours, written from scratch: the halves, and the analysis' quarters (which it left in GENERAL).
    for (VkImage image : { c.eyeHalf, c.upHalf, c.hud->EyeQuarter(), c.hud->UpQuarter() }) {
        ImageBarrier(c, cb, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                     transfer | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, transfer);
    }
    const int32_t hw = int32_t(upWidth / 2), hh = int32_t(upHeight / 2);
    for (int e = 0; e < 2; e++) {
        Blit(c, cb, eyes[e]->image, rect[e][0], rect[e][1], rect[e][2], rect[e][3], c.eyeHalf, e * hw / 2, 0, (e + 1) * hw / 2, hh);
    }
    Blit(c, cb, up, 0, 0, int32_t(upWidth), int32_t(upHeight), c.upHalf, 0, 0, hw, hh);
    if (upWas != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
        ImageBarrier(c, cb, up, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, upWas, VK_ACCESS_TRANSFER_READ_BIT,
                     VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, transfer, all);
    }
    for (VkImage image : { c.eyeHalf, c.upHalf }) {
        ImageBarrier(c, cb, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_ACCESS_TRANSFER_READ_BIT, transfer, transfer);
    }
    const int32_t qw = int32_t(c.width), qh = int32_t(c.height);
    Blit(c, cb, c.eyeHalf, 0, 0, hw, hh, c.hud->EyeQuarter(), 0, 0, qw, qh);
    Blit(c, cb, c.upHalf, 0, 0, hw, hh, c.hud->UpQuarter(), 0, 0, qw, qh);
    // The analysis, against the frame before when that one was analysed too.
    const bool withTiles = c.lastFrame != 0 && c.lastFrame + 1 == submit;
    c.hud->Record(cb, free, withTiles);
    c.f.end(cb);
    VkSubmitInfo submitInfo = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cb;
    if (c.f.submit(c.queue, 1, &submitInfo, s.fence) != VK_SUCCESS) {
        SayOnce("a frame's analysis could not be submitted");
        return;
    }
    c.lastFrame = submit;
    s.state = 1;
    s.frame = submit;
    s.qpc = qpc.QuadPart;
    s.withTiles = withTiles;
    c.frames++;
    g_submitted.notify_one();
    if (c.frames == 1 || c.frames % 2000 == 0) {
        Log("HUD capture: %llu frames analysed, %llu skipped (all in flight), %llu without DLSS\n", (unsigned long long)c.frames,
            (unsigned long long)c.skipped, (unsigned long long)g_withoutDlss);
    }
}

} // namespace fov

#else

namespace fov {
void HudSubmit(vr::EVREye, const vr::Texture_t*, const vr::VRTextureBounds_t*) {
}
} // namespace fov

#endif
