// Offline check of alvr_foveation.dll's Vulkan part without SteamVR: the driver's parameters (full
// rate 30-70 % of each eye, 2x2 up to 20-80 %, 4x4 outside), the DLL's hooks in place before the
// device is created, two eye images handed to the DLL as a Submit would, then two frames drawn
// into the left eye with a pixel shader that gives every pixel its own value (the patterns are
// uploaded at the Submit after the first). Where the shading is coarse, whole blocks of pixels come
// out the same; the test counts that per area, and in a target of another size (no pattern).
//
// foveation_vulkan_test.exe <path of alvr_foveation.dll>
// Shaders: glslc -mfmt=num foveation_vulkan_test.vert / .frag -> test.vert.inc / test.frag.inc

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#define VK_NO_PROTOTYPES
#include "vulkan/vulkan.h"

#include "openvr.h"

#include <cstdio>
#include <cstring>
#include <vector>

#include "../cpp/alvr_server/FoveatedRenderingShared.h"

static const uint32_t kVert[] = {
#include "test.vert.inc"
};
static const uint32_t kFrag[] = {
#include "test.frag.inc"
};
// FOV_TEST_BROKEN4X4: black where the shading is 4x4, as DOOM VFR draws (glslc -mfmt=num
// foveation_vulkan_test_broken.frag -> test.frag_broken.inc).
static const uint32_t kFragBroken[] = {
#include "test.frag_broken.inc"
};

