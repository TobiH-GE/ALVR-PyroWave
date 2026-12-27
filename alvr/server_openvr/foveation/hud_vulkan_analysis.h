#pragma once

// The HUD analysis on the game's Vulkan device (hud_analysis.hlsl, the passes of tools/choicetest/hud_reference/HudGpu.cpp): for
// foveation_hud_capture.cpp, and for tools/choicetest/hudvk_test.cpp, which checks it offline.
//
// It owns the quarter resolution images the capture's blits write (EyeQuarter, UpQuarter: left in
// TRANSFER_DST_OPTIMAL by the blits), everything the passes need, and per slot a host-visible
// buffer the mask and tiles are copied to. Record adds the analysis to a command buffer; once that
// is done on the GPU, MaskOf / TilesOf of the slot hold the results.

#define VK_NO_PROTOTYPES
#include "vulkan/vulkan.h"

#include <cstdint>
#include <string>
#include <vector>

namespace fov {

class HudVk {
public:
    // slots: readback buffers (captures in flight). Formats: the capture's (8 bit eye, upscaled
    // B10G11R11 or RGBA16F). False (and Error()) when anything cannot be made.
    bool Init(VkDevice device, PFN_vkGetDeviceProcAddr getDeviceProc, const VkPhysicalDeviceMemoryProperties& memory,
              VkFormat eyeFormat, VkFormat upFormat, uint32_t width, uint32_t height, int slots);
    const std::string& Error() const { return m_error; }

    VkImage EyeQuarter() const { return m_eyeQ.image; }
    VkImage UpQuarter() const { return m_upQ.image; }
    uint32_t Width() const { return m_width; }
    uint32_t Height() const { return m_height; }
    int TilesX() const { return m_tilesX; }
    int TilesY() const { return m_tilesY; }

    // The analysis of the capture in EyeQuarter / UpQuarter (written by blits just before, in
    // TRANSFER_DST_OPTIMAL), the motion against the capture analysed before when withTiles, and
    // the copies of mask and tiles into the slot's buffer. layer: also copy the HUD layer (checks).
    void Record(VkCommandBuffer cb, int slot, bool withTiles, bool layer = false);
    // Checks: GPU timestamps around the passes into this pool (3 queries: start, before the block
    // matching, end), when given.
    void SetTimestamps(VkQueryPool pool, PFN_vkCmdWriteTimestamp write, PFN_vkCmdResetQueryPool reset) {
        m_tsPool = pool;
        m_tsWrite = write;
        m_tsReset = reset;
    }

    // After the slot's commands are done: the mask ((height / 2) x (width / 2) floats, 1 HUD),
    // the tiles (x, y, confidence, taken per tile, rows of TilesX), the layer (width x height).
    const float* MaskOf(int slot) const;
    const float* TilesOf(int slot) const;
    const float* LayerOf(int slot) const;

    // The tiles as the streamer takes them (x, y per tile): those with a motion of their own and
    // within 12 pixels of their eye's median; the others NaN (no HUD motion there). raw: TilesOf.
    static void TilesForStreamer(const float* raw, int tilesX, int tilesY, uint32_t width, float* out);

private:
    struct Image {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t width = 0, height = 0;
    };
    bool MakeImage(Image& image, VkFormat format, uint32_t width, uint32_t height, VkImageUsageFlags usage);
    bool MakePipeline(const unsigned char* code, size_t bytes, VkPipeline& pipeline);
    VkDescriptorSet MakeSet(std::initializer_list<const Image*> sampled, std::initializer_list<const Image*> storage);
    void Dispatch(VkCommandBuffer cb, VkPipeline pipeline, VkDescriptorSet set, uint32_t groupsX, uint32_t groupsY, float p0 = 0,
                  float p1 = 0, int p2 = 0, int p3 = 0);
    void Box(VkCommandBuffer cb, bool four, VkDescriptorSet h, VkDescriptorSet v, uint32_t width, uint32_t height, int radius);

