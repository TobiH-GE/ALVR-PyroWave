// The second step of looking for a game's depth and motion vectors (foveation_guides.cpp), only
// in the look-only mode (the file alvr_guides_probe in the temp directory): a game that upscales
// through NVIDIA Streamline (sl.interposer.dll, No Man's Sky) tells it every frame which of its
// textures hold depth and motion vectors (slSetTag / slSetTagForFrame), with which camera
// (slSetConstants), and when to upscale (slEvaluateFeature). These four are hooked to READ what
// the game passes; every call goes on to Streamline unchanged. What is found goes to
// alvr_foveation.log in lines starting with "Guides:", each distinct thing once.
//
// Streamline's structures are read by their layout in SDK 2.x as remembered, not from its
// headers (they are not in this repository), so the first of each kind is also written raw, to
// tell from the log whether the layout assumed here is the game's. All reads are guarded: a
// wrong assumption gives odd numbers in the log, not a crash.

#include "foveation_internal.h"

#ifdef _WIN64

#include "MinHook.h"
#include "vulkan/vulkan.h"
#include "../cpp/alvr_server/GameMotionShared.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>

namespace fov {
namespace {

// The third step, a recording for looking at offline: when the file alvr_guides_record_now
// appears in the temp directory, the next kRecordFrames upscales of a Vulkan game have their
// depth, motion vectors and color (before upscaling) copied out, by commands added to the game's
// own command buffer right before Streamline's, and written to alvr_guides_record\ in the temp
// directory with the camera of each. For that the game's Vulkan device is noted when it is made
// (vkCreateDevice is passed on unchanged). The copies take memory in the game while they wait
// (three buffers a frame, 62 MB each at 6240x2496) and are freed once written.
const int kRecordFrames = 4;

// sl::BaseStructure: next, the structure's GUID, its version.
struct SlBase {
    void* next;
    uint8_t type[16];
    uint64_t version;
};
// sl::Resource.
struct SlResource {
    SlBase base;
    char kind; // 0 a 2D texture
    void* native; // VkImage, ID3D12Resource*, ID3D11Resource*
    void* memory;
    void* view;
    uint32_t state; // VkImageLayout, D3D12_RESOURCE_STATES
    uint32_t width;
    uint32_t height;
    uint32_t nativeFormat; // VkFormat, DXGI_FORMAT
    uint32_t mipLevels;
    uint32_t arrayLayers;
    uint64_t gpuVirtualAddress;
    uint32_t flags;
    uint32_t usage;
    uint32_t reserved;
};
// sl::ResourceTag.
struct SlTag {
    SlBase base;
    void* resource;
    uint32_t type; // sl::BufferType
    uint32_t lifecycle;
    uint32_t top, left, width, height; // sl::Extent
};
// sl::ViewportHandle.
struct SlViewport {
    SlBase base;
    uint32_t value;
};
// sl::Constants: five 4x4 matrices, then (offsets in bytes from the structure's start)
const size_t kConstantsBytes = 464;
const size_t kJitter = 352, kMvecScale = 360, kNear = 424, kFar = 428, kFov = 432, kAspect = 436, kFlags = 444;

using SetTagFn = int (*)(const void* viewport, const void* tags, uint32_t count, void* commandBuffer);
using SetTagForFrameFn = int (*)(const void* frame, const void* viewport, const void* tags, uint32_t count, void* commandBuffer);
using SetConstantsFn = int (*)(const void* constants, const void* frame, const void* viewport);
using EvaluateFn = int (*)(uint32_t feature, const void* frame, const void** inputs, uint32_t count, void* commandBuffer);

SetTagFn g_setTag = nullptr;
SetTagForFrameFn g_setTagForFrame = nullptr;
SetConstantsFn g_setConstants = nullptr;
EvaluateFn g_evaluate = nullptr;

std::mutex g_slMutex;
std::set<std::string> g_slReported;
std::atomic<uint32_t> g_tagCalls { 0 }, g_constantCalls { 0 }, g_evaluations { 0 };
bool g_hooksTried = false;
int g_summaries = 0;

// Under g_slMutex: the textures last named as depth (0), motion vectors (1), color to upscale
// (2 here, Streamline's type 3) and type 53 (3 here: No Man's Sky tags it, 5376x2144, its role
// unknown; recorded to find out), the upscaled output (4, Streamline's type 4: the picture before
// the HUD is drawn, for the HUD capture, foveation_hud_capture.cpp), and the camera last set.
struct Seen {
    uint64_t image = 0;
    uint32_t layout = 0, width = 0, height = 0, format = 0;
};
const int kSeen = 5;
Seen g_seen[kSeen];
uint8_t g_lastConstants[kConstantsBytes] = {};

// The game's Vulkan device (the last one made).
using CreateDeviceFn = VkResult(VKAPI_CALL*)(VkPhysicalDevice, const VkDeviceCreateInfo*, const VkAllocationCallbacks*, VkDevice*);
CreateDeviceFn g_vkCreateDevice = nullptr;
std::atomic<VkDevice> g_device { VK_NULL_HANDLE };
std::atomic<VkPhysicalDevice> g_physicalDevice { VK_NULL_HANDLE };
bool g_vulkanTried = false;

// The recording: on the game's render thread (Hook_Evaluate) until the last frame is copied,
// then on the thread that writes the files.
struct Recording {
    bool ready = false;
    int next = 0;
    VkDevice device = VK_NULL_HANDLE;
    Seen seen[kSeen];
    VkBuffer buffers[kRecordFrames][kSeen] = {};
    VkDeviceMemory memory[kRecordFrames][kSeen] = {};
    void* mapped[kRecordFrames][kSeen] = {};
    uint8_t constants[kRecordFrames][kConstantsBytes] = {};
    PFN_vkCmdPipelineBarrier barrier = nullptr;
    PFN_vkCmdCopyImageToBuffer copy = nullptr;
    PFN_vkUnmapMemory unmap = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
    PFN_vkDestroyBuffer destroyBuffer = nullptr;
};
Recording g_recording;
std::atomic<bool> g_recordWanted { false };
// DLSS calls so far (the frame number the cells and the recording go by).
std::atomic<uint64_t> g_upscales { 0 };
// The recording's frames, to write the cells published for them next to it.
std::atomic<uint64_t> g_recordFirstFrame { 0 };

// --- The game's motion vectors as cells, for the streamer (GameMotionShared.h) ---
//
// Per DLSS call, in the game's command buffer ahead of Streamline's: the motion vector texture is
// halved four times by linear blits (each the exact mean of 2x2 texels), giving the mean of every
// 16x16 render pixels, and the result is copied to memory this process reads, with the frame's
// number written behind it. The DLL's own thread (GuidesLoop) sees the number once the GPU is
// done, adds the change of the camera jitter and publishes the cells. Offline the mean was 0.4-4 %
// worse than the median of each cell (guides_cells.py), which would need a compute shader.
const uint32_t kCellPixels = 16;
const int kHalvings = 4; // 2^4 = kCellPixels
const int kReadSlots = 4;
const VkDeviceSize kReadHeader = 256;

struct Cells {
    bool tried = false, ok = false;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0, sourceFormat = 0;
    VkFormat levelFormat = VK_FORMAT_UNDEFINED; // R32G32 float if blits filter it, else R16G16
    VkImage levels[kHalvings] = {};
    VkDeviceMemory levelMemory[kHalvings] = {};
    uint32_t levelWidth[kHalvings] = {}, levelHeight[kHalvings] = {};
    VkBuffer read[kReadSlots] = {};
    VkDeviceMemory readMemory[kReadSlots] = {};
    void* readMapped[kReadSlots] = {};
    // Per read slot: the frame waiting in it (0 none), its jitter, the jitter before, flags, time.
    std::atomic<uint64_t> pending[kReadSlots];
    float jitter[kReadSlots][2] = {}, jitterBefore[kReadSlots][2] = {};
    uint32_t flags[kReadSlots] = {};
    int64_t qpc[kReadSlots] = {};
    int next = 0;
    float lastJitter[2] = {};
    bool haveLastJitter = false;
    uint64_t skipped = 0, published = 0;
    PFN_vkCmdPipelineBarrier barrier = nullptr;
    PFN_vkCmdBlitImage blit = nullptr;
    PFN_vkCmdCopyImageToBuffer copy = nullptr;
    PFN_vkCmdFillBuffer fill = nullptr;
};
Cells g_cells;
AlvrGameMotionShared* g_motionShared = nullptr;

// Reads memory the game points at; false if it cannot be read.
bool SafeCopy(void* destination, const void* source, size_t bytes) {
    if (source == nullptr) {
        return false;
    }
    __try {
        memcpy(destination, source, bytes);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool Once(const std::string& key) {
    std::lock_guard<std::mutex> lock(g_slMutex);
    return g_slReported.insert(key).second;
}

std::string Hex(const void* data, size_t bytes) {
    std::string text;
    char part[4];
    for (size_t i = 0; i < bytes; i++) {
        snprintf(part, sizeof(part), "%02x", static_cast<const uint8_t*>(data)[i]);
        text += part;
        if (i % 8 == 7) {
            text += ' ';
        }
    }
    return text;
}

const char* BufferName(uint32_t type) {
    switch (type) {
    case 0: return "depth";
    case 1: return "motion vectors";
    case 2: return "color without HUD";
    case 3: return "color to upscale";
    case 4: return "upscaled color";
    case 23: return "UI color and alpha";
    default: return "other";
    }
}

uint32_t ViewportValue(const void* viewport) {
    SlViewport v = {};
    return SafeCopy(&v, viewport, sizeof(v)) ? v.value : 0xffffffffu;
}

void ReportTags(const void* viewport, const void* tags, uint32_t count) {
    g_tagCalls++;
    if (tags == nullptr || count == 0 || count > 64) {
        return;
    }
    const uint32_t view = ViewportValue(viewport);
    // The tags lie one after the other; each starts with the same GUID. If the second does not
    // start where this layout says, the layout is another one: said once, and only the first read.
    SlTag first = {};
    if (!SafeCopy(&first, tags, sizeof(first))) {
        return;
    }
    size_t stride = sizeof(SlTag);
    if (count > 1) {
        bool found = false;
        for (size_t candidate : { sizeof(SlTag), size_t(72), size_t(80), size_t(56), size_t(96), size_t(48) }) {
            uint8_t next[32] = {};
            if (SafeCopy(next, static_cast<const uint8_t*>(tags) + candidate, sizeof(next))
                && memcmp(next + 8, first.base.type, 16) == 0) {
                stride = candidate;
                found = true;
                break;
            }
        }
        if (!found) {
            if (Once("tag stride")) {
                Log("Guides: Streamline tags in an unknown layout (%u in the call), only the first is read\n", count);
            }
            count = 1;
        } else if (stride != sizeof(SlTag) && Once("tag stride " + std::to_string(stride))) {
            Log("Guides: Streamline tags are %zu bytes each, not the %zu assumed: the values below may be off\n", stride, sizeof(SlTag));
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        SlTag tag = {};
        if (!SafeCopy(&tag, static_cast<const uint8_t*>(tags) + i * stride, sizeof(tag))) {
            continue;
        }
        SlResource resource = {};
        const bool haveResource = SafeCopy(&resource, tag.resource, sizeof(resource));
        if (haveResource && (tag.type == 0 || tag.type == 1 || tag.type == 3 || tag.type == 4 || tag.type == 53)) {
            std::lock_guard<std::mutex> lock(g_slMutex);
            Seen& seen = g_seen[tag.type == 3 ? 2 : tag.type == 53 ? 3 : tag.type];
            seen.image = uint64_t(uintptr_t(resource.native));
            seen.layout = resource.state;
            seen.width = resource.width;
            seen.height = resource.height;
            seen.format = resource.nativeFormat;
        }
        char key[200];
        snprintf(key, sizeof(key), "tag %u %u %u %u %u %u %u %u %u %u", view, tag.type, tag.width, tag.height, tag.left, tag.top,
                 resource.width, resource.height, resource.nativeFormat, tag.lifecycle);
        if (Once(key)) {
            Log("Guides: Streamline buffer for view %u: %s (type %u), area %ux%u at %u,%u, life cycle %u; texture %ux%u, format %u, "
                "state %u, %u layers, kind %d\n",
                view, BufferName(tag.type), tag.type, tag.width, tag.height, tag.left, tag.top, tag.lifecycle, resource.width,
                resource.height, resource.nativeFormat, resource.state, resource.arrayLayers, int(resource.kind));
        }
        if (Once("raw tag " + std::to_string(tag.type))) {
            Log("Guides: raw, type %u: tag %s\n", tag.type, Hex(&tag, sizeof(tag)).c_str());
            if (haveResource) {
                Log("Guides: raw, type %u: texture %s\n", tag.type, Hex(&resource, sizeof(resource)).c_str());
            }
        }
    }
}

void ReportConstants(const void* constants, const void* viewport) {
    g_constantCalls++;
    uint8_t raw[kConstantsBytes] = {};
    if (!SafeCopy(raw, constants, sizeof(raw))) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_slMutex);
        memcpy(g_lastConstants, raw, sizeof(raw));
    }
    const uint32_t view = ViewportValue(viewport);
    auto f = [&](size_t offset) {
        float value;
        memcpy(&value, raw + offset, sizeof(value));
        return value;
    };
    // Rounded, so that the jitter (new every frame) and a turning camera do not make every frame
    // a new finding.
    char key[200];
    snprintf(key, sizeof(key), "constants %u %.3f %.3f %.3g %.3g %.2f %02x%02x%02x%02x%02x%02x%02x", view, f(kMvecScale),
             f(kMvecScale + 4), f(kNear), f(kFar), f(kFov), raw[kFlags], raw[kFlags + 1], raw[kFlags + 2], raw[kFlags + 3],
             raw[kFlags + 4], raw[kFlags + 5], raw[kFlags + 6]);
    if (Once(key)) {
        Log("Guides: Streamline camera for view %u: motion vector scale %.5f x %.5f, jitter now %.3f, %.3f, near %g, far %g, "
            "field of view %.3f, aspect %.3f; depth inverted %d, camera motion in the vectors %d, 3D vectors %d, reset %d, "
            "orthographic %d, vectors dilated %d, vectors jittered %d\n",
            view, f(kMvecScale), f(kMvecScale + 4), f(kJitter), f(kJitter + 4), f(kNear), f(kFar), f(kFov), f(kAspect),
            int(raw[kFlags]), int(raw[kFlags + 1]), int(raw[kFlags + 2]), int(raw[kFlags + 3]), int(raw[kFlags + 4]),
            int(raw[kFlags + 5]), int(raw[kFlags + 6]));
    }
    if (Once("raw constants " + std::to_string(view))) {
        // All of it as floats, 16 a line (the matrices first: view to clip, clip to view, clip to
        // lens clip, clip to previous clip, previous clip to clip), then the bytes of the flags.
        for (size_t line = 0; line * 64 < kConstantsBytes - 32; line++) {
            std::string text;
            for (size_t i = 0; i < 16 && 32 + line * 64 + i * 4 + 4 <= kConstantsBytes; i++) {
                char part[24];
                snprintf(part, sizeof(part), "%.6g ", f(32 + line * 64 + i * 4));
                text += part;
            }
            Log("Guides: raw, camera of view %u, floats from byte %zu: %s\n", view, 32 + line * 64, text.c_str());
        }
        Log("Guides: raw, camera of view %u, header %s, bytes from %zu: %s\n", view, Hex(raw, 32).c_str(), kFlags,
            Hex(raw + kFlags, kConstantsBytes - kFlags).c_str());
    }
}

void ReportEvaluate(uint32_t feature, const void** inputs, uint32_t count) {
    g_evaluations++;
    std::string kinds;
    uint32_t view = 0xffffffffu;
    for (uint32_t i = 0; i < count && i < 8 && inputs != nullptr; i++) {
        const void* input = nullptr;
        SlViewport head = {};
        if (SafeCopy(&input, inputs + i, sizeof(input)) && SafeCopy(&head, input, sizeof(head))) {
            kinds += Hex(head.base.type, 16) + "| ";
            if (i == 0) {
                view = head.value;
            }
        }
    }
    char key[64];
    snprintf(key, sizeof(key), "evaluate %u %u %u", feature, count, view);
    if (Once(key)) {
        Log("Guides: Streamline runs feature %u (0 is DLSS) with %u inputs, the first naming view %u; input kinds %s\n", feature,
            count, view, kinds.c_str());
    }
}

VkResult VKAPI_CALL Hook_VkCreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* info,
                                        const VkAllocationCallbacks* allocator, VkDevice* device) {
    const VkResult result = g_vkCreateDevice(physical, info, allocator, device);
    if (result == VK_SUCCESS && device != nullptr) {
        g_physicalDevice = physical;
        g_device = *device;
        Log("Guides: the game made a Vulkan device (noted for a recording)\n");
    }
    return result;
}

bool DepthFormat(uint32_t format, bool& stencil) {
    stencil = format == VK_FORMAT_D16_UNORM_S8_UINT || format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_D32_SFLOAT_S8_UINT;
    return stencil || format == VK_FORMAT_D16_UNORM || format == VK_FORMAT_X8_D24_UNORM_PACK32 || format == VK_FORMAT_D32_SFLOAT;
}

void FreeRecording() {
    Recording& r = g_recording;
    for (int frame = 0; frame < kRecordFrames; frame++) {
        for (int k = 0; k < kSeen; k++) {
            if (r.mapped[frame][k] != nullptr) {
                r.unmap(r.device, r.memory[frame][k]);
            }
            if (r.buffers[frame][k] != VK_NULL_HANDLE) {
                r.destroyBuffer(r.device, r.buffers[frame][k], nullptr);
            }
            if (r.memory[frame][k] != VK_NULL_HANDLE) {
                r.freeMemory(r.device, r.memory[frame][k], nullptr);
            }
            r.mapped[frame][k] = nullptr;
            r.buffers[frame][k] = VK_NULL_HANDLE;
            r.memory[frame][k] = VK_NULL_HANDLE;
        }
    }
    r.ready = false;
    r.next = 0;
}

// The buffers the textures are copied to, in memory this process can read.
bool MakeRecording(const Seen seen[kSeen]) {
    Recording& r = g_recording;
    const VkDevice device = g_device.load();
    const HMODULE vulkan = GetModuleHandleW(L"vulkan-1.dll");
    if (device == VK_NULL_HANDLE || vulkan == nullptr) {
        Log("Guides: no recording, the game's Vulkan device was made before it could be noted (start the game anew)\n");
        return false;
    }
    const auto getProc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetProcAddress(vulkan, "vkGetDeviceProcAddr"));
    const auto getMemoryProperties
        = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(GetProcAddress(vulkan, "vkGetPhysicalDeviceMemoryProperties"));
    if (getProc == nullptr || getMemoryProperties == nullptr) {
        return false;
    }
    const auto createBuffer = reinterpret_cast<PFN_vkCreateBuffer>(getProc(device, "vkCreateBuffer"));
    const auto requirements = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(getProc(device, "vkGetBufferMemoryRequirements"));
    const auto allocate = reinterpret_cast<PFN_vkAllocateMemory>(getProc(device, "vkAllocateMemory"));
    const auto bind = reinterpret_cast<PFN_vkBindBufferMemory>(getProc(device, "vkBindBufferMemory"));
    const auto map = reinterpret_cast<PFN_vkMapMemory>(getProc(device, "vkMapMemory"));
    r.unmap = reinterpret_cast<PFN_vkUnmapMemory>(getProc(device, "vkUnmapMemory"));
    r.freeMemory = reinterpret_cast<PFN_vkFreeMemory>(getProc(device, "vkFreeMemory"));
    r.destroyBuffer = reinterpret_cast<PFN_vkDestroyBuffer>(getProc(device, "vkDestroyBuffer"));
    r.barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(getProc(device, "vkCmdPipelineBarrier"));
    r.copy = reinterpret_cast<PFN_vkCmdCopyImageToBuffer>(getProc(device, "vkCmdCopyImageToBuffer"));
    if (!createBuffer || !requirements || !allocate || !bind || !map || !r.unmap || !r.freeMemory || !r.destroyBuffer || !r.barrier
        || !r.copy) {
        Log("Guides: no recording, the Vulkan device lacks functions\n");
        return false;
    }
    r.device = device;
    VkPhysicalDeviceMemoryProperties memory = {};
    getMemoryProperties(g_physicalDevice.load(), &memory);
    for (int frame = 0; frame < kRecordFrames; frame++) {
        for (int k = 0; k < kSeen; k++) {
            if (seen[k].width == 0) {
                continue;
            }
            VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
            info.size = VkDeviceSize(seen[k].width) * seen[k].height * 4;
            info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            bool ok = createBuffer(device, &info, nullptr, &r.buffers[frame][k]) == VK_SUCCESS;
            if (ok) {
                VkMemoryRequirements needed = {};
                requirements(device, r.buffers[frame][k], &needed);
                // Memory the CPU reads fast (cached) if there is such a type, else any it can map.
                uint32_t type = UINT32_MAX;
                for (int pass = 0; pass < 2 && type == UINT32_MAX; pass++) {
                    const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                        | (pass == 0 ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0);
                    for (uint32_t i = 0; i < memory.memoryTypeCount; i++) {
                        if ((needed.memoryTypeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & wanted) == wanted) {
                            type = i;
                            break;
                        }
                    }
                }
                VkMemoryAllocateInfo allocation = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
                allocation.allocationSize = needed.size;
                allocation.memoryTypeIndex = type;
                ok = type != UINT32_MAX && allocate(device, &allocation, nullptr, &r.memory[frame][k]) == VK_SUCCESS
                    && bind(device, r.buffers[frame][k], r.memory[frame][k], 0) == VK_SUCCESS
                    && map(device, r.memory[frame][k], 0, VK_WHOLE_SIZE, 0, &r.mapped[frame][k]) == VK_SUCCESS;
            }
            if (!ok) {
                Log("Guides: no recording, cannot make its buffers (%d of %d made)\n", frame * 3 + k, kRecordFrames * 3);
                FreeRecording();
                return false;
            }
        }
    }
    for (int k = 0; k < kSeen; k++) {
        r.seen[k] = seen[k];
    }
    r.ready = true;
    r.next = 0;
    return true;
}

// After the last frame's copy was recorded: waits for the GPU to have done them, writes the
// files and frees the buffers.
void WriteRecording() {
    Sleep(2000);
    Recording& r = g_recording;
    const std::string folder = TempDir() + "alvr_guides_record\\";
    CreateDirectoryA(folder.c_str(), nullptr);
    static const char* const names[kSeen] = { "depth", "motion", "color", "type53" };
    std::string info;
    char line[256];
    for (int k = 0; k < kSeen; k++) {
        snprintf(line, sizeof(line), "%s %u %u format %u layout %u\n", names[k], r.seen[k].width, r.seen[k].height, r.seen[k].format,
                 r.seen[k].layout);
        info += line;
    }
    size_t written = 0;
    for (int frame = 0; frame < kRecordFrames; frame++) {
        for (int k = 0; k < kSeen; k++) {
            if (r.mapped[frame][k] == nullptr) {
                continue;
            }
            snprintf(line, sizeof(line), "%02d_%s.bin", frame, names[k]);
            FILE* file = nullptr;
            if (fopen_s(&file, (folder + line).c_str(), "wb") == 0 && file != nullptr) {
                written += fwrite(r.mapped[frame][k], 1, size_t(r.seen[k].width) * r.seen[k].height * 4, file);
                fclose(file);
            }
        }
        info += "constants " + std::to_string(frame) + " " + Hex(r.constants[frame], kConstantsBytes) + "\n";
    }
    FILE* file = nullptr;
    if (fopen_s(&file, (folder + "info.txt").c_str(), "wb") == 0 && file != nullptr) {
        fwrite(info.data(), 1, info.size(), file);
        fclose(file);
    }
    Log("Guides: recording written, %d frames, %zu MB in %s\n", kRecordFrames, written >> 20, folder.c_str());
    FreeRecording();
}

// One frame of the recording: the three textures copied by commands in the game's own command
// buffer, ahead of Streamline's. Each texture goes back to the layout the game named for it.
void RecordFrame(VkCommandBuffer commandBuffer) {
    Recording& r = g_recording;
    Seen seen[kSeen];
    uint8_t constants[kConstantsBytes];
    {
        std::lock_guard<std::mutex> lock(g_slMutex);
        for (int k = 0; k < kSeen; k++) {
            seen[k] = g_seen[k];
        }
        memcpy(constants, g_lastConstants, sizeof(constants));
    }
    bool stencil = false;
    // The fourth only if it is there and in a layout it can be copied from.
    if (seen[3].image == 0 || seen[3].width == 0 || seen[3].layout == VK_IMAGE_LAYOUT_UNDEFINED
        || seen[3].layout > VK_IMAGE_LAYOUT_PREINITIALIZED || DepthFormat(seen[3].format, stencil)) {
        seen[3] = Seen();
    }
    for (int k = 0; k < 3; k++) {
        const bool depth = DepthFormat(seen[k].format, stencil);
        if (seen[k].image == 0 || seen[k].width == 0 || seen[k].height == 0 || seen[k].layout > VK_IMAGE_LAYOUT_PREINITIALIZED
            || seen[k].layout == VK_IMAGE_LAYOUT_UNDEFINED || depth != (k == 0)) {
            Log("Guides: no recording, texture %d is not as expected (%ux%u, format %u, layout %u)\n", k, seen[k].width,
                seen[k].height, seen[k].format, seen[k].layout);
            g_recordWanted = false;
            return;
        }
    }
    if (!r.ready && !MakeRecording(seen)) {
        g_recordWanted = false;
        return;
    }
    for (int k = 0; k < kSeen; k++) {
        if (k == 3 && (r.seen[3].width == 0 || seen[3].width == 0)) {
            seen[3] = Seen();
            continue;
        }
        if (seen[k].width != r.seen[k].width || seen[k].height != r.seen[k].height || seen[k].format != r.seen[k].format) {
            Log("Guides: recording stopped, the textures changed size\n");
            g_recordWanted = false;
            return;
        }
    }
    for (int k = 0; k < kSeen; k++) {
        if (seen[k].width == 0) {
            continue;
        }
        DepthFormat(seen[k].format, stencil);
        const VkImage image = VkImage(seen[k].image);
        VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.oldLayout = VkImageLayout(seen[k].layout);
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange.aspectMask
            = k == 0 ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT | (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)) : VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.layerCount = 1;
        r.barrier(commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        VkBufferImageCopy region = {};
        region.imageSubresource.aspectMask = k == 0 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.layerCount = 1;
        region.imageExtent = { seen[k].width, seen[k].height, 1 };
        r.copy(commandBuffer, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.buffers[r.next][k], 1, &region);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.newLayout = VkImageLayout(seen[k].layout);
        r.barrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }
    memcpy(r.constants[r.next], constants, sizeof(constants));
    if (++r.next == kRecordFrames) {
        g_recordWanted = false;
        Log("Guides: %d frames copied, writing them\n", kRecordFrames);
        std::thread(WriteRecording).detach();
    }
}

// The shared memory the streamer reads (made by whichever side comes first).
bool OpenMotionShared() {
    if (g_motionShared != nullptr) {
        return true;
    }
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(AlvrGameMotionShared),
                                        ALVR_GAME_MOTION_MAPPING_NAME);
    if (mapping == nullptr) {
        Log("Guides: cannot make the shared memory for the motion vectors (%lu)\n", GetLastError());
        return false;
    }
    g_motionShared = static_cast<AlvrGameMotionShared*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(AlvrGameMotionShared)));
    if (g_motionShared == nullptr) {
        CloseHandle(mapping);
        return false;
    }
    g_motionShared->magic = ALVR_GAME_MOTION_MAGIC;
    g_motionShared->version = ALVR_GAME_MOTION_VERSION;
    return true;
}