#define CHECK(x)                                                                                                                         \
    do {                                                                                                                                 \
        VkResult r_ = (x);                                                                                                               \
        if (r_ != VK_SUCCESS) {                                                                                                          \
            printf("%s failed: %d\n", #x, int(r_));                                                                                      \
            return 1;                                                                                                                    \
        }                                                                                                                                \
    } while (0)

PFN_vkGetInstanceProcAddr gipa;
PFN_vkGetDeviceProcAddr gdpa;
VkInstance instance;
VkDevice device;
#define IFN(name) auto name = reinterpret_cast<PFN_##name>(gipa(instance, #name))
#define DFN(name) auto name = reinterpret_cast<PFN_##name>(gdpa(device, #name))

int main(int argc, char** argv) {
    const char* dll = argc > 1 ? argv[1] : "alvr_foveation.dll";
    const uint32_t W = 2048, H = 1600;

    // FOV_TEST_PROBE: frames enough for the DLL's 4x4 check, which starts after this many.
    const bool probe = getenv("FOV_TEST_PROBE") != nullptr;
    if (probe) {
        SetEnvironmentVariableW(L"ALVR_FOVEATION_PROBE_AFTER", L"10");
    }
    // A block of its own (the DLL takes the name from the environment), so a running driver keeps its own.
    const wchar_t kTestMapping[] = L"Local\\ALVR_FoveatedRendering_Test";
    SetEnvironmentVariableW(L"ALVR_FOVEATION_MAPPING", kTestMapping);
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(AlvrFoveationShared), kTestMapping);
    auto* shared = static_cast<AlvrFoveationShared*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(AlvrFoveationShared)));
    std::memset(shared, 0, sizeof(*shared));
    shared->magic = ALVR_FOVEATION_MAGIC;
    shared->version = ALVR_FOVEATION_VERSION;
    shared->enabled = 1;
    for (int e = 0; e < 2; e++) {
        for (int y = 0; y < ALVR_FOVEATION_GRID; y++) {
            for (int x = 0; x < ALVR_FOVEATION_GRID; x++) {
                const float u = (x + 0.5f) / ALVR_FOVEATION_GRID, v = (y + 0.5f) / ALVR_FOVEATION_GRID;
                auto inside = [&](float lo, float hi) { return u > lo && u < hi && v > lo && v < hi; };
                shared->rate[e][y][x] = inside(0.3f, 0.7f) ? ALVR_RATE_1X1 : inside(0.2f, 0.8f) ? ALVR_RATE_2X2 : ALVR_RATE_4X4;
            }
        }
    }
    shared->sequence = 2;

    HMODULE vulkan = LoadLibraryA("vulkan-1.dll");
    gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vulkan, "vkGetInstanceProcAddr"));
    // The DLL before the instance and the device, as in a game that it is loaded into early.
    HMODULE module = LoadLibraryA(dll);
    auto install = reinterpret_cast<bool (*)()>(GetProcAddress(module, "AlvrFoveationTestInstallVulkanHooks"));
    auto submit = reinterpret_cast<void (*)(const vr::VRVulkanTextureData_t*, const vr::VRVulkanTextureData_t*)>(
        GetProcAddress(module, "AlvrFoveationTestSubmitVulkan")
    );
    if (!module || !install || !submit) {
        printf("cannot load %s or its test functions\n", dll);
        return 1;
    }
    printf("Vulkan hooks: %s\n", install() ? "installed" : "NOT installed");
    auto vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    // FOV_TEST_VK10: a Vulkan 1.0 instance without extensions, as older games create (DOOM VFR).
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "foveation test", 1, nullptr, 0,
                              getenv("FOV_TEST_VK10") ? VK_API_VERSION_1_0 : VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app };
    CHECK(vkCreateInstance(&ici, nullptr, &instance));
    IFN(vkEnumeratePhysicalDevices);
    IFN(vkGetPhysicalDeviceProperties);
    IFN(vkGetPhysicalDeviceQueueFamilyProperties);
    IFN(vkGetPhysicalDeviceMemoryProperties);
    IFN(vkCreateDevice);
    gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(instance, "vkGetDeviceProcAddr"));
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(instance, &n, nullptr);
    std::vector<VkPhysicalDevice> physicals(n);
    vkEnumeratePhysicalDevices(instance, &n, physicals.data());
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    for (auto p : physicals) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(p, &props);
        if (props.vendorID == 0x10de && physical == VK_NULL_HANDLE) {
            physical = p;
            printf("GPU: %s\n", props.deviceName);
        }
    }
    if (physical == VK_NULL_HANDLE) {
        printf("no NVIDIA GPU\n");
        return 1;
    }


    uint32_t families = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, nullptr);
    std::vector<VkQueueFamilyProperties> familyProps(families);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, familyProps.data());
    uint32_t family = 0;
    while (!(familyProps[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) family++;
    const float priority = 1.f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, family, 1, &priority };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &qci };
    // FOV_TEST_KHR: a device with VK_KHR_fragment_shading_rate (its pipeline rate only, as a game
    // using it for itself) and dynamic rendering, as HL2 VR's DXVK: the DLL's KHR attachment.
    // FOV_TEST_KHR_PASSES: the same device, drawing with render pass objects (No Man's Sky).
    const bool khrPasses = getenv("FOV_TEST_KHR_PASSES") != nullptr;
    const bool khrDevice = getenv("FOV_TEST_KHR") != nullptr || khrPasses;
    const bool khr = khrDevice && !khrPasses; // dynamic rendering
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR fsr = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR };
    fsr.pipelineFragmentShadingRate = VK_TRUE;
    VkPhysicalDeviceVulkan13Features v13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &fsr };
    v13.dynamicRendering = VK_TRUE;
    const char* khrExtensions[] = { VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME };
    if (khrDevice) {
        dci.pNext = &v13;
        dci.enabledExtensionCount = 1;
        dci.ppEnabledExtensionNames = khrExtensions;
        printf("VK_KHR_fragment_shading_rate, %s\n", khr ? "dynamic rendering" : "render pass objects");
    }
    CHECK(vkCreateDevice(physical, &dci, nullptr, &device));
    DFN(vkGetDeviceQueue);
    DFN(vkCreateImage);
    DFN(vkGetImageMemoryRequirements);
    DFN(vkAllocateMemory);
    DFN(vkBindImageMemory);
    DFN(vkCreateImageView);
    DFN(vkCreateRenderPass);
    DFN(vkCreateFramebuffer);
    DFN(vkCreateShaderModule);
    DFN(vkCreatePipelineLayout);
    DFN(vkCreateGraphicsPipelines);
    DFN(vkCreateCommandPool);
    DFN(vkAllocateCommandBuffers);
    DFN(vkBeginCommandBuffer);
    DFN(vkEndCommandBuffer);
    DFN(vkCmdBeginRenderPass);
    DFN(vkCmdEndRenderPass);
    DFN(vkCmdBindPipeline);
    DFN(vkCmdSetViewport);
    DFN(vkCmdSetScissor);
    DFN(vkCmdSetViewportWithCount);
    DFN(vkCmdSetScissorWithCount);
    DFN(vkCmdPushConstants);
    DFN(vkCmdDraw);
    DFN(vkCmdCopyImageToBuffer);
    DFN(vkCreateBuffer);
    DFN(vkGetBufferMemoryRequirements);
    DFN(vkBindBufferMemory);
    DFN(vkMapMemory);
    DFN(vkQueueSubmit);
    DFN(vkQueueWaitIdle);
    DFN(vkResetCommandBuffer);
    DFN(vkCmdBeginRendering);
    DFN(vkCmdEndRendering);
    DFN(vkCmdPipelineBarrier);
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    auto memoryType = [&](uint32_t bits, VkMemoryPropertyFlags flags) {
        for (uint32_t i = 0; i < memory.memoryTypeCount; i++)
            if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & flags) == flags) return i;
        return 0u;
    };

    // Render pass: one color attachment, cleared, left for the copy.
    VkAttachmentDescription attachment = { 0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR,
                                           VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription subpass = { 0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, nullptr, 1, &ref };
    VkRenderPassCreateInfo rpci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &attachment, 1, &subpass };
    VkRenderPass renderPass;
    CHECK(vkCreateRenderPass(device, &rpci, nullptr, &renderPass));

    struct Target {
        uint32_t w, h;
        VkImage image;
        VkImageView view;
        VkFramebuffer framebuffer;
    };
    auto makeTarget = [&](uint32_t w, uint32_t h, Target& t) {
        VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_R8G8B8A8_UNORM;
        ii.extent = { w, h, 1 };
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        vkCreateImage(device, &ii, nullptr, &t.image);
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(device, t.image, &req);
        VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size,
                                    memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
        VkDeviceMemory mem;
        vkAllocateMemory(device, &ai, nullptr, &mem);
        vkBindImageMemory(device, t.image, mem, 0);
        VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vi.image = t.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = ii.format;
        vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageView& view = t.view;
        vkCreateImageView(device, &vi, nullptr, &view);
        VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, renderPass, 1, &view, w, h, 1 };
        vkCreateFramebuffer(device, &fi, nullptr, &t.framebuffer);
        t.w = w;
        t.h = h;
    };
    Target eyes[2], other;
    makeTarget(W, H, eyes[0]);
    makeTarget(W, H, eyes[1]);
    makeTarget(1024, 1024, other);

    VkShaderModuleCreateInfo smi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kVert), kVert };
    VkShaderModule vs, fs;
    CHECK(vkCreateShaderModule(device, &smi, nullptr, &vs));
    const bool broken = getenv("FOV_TEST_BROKEN4X4") != nullptr;
    smi.codeSize = broken ? sizeof(kFragBroken) : sizeof(kFrag);
    smi.pCode = broken ? kFragBroken : kFrag;
    if (broken) {
        printf("black where the shading is 4x4\n");
    }
    CHECK(vkCreateShaderModule(device, &smi, nullptr, &fs));
    VkPushConstantRange push = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8 };
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 0, nullptr, 1, &push };
    VkPipelineLayout layout;
    CHECK(vkCreatePipelineLayout(device, &pli, nullptr, &layout));
    VkPipelineShaderStageCreateInfo stages[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main" },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main" },
    };
    VkPipelineVertexInputStateCreateInfo vertexInput = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo assembly = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
                                                        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo viewportState = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr };
    VkPipelineRasterizationStateCreateInfo raster = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.f;
    VkPipelineMultisampleStateCreateInfo multisample = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, nullptr, 0,
                                                         VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState blendAttachment = {};
    blendAttachment.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo blend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    blend.attachmentCount = 1;
    blend.pAttachments = &blendAttachment;
    // FOV_TEST_WITH_COUNT: the viewport count set when drawing too, as modern engines do.
    const bool withCount = getenv("FOV_TEST_WITH_COUNT") != nullptr;
    const VkDynamicState dynamicStates[] = { withCount ? VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT : VK_DYNAMIC_STATE_VIEWPORT,
                                             withCount ? VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT : VK_DYNAMIC_STATE_SCISSOR };
    if (withCount) {
        viewportState.viewportCount = 0;
        viewportState.scissorCount = 0;
        printf("viewport count set when drawing\n");
    }
    VkPipelineDynamicStateCreateInfo dynamic = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dynamicStates };
    VkGraphicsPipelineCreateInfo gpi = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gpi.stageCount = 2;
    gpi.pStages = stages;
    gpi.pVertexInputState = &vertexInput;
    gpi.pInputAssemblyState = &assembly;
    gpi.pViewportState = &viewportState;
    gpi.pRasterizationState = &raster;
    gpi.pMultisampleState = &multisample;
    gpi.pColorBlendState = &blend;
    gpi.pDynamicState = &dynamic;
    gpi.layout = layout;
    gpi.renderPass = renderPass;
    const VkFormat colorFormat = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo rendering = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, 0, 1, &colorFormat };
    if (khr) {
        gpi.renderPass = VK_NULL_HANDLE;
        gpi.pNext = &rendering;
    }
    // FOV_TEST_NULL_VIEWPORT (with FOV_TEST_WITH_COUNT): no viewport state at all, as Source 2 does.
    if (withCount && getenv("FOV_TEST_NULL_VIEWPORT") != nullptr) {
        gpi.pViewportState = nullptr;
        printf("no viewport state\n");
    }
    VkPipeline pipeline;
    CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpi, nullptr, &pipeline));

    VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family };
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(device, &cpi, nullptr, &pool));
    VkCommandBufferAllocateInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    VkCommandBuffer cmd;
    auto vkAllocateCommandBuffersLoader = reinterpret_cast<PFN_vkAllocateCommandBuffers>(GetProcAddress(vulkan, "vkAllocateCommandBuffers"));
    CHECK(vkAllocateCommandBuffersLoader(device, &cbi, &cmd));

    // Readback buffer, big enough for the eye target.
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, VkDeviceSize(W) * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VkBuffer readback;
    vkCreateBuffer(device, &bi, nullptr, &readback);
    VkMemoryRequirements breq;
    vkGetBufferMemoryRequirements(device, readback, &breq);
    VkMemoryAllocateInfo bai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, breq.size,
                                 memoryType(breq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    VkDeviceMemory readbackMemory;
    vkAllocateMemory(device, &bai, nullptr, &readbackMemory);
    vkBindBufferMemory(device, readback, readbackMemory, 0);
    void* mapped;
    vkMapMemory(device, readbackMemory, 0, VK_WHOLE_SIZE, 0, &mapped);

    vr::VRVulkanTextureData_t eyeData[2];
    for (int e = 0; e < 2; e++) {
        eyeData[e] = { (uint64_t)eyes[e].image, device, physical, instance, queue, family, W, H, VK_FORMAT_R8G8B8A8_UNORM, 1 };
    }
    auto draw = [&](const Target& t) -> int {
        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        CHECK(vkBeginCommandBuffer(cmd, &begin));
        VkClearValue clear = {};
        VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = t.image;
        barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        if (khr) {
            barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr,
                                 1, &barrier);
            VkRenderingAttachmentInfo color = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
            color.imageView = t.view;
            color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, { { 0, 0 }, { t.w, t.h } }, 1, 0, 1, &color };
            vkCmdBeginRendering(cmd, &ri);
        } else {
            VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, renderPass, t.framebuffer, { { 0, 0 }, { t.w, t.h } }, 1, &clear };
            vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        }
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        VkViewport vp = { 0, 0, float(t.w), float(t.h), 0, 1 };
        VkRect2D scissor = { { 0, 0 }, { t.w, t.h } };
        if (withCount) {
            vkCmdSetViewportWithCount(cmd, 1, &vp);
            vkCmdSetScissorWithCount(cmd, 1, &scissor);
        } else {
            vkCmdSetViewport(cmd, 0, 1, &vp);
            vkCmdSetScissor(cmd, 0, 1, &scissor);
        }
        const float size[2] = { float(t.w), float(t.h) };
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8, size);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        if (khr) {
            vkCmdEndRendering(cmd);
            barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                 &barrier);
        } else {
            vkCmdEndRenderPass(cmd);
        }
        VkBufferImageCopy region = {};
        region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.imageExtent = { t.w, t.h, 1 };
        vkCmdCopyImageToBuffer(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &region);
        CHECK(vkEndCommandBuffer(cmd));
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
        CHECK(vkQueueWaitIdle(queue));
        return 0;
    };
    auto report = [&](const char* name, const Target& t) {
        auto pixel = [&](uint32_t x, uint32_t y) { return static_cast<const uint32_t*>(mapped)[size_t(y) * t.w + x]; };
        auto blocks = [&](float u0, float v0, float u1, float v1) {
            int n = 0, same = 0;
            for (uint32_t y = uint32_t(v0 * t.h) & ~3u; y + 4 <= uint32_t(v1 * t.h); y += 4)
                for (uint32_t x = uint32_t(u0 * t.w) & ~3u; x + 4 <= uint32_t(u1 * t.w); x += 4) {
                    bool all = true;
                    for (uint32_t j = 0; j < 4 && all; j++)
                        for (uint32_t i = 0; i < 4 && all; i++) all = pixel(x + i, y + j) == pixel(x, y);
                    n++;
                    same += all;
                }
            return n ? 100.0 * same / n : 0.0;
        };
        auto pairs = [&](float u0, float v0, float u1, float v1) {
            int n = 0, same = 0;
            for (uint32_t y = uint32_t(v0 * t.h); y < uint32_t(v1 * t.h); y++)
                for (uint32_t x = uint32_t(u0 * t.w) & ~1u; x + 2 <= uint32_t(u1 * t.w); x += 2) {
                    n++;
                    same += pixel(x, y) == pixel(x + 1, y);
                }
            return n ? 100.0 * same / n : 0.0;
        };
        printf("%s %ux%u: 4x4 blocks all alike: center %.1f %%, corner %.1f %%, ring 2x2 %.1f %%; pairs alike: center %.1f %%, ring %.1f %%\n",
               name, t.w, t.h, blocks(0.4f, 0.4f, 0.6f, 0.6f), blocks(0.f, 0.f, 0.15f, 0.15f), blocks(0.21f, 0.21f, 0.29f, 0.29f),
               pairs(0.4f, 0.4f, 0.6f, 0.6f), pairs(0.21f, 0.21f, 0.29f, 0.29f));
    };

    submit(&eyeData[0], &eyeData[1]);
    if (draw(eyes[0])) return 1;
    report("frame 1 (pattern asked for)", eyes[0]);
    submit(&eyeData[0], &eyeData[1]);
    if (draw(eyes[0])) return 1;
    report("frame 2, eye target", eyes[0]);
    if (draw(other)) return 1;
    report("frame 2, other target", other);
    if (probe) {
        for (int frame = 0; frame < 150; frame++) {
            if (draw(eyes[0]) || draw(eyes[1])) return 1;
            submit(&eyeData[0], &eyeData[1]);
        }
        if (draw(eyes[0])) return 1;
        report("after the 4x4 check, eye target", eyes[0]);
    }
    return 0;
}
