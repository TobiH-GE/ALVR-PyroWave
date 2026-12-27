// Only the 64 bit DLL (no 32 bit game upscales through Streamline).
#if defined(_WIN64)

#include "hud_vulkan_analysis.h"

#include "hud_spirv/Apply.h"
#include "hud_spirv/BoxH1.h"
#include "hud_spirv/BoxH4.h"
#include "hud_spirv/BoxV1.h"
#include "hud_spirv/BoxV4.h"
#include "hud_spirv/Coef.h"
#include "hud_spirv/Consistent.h"
#include "hud_spirv/Halve.h"
#include "hud_spirv/Mask.h"
#include "hud_spirv/Match.h"
#include "hud_spirv/Moments.h"
#include "hud_spirv/Motion.h"
#include "hud_spirv/Prepare.h"
#include "hud_spirv/Weights.h"

#include <algorithm>
#include <limits>
#include <cmath>
#include <cstring>

namespace fov {
namespace {

const int kTile = 32;
const float kGoodConfidence = 0.3f;

uint32_t MemoryType(const VkPhysicalDeviceMemoryProperties& memory, uint32_t bits, VkMemoryPropertyFlags wanted) {
    for (uint32_t i = 0; i < memory.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & wanted) == wanted) {
            return i;
        }
    }
    return UINT32_MAX;
}

uint32_t Groups(uint32_t n, uint32_t size) {
    return (n + size - 1) / size;
}

} // namespace