// The halving images and the read slots, for motion vectors of this size and format.
bool MakeCells(const Seen& motion) {
    Cells& c = g_cells;
    c.tried = true;
    const VkDevice device = g_device.load();
    const HMODULE vulkan = GetModuleHandleW(L"vulkan-1.dll");
    if (device == VK_NULL_HANDLE || vulkan == nullptr || !OpenMotionShared()) {
        return false;
    }
    const auto getProc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetProcAddress(vulkan, "vkGetDeviceProcAddr"));
    const auto formatProperties
        = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(GetProcAddress(vulkan, "vkGetPhysicalDeviceFormatProperties"));
    const auto getMemoryProperties
        = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(GetProcAddress(vulkan, "vkGetPhysicalDeviceMemoryProperties"));
    if (getProc == nullptr || formatProperties == nullptr || getMemoryProperties == nullptr) {
        return false;
    }
    const auto createImage = reinterpret_cast<PFN_vkCreateImage>(getProc(device, "vkCreateImage"));
    const auto imageRequirements = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(getProc(device, "vkGetImageMemoryRequirements"));
    const auto bindImage = reinterpret_cast<PFN_vkBindImageMemory>(getProc(device, "vkBindImageMemory"));
    const auto createBuffer = reinterpret_cast<PFN_vkCreateBuffer>(getProc(device, "vkCreateBuffer"));
    const auto bufferRequirements = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(getProc(device, "vkGetBufferMemoryRequirements"));
    const auto bindBuffer = reinterpret_cast<PFN_vkBindBufferMemory>(getProc(device, "vkBindBufferMemory"));
    const auto allocate = reinterpret_cast<PFN_vkAllocateMemory>(getProc(device, "vkAllocateMemory"));
    const auto map = reinterpret_cast<PFN_vkMapMemory>(getProc(device, "vkMapMemory"));
    c.barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(getProc(device, "vkCmdPipelineBarrier"));
    c.blit = reinterpret_cast<PFN_vkCmdBlitImage>(getProc(device, "vkCmdBlitImage"));
    c.copy = reinterpret_cast<PFN_vkCmdCopyImageToBuffer>(getProc(device, "vkCmdCopyImageToBuffer"));
    c.fill = reinterpret_cast<PFN_vkCmdFillBuffer>(getProc(device, "vkCmdFillBuffer"));
    if (!createImage || !imageRequirements || !bindImage || !createBuffer || !bufferRequirements || !bindBuffer || !allocate || !map
        || !c.barrier || !c.blit || !c.copy || !c.fill) {
        Log("Guides: no motion cells, the Vulkan device lacks functions\n");
        return false;
    }
    const VkPhysicalDevice physical = g_physicalDevice.load();
    VkFormatProperties source = {}, wide = {};
    formatProperties(physical, VkFormat(motion.format), &source);
    formatProperties(physical, VK_FORMAT_R32G32_SFLOAT, &wide);
    const VkFormatFeatureFlags blitLinear = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((source.optimalTilingFeatures & blitLinear) != blitLinear) {
        Log("Guides: no motion cells, the motion vectors' format %u cannot be blitted with filtering\n", motion.format);
        return false;
    }
    c.levelFormat = (wide.optimalTilingFeatures & (blitLinear | VK_FORMAT_FEATURE_BLIT_DST_BIT)) == (blitLinear | VK_FORMAT_FEATURE_BLIT_DST_BIT)
        ? VK_FORMAT_R32G32_SFLOAT
        : VK_FORMAT_R16G16_SFLOAT;
    VkPhysicalDeviceMemoryProperties memory = {};
    getMemoryProperties(physical, &memory);
    auto memoryType = [&](uint32_t bits, VkMemoryPropertyFlags wanted, VkMemoryPropertyFlags better) {
        for (int pass = 0; pass < 2; pass++) {
            const VkMemoryPropertyFlags flags = wanted | (pass == 0 ? better : 0);
            for (uint32_t i = 0; i < memory.memoryTypeCount; i++) {
                if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & flags) == flags) {
                    return i;
                }
            }
        }
        return UINT32_MAX;
    };
    c.device = device;
    c.width = motion.width;
    c.height = motion.height;
    c.sourceFormat = motion.format;
    uint32_t w = motion.width, h = motion.height;
    for (int k = 0; k < kHalvings; k++) {
        w = (w + 1) / 2;
        h = (h + 1) / 2;
        c.levelWidth[k] = w;
        c.levelHeight[k] = h;
        VkImageCreateInfo info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = c.levelFormat;
        info.extent = { w, h, 1 };
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (createImage(device, &info, nullptr, &c.levels[k]) != VK_SUCCESS) {
            return false;
        }
        VkMemoryRequirements needed = {};
        imageRequirements(device, c.levels[k], &needed);
        VkMemoryAllocateInfo allocation = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        allocation.allocationSize = needed.size;
        allocation.memoryTypeIndex = memoryType(needed.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        if (allocation.memoryTypeIndex == UINT32_MAX || allocate(device, &allocation, nullptr, &c.levelMemory[k]) != VK_SUCCESS
            || bindImage(device, c.levels[k], c.levelMemory[k], 0) != VK_SUCCESS) {
            return false;
        }
    }
    const VkDeviceSize texel = c.levelFormat == VK_FORMAT_R32G32_SFLOAT ? 8 : 4;
    for (int s = 0; s < kReadSlots; s++) {
        VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        info.size = kReadHeader + VkDeviceSize(w) * h * texel;
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (createBuffer(device, &info, nullptr, &c.read[s]) != VK_SUCCESS) {
            return false;
        }
        VkMemoryRequirements needed = {};
        bufferRequirements(device, c.read[s], &needed);
        VkMemoryAllocateInfo allocation = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        allocation.allocationSize = needed.size;
        allocation.memoryTypeIndex = memoryType(needed.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                                VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (allocation.memoryTypeIndex == UINT32_MAX || allocate(device, &allocation, nullptr, &c.readMemory[s]) != VK_SUCCESS
            || bindBuffer(device, c.read[s], c.readMemory[s], 0) != VK_SUCCESS
            || map(device, c.readMemory[s], 0, VK_WHOLE_SIZE, 0, &c.readMapped[s]) != VK_SUCCESS) {
            return false;
        }
        memset(c.readMapped[s], 0, size_t(kReadHeader));
        c.pending[s] = 0;
    }
    if (w * h > ALVR_GAME_MOTION_MAX_CELLS) {
        Log("Guides: no motion cells, %ux%u cells are more than the shared memory holds\n", w, h);
        return false;
    }
    Log("Guides: motion cells ready: %ux%u render pixels in %ux%u cells of %u, halved as %s\n", motion.width, motion.height, w, h,
        kCellPixels, c.levelFormat == VK_FORMAT_R32G32_SFLOAT ? "32 bit float" : "16 bit float");
    return true;
}

// One frame's cells, by commands in the game's command buffer ahead of Streamline's.
void RecordCells(VkCommandBuffer commandBuffer, uint64_t frame) {
    Cells& c = g_cells;
    Seen motion;
    uint8_t constants[kConstantsBytes];
    {
        std::lock_guard<std::mutex> lock(g_slMutex);
        motion = g_seen[1];
        memcpy(constants, g_lastConstants, sizeof(constants));
    }
    if (motion.image == 0 || motion.width == 0 || motion.layout == VK_IMAGE_LAYOUT_UNDEFINED || motion.layout > VK_IMAGE_LAYOUT_PREINITIALIZED) {
        return;
    }
    if (!c.tried) {
        c.ok = MakeCells(motion);
        if (!c.ok) {
            Log("Guides: no motion cells for this game\n");
        }
    }
    if (!c.ok) {
        return;
    }
    if (motion.width != c.width || motion.height != c.height || motion.format != c.sourceFormat) {
        Log("Guides: the motion vectors changed to %ux%u (format %u), no more cells (restart the game)\n", motion.width, motion.height,
            motion.format);
        c.ok = false;
        return;
    }
    const int slot = c.next;
    if (c.pending[slot].load() != 0) {
        // The GPU has not got through that slot yet: this frame goes without cells.
        c.skipped++;
        return;
    }
    float jitter[2];
    memcpy(jitter, constants + kJitter, sizeof(jitter));
    c.jitter[slot][0] = jitter[0];
    c.jitter[slot][1] = jitter[1];
    c.jitterBefore[slot][0] = c.haveLastJitter ? c.lastJitter[0] : jitter[0];
    c.jitterBefore[slot][1] = c.haveLastJitter ? c.lastJitter[1] : jitter[1];
    c.lastJitter[0] = jitter[0];
    c.lastJitter[1] = jitter[1];
    c.haveLastJitter = true;
    c.flags[slot] = constants[kFlags + 1] ? ALVR_GAME_MOTION_CAMERA_INCLUDED : 0;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    c.qpc[slot] = now.QuadPart;

    auto imageBarrier = [&](VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags srcAccess, VkAccessFlags dstAccess,
                            VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
        VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b.srcAccessMask = srcAccess;
        b.dstAccessMask = dstAccess;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        c.barrier(commandBuffer, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
    };
    const VkImage source = VkImage(motion.image);
    const VkImageLayout sourceLayout = VkImageLayout(motion.layout);
    imageBarrier(source, sourceLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImage from = source;
    uint32_t fromWidth = c.width, fromHeight = c.height;
    for (int k = 0; k < kHalvings; k++) {
        // Its content of the frame before is not needed; its last read (the copy) must be over.
        imageBarrier(c.levels[k], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                     VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageBlit region = {};
        region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.srcOffsets[1] = { int32_t(fromWidth), int32_t(fromHeight), 1 };
        region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.dstOffsets[1] = { int32_t(c.levelWidth[k]), int32_t(c.levelHeight[k]), 1 };
        c.blit(commandBuffer, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c.levels[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
               VK_FILTER_LINEAR);
        imageBarrier(c.levels[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        if (k == 0) {
            // The game's texture is read: back to where the game left it.
            imageBarrier(source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sourceLayout, 0, VK_ACCESS_MEMORY_READ_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        }
        from = c.levels[k];
        fromWidth = c.levelWidth[k];
        fromHeight = c.levelHeight[k];
    }
    VkBufferImageCopy region = {};
    region.bufferOffset = kReadHeader;
    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.imageExtent = { fromWidth, fromHeight, 1 };
    c.copy(commandBuffer, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c.read[slot], 1, &region);
    // The frame's number behind the cells: once the CPU sees it, the cells are there.
    VkMemoryBarrier written = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    written.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    written.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    c.barrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &written, 0, nullptr, 0, nullptr);
    c.pending[slot] = frame;
    c.fill(commandBuffer, c.read[slot], 0, 4, uint32_t(frame));
    written.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    c.barrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &written, 0, nullptr, 0, nullptr);
    c.next = (slot + 1) % kReadSlots;
}

float HalfToFloat(uint16_t h) {
    const uint32_t sign = uint32_t(h >> 15) << 31, exponent = (h >> 10) & 0x1f, mantissa = h & 0x3ff;
    uint32_t bits;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else {
            float value = float(mantissa) / 1024.0f / 16384.0f;
            return (h >> 15) ? -value : value;
        }
    } else if (exponent == 31) {
        bits = sign | 0x7f800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 112) << 23) | (mantissa << 13);
    }
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

// The DLL's thread: publishes every slot the GPU is through with. Also writes the cells of the
// frames a recording took, next to it, for checking them offline.
void PublishCells() {
    Cells& c = g_cells;
    if (!c.ok || g_motionShared == nullptr) {
        return;
    }
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    for (int s = 0; s < kReadSlots; s++) {
        const uint64_t frame = c.pending[s].load();
        if (frame == 0) {
            continue;
        }
        if (*static_cast<volatile const uint32_t*>(c.readMapped[s]) != uint32_t(frame)) {
            // A command buffer the game never submitted would keep the slot forever.
            if (now.QuadPart - c.qpc[s] > frequency.QuadPart) {
                c.pending[s] = 0;
                c.skipped++;
            }
            continue;
        }
        const uint32_t cellsX = c.levelWidth[kHalvings - 1], cellsY = c.levelHeight[kHalvings - 1];
        const float dx = c.jitterBefore[s][0] - c.jitter[s][0], dy = c.jitterBefore[s][1] - c.jitter[s][1];
        const uint32_t latest = g_motionShared->latest;
        const int target = latest == 0 ? 0 : int(latest % ALVR_GAME_MOTION_SLOTS);
        AlvrGameMotionSlot& out = g_motionShared->slots[target];
        out.sequence = out.sequence + 1; // odd: being written
        MemoryBarrier();
        out.flags = c.flags[s];
        out.frame = frame;
        out.qpc = c.qpc[s];
        out.submits = 0;
        out.processId = GetCurrentProcessId();
        out.renderWidth = c.width;
        out.renderHeight = c.height;
        out.cellPixels = kCellPixels;
        out.cellsX = cellsX;
        out.cellsY = cellsY;
        out.jitter[0] = c.jitter[s][0];
        out.jitter[1] = c.jitter[s][1];
        out.jitterBefore[0] = c.jitterBefore[s][0];
        out.jitterBefore[1] = c.jitterBefore[s][1];
        const uint8_t* data = static_cast<const uint8_t*>(c.readMapped[s]) + kReadHeader;
        const size_t cells = size_t(cellsX) * cellsY;
        if (c.levelFormat == VK_FORMAT_R32G32_SFLOAT) {
            const float* v = reinterpret_cast<const float*>(data);
            for (size_t i = 0; i < cells; i++) {
                out.vectors[2 * i] = v[2 * i] + dx;
                out.vectors[2 * i + 1] = v[2 * i + 1] + dy;
            }
        } else {
            const uint16_t* v = reinterpret_cast<const uint16_t*>(data);
            for (size_t i = 0; i < cells; i++) {
                out.vectors[2 * i] = HalfToFloat(v[2 * i]) + dx;
                out.vectors[2 * i + 1] = HalfToFloat(v[2 * i + 1]) + dy;
            }
        }
        MemoryBarrier();
        out.sequence = out.sequence + 1; // even: complete
        g_motionShared->latest = uint32_t(target + 1);
        c.published++;
        const uint64_t first = g_recordFirstFrame.load();
        if (first != 0 && frame >= first && frame < first + kRecordFrames) {
            const std::string folder = TempDir() + "alvr_guides_record\\";
            CreateDirectoryA(folder.c_str(), nullptr);
            char name[64];
            snprintf(name, sizeof(name), "%02d_cells.bin", int(frame - first));
            FILE* file = nullptr;
            if (fopen_s(&file, (folder + name).c_str(), "wb") == 0 && file != nullptr) {
                const uint32_t header[4] = { cellsX, cellsY, kCellPixels, uint32_t(frame) };
                fwrite(header, sizeof(header), 1, file);
                fwrite(out.vectors, sizeof(float), cells * 2, file);
                fclose(file);
            }
        }
        c.pending[s] = 0;
    }
}

int Hook_SetTag(const void* viewport, const void* tags, uint32_t count, void* commandBuffer) {
    ReportTags(viewport, tags, count);
    return g_setTag(viewport, tags, count, commandBuffer);
}

int Hook_SetTagForFrame(const void* frame, const void* viewport, const void* tags, uint32_t count, void* commandBuffer) {
    ReportTags(viewport, tags, count);
    return g_setTagForFrame(frame, viewport, tags, count, commandBuffer);
}

int Hook_SetConstants(const void* constants, const void* frame, const void* viewport) {
    ReportConstants(constants, viewport);
    return g_setConstants(constants, frame, viewport);
}

// DLSS calls so far in any mode (the HUD capture takes a frame only when DLSS ran for it).
std::atomic<uint64_t> g_dlssCalls { 0 };

int Hook_Evaluate(uint32_t feature, const void* frame, const void** inputs, uint32_t count, void* commandBuffer) {
    ReportEvaluate(feature, inputs, count);
    if (feature == 0) {
        g_dlssCalls++;
    }
    // DLSS of a Vulkan game (the device was noted, so the command buffer is Vulkan's).
    if (feature == 0 && commandBuffer != nullptr && g_device.load() != VK_NULL_HANDLE) {
        const uint64_t frame = ++g_upscales;
        if (g_recordWanted.load()) {
            if (g_recording.next == 0) {
                g_recordFirstFrame = frame;
            }
            RecordFrame(static_cast<VkCommandBuffer>(commandBuffer));
        }
        // The game's motion vectors as cells (parked with the streamer's use of them): only in the
        // look-only mode, not while the hooks run for the HUD capture.
        if (GuidesOnly()) {
            RecordCells(static_cast<VkCommandBuffer>(commandBuffer), frame);
        }
    }
    return g_evaluate(feature, frame, inputs, count, commandBuffer);
}

template <typename T>
bool HookExport(HMODULE module, const char* name, void* detour, T& original) {
    void* target = reinterpret_cast<void*>(GetProcAddress(module, name));
    if (target == nullptr) {
        Log("Guides: Streamline has no %s here\n", name);
        return false;
    }
    if (MH_CreateHook(target, detour, reinterpret_cast<void**>(&original)) != MH_OK || MH_EnableHook(target) != MH_OK) {
        Log("Guides: cannot read along at %s\n", name);
        original = nullptr;
        return false;
    }
    return true;
}

} // namespace

uint64_t GuidesDlssCalls() {
    return g_dlssCalls.load();
}

// The upscaled color last named to Streamline (its type 4), for the HUD capture: false when none was.
bool GuidesUpscaled(uint64_t& image, uint32_t& layout, uint32_t& width, uint32_t& height, uint32_t& format) {
    std::lock_guard<std::mutex> lock(g_slMutex);
    const Seen& seen = g_seen[4];
    if (seen.image == 0 || seen.width == 0 || seen.height == 0) {
        return false;
    }
    image = seen.image;
    layout = seen.layout;
    width = seen.width;
    height = seen.height;
    format = seen.format;
    return true;
}

// From GuidesTick in the look-only mode, every five seconds, and from the HUD capture while the
// streamer wants it (the hooks then only note the textures).
void GuidesStreamlineTick() {
    if (!g_hooksTried) {
        const HMODULE streamline = GetModuleHandleA("sl.interposer.dll");
        if (streamline == nullptr) {
            return;
        }
        g_hooksTried = true;
        if (!InitMinHook()) {
            Log("Guides: MinHook does not initialize, Streamline's calls are not read\n");
            return;
        }
        int hooked = 0;
        hooked += HookExport(streamline, "slSetTag", &Hook_SetTag, g_setTag);
        hooked += HookExport(streamline, "slSetTagForFrame", &Hook_SetTagForFrame, g_setTagForFrame);
        hooked += HookExport(streamline, "slSetConstants", &Hook_SetConstants, g_setConstants);
        hooked += HookExport(streamline, "slEvaluateFeature", &Hook_Evaluate, g_evaluate);
        Log("Guides: reading along at %d of Streamline's calls (tags, camera, upscale); each goes on unchanged\n", hooked);
        return;
    }
    const uint32_t tags = g_tagCalls.exchange(0), constants = g_constantCalls.exchange(0), evaluations = g_evaluations.exchange(0);
    if (g_summaries < 6 && (tags || constants || evaluations || g_summaries == 0)) {
        g_summaries++;
        Log("Guides: Streamline in the last 5 s: %u calls naming buffers, %u with a camera, %u upscales; motion cells published %llu, skipped %llu so far\n",
            tags, constants, evaluations, (unsigned long long)g_cells.published, (unsigned long long)g_cells.skipped);
    }
}

namespace {

// --- The HUD experiment: Streamline's type 53 texture after the frame is drawn ---
//
// At the left eye's Submit (the game has drawn and handed over the frame, HUD included) the
// texture last tagged as type 53 is copied, by a command buffer of the DLL's own submitted to the
// queue the game names in its Submit, for four frames. Its layout then is not known: the one it
// was tagged in is assumed (the copy reads it from there and puts it back).
const int kHudFrames = 4;
struct HudCapture {
    bool ready = false, failed = false;
    int next = 0;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer commands[kHudFrames] = {};
    VkFence fences[kHudFrames] = {};
    VkBuffer buffers[kHudFrames] = {};
    VkDeviceMemory memory[kHudFrames] = {};
    void* mapped[kHudFrames] = {};
    Seen seen;
    uint32_t eyeWidth = 0, eyeHeight = 0, eyeFormat = 0;
    PFN_vkBeginCommandBuffer begin = nullptr;
    PFN_vkEndCommandBuffer end = nullptr;
    PFN_vkQueueSubmit submit = nullptr;
    PFN_vkWaitForFences wait = nullptr;
    PFN_vkCmdPipelineBarrier barrier = nullptr;
    PFN_vkCmdCopyImageToBuffer copy = nullptr;
    PFN_vkUnmapMemory unmap = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
    PFN_vkDestroyBuffer destroyBuffer = nullptr;
    PFN_vkDestroyFence destroyFence = nullptr;
    PFN_vkDestroyCommandPool destroyPool = nullptr;
};
HudCapture g_hud;
std::atomic<bool> g_hudWanted { false };

void FreeHud() {
    HudCapture& h = g_hud;
    for (int i = 0; i < kHudFrames; i++) {
        if (h.mapped[i] != nullptr) h.unmap(h.device, h.memory[i]);
        if (h.buffers[i] != VK_NULL_HANDLE) h.destroyBuffer(h.device, h.buffers[i], nullptr);
        if (h.memory[i] != VK_NULL_HANDLE) h.freeMemory(h.device, h.memory[i], nullptr);
        if (h.fences[i] != VK_NULL_HANDLE) h.destroyFence(h.device, h.fences[i], nullptr);
        h.mapped[i] = nullptr;
        h.buffers[i] = VK_NULL_HANDLE;
        h.memory[i] = VK_NULL_HANDLE;
        h.fences[i] = VK_NULL_HANDLE;
    }
    if (h.pool != VK_NULL_HANDLE) h.destroyPool(h.device, h.pool, nullptr);
    h.pool = VK_NULL_HANDLE;
    h.ready = false;
    h.next = 0;
}

bool MakeHud(const vr::VRVulkanTextureData_t& eyeData, const Seen& seen) {
    HudCapture& h = g_hud;
    const HMODULE vulkan = GetModuleHandleW(L"vulkan-1.dll");
    const VkDevice device = reinterpret_cast<VkDevice>(eyeData.m_pDevice);
    if (vulkan == nullptr || device == VK_NULL_HANDLE) {
        return false;
    }
    const auto getProc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetProcAddress(vulkan, "vkGetDeviceProcAddr"));
    const auto getMemoryProperties
        = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(GetProcAddress(vulkan, "vkGetPhysicalDeviceMemoryProperties"));
    const auto createPool = reinterpret_cast<PFN_vkCreateCommandPool>(getProc(device, "vkCreateCommandPool"));
    const auto allocateCommands = reinterpret_cast<PFN_vkAllocateCommandBuffers>(getProc(device, "vkAllocateCommandBuffers"));
    const auto createFence = reinterpret_cast<PFN_vkCreateFence>(getProc(device, "vkCreateFence"));
    const auto createBuffer = reinterpret_cast<PFN_vkCreateBuffer>(getProc(device, "vkCreateBuffer"));
    const auto requirements = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(getProc(device, "vkGetBufferMemoryRequirements"));
    const auto allocate = reinterpret_cast<PFN_vkAllocateMemory>(getProc(device, "vkAllocateMemory"));
    const auto bind = reinterpret_cast<PFN_vkBindBufferMemory>(getProc(device, "vkBindBufferMemory"));
    const auto map = reinterpret_cast<PFN_vkMapMemory>(getProc(device, "vkMapMemory"));
    h.begin = reinterpret_cast<PFN_vkBeginCommandBuffer>(getProc(device, "vkBeginCommandBuffer"));
    h.end = reinterpret_cast<PFN_vkEndCommandBuffer>(getProc(device, "vkEndCommandBuffer"));
    h.submit = reinterpret_cast<PFN_vkQueueSubmit>(getProc(device, "vkQueueSubmit"));
    h.wait = reinterpret_cast<PFN_vkWaitForFences>(getProc(device, "vkWaitForFences"));
    h.barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(getProc(device, "vkCmdPipelineBarrier"));
    h.copy = reinterpret_cast<PFN_vkCmdCopyImageToBuffer>(getProc(device, "vkCmdCopyImageToBuffer"));
    h.unmap = reinterpret_cast<PFN_vkUnmapMemory>(getProc(device, "vkUnmapMemory"));
    h.freeMemory = reinterpret_cast<PFN_vkFreeMemory>(getProc(device, "vkFreeMemory"));
    h.destroyBuffer = reinterpret_cast<PFN_vkDestroyBuffer>(getProc(device, "vkDestroyBuffer"));
    h.destroyFence = reinterpret_cast<PFN_vkDestroyFence>(getProc(device, "vkDestroyFence"));
    h.destroyPool = reinterpret_cast<PFN_vkDestroyCommandPool>(getProc(device, "vkDestroyCommandPool"));
    if (!getMemoryProperties || !createPool || !allocateCommands || !createFence || !createBuffer || !requirements || !allocate || !bind
        || !map || !h.begin || !h.end || !h.submit || !h.wait || !h.barrier || !h.copy || !h.unmap || !h.freeMemory
        || !h.destroyBuffer || !h.destroyFence || !h.destroyPool) {
        return false;
    }
    h.device = device;
    h.queue = reinterpret_cast<VkQueue>(eyeData.m_pQueue);
    VkCommandPoolCreateInfo poolInfo = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    poolInfo.queueFamilyIndex = eyeData.m_nQueueFamilyIndex;
    if (createPool(device, &poolInfo, nullptr, &h.pool) != VK_SUCCESS) {
        return false;
    }
    VkCommandBufferAllocateInfo commandInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    commandInfo.commandPool = h.pool;
    commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commandInfo.commandBufferCount = kHudFrames;
    if (allocateCommands(device, &commandInfo, h.commands) != VK_SUCCESS) {
        return false;
    }
    VkPhysicalDeviceMemoryProperties memory = {};
    getMemoryProperties(reinterpret_cast<VkPhysicalDevice>(eyeData.m_pPhysicalDevice), &memory);
    for (int i = 0; i < kHudFrames; i++) {
        VkFenceCreateInfo fenceInfo = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        info.size = VkDeviceSize(seen.width) * seen.height * 4;
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (createFence(device, &fenceInfo, nullptr, &h.fences[i]) != VK_SUCCESS || createBuffer(device, &info, nullptr, &h.buffers[i]) != VK_SUCCESS) {
            return false;
        }
        VkMemoryRequirements needed = {};
        requirements(device, h.buffers[i], &needed);
        uint32_t type = UINT32_MAX;
        const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (uint32_t k = 0; k < memory.memoryTypeCount && type == UINT32_MAX; k++) {
            if ((needed.memoryTypeBits & (1u << k)) && (memory.memoryTypes[k].propertyFlags & wanted) == wanted) {
                type = k;
            }
        }
        VkMemoryAllocateInfo allocation = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        allocation.allocationSize = needed.size;
        allocation.memoryTypeIndex = type;
        if (type == UINT32_MAX || allocate(device, &allocation, nullptr, &h.memory[i]) != VK_SUCCESS
            || bind(device, h.buffers[i], h.memory[i], 0) != VK_SUCCESS
            || map(device, h.memory[i], 0, VK_WHOLE_SIZE, 0, &h.mapped[i]) != VK_SUCCESS) {
            return false;
        }
    }
    h.seen = seen;
    h.ready = true;
    return true;
}

void WriteHud() {
    HudCapture& h = g_hud;
    h.wait(h.device, kHudFrames, h.fences, VK_TRUE, 2000000000ull);
    const std::string folder = TempDir() + "alvr_guides_hud\\";
    CreateDirectoryA(folder.c_str(), nullptr);
    char line[256];
    for (int i = 0; i < kHudFrames; i++) {
        snprintf(line, sizeof(line), "%02d_type53.bin", i);
        FILE* file = nullptr;
        if (fopen_s(&file, (folder + line).c_str(), "wb") == 0 && file != nullptr) {
            fwrite(h.mapped[i], 1, size_t(h.seen.width) * h.seen.height * 4, file);
            fclose(file);
        }
    }
    snprintf(line, sizeof(line), "type53 %u %u format %u layout %u\neye %u %u format %u\n", h.seen.width, h.seen.height,
             h.seen.format, h.seen.layout, h.eyeWidth, h.eyeHeight, h.eyeFormat);
    FILE* file = nullptr;
    if (fopen_s(&file, (folder + "info.txt").c_str(), "wb") == 0 && file != nullptr) {
        fputs(line, file);
        fclose(file);
    }
    Log("Guides: the HUD experiment's %d copies of type 53 written to %s\n", kHudFrames, folder.c_str());
    FreeHud();
}

} // namespace

void GuidesSubmit(vr::EVREye eye, const vr::Texture_t* texture) {
    if (eye != vr::Eye_Left || !g_hudWanted.load() || texture->eType != vr::TextureType_Vulkan) {
        return;
    }
    HudCapture& h = g_hud;
    const auto& eyeData = *static_cast<const vr::VRVulkanTextureData_t*>(texture->handle);
    Seen seen;
    {
        std::lock_guard<std::mutex> lock(g_slMutex);
        seen = g_seen[3];
    }
    if (seen.image == 0 || seen.width == 0 || seen.layout == VK_IMAGE_LAYOUT_UNDEFINED || seen.layout > VK_IMAGE_LAYOUT_PREINITIALIZED) {
        Log("Guides: HUD experiment: no type 53 texture tagged\n");
        g_hudWanted = false;
        return;
    }
    if (!h.ready) {
        h.eyeWidth = eyeData.m_nWidth;
        h.eyeHeight = eyeData.m_nHeight;
        h.eyeFormat = eyeData.m_nFormat;
        if (!MakeHud(eyeData, seen)) {
            Log("Guides: HUD experiment: cannot make its command buffers or buffers\n");
            g_hudWanted = false;
            FreeHud();
            return;
        }
    }
    const int i = h.next;
    VkCommandBufferBeginInfo beginInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    const VkCommandBuffer cb = h.commands[i];
    h.begin(cb, &beginInfo);
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.oldLayout = VkImageLayout(h.seen.layout);
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = VkImage(seen.image);
    b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    h.barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy region = {};
    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.imageExtent = { h.seen.width, h.seen.height, 1 };
    h.copy(cb, VkImage(seen.image), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, h.buffers[i], 1, &region);
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.newLayout = VkImageLayout(h.seen.layout);
    h.barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    h.end(cb);
    VkSubmitInfo submitInfo = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cb;
    if (h.submit(h.queue, 1, &submitInfo, h.fences[i]) != VK_SUCCESS) {
        Log("Guides: HUD experiment: the copy could not be submitted\n");
        g_hudWanted = false;
        return;
    }
    if (++h.next == kHudFrames) {
        g_hudWanted = false;
        Log("Guides: HUD experiment: %d frames copied at Submit, writing them\n", kHudFrames);
        std::thread(WriteHud).detach();
    }
}

// The look-only mode's thread, for as long as the game runs: every 2 ms a quick look whether
// Vulkan has been loaded (its vkCreateDevice is then read along, to note the device before the
// game makes it), twice a second whether a recording is asked for, every 5 s the rest.
void GuidesLoop() {
    ULONGLONG lastTrigger = 0;
    for (;;) {
        if (!g_vulkanTried) {
            const HMODULE vulkan = GetModuleHandleW(L"vulkan-1.dll");
            if (vulkan != nullptr) {
                g_vulkanTried = true;
                void* target = reinterpret_cast<void*>(GetProcAddress(vulkan, "vkCreateDevice"));
                if (target == nullptr || !InitMinHook()
                    || MH_CreateHook(target, reinterpret_cast<void*>(&Hook_VkCreateDevice), reinterpret_cast<void**>(&g_vkCreateDevice)) != MH_OK
                    || MH_EnableHook(target) != MH_OK) {
                    Log("Guides: cannot read along at vkCreateDevice, no recording in this game\n");
                } else {
                    Log("Guides: Vulkan is loaded, reading along at vkCreateDevice\n");
                }
            }
        }
        const ULONGLONG now = GetTickCount64();
        if (now - lastTrigger >= 500) {
            lastTrigger = now;
            if (!g_recordWanted.load() && !g_recording.ready && TakeTrigger("alvr_guides_record_now")) {
                Log("Guides: recording the next %d upscales\n", kRecordFrames);
                g_recordWanted = true;
            }
            if (!g_hudWanted.load() && !g_hud.ready && TakeTrigger("alvr_guides_hud_now")) {
                Log("Guides: HUD experiment: copying type 53 at the next %d Submits\n", kHudFrames);
                g_hudWanted = true;
            }
        }
        PublishCells();
        // Looks every five seconds by its own clock.
        GuidesTick();
        Sleep(2);
    }
}

} // namespace fov

#else

namespace fov {
// The 32 bit DLL: no game with Streamline there.
void GuidesStreamlineTick() {
}
bool GuidesUpscaled(uint64_t&, uint32_t&, uint32_t&, uint32_t&, uint32_t&) {
    return false;
}
uint64_t GuidesDlssCalls() {
    return 0;
}
void GuidesSubmit(vr::EVREye, const vr::Texture_t*) {
}
void GuidesLoop() {
    for (;;) {
        GuidesTick();
        Sleep(5000);
    }
}
} // namespace fov

#endif
