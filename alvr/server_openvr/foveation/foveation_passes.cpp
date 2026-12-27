// Look-only recorder of a Vulkan game's drawing order, see foveation_passes.h.
//
// Every command buffer keeps a list of what was recorded into it; vkQueueSubmit puts the lists in the
// order the GPU runs them. For two frames of a recording, the color images are also copied to memory
// after each render pass (a part around the middle of the left eye): every step on an image of the
// eyes' size, and the last state of each other image. A game is not changed by this beyond its images
// allowing copies and the time the copies take.

#define VK_NO_PROTOTYPES
#include "vulkan/vulkan.h"

#include "foveation_internal.h"
#include "foveation_passes.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <unordered_map>

#include "MinHook.h"

namespace fov {
namespace {

constexpr VkDeviceSize kPoolBytes = 1ull << 30;
constexpr uint32_t kCropWidth = 2600, kCropHeight = 2000;
constexpr int kMaxRecordings = 20;
constexpr ULONGLONG kEveryMs = 20000;

struct ImageI {
    uint32_t width, height, mips, layers, samples;
    VkFormat format;
    VkImageUsageFlags usage;
    uint32_t id;
};
struct ViewI {
    uint64_t image;
    uint32_t mip, layer;
};
struct AttachmentI {
    uint32_t index; // in the framebuffer
    VkImageLayout layout; // after the pass
    bool stored, cleared;
};
struct PassI {
    std::vector<AttachmentI> colors;
    bool depth = false;
    uint32_t subpasses = 1;
};
struct PipelineI {
    uint32_t id;
    std::string text;
};

std::mutex g_m; // the tables
std::unordered_map<uint64_t, ImageI> g_images;
std::unordered_map<uint64_t, ViewI> g_views;
std::unordered_map<uint64_t, PassI> g_passes;
std::unordered_map<uint64_t, std::vector<uint64_t>> g_framebuffers;
std::unordered_map<uint64_t, PipelineI> g_pipelines;
std::unordered_map<uint64_t, uint64_t> g_shaders;
uint32_t g_nextImage = 0, g_nextPipeline = 0;

struct Target {
    uint64_t image = 0;
    uint32_t mip = 0, layer = 0, width = 0, height = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool stored = true, cleared = false;
};
struct DrawGroup {
    uint64_t pipeline = 0;
    VkViewport viewport {};
    uint32_t draws = 0, indirect = 0;
    uint64_t vertices = 0;
};
struct Event {
    enum Kind { Pass, Text, Secondary } kind;
    std::string text;
    std::vector<Target> targets;
    bool depth = false;
    std::vector<DrawGroup> groups;
    std::vector<int> snapshots;
    VkCommandBuffer secondary = VK_NULL_HANDLE;
};
struct CmdLog {
    std::vector<Event> events;
    std::vector<DrawGroup> loose; // a secondary command buffer's draws inside the primary's pass
    uint64_t pipeline = 0;
    VkViewport viewport {};
    bool inPass = false;
};
std::mutex g_cmdMutex;
std::unordered_map<VkCommandBuffer, std::unique_ptr<CmdLog>> g_cmds;

// A command buffer is recorded by one thread at a time, so only finding it needs the lock.
CmdLog& Cmd(VkCommandBuffer cmd) {
    thread_local VkCommandBuffer last = VK_NULL_HANDLE;
    thread_local CmdLog* log = nullptr;
    if (cmd != last || log == nullptr) {
        std::lock_guard<std::mutex> lock(g_cmdMutex);
        auto& entry = g_cmds[cmd];
        if (!entry) {
            entry = std::make_unique<CmdLog>();
        }
        log = entry.get();
        last = cmd;
    }
    return *log;
}

// --- The device ---

VkDevice g_device = VK_NULL_HANDLE;
VkPhysicalDeviceMemoryProperties g_memory;
PFN_vkCreateBuffer p_createBuffer;
PFN_vkGetBufferMemoryRequirements p_bufferRequirements;
PFN_vkAllocateMemory p_allocateMemory;
PFN_vkBindBufferMemory p_bindBufferMemory;
PFN_vkMapMemory p_mapMemory;
PFN_vkCreateFence p_createFence;
PFN_vkResetFences p_resetFences;
PFN_vkWaitForFences p_waitForFences;
PFN_vkCmdPipelineBarrier p_barrier;
PFN_vkCmdCopyImageToBuffer p_copyImageToBuffer;

PFN_vkCreateShaderModule o_createShaderModule;
PFN_vkCreateRenderPass o_createRenderPass;
PFN_vkCreateRenderPass2 o_createRenderPass2, o_createRenderPass2Khr;
PFN_vkCmdEndRenderPass o_endRenderPass;
PFN_vkCmdEndRenderPass2 o_endRenderPass2, o_endRenderPass2Khr;
PFN_vkCmdEndRendering o_endRendering, o_endRenderingKhr;
PFN_vkCmdBindPipeline o_bindPipeline;
PFN_vkCmdSetViewport o_setViewport;
PFN_vkCmdDraw o_draw;
PFN_vkCmdDrawIndexed o_drawIndexed;
PFN_vkCmdDrawIndirect o_drawIndirect;
PFN_vkCmdDrawIndexedIndirect o_drawIndexedIndirect;
PFN_vkCmdDrawIndirectCount o_drawIndirectCount, o_drawIndirectCountKhr;
PFN_vkCmdDrawIndexedIndirectCount o_drawIndexedIndirectCount, o_drawIndexedIndirectCountKhr;
PFN_vkCmdExecuteCommands o_executeCommands;
PFN_vkCmdDispatch o_dispatch;
PFN_vkCmdDispatchIndirect o_dispatchIndirect;
PFN_vkCmdCopyImage o_copyImage;
PFN_vkCmdBlitImage o_blitImage;
PFN_vkCmdResolveImage o_resolveImage;
PFN_vkCmdCopyImage2 o_copyImage2, o_copyImage2Khr;
PFN_vkCmdBlitImage2 o_blitImage2, o_blitImage2Khr;
PFN_vkCmdResolveImage2 o_resolveImage2, o_resolveImage2Khr;
PFN_vkQueueSubmit o_queueSubmit;
PFN_vkQueueSubmit2 o_queueSubmit2, o_queueSubmit2Khr;

// --- A recording ---

struct Snapshot {
    uint64_t image;
    uint32_t imageId, mip, x, y, width, height, imageWidth, imageHeight, bytes;
    VkFormat format;
    VkDeviceSize offset;
    bool full;
};
std::mutex g_rec; // the recording below
std::atomic<bool> g_armed { false }, g_listing { false }, g_writing { false };
VkBuffer g_pool = VK_NULL_HANDLE;
uint8_t* g_poolData = nullptr;
VkDeviceSize g_poolUsed = 0;
std::vector<Snapshot> g_snapshots;
std::unordered_map<uint64_t, int> g_lastOf; // of images not of the eyes' size
uint32_t g_dropped = 0;
std::string g_list;
uint32_t g_fullWidth = 0, g_fullHeight = 0;
std::string g_folder;
VkFence g_fence = VK_NULL_HANDLE;

std::string Format(const char* format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    return text;
}

// Bytes per pixel of the color formats games draw into; 0: not copied.
uint32_t Bytes(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        return 4;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R16G16B16A16_UNORM:
        return 8;
    default:
        return 0;
    }
}

bool FullSize(uint32_t w, uint32_t h) {
    return g_fullHeight != 0 && h >= g_fullHeight * 95 / 100 && w >= g_fullWidth * 45 / 100;
}

// Copies the target's middle after a pass. In the game's command buffer, outside any pass.
int Snap(VkCommandBuffer cmd, const Target& t) {
    ImageI image;
    {
        std::lock_guard<std::mutex> lock(g_m);
        auto it = g_images.find(t.image);
        if (it == g_images.end()) {
            return -1;
        }
        image = it->second;
    }
    const uint32_t bytes = Bytes(image.format);
    if (bytes == 0 || image.samples != 1 || !t.stored || !(image.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || t.width < 512 || t.height < 256
        || t.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        return -1;
    }
    Snapshot s;
    int index;
    {
        std::lock_guard<std::mutex> lock(g_rec);
        if (!g_armed || g_pool == VK_NULL_HANDLE) {
            return -1;
        }
        const bool full = FullSize(t.width, t.height);
        // An image of both eyes: the left half.
        const float aspect = float(t.width) / t.height, eyes = float(g_fullWidth) / g_fullHeight;
        const bool both = eyes > 1.6f && aspect > eyes * 0.97f && aspect < eyes * 1.03f && t.width > kCropWidth;
        const uint32_t w = both ? t.width / 2 : t.width;
        const uint64_t key = t.image * 31 + t.mip * 7 + t.layer;
        auto last = g_lastOf.find(key);
        if (!full && last != g_lastOf.end()) {
            index = last->second;
            s = g_snapshots[index];
        } else {
            s.image = t.image;
            s.imageId = image.id;
            s.mip = t.mip;
            s.width = std::min(kCropWidth, w);
            s.height = std::min(kCropHeight, t.height);
            // Straight ahead is right of the middle in the left eye.
            s.x = uint32_t(std::clamp(int(w * (w > kCropWidth ? 0.6f : 0.5f)) - int(s.width / 2), 0, int(w - s.width)));
            s.y = uint32_t(std::clamp(int(t.height * (w > kCropWidth ? 0.54f : 0.5f)) - int(s.height / 2), 0, int(t.height - s.height)));
            s.imageWidth = t.width;
            s.imageHeight = t.height;
            s.bytes = bytes;
            s.format = image.format;
            s.offset = g_poolUsed;
            s.full = full;
            const VkDeviceSize size = VkDeviceSize(s.width) * s.height * bytes;
            if (g_poolUsed + size > kPoolBytes) {
                g_dropped++;
                return -1;
            }
            g_poolUsed += size;
            index = int(g_snapshots.size());
            g_snapshots.push_back(s);
            if (!full) {
                g_lastOf[key] = index;
            }
        }
    }
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.oldLayout = t.layout;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = (VkImage)t.image;
    b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, t.mip, 1, t.layer, 1 };
    // (The buffer: an earlier copy to the same place comes first.)
    VkMemoryBarrier buffer = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT };
    p_barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &buffer, 0, nullptr, 1, &b);
    VkBufferImageCopy region = {};
    region.bufferOffset = s.offset;
    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, t.mip, t.layer, 1 };
    region.imageOffset = { int32_t(s.x), int32_t(s.y), 0 };
    region.imageExtent = { s.width, s.height, 1 };
    p_copyImageToBuffer(cmd, (VkImage)t.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_pool, 1, &region);
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.newLayout = t.layout;
    p_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    return index;
}

