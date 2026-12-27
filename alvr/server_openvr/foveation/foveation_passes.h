#pragma once

// Look-only recorder of a Vulkan game's drawing order (foveation_passes.cpp): which steps draw into
// which image, and the images after them. For finding where a game draws its HUD. On only while the
// file %TEMP%\alvr_passes_probe is there when the game makes its device; it holds the folder to write to.
// Include vulkan.h before.

namespace fov {

// Whether the file is there (looked for once per process). False: nothing below does anything.
bool PassesOn();

void PassesDevice(VkDevice device, const VkPhysicalDeviceMemoryProperties& memory, PFN_vkGetDeviceProcAddr getProc);
void PassesDeviceGone(VkDevice device);
// The image's creation info with copying from it allowed (`copy` holds it), or the game's.
const VkImageCreateInfo* PassesImageInfo(const VkImageCreateInfo* info, VkImageCreateInfo& copy);
void PassesImage(VkImage image, const VkImageCreateInfo* info);
void PassesView(VkImageView view, const VkImageViewCreateInfo* info);
void PassesRenderPass(VkRenderPass pass, const VkRenderPassCreateInfo* info);
void PassesRenderPass2(VkRenderPass pass, const VkRenderPassCreateInfo2* info);
void PassesFramebuffer(VkFramebuffer framebuffer, const VkFramebufferCreateInfo* info);
void PassesPipelines(uint32_t count, const VkGraphicsPipelineCreateInfo* infos, const VkPipeline* pipelines);
void PassesBeginCommandBuffer(VkCommandBuffer cmd);
void PassesBeginRenderPass(VkCommandBuffer cmd, const VkRenderPassBeginInfo* begin);
void PassesBeginRendering(VkCommandBuffer cmd, const VkRenderingInfo* info);
// The right eye's Submit, on the queue the game hands over.
void PassesFrameEnd(VkQueue queue, uint32_t width, uint32_t height, uint64_t eyeImage);

} // namespace fov