bool HudVk::MakeImage(Image& image, VkFormat format, uint32_t width, uint32_t height, VkImageUsageFlags usage) {
    VkImageCreateInfo info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = { width, height, 1 };
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (f.createImage(m_device, &info, nullptr, &image.image) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements needed = {};
    f.imageRequirements(m_device, image.image, &needed);
    VkMemoryAllocateInfo allocation = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    allocation.allocationSize = needed.size;
    allocation.memoryTypeIndex = MemoryType(m_memory, needed.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (allocation.memoryTypeIndex == UINT32_MAX || f.allocate(m_device, &allocation, nullptr, &memory) != VK_SUCCESS
        || f.bindImage(m_device, image.image, memory, 0) != VK_SUCCESS) {
        return false;
    }
    VkImageViewCreateInfo view = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    view.image = image.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    if (f.createView(m_device, &view, nullptr, &image.view) != VK_SUCCESS) {
        return false;
    }
    image.format = format;
    image.width = width;
    image.height = height;
    return true;
}

bool HudVk::MakePipeline(const unsigned char* code, size_t bytes, VkPipeline& pipeline) {
    VkShaderModuleCreateInfo info = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    // The headers hold bytes; Vulkan reads words, so a copy with the right alignment.
    std::vector<uint32_t> words((bytes + 3) / 4);
    memcpy(words.data(), code, bytes);
    info.codeSize = bytes;
    info.pCode = words.data();
    VkShaderModule module = VK_NULL_HANDLE;
    if (f.createShader(m_device, &info, nullptr, &module) != VK_SUCCESS) {
        return false;
    }
    VkComputePipelineCreateInfo p = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    p.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
    p.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    p.stage.module = module;
    p.stage.pName = "main";
    p.layout = m_layout;
    const bool ok = f.createPipelines(m_device, VK_NULL_HANDLE, 1, &p, nullptr, &pipeline) == VK_SUCCESS;
    f.destroyShader(m_device, module, nullptr);
    return ok;
}

VkDescriptorSet HudVk::MakeSet(std::initializer_list<const Image*> sampled, std::initializer_list<const Image*> storage) {
    VkDescriptorSetAllocateInfo info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    info.descriptorPool = m_pool;
    info.descriptorSetCount = 1;
    info.pSetLayouts = &m_setLayout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (f.allocateSets(m_device, &info, &set) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    std::vector<VkDescriptorImageInfo> images;
    images.reserve(8);
    std::vector<VkWriteDescriptorSet> writes;
    uint32_t binding = 0;
    for (const Image* image : sampled) {
        images.push_back({ VK_NULL_HANDLE, image->view, VK_IMAGE_LAYOUT_GENERAL });
        VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        w.dstSet = set;
        w.dstBinding = binding++;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        w.pImageInfo = &images.back();
        writes.push_back(w);
    }
    binding = 4;
    for (const Image* image : storage) {
        images.push_back({ VK_NULL_HANDLE, image->view, VK_IMAGE_LAYOUT_GENERAL });
        VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        w.dstSet = set;
        w.dstBinding = binding++;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w.pImageInfo = &images.back();
        writes.push_back(w);
    }
    f.updateSets(m_device, uint32_t(writes.size()), writes.data(), 0, nullptr);
    return set;
}

bool HudVk::Init(VkDevice device, PFN_vkGetDeviceProcAddr getDeviceProc, const VkPhysicalDeviceMemoryProperties& memory,
                 VkFormat eyeFormat, VkFormat upFormat, uint32_t width, uint32_t height, int slots) {
    m_device = device;
    m_memory = memory;
    m_width = width;
    m_height = height;
    m_tilesX = int(Groups(width, kTile));
    m_tilesY = int(Groups(height, kTile));
#define LOAD(name, field)                                                                                                    \
    f.field = reinterpret_cast<PFN_##name>(getDeviceProc(device, #name));                                                 \
    if (!f.field) {                                                                                                          \
        m_error = "no " #name;                                                                                               \
        return false;                                                                                                        \
    }
    LOAD(vkCreateImage, createImage)
    LOAD(vkGetImageMemoryRequirements, imageRequirements)
    LOAD(vkBindImageMemory, bindImage)
    LOAD(vkCreateImageView, createView)
    LOAD(vkCreateBuffer, createBuffer)
    LOAD(vkGetBufferMemoryRequirements, bufferRequirements)
    LOAD(vkBindBufferMemory, bindBuffer)
    LOAD(vkAllocateMemory, allocate)
    LOAD(vkMapMemory, map)
    LOAD(vkCreateShaderModule, createShader)
    LOAD(vkDestroyShaderModule, destroyShader)
    LOAD(vkCreateDescriptorSetLayout, createSetLayout)
    LOAD(vkCreatePipelineLayout, createPipelineLayout)
    LOAD(vkCreateComputePipelines, createPipelines)
    LOAD(vkCreateDescriptorPool, createPool)
    LOAD(vkAllocateDescriptorSets, allocateSets)
    LOAD(vkUpdateDescriptorSets, updateSets)
    LOAD(vkCmdBindPipeline, bindPipeline)
    LOAD(vkCmdBindDescriptorSets, bindSets)
    LOAD(vkCmdPushConstants, pushConstants)
    LOAD(vkCmdDispatch, dispatch)
    LOAD(vkCmdPipelineBarrier, barrier)
    LOAD(vkCmdCopyImageToBuffer, copy)
#undef LOAD

    const uint32_t ew = width / 2, eh = height / 2;
    const VkImageUsageFlags work = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const VkImageUsageFlags readBack = work | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const VkImageUsageFlags blitTarget = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const VkFormat f4 = VK_FORMAT_R32G32B32A32_SFLOAT, f1 = VK_FORMAT_R32_SFLOAT;
    if (!MakeImage(m_eyeQ, eyeFormat, width, height, blitTarget) || !MakeImage(m_upQ, upFormat, width, height, blitTarget)
        || !MakeImage(m_lg, f4, width, height, work) || !MakeImage(m_ge, f4, ew, eh, work) || !MakeImage(m_w, f1, ew, eh, work)
        || !MakeImage(m_m1, f4, ew, eh, work) || !MakeImage(m_m1t, f4, ew, eh, work) || !MakeImage(m_m1b, f4, ew, eh, work)
        || !MakeImage(m_m2, f1, ew, eh, work) || !MakeImage(m_m2t, f1, ew, eh, work) || !MakeImage(m_m2b, f1, ew, eh, work)
        || !MakeImage(m_ab, f4, ew, eh, work) || !MakeImage(m_abt, f4, ew, eh, work) || !MakeImage(m_abb, f4, ew, eh, work)
        || !MakeImage(m_bg, f1, width, height, readBack) || !MakeImage(m_mask, f1, ew, eh, readBack)
        || !MakeImage(m_motionImg[0], f1, width, height, work) || !MakeImage(m_motionImg[1], f1, width, height, work)
        || !MakeImage(m_tiles, f4, uint32_t(m_tilesX), uint32_t(m_tilesY), readBack)) {
        m_error = "cannot make the images";
        return false;
    }
    VkDescriptorSetLayoutBinding bindings[6] = {};
    for (uint32_t i = 0; i < 6; i++) {
        bindings[i].binding = i;
        bindings[i].descriptorType = i < 4 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo setInfo = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    setInfo.bindingCount = 6;
    setInfo.pBindings = bindings;
    VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 16 };
    VkPipelineLayoutCreateInfo layoutInfo = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &m_setLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &push;
    const int sets = 24;
    VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4 * sets }, { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * sets } };
    VkDescriptorPoolCreateInfo poolInfo = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    poolInfo.maxSets = sets;
    poolInfo.poolSizeCount = 2;
    poolInfo.pPoolSizes = sizes;
    if (f.createSetLayout(m_device, &setInfo, nullptr, &m_setLayout) != VK_SUCCESS
        || f.createPipelineLayout(m_device, &layoutInfo, nullptr, &m_layout) != VK_SUCCESS
        || f.createPool(m_device, &poolInfo, nullptr, &m_pool) != VK_SUCCESS) {
        m_error = "cannot make the pipeline layout or descriptor pool";
        return false;
    }
#define PIPE(name, field) MakePipeline(kHud##name##Spirv, sizeof(kHud##name##Spirv), field)
    if (!PIPE(Prepare, m_prepare) || !PIPE(Halve, m_halve) || !PIPE(Moments, m_moments) || !PIPE(BoxH1, m_boxH1)
        || !PIPE(BoxV1, m_boxV1) || !PIPE(BoxH4, m_boxH4) || !PIPE(BoxV4, m_boxV4) || !PIPE(Coef, m_coef) || !PIPE(Apply, m_apply)
        || !PIPE(Weights, m_weights) || !PIPE(Mask, m_maskPipe) || !PIPE(Motion, m_motionPipe) || !PIPE(Match, m_match)
        || !PIPE(Consistent, m_consistent)) {
        m_error = "cannot make the compute pipelines";
        return false;
    }
#undef PIPE
    m_sPrepare = MakeSet({ &m_eyeQ, &m_upQ }, { &m_lg });
    m_sHalve = MakeSet({ &m_lg }, { &m_ge });
    m_sMoments = MakeSet({ &m_ge, &m_w }, { &m_m1, &m_m2 });
    m_sM1H = MakeSet({ &m_m1 }, { &m_m1t });
    m_sM1V = MakeSet({ &m_m1t }, { &m_m1b });
    m_sM2H = MakeSet({ &m_m2 }, { &m_m2t });
    m_sM2V = MakeSet({ &m_m2t }, { &m_m2b });
    m_sCoef = MakeSet({ &m_m1b, &m_m2b }, { &m_ab });
    m_sABH = MakeSet({ &m_ab }, { &m_abt });
    m_sABV = MakeSet({ &m_abt }, { &m_abb });
    m_sApply = MakeSet({ &m_abb, &m_lg }, { &m_bg });
    m_sWeights = MakeSet({ &m_lg, &m_bg }, { &m_w });
    m_sMask = MakeSet({ &m_bg }, { &m_mask });
    for (int i = 0; i < 2; i++) {
        m_sMotion[i] = MakeSet({ &m_bg }, { &m_motionImg[i] });
        // Older = the other one, newer = i.
        m_sMatch[i] = MakeSet({ &m_motionImg[1 - i], &m_motionImg[i] }, { &m_tiles });
        m_sConsistent[i] = MakeSet({ &m_bg, &m_motionImg[1 - i], &m_tiles }, { &m_mask });
    }
    if (!m_sPrepare || !m_sHalve || !m_sMoments || !m_sM1H || !m_sM1V || !m_sM2H || !m_sM2V || !m_sCoef || !m_sABH || !m_sABV
        || !m_sApply || !m_sWeights || !m_sMask || !m_sMotion[0] || !m_sMotion[1] || !m_sMatch[0] || !m_sMatch[1]
        || !m_sConsistent[0] || !m_sConsistent[1]) {
        m_error = "cannot make the descriptor sets";
        return false;
    }
    m_maskBytes = size_t(ew) * eh * 4;
    m_tilesBytes = size_t(m_tilesX) * m_tilesY * 16;
    m_layerBytes = size_t(width) * height * 4;
    m_slots.resize(size_t(slots));
    for (Slot& s : m_slots) {
        VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        info.size = m_maskBytes + m_tilesBytes + m_layerBytes;
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (f.createBuffer(m_device, &info, nullptr, &s.buffer) != VK_SUCCESS) {
            m_error = "cannot make the readback buffers";
            return false;
        }
        VkMemoryRequirements needed = {};
        f.bufferRequirements(m_device, s.buffer, &needed);
        uint32_t type = MemoryType(m_memory, needed.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (type == UINT32_MAX) {
            type = MemoryType(m_memory, needed.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        }
        VkMemoryAllocateInfo allocation = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        allocation.allocationSize = needed.size;
        allocation.memoryTypeIndex = type;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (type == UINT32_MAX || f.allocate(m_device, &allocation, nullptr, &mem) != VK_SUCCESS
            || f.bindBuffer(m_device, s.buffer, mem, 0) != VK_SUCCESS || f.map(m_device, mem, 0, VK_WHOLE_SIZE, 0, &s.mapped) != VK_SUCCESS) {
            m_error = "cannot make the readback buffers";
            return false;
        }
    }
    return true;
}

void HudVk::Dispatch(VkCommandBuffer cb, VkPipeline pipeline, VkDescriptorSet set, uint32_t groupsX, uint32_t groupsY, float p0,
                     float p1, int p2, int p3) {
    struct {
        float p0, p1;
        int p2, p3;
    } params = { p0, p1, p2, p3 };
    f.bindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    f.bindSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, m_layout, 0, 1, &set, 0, nullptr);
    f.pushConstants(cb, m_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
    f.dispatch(cb, groupsX, groupsY, 1);
    // Each pass reads what the one before wrote.
    VkMemoryBarrier b = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    f.barrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
}

void HudVk::Box(VkCommandBuffer cb, bool four, VkDescriptorSet h, VkDescriptorSet v, uint32_t width, uint32_t height, int radius) {
    Dispatch(cb, four ? m_boxH4 : m_boxH1, h, Groups(width, 16), Groups(height, 16), 0, 0, radius);
    Dispatch(cb, four ? m_boxV4 : m_boxV1, v, Groups(width, 16), Groups(height, 16), 0, 0, radius);
}

void HudVk::Record(VkCommandBuffer cb, int slot, bool withTiles, bool layer) {
    const uint32_t w = m_width, h = m_height, ew = w / 2, eh = h / 2;
    auto imageBarrier = [&](VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst,
                            VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
        VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b.srcAccessMask = src;
        b.dstAccessMask = dst;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        f.barrier(cb, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
    };
    // The working images live in GENERAL; the first time they come from UNDEFINED.
    if (!m_layoutsSet) {
        m_layoutsSet = true;
        for (const Image* image : { &m_lg, &m_ge, &m_w, &m_m1, &m_m1t, &m_m1b, &m_m2, &m_m2t, &m_m2b, &m_ab, &m_abt, &m_abb, &m_bg,
                                    &m_mask, &m_motionImg[0], &m_motionImg[1], &m_tiles }) {
            imageBarrier(image->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
                         VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        }
    }
    // The blits' results, for reading.
    for (VkImage image : { m_eyeQ.image, m_upQ.image }) {
        imageBarrier(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    }
    // The last copies out of mask / tiles / layer (the frame before) are done before they are written.
    VkMemoryBarrier copied = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    copied.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    copied.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    f.barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &copied, 0, nullptr, 0, nullptr);

    if (m_tsPool) {
        // After the blits (or the test's upload) are done.
        m_tsReset(cb, m_tsPool, 0, 3);
        m_tsWrite(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, m_tsPool, 0);
    }
    Dispatch(cb, m_prepare, m_sPrepare, Groups(w, 16), Groups(h, 16));
    Dispatch(cb, m_halve, m_sHalve, Groups(ew, 16), Groups(eh, 16));
    // Pass 1 (unweighted, radius 1 at the eighth), then two robust passes leaving out what the
    // background does not explain: (threshold, growth, radius) 0.03, 1, 3 and 0.02, 2, 6.
    struct {
        float threshold;
        int grow, radius;
    } const passes[3] = { { 0, 0, 1 }, { 0.03f, 1, 3 }, { 0.02f, 2, 6 } };
    for (int p = 0; p < 3; p++) {
        if (p > 0) {
            Dispatch(cb, m_weights, m_sWeights, Groups(ew, 16), Groups(eh, 16), passes[p].threshold, 0, passes[p].grow);
        }
        Dispatch(cb, m_moments, m_sMoments, Groups(ew, 16), Groups(eh, 16), 0, 0, p > 0 ? 1 : 0);
        Box(cb, true, m_sM1H, m_sM1V, ew, eh, passes[p].radius);
        Box(cb, false, m_sM2H, m_sM2V, ew, eh, passes[p].radius);
        Dispatch(cb, m_coef, m_sCoef, Groups(ew, 16), Groups(eh, 16));
        Box(cb, true, m_sABH, m_sABV, ew, eh, passes[p].radius);
        Dispatch(cb, m_apply, m_sApply, Groups(w, 16), Groups(h, 16), 0, 0, p == 2 ? 1 : 0);
    }
    // m_bg is the HUD layer now.
    Dispatch(cb, m_maskPipe, m_sMask, Groups(ew, 16), Groups(eh, 16), 0.08f);
    const int motion = 1 - m_motion;
    Dispatch(cb, m_motionPipe, m_sMotion[motion], Groups(w, 16), Groups(h, 16));
    const bool tiles = withTiles && m_haveMotion;
    if (m_tsPool) {
        m_tsWrite(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, m_tsPool, 1);
    }
    if (tiles) {
        Dispatch(cb, m_match, m_sMatch[motion], uint32_t(m_tilesX), uint32_t(m_tilesY), kGoodConfidence);
        // The mask again, only where the HUD's motion explains the layer.
        Dispatch(cb, m_consistent, m_sConsistent[motion], Groups(ew, 16), Groups(eh, 16), 0.08f);
    }
    m_motion = motion;
    m_haveMotion = true;

    if (m_tsPool) {
        m_tsWrite(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, m_tsPool, 2);
    }
    VkMemoryBarrier toCopy = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    toCopy.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    toCopy.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    f.barrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &toCopy, 0, nullptr, 0, nullptr);
    const Slot& s = m_slots[size_t(slot)];
    VkBufferImageCopy region = {};
    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.imageExtent = { ew, eh, 1 };
    f.copy(cb, m_mask.image, VK_IMAGE_LAYOUT_GENERAL, s.buffer, 1, &region);
    if (tiles) {
        region.bufferOffset = m_maskBytes;
        region.imageExtent = { uint32_t(m_tilesX), uint32_t(m_tilesY), 1 };
        f.copy(cb, m_tiles.image, VK_IMAGE_LAYOUT_GENERAL, s.buffer, 1, &region);
    }
    if (layer) {
        region.bufferOffset = m_maskBytes + m_tilesBytes;
        region.imageExtent = { w, h, 1 };
        f.copy(cb, m_bg.image, VK_IMAGE_LAYOUT_GENERAL, s.buffer, 1, &region);
    }
    VkMemoryBarrier host = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    f.barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr, 0, nullptr);
}

const float* HudVk::MaskOf(int slot) const {
    return static_cast<const float*>(m_slots[size_t(slot)].mapped);
}

const float* HudVk::TilesOf(int slot) const {
    return reinterpret_cast<const float*>(static_cast<const uint8_t*>(m_slots[size_t(slot)].mapped) + m_maskBytes);
}

const float* HudVk::LayerOf(int slot) const {
    return reinterpret_cast<const float*>(static_cast<const uint8_t*>(m_slots[size_t(slot)].mapped) + m_maskBytes + m_tilesBytes);
}

void HudVk::TilesForStreamer(const float* raw, int tilesX, int tilesY, uint32_t width, float* out) {
    const size_t count = size_t(tilesX) * tilesY;
    const float none = std::numeric_limits<float>::quiet_NaN();
    for (int eye = 0; eye < 2; eye++) {
        std::vector<float> xs, ys;
        auto inEye = [&](size_t t) { return (int(t % tilesX) * kTile < int(width / 2) ? 0 : 1) == eye; };
        for (size_t t = 0; t < count; t++) {
            if (inEye(t) && raw[4 * t + 3] > 0.5f) {
                xs.push_back(raw[4 * t]);
                ys.push_back(raw[4 * t + 1]);
            }
        }
        auto median = [](std::vector<float>& v) {
            if (v.empty()) {
                return 0.0f;
            }
            std::sort(v.begin(), v.end());
            const size_t m = v.size() / 2;
            return v.size() % 2 ? v[m] : 0.5f * (v[m - 1] + v[m]);
        };
        const float mx = median(xs), my = median(ys);
        for (size_t t = 0; t < count; t++) {
            if (!inEye(t)) {
                continue;
            }
            // Only tiles with a motion of their own, not far off the eye's median: a tile of scene
            // detail that is not HUD gets none (it was given the HUD's median before, live
            // 2026-12-05, and the scene there jumped with the HUD).
            const bool taken = raw[4 * t + 3] > 0.5f && std::hypot(raw[4 * t] - mx, raw[4 * t + 1] - my) < 12.0f;
            out[2 * t] = taken ? raw[4 * t] : none;
            out[2 * t + 1] = taken ? raw[4 * t + 1] : none;
        }
    }
}

} // namespace fov

#endif