void OnPassEnd(VkCommandBuffer cmd) {
    CmdLog& log = Cmd(cmd);
    if (!log.inPass || log.events.empty()) {
        return;
    }
    log.inPass = false;
    if (!g_armed) {
        return;
    }
    // The pass is the last one (secondary command buffers come after it in the list).
    for (size_t i = log.events.size(); i-- > 0;) {
        if (log.events[i].kind == Event::Pass) {
            const std::vector<Target> targets = log.events[i].targets;
            for (const Target& t : targets) {
                const int s = Snap(cmd, t);
                if (s >= 0) {
                    log.events[i].snapshots.push_back(s);
                }
            }
            return;
        }
    }
}

void OnDraw(VkCommandBuffer cmd, uint64_t vertices, bool indirect) {
    CmdLog& log = Cmd(cmd);
    std::vector<DrawGroup>* groups = &log.loose;
    if (log.inPass && !log.events.empty() && log.events.back().kind == Event::Pass) {
        groups = &log.events.back().groups;
    }
    if (groups->empty() || groups->back().pipeline != log.pipeline || std::memcmp(&groups->back().viewport, &log.viewport, sizeof(VkViewport)) != 0) {
        DrawGroup g;
        g.pipeline = log.pipeline;
        g.viewport = log.viewport;
        groups->push_back(g);
    }
    groups->back().draws++;
    groups->back().indirect += indirect;
    groups->back().vertices += vertices;
}

