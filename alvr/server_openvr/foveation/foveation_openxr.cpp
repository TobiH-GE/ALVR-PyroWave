// OpenXR part of alvr_foveation.dll: an implicit OpenXR API layer (alvr_foveation_layer.json,
// registered by the driver while it runs, GameFoveation.cpp). OpenXR games do not use OpenVR's
// Submit, so the layer takes the eyes from xrEndFrame instead: the swapchain image each projection
// view names, its size and the rectangle the eye covers. The rest is the same as for OpenVR games
// (alvr_foveation.cpp, foveation_vulkan.cpp): the shading rate pattern wherever the game renders
// into an eye.
//
// After the layer framework of OpenXR-Toolkit (Matthieu Bucchianeri, MIT): the negotiation with the
// loader, and the eyes known by their swapchains rather than by one submitted texture.

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D12
#define XR_USE_GRAPHICS_API_VULKAN
#define VK_NO_PROTOTYPES

#include "foveation_internal.h"

#include <d3d11.h>
#include <d3d12.h>
#include <unknwn.h>

#include "vulkan/vulkan.h"

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

#include <cstring>
#include <mutex>
#include <unordered_map>

namespace fov {
namespace {

const char kLayerName[] = "XR_APILAYER_ALVR_foveation";

// Without the driver, or in a game with an anti-cheat: the layer only passes the calls on.
bool g_passive = false;

PFN_xrGetInstanceProcAddr g_next = nullptr;
// The next xrGetInstanceProcAddr per live instance. Unity creates an instance, destroys it and
// creates another, and the runtime may be unloaded in between: a layer above us (KRVR) asking with
// the old instance or none then made g_next call into nothing (Wake, 2026-10-24).
std::mutex g_instancesMutex;
std::unordered_map<XrInstance, PFN_xrGetInstanceProcAddr> g_instances;

// The next xrGetInstanceProcAddr to ask for `instance`: its own, for no instance one of a live
// instance (the runtime is loaded then); null when there is none to ask safely.
PFN_xrGetInstanceProcAddr NextFor(XrInstance instance) {
    std::lock_guard<std::mutex> lock(g_instancesMutex);
    if (instance == XR_NULL_HANDLE) {
        return g_instances.empty() ? nullptr : g_instances.begin()->second;
    }
    const auto found = g_instances.find(instance);
    return found != g_instances.end() ? found->second : nullptr;
}
PFN_xrCreateSession g_createSession = nullptr;
PFN_xrDestroySession g_destroySession = nullptr;
PFN_xrCreateSwapchain g_createSwapchain = nullptr;
PFN_xrDestroySwapchain g_destroySwapchain = nullptr;
PFN_xrEnumerateSwapchainImages g_enumerateSwapchainImages = nullptr;
PFN_xrAcquireSwapchainImage g_acquireSwapchainImage = nullptr;
PFN_xrEndFrame g_endFrame = nullptr;
PFN_xrEnumerateViewConfigurationViews g_enumerateViews = nullptr;

enum class Api { None, D3D11, D3D12, Vulkan, Other };

// The session's graphics (one session at a time).
struct Session {
    XrSession session = XR_NULL_HANDLE;
    Api api = Api::None;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    ID3D12CommandQueue* queue12 = nullptr;
};
Session g_session;

struct Swapchain {
    XrSwapchainCreateInfo info {};
    std::vector<void*> images; // ID3D11Texture2D* or VkImage
    uint32_t acquired = 0;
};
std::mutex g_xrMutex;
std::unordered_map<XrSwapchain, Swapchain> g_swapchains;

const char* ApiName(XrStructureType type) {
    switch (type) {
    case XR_TYPE_GRAPHICS_BINDING_D3D11_KHR:
        return "D3D11";
    case XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR:
        return "Vulkan";
    case XR_TYPE_GRAPHICS_BINDING_D3D12_KHR:
        return "D3D12";
    case XR_TYPE_GRAPHICS_BINDING_OPENGL_WIN32_KHR:
        return "OpenGL";
    default:
        return "unknown";
    }
}

XRAPI_ATTR XrResult XRAPI_CALL Layer_CreateSession(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session) {
    const XrResult result = g_createSession(instance, info, session);
    if (XR_FAILED(result)) {
        return result;
    }
    std::lock_guard<std::mutex> lock(g_xrMutex);
    g_session = {};
    g_session.session = *session;
    g_session.api = Api::Other;
    for (auto* s = static_cast<const XrBaseInStructure*>(info->next); s != nullptr; s = s->next) {
        if (s->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) {
            g_session.api = Api::D3D11;
        } else if (s->type == XR_TYPE_GRAPHICS_BINDING_D3D12_KHR) {
            auto* d3d12 = reinterpret_cast<const XrGraphicsBindingD3D12KHR*>(s);
            g_session.api = Api::D3D12;
            g_session.queue12 = d3d12->queue;
            // Hooked now at the latest, before the game makes views of its swapchain images.
            D3d12InitDevice(d3d12->device);
        } else if (s->type == XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR) {
            auto* vk = reinterpret_cast<const XrGraphicsBindingVulkanKHR*>(s);
            g_session.api = Api::Vulkan;
            g_session.instance = vk->instance;
            g_session.physicalDevice = vk->physicalDevice;
            g_session.device = vk->device;
            g_session.queueFamily = vk->queueFamilyIndex;
            // The queue the game hands the runtime: the patterns are uploaded on it in xrEndFrame,
            // where the runtime may use it as well.
            if (HMODULE loader = GetModuleHandleW(L"vulkan-1.dll")) {
                if (auto getQueue = reinterpret_cast<PFN_vkGetDeviceQueue>(GetProcAddress(loader, "vkGetDeviceQueue"))) {
                    getQueue(vk->device, vk->queueFamilyIndex, vk->queueIndex, &g_session.queue);
                }
            }
        }
        if (s->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR || s->type == XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR
            || s->type == XR_TYPE_GRAPHICS_BINDING_D3D12_KHR || s->type == XR_TYPE_GRAPHICS_BINDING_OPENGL_WIN32_KHR) {
            Log("OpenXR session with %s%s\n", ApiName(s->type),
                g_session.api == Api::Other ? ": not supported yet, foveated rendering off" : "");
        }
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL Layer_DestroySession(XrSession session) {
    {
        std::lock_guard<std::mutex> lock(g_xrMutex);
        if (session == g_session.session) {
            g_session = {};
        }
    }
    return g_destroySession(session);
}

XRAPI_ATTR XrResult XRAPI_CALL Layer_CreateSwapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* swapchain) {
    const XrResult result = g_createSwapchain(session, info, swapchain);
    if (XR_SUCCEEDED(result)) {
        std::lock_guard<std::mutex> lock(g_xrMutex);
        g_swapchains[*swapchain].info = *info;
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL Layer_DestroySwapchain(XrSwapchain swapchain) {
    {
        std::lock_guard<std::mutex> lock(g_xrMutex);
        auto it = g_swapchains.find(swapchain);
        if (it != g_swapchains.end()) {
            std::lock_guard<std::mutex> eyesLock(g_mutex);
            for (auto& set : g_eyeImages) {
                for (void* image : it->second.images) {
                    set.erase(image);
                }
            }
            g_swapchains.erase(it);
        }
    }
    return g_destroySwapchain(swapchain);
}

XRAPI_ATTR XrResult XRAPI_CALL Layer_EnumerateSwapchainImages(XrSwapchain swapchain, uint32_t capacity, uint32_t* count,
                                                              XrSwapchainImageBaseHeader* images) {
    const XrResult result = g_enumerateSwapchainImages(swapchain, capacity, count, images);
    if (XR_SUCCEEDED(result) && images != nullptr && capacity > 0) {
        std::lock_guard<std::mutex> lock(g_xrMutex);
        auto it = g_swapchains.find(swapchain);
        if (it != g_swapchains.end()) {
            it->second.images.clear();
            for (uint32_t i = 0; i < *count; i++) {
                if (images->type == XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR) {
                    it->second.images.push_back(reinterpret_cast<XrSwapchainImageD3D11KHR*>(images)[i].texture);
                } else if (images->type == XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR) {
                    it->second.images.push_back(reinterpret_cast<XrSwapchainImageD3D12KHR*>(images)[i].texture);
                } else if (images->type == XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR) {
                    it->second.images.push_back(reinterpret_cast<void*>(uintptr_t(reinterpret_cast<XrSwapchainImageVulkanKHR*>(images)[i].image)));
                }
            }
        }
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL Layer_AcquireSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo* info,
                                                           uint32_t* index) {
    const XrResult result = g_acquireSwapchainImage(swapchain, info, index);
    if (XR_SUCCEEDED(result)) {
        std::lock_guard<std::mutex> lock(g_xrMutex);
        auto it = g_swapchains.find(swapchain);
        if (it != g_swapchains.end()) {
            it->second.acquired = *index;
        }
    }
    return result;
}

// The two views of the frame's first stereo projection layer, handed over as OpenVR's Submit
// would: the image last acquired from each view's swapchain, and the rectangle the eye covers.
void OnEndFrame(const XrFrameEndInfo* info) {
    // An OpenVR game through OpenComposite: its own Submit gives the eyes (g_openVrGame).
    if (info == nullptr || !DriverPresent() || g_openVrGame) {
        return;
    }
    const XrCompositionLayerProjection* projection = nullptr;
    for (uint32_t i = 0; i < info->layerCount && projection == nullptr; i++) {
        if (info->layers[i] != nullptr && info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            auto* p = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[i]);
            if (p->viewCount == 2) {
                projection = p;
            }
        }
    }
    if (projection == nullptr) {
        return;
    }
    {
        // What rides along with the left view (foveation_guides.cpp, only logged).
        bool depth = false, warp = false;
        uint32_t dw = 0, dh = 0, ww = 0, wh = 0;
        float nearZ = 0, farZ = 0, minDepth = 0, maxDepth = 0;
        for (auto* next = static_cast<const XrBaseInStructure*>(projection->views[0].next); next != nullptr; next = next->next) {
            if (next->type == XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR) {
                auto* d = reinterpret_cast<const XrCompositionLayerDepthInfoKHR*>(next);
                depth = true;
                dw = uint32_t(d->subImage.imageRect.extent.width);
                dh = uint32_t(d->subImage.imageRect.extent.height);
                nearZ = d->nearZ;
                farZ = d->farZ;
                minDepth = d->minDepth;
                maxDepth = d->maxDepth;
            } else if (next->type == XR_TYPE_COMPOSITION_LAYER_SPACE_WARP_INFO_FB) {
                auto* w = reinterpret_cast<const XrCompositionLayerSpaceWarpInfoFB*>(next);
                warp = true;
                ww = uint32_t(w->motionVectorSubImage.imageRect.extent.width);
                wh = uint32_t(w->motionVectorSubImage.imageRect.extent.height);
            }
        }
        GuidesOpenXrFrame(depth, dw, dh, nearZ, farZ, minDepth, maxDepth, warp, ww, wh);
    }
    std::lock_guard<std::mutex> lock(g_xrMutex);
    if (g_session.api != Api::D3D11 && g_session.api != Api::D3D12 && g_session.api != Api::Vulkan) {
        return;
    }
    for (int eye = 0; eye < 2; eye++) {
        const XrSwapchainSubImage& sub = projection->views[eye].subImage;
        auto it = g_swapchains.find(sub.swapchain);
        if (it == g_swapchains.end() || it->second.acquired >= it->second.images.size()) {
            return;
        }
        const Swapchain& s = it->second;
        {
            std::lock_guard<std::mutex> eyesLock(g_mutex);
            for (void* image : s.images) {
                g_eyeImages[eye].insert(image);
            }
        }
        const float w = float(s.info.width), h = float(s.info.height);
        const vr::VRTextureBounds_t bounds = { sub.imageRect.offset.x / w, sub.imageRect.offset.y / h,
                                               (sub.imageRect.offset.x + sub.imageRect.extent.width) / w,
                                               (sub.imageRect.offset.y + sub.imageRect.extent.height) / h };
        void* image = s.images[s.acquired];
        if (g_session.api == Api::D3D11) {
            const vr::Texture_t texture = { image, vr::TextureType_DirectX, vr::ColorSpace_Auto };
            SubmitEye(vr::EVREye(eye), &texture, &bounds, vr::Submit_Default);
        } else if (g_session.api == Api::D3D12) {
            vr::D3D12TextureData_t d3d12 = { static_cast<ID3D12Resource*>(image), g_session.queue12, 0 };
            const vr::Texture_t texture = { &d3d12, vr::TextureType_DirectX12, vr::ColorSpace_Auto };
            SubmitEye(vr::EVREye(eye), &texture, &bounds, vr::Submit_Default);
        } else {
            vr::VRVulkanTextureArrayData_t vk = {};
            vk.m_nImage = reinterpret_cast<uint64_t>(image);
            vk.m_pDevice = g_session.device;
            vk.m_pPhysicalDevice = g_session.physicalDevice;
            vk.m_pInstance = g_session.instance;
            vk.m_pQueue = g_session.queue;
            vk.m_nQueueFamilyIndex = g_session.queueFamily;
            vk.m_nWidth = s.info.width;
            vk.m_nHeight = s.info.height;
            vk.m_nFormat = uint32_t(s.info.format);
            vk.m_nSampleCount = s.info.sampleCount;
            vk.m_unArrayIndex = sub.imageArrayIndex;
            vk.m_unArraySize = s.info.arraySize;
            const vr::Texture_t texture = { &vk, vr::TextureType_Vulkan, vr::ColorSpace_Auto };
            SubmitEye(vr::EVREye(eye), &texture, &bounds, s.info.arraySize > 1 ? vr::Submit_VulkanTextureWithArrayData : vr::Submit_Default);
        }
    }
}

XRAPI_ATTR XrResult XRAPI_CALL Layer_EndFrame(XrSession session, const XrFrameEndInfo* info) {
    OnEndFrame(info);
    return g_endFrame(session, info);
}

// The size the game renders each view at: lowered for upscaling (fov::ScaleRenderSize), the driver
// scales the eyes back up when it composes the frame.
XRAPI_ATTR XrResult XRAPI_CALL Layer_EnumerateViewConfigurationViews(XrInstance instance, XrSystemId system,
                                                                     XrViewConfigurationType type, uint32_t capacity,
                                                                     uint32_t* count, XrViewConfigurationView* views) {
    // The next one's function for this very instance: Unity creates an instance, destroys it and
    // creates another, and a pointer kept from the first may point into a runtime unloaded since
    // (Wake crashed calling into nothing, 2026-10-24).
    PFN_xrEnumerateViewConfigurationViews next = nullptr;
    const PFN_xrGetInstanceProcAddr nextProcAddr = NextFor(instance);
    if (nextProcAddr == nullptr
        || XR_FAILED(nextProcAddr(instance, "xrEnumerateViewConfigurationViews", reinterpret_cast<PFN_xrVoidFunction*>(&next)))
        || next == nullptr) {
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    const XrResult result = next(instance, system, type, capacity, count, views);
    if (XR_SUCCEEDED(result) && views != nullptr && count != nullptr) {
        for (uint32_t i = 0; i < *count && i < capacity; i++) {
            ScaleRenderSize(views[i].recommendedImageRectWidth, views[i].recommendedImageRectHeight,
                            "OpenXR recommendedImageRect");
        }
    }
    return result;
}

// The instance gone: its next xrGetInstanceProcAddr is no longer asked.
XRAPI_ATTR XrResult XRAPI_CALL Layer_DestroyInstance(XrInstance instance) {
    PFN_xrDestroyInstance next = nullptr;
    const PFN_xrGetInstanceProcAddr nextProcAddr = NextFor(instance);
    if (nextProcAddr == nullptr
        || XR_FAILED(nextProcAddr(instance, "xrDestroyInstance", reinterpret_cast<PFN_xrVoidFunction*>(&next))) || next == nullptr) {
        return XR_ERROR_HANDLE_INVALID;
    }
    const XrResult result = next(instance);
    std::lock_guard<std::mutex> lock(g_instancesMutex);
    g_instances.erase(instance);
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL Layer_GetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function) {
    const PFN_xrGetInstanceProcAddr next = NextFor(instance);
    if (next == nullptr) {
        // Asked before any instance (the loader looks for xrInitializeLoaderKHR right after the
        // negotiation), or for one already destroyed: the layer has nothing of its own then.
        if (function != nullptr) {
            *function = nullptr;
        }
        return instance == XR_NULL_HANDLE ? XR_ERROR_FUNCTION_UNSUPPORTED : XR_ERROR_HANDLE_INVALID;
    }
    const XrResult result = next(instance, name, function);
    if (XR_SUCCEEDED(result) && name != nullptr && strcmp(name, "xrDestroyInstance") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&Layer_DestroyInstance);
        return result;
    }
    if (XR_FAILED(result) || name == nullptr || g_passive) {
        return result;
    }
    struct Intercept {
        const char* name;
        PFN_xrVoidFunction ours;
    };
    static const Intercept kIntercepts[] = {
        { "xrGetInstanceProcAddr", reinterpret_cast<PFN_xrVoidFunction>(&Layer_GetInstanceProcAddr) },
        { "xrCreateSession", reinterpret_cast<PFN_xrVoidFunction>(&Layer_CreateSession) },
        { "xrDestroySession", reinterpret_cast<PFN_xrVoidFunction>(&Layer_DestroySession) },
        { "xrCreateSwapchain", reinterpret_cast<PFN_xrVoidFunction>(&Layer_CreateSwapchain) },
        { "xrDestroySwapchain", reinterpret_cast<PFN_xrVoidFunction>(&Layer_DestroySwapchain) },
        { "xrEnumerateSwapchainImages", reinterpret_cast<PFN_xrVoidFunction>(&Layer_EnumerateSwapchainImages) },
        { "xrAcquireSwapchainImage", reinterpret_cast<PFN_xrVoidFunction>(&Layer_AcquireSwapchainImage) },
        { "xrEndFrame", reinterpret_cast<PFN_xrVoidFunction>(&Layer_EndFrame) },
        { "xrEnumerateViewConfigurationViews", reinterpret_cast<PFN_xrVoidFunction>(&Layer_EnumerateViewConfigurationViews) },
    };
    for (const auto& i : kIntercepts) {
        if (strcmp(name, i.name) == 0
            && (i.ours != reinterpret_cast<PFN_xrVoidFunction>(&Layer_EnumerateViewConfigurationViews) || g_enumerateViews != nullptr)) {
            *function = i.ours;
            break;
        }
    }
    return result;
}

template <typename T>
bool Next(XrInstance instance, const char* name, T& function) {
    return XR_SUCCEEDED(g_next(instance, name, reinterpret_cast<PFN_xrVoidFunction*>(&function))) && function != nullptr;
}

XRAPI_ATTR XrResult XRAPI_CALL Layer_CreateApiLayerInstance(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* layerInfo,
                                                           XrInstance* instance) {
    if (layerInfo == nullptr || layerInfo->nextInfo == nullptr || strcmp(layerInfo->nextInfo->layerName, kLayerName) != 0) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }
    g_next = layerInfo->nextInfo->nextGetInstanceProcAddr;
    // The next layer (or the runtime) sees the chain without us.
    XrApiLayerCreateInfo chain = *layerInfo;
    chain.nextInfo = layerInfo->nextInfo->next;
    const XrResult result = layerInfo->nextInfo->nextCreateApiLayerInstance(info, &chain, instance);
    if (XR_SUCCEEDED(result)) {
        std::lock_guard<std::mutex> lock(g_instancesMutex);
        g_instances[*instance] = g_next;
    }
    if (XR_SUCCEEDED(result) && info != nullptr) {
        GuidesOpenXrExtensions(info->enabledExtensionNames, info->enabledExtensionCount);
    }
    if (XR_FAILED(result) || g_passive) {
        return result;
    }
    if (!Next(*instance, "xrCreateSession", g_createSession) || !Next(*instance, "xrDestroySession", g_destroySession)
        || !Next(*instance, "xrCreateSwapchain", g_createSwapchain) || !Next(*instance, "xrDestroySwapchain", g_destroySwapchain)
        || !Next(*instance, "xrEnumerateSwapchainImages", g_enumerateSwapchainImages)
        || !Next(*instance, "xrAcquireSwapchainImage", g_acquireSwapchainImage) || !Next(*instance, "xrEndFrame", g_endFrame)) {
        Log("OpenXR: the runtime lacks core functions\n");
        return XR_ERROR_INITIALIZATION_FAILED;
    }
    // Not needed for foveated rendering: without it the game just keeps its render size.
    Next(*instance, "xrEnumerateViewConfigurationViews", g_enumerateViews);
    Log("OpenXR instance of \"%s\" (engine \"%s\"): layer active\n", info->applicationInfo.applicationName,
        info->applicationInfo.engineName);
    // A Vulkan game creates its device after this: vkCreateDevice hooked as soon as Vulkan is in.
    if (DriverPresent() && InitMinHook()) {
        VulkanInstallHooks();
        D3d12InstallHooks();
    }
    return result;
}

} // namespace
} // namespace fov

extern "C" __declspec(dllexport) XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(const XrNegotiateLoaderInfo* loaderInfo,
                                                                                         const char* layerName,
                                                                                         XrNegotiateApiLayerRequest* request) {
    using namespace fov;
    if (layerName == nullptr || strcmp(layerName, kLayerName) != 0 || loaderInfo == nullptr || request == nullptr
        || loaderInfo->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO
        || request->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST
        || loaderInfo->minInterfaceVersion > XR_CURRENT_LOADER_API_LAYER_VERSION
        || loaderInfo->maxInterfaceVersion < XR_CURRENT_LOADER_API_LAYER_VERSION) {
        Log("OpenXR loader negotiation: not a loader this layer works with\n");
        return XR_ERROR_INITIALIZATION_FAILED;
    }
    g_passive = AntiCheatProcess() || !DriverPresent() || ExcludedProcess() || GuidesOnly();
    g_openXr = !g_passive;
    request->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    // The newest API version the loader and the layer both know; the layer only passes calls on.
    request->layerApiVersion = loaderInfo->maxApiVersion < XR_CURRENT_API_VERSION ? loaderInfo->maxApiVersion : XR_CURRENT_API_VERSION;
    request->getInstanceProcAddr = &Layer_GetInstanceProcAddr;
    request->createApiLayerInstance = &Layer_CreateApiLayerInstance;
    return XR_SUCCESS;
}