    struct Functions {
        PFN_vkCreateImage createImage = nullptr;
        PFN_vkGetImageMemoryRequirements imageRequirements = nullptr;
        PFN_vkBindImageMemory bindImage = nullptr;
        PFN_vkCreateImageView createView = nullptr;
        PFN_vkCreateBuffer createBuffer = nullptr;
        PFN_vkGetBufferMemoryRequirements bufferRequirements = nullptr;
        PFN_vkBindBufferMemory bindBuffer = nullptr;
        PFN_vkAllocateMemory allocate = nullptr;
        PFN_vkMapMemory map = nullptr;
        PFN_vkCreateShaderModule createShader = nullptr;
        PFN_vkDestroyShaderModule destroyShader = nullptr;
        PFN_vkCreateDescriptorSetLayout createSetLayout = nullptr;
        PFN_vkCreatePipelineLayout createPipelineLayout = nullptr;
        PFN_vkCreateComputePipelines createPipelines = nullptr;
        PFN_vkCreateDescriptorPool createPool = nullptr;
        PFN_vkAllocateDescriptorSets allocateSets = nullptr;
        PFN_vkUpdateDescriptorSets updateSets = nullptr;
        PFN_vkCmdBindPipeline bindPipeline = nullptr;
        PFN_vkCmdBindDescriptorSets bindSets = nullptr;
        PFN_vkCmdPushConstants pushConstants = nullptr;
        PFN_vkCmdDispatch dispatch = nullptr;
        PFN_vkCmdPipelineBarrier barrier = nullptr;
        PFN_vkCmdCopyImageToBuffer copy = nullptr;
    } f;

    VkQueryPool m_tsPool = VK_NULL_HANDLE;
    PFN_vkCmdWriteTimestamp m_tsWrite = nullptr;
    PFN_vkCmdResetQueryPool m_tsReset = nullptr;
    VkDevice m_device = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties m_memory = {};
    std::string m_error;
    uint32_t m_width = 0, m_height = 0;
    int m_tilesX = 0, m_tilesY = 0;
    bool m_layoutsSet = false;     // the images moved from UNDEFINED to GENERAL once
    int m_motion = 0;              // m_motionImg written last
    bool m_haveMotion = false;

    Image m_eyeQ, m_upQ, m_lg, m_ge, m_w, m_m1, m_m1t, m_m1b, m_m2, m_m2t, m_m2b, m_ab, m_abt, m_abb, m_bg, m_mask, m_motionImg[2],
        m_tiles;
    VkDescriptorSetLayout m_setLayout = VK_NULL_HANDLE;
    VkPipelineLayout m_layout = VK_NULL_HANDLE;
    VkDescriptorPool m_pool = VK_NULL_HANDLE;
    VkPipeline m_prepare = VK_NULL_HANDLE, m_halve = VK_NULL_HANDLE, m_moments = VK_NULL_HANDLE, m_boxH1 = VK_NULL_HANDLE,
               m_boxV1 = VK_NULL_HANDLE, m_boxH4 = VK_NULL_HANDLE, m_boxV4 = VK_NULL_HANDLE, m_coef = VK_NULL_HANDLE,
               m_apply = VK_NULL_HANDLE, m_weights = VK_NULL_HANDLE, m_maskPipe = VK_NULL_HANDLE, m_motionPipe = VK_NULL_HANDLE,
               m_match = VK_NULL_HANDLE, m_consistent = VK_NULL_HANDLE;
    VkDescriptorSet m_sPrepare = VK_NULL_HANDLE, m_sHalve = VK_NULL_HANDLE, m_sMoments = VK_NULL_HANDLE, m_sM1H = VK_NULL_HANDLE,
                    m_sM1V = VK_NULL_HANDLE, m_sM2H = VK_NULL_HANDLE, m_sM2V = VK_NULL_HANDLE, m_sCoef = VK_NULL_HANDLE,
                    m_sABH = VK_NULL_HANDLE, m_sABV = VK_NULL_HANDLE, m_sApply = VK_NULL_HANDLE, m_sWeights = VK_NULL_HANDLE,
                    m_sMask = VK_NULL_HANDLE, m_sMotion[2] = {}, m_sMatch[2] = {}, m_sConsistent[2] = {};

    struct Slot {
        VkBuffer buffer = VK_NULL_HANDLE;
        void* mapped = nullptr;
    };
    std::vector<Slot> m_slots;
    size_t m_maskBytes = 0, m_tilesBytes = 0, m_layerBytes = 0;
};

} // namespace fov