std::string ImageText(uint64_t image) {
    std::lock_guard<std::mutex> lock(g_m);
    auto it = g_images.find(image);
    if (it == g_images.end()) {
        return "image ?";
    }
    const ImageI& i = it->second;
    return Format("image %u %ux%u format %d%s%s", i.id, i.width, i.height, int(i.format), i.layers > 1 ? Format(" layers %u", i.layers).c_str() : "",
                  i.samples > 1 ? Format(" samples %u", i.samples).c_str() : "");
}

void OnText(VkCommandBuffer cmd, std::string text) {
    Event e;
    e.kind = Event::Text;
    e.text = std::move(text);
    Cmd(cmd).events.push_back(std::move(e));
}

void OnTransfer(VkCommandBuffer cmd, const char* what, VkImage from, VkImage to) {
    if (g_listing) {
        OnText(cmd, std::string(what) + ": " + ImageText((uint64_t)from) + " -> " + ImageText((uint64_t)to));
    }
}

// --- The list, in the order of the GPU ---

void ListGroups(const std::vector<DrawGroup>& groups, std::string& out) {
    // (A long pass: its first and last groups, which is where a HUD would be.)
    for (size_t i = 0; i < groups.size(); i++) {
        if (groups.size() > 400 && i == 200) {
            out += Format("      ... %zu more\n", groups.size() - 400);
            i = groups.size() - 200;
        }
        const DrawGroup& g = groups[i];
        std::string text = "?";
        {
            std::lock_guard<std::mutex> lock(g_m);
            auto it = g_pipelines.find(g.pipeline);
            if (it != g_pipelines.end()) {
                text = Format("p%u %s", it->second.id, it->second.text.c_str());
            }
        }
        out += Format("      %u draws%s, %llu vertices, viewport %.0f,%.0f %.0fx%.0f, ", g.draws, g.indirect ? " (indirect)" : "",
                      (unsigned long long)g.vertices, g.viewport.x, g.viewport.y, g.viewport.width, g.viewport.height)
            + text + "\n";
    }
}

void List(VkCommandBuffer cmd, std::string& out, int depth) {
    CmdLog* log = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_cmdMutex);
        auto it = g_cmds.find(cmd);
        if (it != g_cmds.end()) {
            log = it->second.get();
        }
    }
    if (log == nullptr || depth > 3) {
        return;
    }
    for (const Event& e : log->events) {
        if (e.kind == Event::Secondary) {
            List(e.secondary, out, depth + 1);
        } else if (e.kind == Event::Text) {
            out += "  " + e.text + "\n";
        } else {
            out += "  PASS";
            for (const Target& t : e.targets) {
                out += " [" + ImageText(t.image) + (t.mip ? Format(" mip %u", t.mip) : "") + (t.cleared ? " cleared" : "") + (t.stored ? "" : " not stored")
                    + "]";
            }
            out += e.depth ? " depth" : "";
            for (int s : e.snapshots) {
                out += Format(" -> snapshot %d", s);
            }
            out += "\n";
            ListGroups(e.groups, out);
        }
    }
    if (!log->loose.empty()) {
        out += "      (secondary command buffer)\n";
        ListGroups(log->loose, out);
    }
}

void OnQueueSubmit(const std::vector<VkCommandBuffer>& cmds) {
    if (!g_listing || cmds.empty()) {
        return;
    }
    std::string out = Format("SUBMIT of %zu command buffers\n", cmds.size());
    for (VkCommandBuffer c : cmds) {
        List(c, out, 0);
    }
    std::lock_guard<std::mutex> lock(g_rec);
    g_list += out;
}

// --- Hooks ---

VKAPI_ATTR VkResult VKAPI_CALL H_CreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo* info, const VkAllocationCallbacks* a,
                                                   VkShaderModule* module) {
    const VkResult r = o_createShaderModule(device, info, a, module);
    if (r == VK_SUCCESS && info != nullptr && info->pCode != nullptr) {
        uint64_t hash = 14695981039346656037ull; // FNV-1a
        for (size_t i = 0; i < info->codeSize / 4; i++) {
            hash = (hash ^ info->pCode[i]) * 1099511628211ull;
        }
        std::lock_guard<std::mutex> lock(g_m);
        g_shaders[(uint64_t)*module] = hash;
    }
    return r;
}
// Render passes on a device without the KHR attachment (with it foveation_vulkan.cpp hooks these, and
// tells PassesRenderPass itself).
VKAPI_ATTR VkResult VKAPI_CALL H_CreateRenderPass(VkDevice device, const VkRenderPassCreateInfo* info, const VkAllocationCallbacks* a, VkRenderPass* pass) {
    const VkResult r = o_createRenderPass(device, info, a, pass);
    if (r == VK_SUCCESS) {
        PassesRenderPass(*pass, info);
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL H_CreateRenderPass2(VkDevice device, const VkRenderPassCreateInfo2* info, const VkAllocationCallbacks* a, VkRenderPass* pass) {
    const VkResult r = o_createRenderPass2(device, info, a, pass);
    if (r == VK_SUCCESS) {
        PassesRenderPass2(*pass, info);
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL H_CreateRenderPass2Khr(VkDevice device, const VkRenderPassCreateInfo2* info, const VkAllocationCallbacks* a, VkRenderPass* pass) {
    const VkResult r = o_createRenderPass2Khr(device, info, a, pass);
    if (r == VK_SUCCESS) {
        PassesRenderPass2(*pass, info);
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL H_EndRenderPass(VkCommandBuffer cmd) {
    o_endRenderPass(cmd);
    OnPassEnd(cmd);
}
VKAPI_ATTR void VKAPI_CALL H_EndRenderPass2(VkCommandBuffer cmd, const VkSubpassEndInfo* info) {
    o_endRenderPass2(cmd, info);
    OnPassEnd(cmd);
}
VKAPI_ATTR void VKAPI_CALL H_EndRenderPass2Khr(VkCommandBuffer cmd, const VkSubpassEndInfo* info) {
    o_endRenderPass2Khr(cmd, info);
    OnPassEnd(cmd);
}
VKAPI_ATTR void VKAPI_CALL H_EndRendering(VkCommandBuffer cmd) {
    o_endRendering(cmd);
    OnPassEnd(cmd);
}
VKAPI_ATTR void VKAPI_CALL H_EndRenderingKhr(VkCommandBuffer cmd) {
    o_endRenderingKhr(cmd);
    OnPassEnd(cmd);
}
VKAPI_ATTR void VKAPI_CALL H_BindPipeline(VkCommandBuffer cmd, VkPipelineBindPoint point, VkPipeline pipeline) {
    if (point == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        Cmd(cmd).pipeline = (uint64_t)pipeline;
    }
    o_bindPipeline(cmd, point, pipeline);
}
VKAPI_ATTR void VKAPI_CALL H_SetViewport(VkCommandBuffer cmd, uint32_t first, uint32_t count, const VkViewport* viewports) {
    if (first == 0 && count > 0) {
        Cmd(cmd).viewport = viewports[0];
    }
    o_setViewport(cmd, first, count, viewports);
}
VKAPI_ATTR void VKAPI_CALL H_Draw(VkCommandBuffer cmd, uint32_t v, uint32_t i, uint32_t fv, uint32_t fi) {
    OnDraw(cmd, uint64_t(v) * i, false);
    o_draw(cmd, v, i, fv, fi);
}
VKAPI_ATTR void VKAPI_CALL H_DrawIndexed(VkCommandBuffer cmd, uint32_t n, uint32_t i, uint32_t fx, int32_t vo, uint32_t fi) {
    OnDraw(cmd, uint64_t(n) * i, false);
    o_drawIndexed(cmd, n, i, fx, vo, fi);
}
VKAPI_ATTR void VKAPI_CALL H_DrawIndirect(VkCommandBuffer cmd, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s) {
    OnDraw(cmd, 0, true);
    o_drawIndirect(cmd, b, o, n, s);
}
VKAPI_ATTR void VKAPI_CALL H_DrawIndexedIndirect(VkCommandBuffer cmd, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s) {
    OnDraw(cmd, 0, true);
    o_drawIndexedIndirect(cmd, b, o, n, s);
}
#define COUNTED(name, original)                                                                                                          \
    VKAPI_ATTR void VKAPI_CALL name(VkCommandBuffer cmd, VkBuffer b, VkDeviceSize o, VkBuffer cb, VkDeviceSize co, uint32_t n, uint32_t s) { \
        OnDraw(cmd, 0, true);                                                                                                            \
        original(cmd, b, o, cb, co, n, s);                                                                                               \
    }
COUNTED(H_DrawIndirectCount, o_drawIndirectCount)
COUNTED(H_DrawIndirectCountKhr, o_drawIndirectCountKhr)
COUNTED(H_DrawIndexedIndirectCount, o_drawIndexedIndirectCount)
COUNTED(H_DrawIndexedIndirectCountKhr, o_drawIndexedIndirectCountKhr)
VKAPI_ATTR void VKAPI_CALL H_ExecuteCommands(VkCommandBuffer cmd, uint32_t n, const VkCommandBuffer* cmds) {
    CmdLog& log = Cmd(cmd);
    for (uint32_t i = 0; i < n; i++) {
        Event e;
        e.kind = Event::Secondary;
        e.secondary = cmds[i];
        log.events.push_back(std::move(e));
    }
    o_executeCommands(cmd, n, cmds);
}
VKAPI_ATTR void VKAPI_CALL H_Dispatch(VkCommandBuffer cmd, uint32_t x, uint32_t y, uint32_t z) {
    if (g_listing) {
        OnText(cmd, Format("compute %ux%ux%u", x, y, z));
    }
    o_dispatch(cmd, x, y, z);
}
VKAPI_ATTR void VKAPI_CALL H_DispatchIndirect(VkCommandBuffer cmd, VkBuffer b, VkDeviceSize o) {
    if (g_listing) {
        OnText(cmd, "compute (indirect)");
    }
    o_dispatchIndirect(cmd, b, o);
}
VKAPI_ATTR void VKAPI_CALL H_CopyImage(VkCommandBuffer cmd, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy* r) {
    OnTransfer(cmd, "copy", s, d);
    o_copyImage(cmd, s, sl, d, dl, n, r);
}
VKAPI_ATTR void VKAPI_CALL H_BlitImage(VkCommandBuffer cmd, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit* r,
                                       VkFilter f) {
    OnTransfer(cmd, "scaled copy", s, d);
    o_blitImage(cmd, s, sl, d, dl, n, r, f);
}
VKAPI_ATTR void VKAPI_CALL H_ResolveImage(VkCommandBuffer cmd, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n,
                                          const VkImageResolve* r) {
    OnTransfer(cmd, "resolve", s, d);
    o_resolveImage(cmd, s, sl, d, dl, n, r);
}
#define TRANSFER2(name, original, type, what)                    \
    VKAPI_ATTR void VKAPI_CALL name(VkCommandBuffer cmd, const type* i) { \
        OnTransfer(cmd, what, i->srcImage, i->dstImage);         \
        original(cmd, i);                                        \
    }
TRANSFER2(H_CopyImage2, o_copyImage2, VkCopyImageInfo2, "copy")
TRANSFER2(H_CopyImage2Khr, o_copyImage2Khr, VkCopyImageInfo2, "copy")
TRANSFER2(H_BlitImage2, o_blitImage2, VkBlitImageInfo2, "scaled copy")
TRANSFER2(H_BlitImage2Khr, o_blitImage2Khr, VkBlitImageInfo2, "scaled copy")
TRANSFER2(H_ResolveImage2, o_resolveImage2, VkResolveImageInfo2, "resolve")
TRANSFER2(H_ResolveImage2Khr, o_resolveImage2Khr, VkResolveImageInfo2, "resolve")

VKAPI_ATTR VkResult VKAPI_CALL H_QueueSubmit(VkQueue queue, uint32_t n, const VkSubmitInfo* s, VkFence fence) {
    if (g_listing) {
        std::vector<VkCommandBuffer> cmds;
        for (uint32_t i = 0; i < n; i++) {
            cmds.insert(cmds.end(), s[i].pCommandBuffers, s[i].pCommandBuffers + s[i].commandBufferCount);
        }
        OnQueueSubmit(cmds);
    }
    return o_queueSubmit(queue, n, s, fence);
}
VkResult Submit2(PFN_vkQueueSubmit2 original, VkQueue queue, uint32_t n, const VkSubmitInfo2* s, VkFence fence) {
    if (g_listing) {
        std::vector<VkCommandBuffer> cmds;
        for (uint32_t i = 0; i < n; i++) {
            for (uint32_t k = 0; k < s[i].commandBufferInfoCount; k++) {
                cmds.push_back(s[i].pCommandBufferInfos[k].commandBuffer);
            }
        }
        OnQueueSubmit(cmds);
    }
    return original(queue, n, s, fence);
}
VKAPI_ATTR VkResult VKAPI_CALL H_QueueSubmit2(VkQueue queue, uint32_t n, const VkSubmitInfo2* s, VkFence fence) {
    return Submit2(o_queueSubmit2, queue, n, s, fence);
}
VKAPI_ATTR VkResult VKAPI_CALL H_QueueSubmit2Khr(VkQueue queue, uint32_t n, const VkSubmitInfo2* s, VkFence fence) {
    return Submit2(o_queueSubmit2Khr, queue, n, s, fence);
}

bool MakePool() {
    if (g_pool != VK_NULL_HANDLE) {
        return true;
    }
    VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    info.size = kPoolBytes;
    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buffer;
    if (p_createBuffer(g_device, &info, nullptr, &buffer) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements needs;
    p_bufferRequirements(g_device, buffer, &needs);
    const VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    for (uint32_t i = 0; i < g_memory.memoryTypeCount; i++) {
        if ((needs.memoryTypeBits & (1u << i)) && (g_memory.memoryTypes[i].propertyFlags & flags) == flags) {
            VkMemoryAllocateInfo alloc = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size, i };
            VkDeviceMemory memory;
            void* data = nullptr;
            if (p_allocateMemory(g_device, &alloc, nullptr, &memory) == VK_SUCCESS && p_bindBufferMemory(g_device, buffer, memory, 0) == VK_SUCCESS
                && p_mapMemory(g_device, memory, 0, VK_WHOLE_SIZE, 0, &data) == VK_SUCCESS) {
                VkFenceCreateInfo fence = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
                p_createFence(g_device, &fence, nullptr, &g_fence);
                g_poolData = static_cast<uint8_t*>(data);
                g_pool = buffer;
                return true;
            }
        }
    }
    return false;
}

void Write(int number) {
    if (p_waitForFences(g_device, 1, &g_fence, VK_TRUE, 5000000000ull) != VK_SUCCESS) {
        Log("Passes: the GPU did not finish, recording dropped\n");
        g_writing = false;
        return;
    }
    SYSTEMTIME t;
    GetLocalTime(&t);
    const std::string folder = g_folder + Format("\\passes_%04d%02d%02d_%02d%02d%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    CreateDirectoryA(folder.c_str(), nullptr);
    std::lock_guard<std::mutex> lock(g_rec);
    FILE* file = nullptr;
    if (fopen_s(&file, (folder + "\\list.txt").c_str(), "wb") == 0 && file != nullptr) {
        fprintf(file, "eyes %ux%u, dropped %u\n", g_fullWidth, g_fullHeight, g_dropped);
        for (size_t i = 0; i < g_snapshots.size(); i++) {
            const Snapshot& s = g_snapshots[i];
            fprintf(file, "snapshot %zu image %u mip %u of %ux%u format %d bytes %u part %u %u %u %u %s\n", i, s.imageId, s.mip, s.imageWidth,
                    s.imageHeight, int(s.format), s.bytes, s.x, s.y, s.width, s.height, s.full ? "full" : "last");
        }
        fwrite(g_list.data(), 1, g_list.size(), file);
        fclose(file);
    }
    for (size_t i = 0; i < g_snapshots.size(); i++) {
        const Snapshot& s = g_snapshots[i];
        if (fopen_s(&file, (folder + Format("\\%03zu.raw", i)).c_str(), "wb") == 0 && file != nullptr) {
            fwrite(g_poolData + s.offset, 1, size_t(s.width) * s.height * s.bytes, file);
            fclose(file);
        }
    }
    Log("Passes: recording %d written to %s: %zu images, %llu MB, %u without room\n", number, folder.c_str(), g_snapshots.size(),
        (unsigned long long)(g_poolUsed >> 20), g_dropped);
    g_writing = false;
}

template <typename T>
void Load(PFN_vkGetDeviceProcAddr get, T& f, const char* name) {
    f = reinterpret_cast<T>(get(g_device, name));
}

int g_hooked = 0;
void Hook(PFN_vkGetDeviceProcAddr get, const char* name, void* detour, void** original) {
    void* target = reinterpret_cast<void*>(get(g_device, name));
    if (target != nullptr && MH_CreateHook(target, detour, original) == MH_OK && MH_EnableHook(target) == MH_OK) {
        g_hooked++;
    }
}

} // namespace

bool PassesOn() {
#ifdef _WIN64
    static const bool on = [] {
        FILE* file = nullptr;
        if (TempDir().empty() || fopen_s(&file, (TempDir() + "alvr_passes_probe").c_str(), "rb") != 0 || file == nullptr) {
            return false;
        }
        char text[MAX_PATH] = {};
        fread(text, 1, sizeof(text) - 1, file);
        fclose(file);
        g_folder = text;
        while (!g_folder.empty() && (g_folder.back() == '\n' || g_folder.back() == '\r' || g_folder.back() == ' ')) {
            g_folder.pop_back();
        }
        const DWORD attributes = GetFileAttributesA(g_folder.c_str());
        const bool found = !g_folder.empty() && attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
        Log("Passes: alvr_passes_probe is there, recording the drawing order %s %s\n", found ? "to" : "NOT possible, no folder", g_folder.c_str());
        return found;
    }();
    return on;
#else
    return false;
#endif
}

void PassesDevice(VkDevice device, const VkPhysicalDeviceMemoryProperties& memory, PFN_vkGetDeviceProcAddr get) {
    if (!PassesOn() || g_device != VK_NULL_HANDLE) {
        return;
    }
    g_device = device;
    g_memory = memory;
    Load(get, p_createBuffer, "vkCreateBuffer");
    Load(get, p_bufferRequirements, "vkGetBufferMemoryRequirements");
    Load(get, p_allocateMemory, "vkAllocateMemory");
    Load(get, p_bindBufferMemory, "vkBindBufferMemory");
    Load(get, p_mapMemory, "vkMapMemory");
    Load(get, p_createFence, "vkCreateFence");
    Load(get, p_resetFences, "vkResetFences");
    Load(get, p_waitForFences, "vkWaitForFences");
    Load(get, p_barrier, "vkCmdPipelineBarrier");
    Load(get, p_copyImageToBuffer, "vkCmdCopyImageToBuffer");
#define HOOK(name, detour, original) Hook(get, name, (void*)&detour, (void**)&original)
    HOOK("vkCreateShaderModule", H_CreateShaderModule, o_createShaderModule);
    HOOK("vkCreateRenderPass", H_CreateRenderPass, o_createRenderPass);
    HOOK("vkCreateRenderPass2", H_CreateRenderPass2, o_createRenderPass2);
    HOOK("vkCreateRenderPass2KHR", H_CreateRenderPass2Khr, o_createRenderPass2Khr);
    HOOK("vkCmdEndRenderPass", H_EndRenderPass, o_endRenderPass);
    HOOK("vkCmdEndRenderPass2", H_EndRenderPass2, o_endRenderPass2);
    HOOK("vkCmdEndRenderPass2KHR", H_EndRenderPass2Khr, o_endRenderPass2Khr);
    HOOK("vkCmdEndRendering", H_EndRendering, o_endRendering);
    HOOK("vkCmdEndRenderingKHR", H_EndRenderingKhr, o_endRenderingKhr);
    HOOK("vkCmdBindPipeline", H_BindPipeline, o_bindPipeline);
    HOOK("vkCmdSetViewport", H_SetViewport, o_setViewport);
    HOOK("vkCmdDraw", H_Draw, o_draw);
    HOOK("vkCmdDrawIndexed", H_DrawIndexed, o_drawIndexed);
    HOOK("vkCmdDrawIndirect", H_DrawIndirect, o_drawIndirect);
    HOOK("vkCmdDrawIndexedIndirect", H_DrawIndexedIndirect, o_drawIndexedIndirect);
    HOOK("vkCmdDrawIndirectCount", H_DrawIndirectCount, o_drawIndirectCount);
    HOOK("vkCmdDrawIndirectCountKHR", H_DrawIndirectCountKhr, o_drawIndirectCountKhr);
    HOOK("vkCmdDrawIndexedIndirectCount", H_DrawIndexedIndirectCount, o_drawIndexedIndirectCount);
    HOOK("vkCmdDrawIndexedIndirectCountKHR", H_DrawIndexedIndirectCountKhr, o_drawIndexedIndirectCountKhr);
    HOOK("vkCmdExecuteCommands", H_ExecuteCommands, o_executeCommands);
    HOOK("vkCmdDispatch", H_Dispatch, o_dispatch);
    HOOK("vkCmdDispatchIndirect", H_DispatchIndirect, o_dispatchIndirect);
    HOOK("vkCmdCopyImage", H_CopyImage, o_copyImage);
    HOOK("vkCmdBlitImage", H_BlitImage, o_blitImage);
    HOOK("vkCmdResolveImage", H_ResolveImage, o_resolveImage);
    HOOK("vkCmdCopyImage2", H_CopyImage2, o_copyImage2);
    HOOK("vkCmdCopyImage2KHR", H_CopyImage2Khr, o_copyImage2Khr);
    HOOK("vkCmdBlitImage2", H_BlitImage2, o_blitImage2);
    HOOK("vkCmdBlitImage2KHR", H_BlitImage2Khr, o_blitImage2Khr);
    HOOK("vkCmdResolveImage2", H_ResolveImage2, o_resolveImage2);
    HOOK("vkCmdResolveImage2KHR", H_ResolveImage2Khr, o_resolveImage2Khr);
    HOOK("vkQueueSubmit", H_QueueSubmit, o_queueSubmit);
    HOOK("vkQueueSubmit2", H_QueueSubmit2, o_queueSubmit2);
    HOOK("vkQueueSubmit2KHR", H_QueueSubmit2Khr, o_queueSubmit2Khr);
#undef HOOK
    Log("Passes: reading along at %d Vulkan functions\n", g_hooked);
}

void PassesDeviceGone(VkDevice device) {
    if (PassesOn() && device == g_device) {
        g_armed = g_listing = false;
        while (g_writing) {
            Sleep(5);
        }
        // (The pool goes with the process; another device is not recorded.)
        g_pool = VK_NULL_HANDLE;
        g_fullHeight = 0;
    }
}

const VkImageCreateInfo* PassesImageInfo(const VkImageCreateInfo* info, VkImageCreateInfo& copy) {
    if (!PassesOn() || info == nullptr || info->sType != VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO || !(info->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
        || (info->usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) || Bytes(info->format) == 0) {
        return info;
    }
    copy = *info;
    copy.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    return &copy;
}

void PassesImage(VkImage image, const VkImageCreateInfo* info) {
    if (PassesOn() && info->imageType == VK_IMAGE_TYPE_2D) {
        std::lock_guard<std::mutex> lock(g_m);
        g_images[(uint64_t)image] = { info->extent.width, info->extent.height, info->mipLevels, info->arrayLayers, uint32_t(info->samples), info->format,
                                      info->usage,        g_nextImage++ };
    }
}

void PassesView(VkImageView view, const VkImageViewCreateInfo* info) {
    if (PassesOn()) {
        std::lock_guard<std::mutex> lock(g_m);
        g_views[(uint64_t)view] = { (uint64_t)info->image, info->subresourceRange.baseMipLevel, info->subresourceRange.baseArrayLayer };
    }
}

namespace {
template <typename Info>
void KeepPass(VkRenderPass pass, const Info* info) {
    PassI p;
    p.subpasses = info->subpassCount;
    std::set<uint32_t> seen;
    for (uint32_t s = 0; s < info->subpassCount; s++) {
        const auto& sub = info->pSubpasses[s];
        p.depth |= sub.pDepthStencilAttachment != nullptr && sub.pDepthStencilAttachment->attachment != VK_ATTACHMENT_UNUSED;
        for (int resolve = 0; resolve < 2; resolve++) {
            const auto* refs = resolve ? sub.pResolveAttachments : sub.pColorAttachments;
            for (uint32_t c = 0; refs != nullptr && c < sub.colorAttachmentCount; c++) {
                const uint32_t a = refs[c].attachment;
                if (a != VK_ATTACHMENT_UNUSED && a < info->attachmentCount && seen.insert(a).second) {
                    const auto& d = info->pAttachments[a];
                    p.colors.push_back({ a, d.finalLayout, d.storeOp == VK_ATTACHMENT_STORE_OP_STORE, d.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR });
                }
            }
        }
    }
    std::lock_guard<std::mutex> lock(g_m);
    g_passes[(uint64_t)pass] = std::move(p);
}
} // namespace

void PassesRenderPass(VkRenderPass pass, const VkRenderPassCreateInfo* info) {
    if (PassesOn()) {
        KeepPass(pass, info);
    }
}
void PassesRenderPass2(VkRenderPass pass, const VkRenderPassCreateInfo2* info) {
    if (PassesOn()) {
        KeepPass(pass, info);
    }
}

void PassesFramebuffer(VkFramebuffer framebuffer, const VkFramebufferCreateInfo* info) {
    if (PassesOn()) {
        std::vector<uint64_t> views;
        if (!(info->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT)) {
            for (uint32_t i = 0; i < info->attachmentCount; i++) {
                views.push_back((uint64_t)info->pAttachments[i]);
            }
        }
        std::lock_guard<std::mutex> lock(g_m);
        g_framebuffers[(uint64_t)framebuffer] = std::move(views);
    }
}

void PassesPipelines(uint32_t count, const VkGraphicsPipelineCreateInfo* infos, const VkPipeline* pipelines) {
    if (!PassesOn()) {
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        const VkGraphicsPipelineCreateInfo& c = infos[i];
        std::string text;
        if (c.pColorBlendState != nullptr && c.pColorBlendState->attachmentCount > 0 && c.pColorBlendState->pAttachments != nullptr) {
            const auto& b = c.pColorBlendState->pAttachments[0];
            text += b.blendEnable ? Format("BLEND color %d*src %d*dst op %d alpha %d %d", b.srcColorBlendFactor, b.dstColorBlendFactor, b.colorBlendOp,
                                           b.srcAlphaBlendFactor, b.dstAlphaBlendFactor)
                                  : "opaque";
            text += b.colorWriteMask != 0xf ? Format(" mask %x", b.colorWriteMask) : "";
        } else {
            text += "no color";
        }
        if (c.pDepthStencilState != nullptr) {
            text += Format(", depth test %u write %u, stencil %u", c.pDepthStencilState->depthTestEnable, c.pDepthStencilState->depthWriteEnable,
                           c.pDepthStencilState->stencilTestEnable);
        }
        std::lock_guard<std::mutex> lock(g_m);
        for (uint32_t s = 0; s < c.stageCount && c.pStages != nullptr; s++) {
            auto it = g_shaders.find((uint64_t)c.pStages[s].module);
            text += Format(", stage %x %016llx", unsigned(c.pStages[s].stage), it != g_shaders.end() ? (unsigned long long)it->second : 0ull);
        }
        g_pipelines[(uint64_t)pipelines[i]] = { g_nextPipeline++, text };
    }
}

void PassesBeginCommandBuffer(VkCommandBuffer cmd) {
    if (PassesOn()) {
        CmdLog& log = Cmd(cmd);
        log.events.clear();
        log.loose.clear();
        log.pipeline = 0;
        log.viewport = {};
        log.inPass = false;
    }
}

void PassesBeginRenderPass(VkCommandBuffer cmd, const VkRenderPassBeginInfo* begin) {
    if (!PassesOn() || begin == nullptr) {
        return;
    }
    Event e;
    e.kind = Event::Pass;
    {
        std::lock_guard<std::mutex> lock(g_m);
        const VkRenderPassAttachmentBeginInfo* imageless = nullptr;
        for (auto* n = static_cast<const VkBaseInStructure*>(begin->pNext); n != nullptr; n = n->pNext) {
            if (n->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
                imageless = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(n);
            }
        }
        auto fb = g_framebuffers.find((uint64_t)begin->framebuffer);
        auto pass = g_passes.find((uint64_t)begin->renderPass);
        if (pass != g_passes.end()) {
            e.depth = pass->second.depth;
            for (const AttachmentI& a : pass->second.colors) {
                uint64_t view = 0;
                if (imageless != nullptr && a.index < imageless->attachmentCount) {
                    view = (uint64_t)imageless->pAttachments[a.index];
                } else if (fb != g_framebuffers.end() && a.index < fb->second.size()) {
                    view = fb->second[a.index];
                }
                auto v = g_views.find(view);
                if (v == g_views.end()) {
                    continue;
                }
                Target t;
                t.image = v->second.image;
                t.mip = v->second.mip;
                t.layer = v->second.layer;
                auto image = g_images.find(t.image);
                if (image != g_images.end()) {
                    t.width = std::max(1u, image->second.width >> t.mip);
                    t.height = std::max(1u, image->second.height >> t.mip);
                }
                t.layout = a.layout;
                t.stored = a.stored;
                t.cleared = a.cleared;
                e.targets.push_back(t);
            }
        }
    }
    CmdLog& log = Cmd(cmd);
    log.events.push_back(std::move(e));
    log.inPass = true;
}

void PassesBeginRendering(VkCommandBuffer cmd, const VkRenderingInfo* info) {
    if (!PassesOn() || info == nullptr) {
        return;
    }
    Event e;
    e.kind = Event::Pass;
    e.depth = info->pDepthAttachment != nullptr && info->pDepthAttachment->imageView != VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lock(g_m);
        for (uint32_t i = 0; i < info->colorAttachmentCount; i++) {
            const VkRenderingAttachmentInfo& a = info->pColorAttachments[i];
            const bool resolved = a.resolveMode != VK_RESOLVE_MODE_NONE && a.resolveImageView != VK_NULL_HANDLE;
            auto v = g_views.find((uint64_t)(resolved ? a.resolveImageView : a.imageView));
            if (v == g_views.end()) {
                continue;
            }
            Target t;
            t.image = v->second.image;
            t.mip = v->second.mip;
            t.layer = v->second.layer;
            auto image = g_images.find(t.image);
            if (image != g_images.end()) {
                t.width = std::max(1u, image->second.width >> t.mip);
                t.height = std::max(1u, image->second.height >> t.mip);
            }
            t.layout = resolved ? a.resolveImageLayout : a.imageLayout;
            // (A rendering continued in another command buffer cannot be followed by a copy.)
            t.stored = (resolved || a.storeOp == VK_ATTACHMENT_STORE_OP_STORE) && !(info->flags & VK_RENDERING_SUSPENDING_BIT);
            t.cleared = a.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
            e.targets.push_back(t);
        }
    }
    CmdLog& log = Cmd(cmd);
    log.events.push_back(std::move(e));
    log.inPass = true;
}

void PassesFrameEnd(VkQueue queue, uint32_t width, uint32_t height, uint64_t eyeImage) {
    if (!PassesOn() || g_device == VK_NULL_HANDLE) {
        return;
    }
    // (ALVR_PASSES_EVERY_MS: for the test program.)
    static const ULONGLONG every = [] {
        char text[16] = {};
        return GetEnvironmentVariableA("ALVR_PASSES_EVERY_MS", text, sizeof(text)) > 0 ? ULONGLONG(atoi(text)) : kEveryMs;
    }();
    static ULONGLONG next = GetTickCount64() + every;
    static int recordings = 0, frame = -1;
    if (frame < 0) {
        if (recordings >= kMaxRecordings || GetTickCount64() < next || g_writing) {
            return;
        }
        std::lock_guard<std::mutex> lock(g_rec);
        g_fullWidth = width;
        g_fullHeight = height;
        if (!MakePool()) {
            Log("Passes: no memory for the images, no recording\n");
            recordings = kMaxRecordings;
            return;
        }
        g_snapshots.clear();
        g_lastOf.clear();
        g_poolUsed = 0;
        g_dropped = 0;
        g_list.clear();
        frame = 0;
        g_listing = true;
        g_armed = true;
        return;
    }
    const std::string eye = ImageText(eyeImage);
    {
        std::lock_guard<std::mutex> lock(g_rec);
        g_list += Format("===== right eye handed over, frame %d: ", frame) + eye + "\n";
    }
    frame++;
    if (frame == 2) {
        g_armed = false;
    } else if (frame == 6) {
        // What was recorded with copies has been submitted by now; the fence comes after it.
        g_listing = false;
        frame = -1;
        next = GetTickCount64() + every;
        p_resetFences(g_device, 1, &g_fence);
        if (o_queueSubmit != nullptr && o_queueSubmit(queue, 0, nullptr, g_fence) == VK_SUCCESS) {
            g_writing = true;
            std::thread(Write, ++recordings).detach();
        }
    }
}

} // namespace fov
