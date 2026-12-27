#ifdef ALVR_PYROWAVE

#include "VideoEncoderPyroWave.h"
#include "HudMaskMonitor.h"
#include "ServerFrameGen.h"

#include "alvr_server/Logger.h"
#include "alvr_server/Settings.h"
#include "alvr_server/bindings.h"

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <type_traits>

using Microsoft::WRL::ComPtr;

namespace {

// The DLL name depends on the toolchain it was built with (DLL_NAME_WITH_SOVERSION, lib
// prefix with MinGW). Tried in order, next to the driver DLL.
const wchar_t* const kDllNames[] = {
    L"pyrowave-shared-0.dll",
    L"pyrowave-shared.dll",
    L"libpyrowave-shared-0.dll",
    L"libpyrowave-shared.dll",
};

std::wstring DriverDirectory() {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&DriverDirectory),
            &self
        )) {
        return L"";
    }
    wchar_t path[MAX_PATH];
    DWORD len = GetModuleFileNameW(self, path, MAX_PATH);
    if (len == 0 || len == MAX_PATH) {
        return L"";
    }
    std::wstring dir(path, len);
    size_t slash = dir.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"" : dir.substr(0, slash + 1);
}

// The shared texture's format for a given input format, and its Vulkan equivalent. Only
// formats PyroWave's RGB input path takes (UNORM RGB(A)); sRGB inputs are read as UNORM, i.e.
// as the gamma-encoded values, which is what the client expects.
bool MapInputFormat(DXGI_FORMAT input, DXGI_FORMAT* shared, VkFormat* vk) {
    switch (input) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        *shared = DXGI_FORMAT_R8G8B8A8_UNORM;
        *vk = VK_FORMAT_R8G8B8A8_UNORM;
        return true;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        *shared = DXGI_FORMAT_B8G8R8A8_UNORM;
        *vk = VK_FORMAT_B8G8R8A8_UNORM;
        return true;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        *shared = DXGI_FORMAT_R10G10B10A2_UNORM;
        *vk = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        return true;
    default:
        return false;
    }
}

double MsSince(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
}

double MsBetween(std::chrono::steady_clock::time_point from, std::chrono::steady_clock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

// The phases of one frame, from SteamVR's present to the packets queued for the network. They
// add up to "total", which is what the dashboard shows as Encoding (frame composed -> frame
// encoded, reported when VideoSendPackets gets the frame's last piece).
const char* const kPhaseNames[VideoEncoderPyroWave::kPhaseCount] = {
    "wake",          // present thread -> encoder thread
    "copy submit",   // CPU: CopyResource, fence signal, flush
    "encode submit", // CPU: record and submit the Vulkan encode
    "D3D11 GPU",     // until D3D11 finished the composition (FrameRender) and the copy
    "Vulkan GPU",    // then until PyroWave's encode finished on its compute queue
    "plan",          // CPU: plan_packets (which blocks go into which packet)
    "first piece",   // CPU: write the first ~256 KB of packets and queue them to the send thread
    "rest",          // CPU: the same for the rest of the frame, while the first is on the wire
    "total",
};

} // namespace

VideoEncoderPyroWave::VideoEncoderPyroWave(
    std::shared_ptr<CD3DRender> d3dRender, int width, int height
)
    : m_d3dRender(d3dRender)
    , m_width(width)
    , m_height(height)
    , m_chroma(
          Settings::Instance().m_pyroWaveChroma444 ? PYROWAVE_CHROMA_SUBSAMPLING_444
                                                   : PYROWAVE_CHROMA_SUBSAMPLING_420
      )
    , m_maxFrameBytes((size_t)((double)width * height * Settings::Instance().m_pyroWaveBitsPerPixel
                               / 8.0)) { }

VideoEncoderPyroWave::~VideoEncoderPyroWave() { Shutdown(); }

void VideoEncoderPyroWave::LoadApi() {
    std::wstring dir = DriverDirectory();
    for (const wchar_t* name : kDllNames) {
        std::wstring path = dir + name;
        // LOAD_WITH_ALTERED_SEARCH_PATH: resolve the DLL's own dependencies from its directory.
        m_api.module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (m_api.module) {
            Info("PyroWave: loaded %ls\n", path.c_str());
            break;
        }
    }
    if (!m_api.module) {
        throw MakeException(
            "PyroWave: pyrowave-shared DLL not found next to the driver (%ls). See "
            "deps/windows/pyrowave/README.md.",
            dir.c_str()
        );
    }

    bool missing = false;
    auto resolve = [&](auto& fn, const char* name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(
            reinterpret_cast<void*>(GetProcAddress(m_api.module, name))
        );
        if (!fn) {
            Error("PyroWave: DLL has no entry point %s\n", name);
            missing = true;
        }
    };
    resolve(m_api.get_api_version, "pyrowave_get_api_version");
    resolve(m_api.create_device_by_compat2, "pyrowave_create_device_by_compat2");
    resolve(m_api.device_get_global_priority, "pyrowave_device_get_global_priority");
    resolve(m_api.device_destroy, "pyrowave_device_destroy");
    resolve(m_api.device_report_performance_stats, "pyrowave_device_report_performance_stats");
    resolve(m_api.sync_object_create, "pyrowave_sync_object_create");
    resolve(m_api.sync_object_get_semaphore, "pyrowave_sync_object_get_semaphore");
    resolve(m_api.sync_object_destroy, "pyrowave_sync_object_destroy");
    resolve(m_api.image_create, "pyrowave_image_create");
    resolve(m_api.image_get_image_view, "pyrowave_image_get_image_view");
    resolve(m_api.image_destroy, "pyrowave_image_destroy");
    resolve(m_api.encoder_create, "pyrowave_encoder_create");
    resolve(
        m_api.encoder_encode_gpu_scaled_synchronous,
        "pyrowave_encoder_encode_gpu_scaled_synchronous"
    );
    resolve(m_api.encoder_get_mapped_raw_bitstream, "pyrowave_encoder_get_mapped_raw_bitstream");
    resolve(m_api.encoder_destroy, "pyrowave_encoder_destroy");
    // Optional (Video -> Encoder -> PyroWave -> Quality target): no error when it is missing.
    m_api.encoder_set_quality_threshold
        = reinterpret_cast<decltype(m_api.encoder_set_quality_threshold)>(
            reinterpret_cast<void*>(
                GetProcAddress(m_api.module, "pyrowave_encoder_set_quality_threshold")
            )
        );
    // Optional too (... -> Weight detail for the headset).
    m_api.encoder_set_viewing_model = reinterpret_cast<decltype(m_api.encoder_set_viewing_model)>(
        reinterpret_cast<void*>(GetProcAddress(m_api.module, "pyrowave_encoder_set_viewing_model"))
    );
    if (missing) {
        throw MakeException("PyroWave: the DLL does not match the header this was built with");
    }

    // The ABI is not stable before 1.0, so a DLL from another minor version is refused rather
    // than trusted.
    uint32_t major = 0, minor = 0, patch = 0;
    m_api.get_api_version(&major, &minor, &patch);
    if (major != PYROWAVE_API_VERSION_MAJOR || minor != PYROWAVE_API_VERSION_MINOR) {
        throw MakeException(
            "PyroWave: DLL has API version %u.%u.%u, the driver was built against %u.%u.%u",
            major,
            minor,
            patch,
            PYROWAVE_API_VERSION_MAJOR,
            PYROWAVE_API_VERSION_MINOR,
            PYROWAVE_API_VERSION_PATCH
        );
    }
}

void VideoEncoderPyroWave::Initialize() {
    if (Settings::Instance().m_enableHdr) {
        throw MakeException("PyroWave: HDR is not supported yet, turn it off to use PyroWave");
    }
    if (m_chroma == PYROWAVE_CHROMA_SUBSAMPLING_420 && (m_width % 2 || m_height % 2)) {
        throw MakeException(
            "PyroWave: 4:2:0 needs an even resolution, the stream is %dx%d", m_width, m_height
        );
    }
    if (m_maxFrameBytes < 64 * 1024) {
        throw MakeException(
            "PyroWave: %.2f bits per pixel leaves only %zu bytes per frame",
            Settings::Instance().m_pyroWaveBitsPerPixel,
            m_maxFrameBytes
        );
    }

    LoadApi();

    ID3D11Device* device = m_d3dRender->GetDevice();
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&m_device5)))
        || FAILED(m_d3dRender->GetContext()->QueryInterface(IID_PPV_ARGS(&m_context4)))) {
        throw MakeException("PyroWave: D3D11.4 is required for shared fences");
    }

    // Vulkan has to run on the GPU that renders the frames; the adapter LUID identifies it.
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC adapterDesc = {};
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))
        || FAILED(dxgiDevice->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&adapterDesc))) {
        throw MakeException("PyroWave: could not identify the D3D11 adapter");
    }
    // The composition (FrameRender) and the copy run on this device's graphics queue, which the
    // game fills with its next frame: measured ~4 ms of waiting there while a GPU-heavy game ran.
    // FrameRender already asks for the realtime scheduling class for the process, which Windows
    // only grants to administrators; the device's own GPU thread priority is the part a normal
    // user may raise.
    {
        HRESULT hr = dxgiDevice->SetGPUThreadPriority(7);
        INT gpuPriority = 0;
        dxgiDevice->GetGPUThreadPriority(&gpuPriority);
        Info(
            "PyroWave: D3D11 GPU thread priority %d%s\n",
            gpuPriority,
            SUCCEEDED(hr) ? "" : " (raising it to 7 failed)"
        );
    }
    static_assert(sizeof(LUID) == sizeof(pyrowave_luid), "LUID size mismatch");
    pyrowave_luid luid;
    memcpy(luid.luid, &adapterDesc.AdapterLuid, sizeof(luid.luid));

    VkQueueGlobalPriority priority = Settings::Instance().m_pyroWaveHighPriorityQueue
        ? VK_QUEUE_GLOBAL_PRIORITY_HIGH
        : VK_QUEUE_GLOBAL_PRIORITY_MEDIUM;
    pyrowave_result res
        = m_api.create_device_by_compat2(0, 0, nullptr, nullptr, &luid, priority, &m_device);
    if (res != PYROWAVE_SUCCESS) {
        throw MakeException(
            "PyroWave: no Vulkan device for adapter %ls (error %d)", adapterDesc.Description, res
        );
    }
    VkQueueGlobalPriority granted = m_api.device_get_global_priority(m_device);
    Info(
        "PyroWave: Vulkan device on %ls, queue priority %s\n",
        adapterDesc.Description,
        granted == VK_QUEUE_GLOBAL_PRIORITY_HIGH           ? "high"
            : granted == VK_QUEUE_GLOBAL_PRIORITY_REALTIME ? "realtime"
            : granted == VK_QUEUE_GLOBAL_PRIORITY_LOW      ? "low"
                                                           : "medium"
    );
    if (priority == VK_QUEUE_GLOBAL_PRIORITY_HIGH && granted != priority) {
        Warn("PyroWave: high queue priority was requested but not granted\n");
    }

    pyrowave_encoder_create_info encoderInfo = {};
    encoderInfo.device = m_device;
    encoderInfo.width = m_width;
    encoderInfo.height = m_height;
    encoderInfo.chroma = m_chroma;
    res = m_api.encoder_create(&encoderInfo, &m_encoder);
    if (res != PYROWAVE_SUCCESS) {
        ReleaseResources();
        throw MakeException("PyroWave: encoder_create failed (error %d)", res);
    }
    // Which detail the rate control leaves out first. PyroWave's default is a monitor of 65 pixels
    // per degree; the stream has about 39 in the middle of the picture on Vision Pro (38.6 measured
    // from its field of view, 2026-12-25) and fewer outside. The gain hardly depends on the exact
    // value (12 instead of 19.3 cycles per degree: within 1 dB).
    if (Settings::Instance().m_pyroWaveHeadsetWeights) {
        constexpr float kNyquistCpd = 19.3f;
        // As much as luma: with PyroWave's 0.6 the bits would move from chroma to luma.
        constexpr float kChromaWeight = 1.0f;
        // 2^-0.75: three buckets down, so a quality target gives frames of about the same size as
        // with the default weights (offline: cockpit 1.28 against 1.24 bpp at 52).
        constexpr float kWeight = 0.5946f;
        if (!m_api.encoder_set_viewing_model) {
            Warn("PyroWave: \"Weight detail for the headset\" is on, but the DLL has no "
                 "pyrowave_encoder_set_viewing_model (pyrowave-patches/0006)\n");
        } else if (m_api.encoder_set_viewing_model(m_encoder, kNyquistCpd, kChromaWeight, kWeight)
                   != PYROWAVE_SUCCESS) {
            Warn("PyroWave: the weights for the headset were refused by the DLL\n");
        } else {
            Info("PyroWave: rate control weighted for the headset (%.1f pixels per degree)\n",
                 2.0f * kNyquistCpd);
        }
    } else {
        Info("PyroWave: rate control with PyroWave's own weights (PC monitor)\n");
    }
    // Quality target: easy frames come out smaller than the limit (the bitstream format is the
    // same, so the headset needs nothing).
    const uint32_t qualityThreshold = Settings::Instance().m_pyroWaveQualityThreshold;
    if (qualityThreshold != 0) {
        if (!m_api.encoder_set_quality_threshold) {
            Warn("PyroWave: the quality target is on, but the DLL has no "
                 "pyrowave_encoder_set_quality_threshold (pyrowave-patches/0004); every frame is "
                 "filled up to the limit\n");
        } else if (m_api.encoder_set_quality_threshold(m_encoder, qualityThreshold)
                   != PYROWAVE_SUCCESS) {
            Warn("PyroWave: quality target %u refused by the DLL\n", qualityThreshold);
        } else {
            Info("PyroWave: quality target %u (frames that are easy to code come out smaller than "
                 "the limit)\n",
                 qualityThreshold);
        }
    }

    // Sharing a fence from D3D11 to Vulkan is the well supported direction.
    HANDLE fenceHandle = nullptr;
    if (FAILED(m_device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&m_fence)))
        || FAILED(m_fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fenceHandle))) {
        ReleaseResources();
        throw MakeException("PyroWave: could not create a shared D3D11 fence");
    }
    pyrowave_sync_object_create_info syncInfo = {};
    syncInfo.device = m_device;
    // Takes ownership of the handle, also on failure.
    syncInfo.external_handle = (pyrowave_os_handle)fenceHandle;
    // D3D11 fences are D3D12 fences on Windows 10 and later.
    syncInfo.handle_type = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    syncInfo.semaphore_type = VK_SEMAPHORE_TYPE_TIMELINE;
    res = m_api.sync_object_create(&syncInfo, &m_sync);
    if (res != PYROWAVE_SUCCESS) {
        ReleaseResources();
        throw MakeException("PyroWave: could not import the D3D11 fence (error %d)", res);
    }
    m_copyDoneEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!m_copyDoneEvent) {
        ReleaseResources();
        throw MakeException("PyroWave: could not create an event");
    }
    CreateGpuTimers();

    m_statStart = std::chrono::steady_clock::now();

    const bool chroma444 = m_chroma == PYROWAVE_CHROMA_SUBSAMPLING_444;
    if (!m_geometry.init(
            m_width, m_height, chroma444, (int)Settings::Instance().m_pyroWaveStripeHeight
        )) {
        ReleaseResources();
        throw MakeException(
            "PyroWave: stripe height %u is not a multiple of 32",
            Settings::Instance().m_pyroWaveStripeHeight
        );
    }
    m_stripeBlocks = m_geometry.stripe_blocks();

    m_packetBytes = Settings::Instance().m_pyroWavePacketBytes;
    const size_t overhead = sizeof(PyroWaveStripes::PacketPrefix) + 2 * sizeof(uint32_t);
    if (m_packetBytes < overhead + 256) {
        ReleaseResources();
        throw MakeException(
            "PyroWave: a packet size of %zu bytes leaves no room for data, raise the packet size",
            m_packetBytes
        );
    }
    // A piece stops at the first packet that reaches kSendPieceBytes; one oversized block can
    // still make it longer, and the buffer then grows.
    m_sendBuffer.reserve(kSendPieceBytes + 2 * m_packetBytes);

    Info(
        "PyroWave: encoder ready, %dx%d %s, at most %zu bytes per frame (%.2f bpp), %d stripes of "
        "%d rows, packets of up to %zu bytes\n",
        m_width,
        m_height,
        chroma444 ? "4:4:4" : "4:2:0",
        m_maxFrameBytes,
        Settings::Instance().m_pyroWaveBitsPerPixel,
        m_geometry.stripe_count(),
        m_geometry.stripe_height,
        m_packetBytes
    );
}

void VideoEncoderPyroWave::CreateSharedTexture(const D3D11_TEXTURE2D_DESC& inputDesc) {
    DXGI_FORMAT sharedFormat;
    VkFormat vkFormat;
    if (!MapInputFormat(inputDesc.Format, &sharedFormat, &vkFormat)) {
        throw MakeException(
            "PyroWave: frame texture format %d is not supported", (int)inputDesc.Format
        );
    }
    if ((int)inputDesc.Width != m_width || (int)inputDesc.Height != m_height) {
        // PyroWave's input stage scales, so this still works, but it is not what anyone wants.
        Warn(
            "PyroWave: frame is %ux%u, the encoder %dx%d; frames will be rescaled\n",
            inputDesc.Width,
            inputDesc.Height,
            m_width,
            m_height
        );
    }

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = inputDesc.Width;
    desc.Height = inputDesc.Height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = sharedFormat;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    if (FAILED(m_device5->CreateTexture2D(&desc, nullptr, &m_sharedTexture))) {
        throw MakeException("PyroWave: could not create the shared texture");
    }

    ComPtr<IDXGIResource1> dxgiResource;
    HANDLE textureHandle = nullptr;
    if (FAILED(m_sharedTexture.As(&dxgiResource))
        || FAILED(dxgiResource->CreateSharedHandle(
            nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &textureHandle
        ))) {
        m_sharedTexture.Reset();
        throw MakeException("PyroWave: could not share the texture");
    }

    VkImageCreateInfo imageCreateInfo = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    imageCreateInfo.imageType = VK_IMAGE_TYPE_2D;
    imageCreateInfo.format = vkFormat;
    imageCreateInfo.extent = { desc.Width, desc.Height, 1 };
    imageCreateInfo.mipLevels = 1;
    imageCreateInfo.arrayLayers = 1;
    imageCreateInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageCreateInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageCreateInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
        | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    imageCreateInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    pyrowave_image_create_info info = {};
    info.device = m_device;
    // Takes ownership of the handle, also on failure.
    info.external_handle = (pyrowave_os_handle)textureHandle;
    info.handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    info.image_create_info = &imageCreateInfo;
    pyrowave_result res = m_api.image_create(&info, &m_image);
    if (res != PYROWAVE_SUCCESS) {
        m_sharedTexture.Reset();
        throw MakeException("PyroWave: could not import the shared texture (error %d)", res);
    }

    res = m_api.image_get_image_view(
        m_image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_USAGE_SAMPLED_BIT, &m_imageView
    );
    if (res != PYROWAVE_SUCCESS) {
        m_api.image_destroy(m_image);
        m_image = nullptr;
        m_sharedTexture.Reset();
        throw MakeException("PyroWave: no image view for the shared texture (error %d)", res);
    }
}

void VideoEncoderPyroWave::CreateGpuTimers() {
    D3D11_QUERY_DESC disjointDesc = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
    D3D11_QUERY_DESC timestampDesc = { D3D11_QUERY_TIMESTAMP, 0 };
    for (GpuTimer& timer : m_gpuTimers) {
        if (FAILED(m_device5->CreateQuery(&disjointDesc, &timer.disjoint))
            || FAILED(m_device5->CreateQuery(&timestampDesc, &timer.composeStart))
            || FAILED(m_device5->CreateQuery(&timestampDesc, &timer.copyStart))
            || FAILED(m_device5->CreateQuery(&timestampDesc, &timer.copyEnd))) {
            // Only for the log; the encoder works without them.
            Warn("PyroWave: no D3D11 timestamp queries, the composition is not timed on the GPU\n");
            for (GpuTimer& t : m_gpuTimers) {
                t = GpuTimer();
            }
            return;
        }
    }
}

void VideoEncoderPyroWave::BeforeFrameRender() {
    if (m_failed || !m_gpuTimers[0].disjoint) {
        return;
    }
    ID3D11DeviceContext* context = m_d3dRender->GetContext();
    if (m_gpuTimerActive >= 0) {
        // The last frame never reached Transmit: close its measurement without using it.
        GpuTimer& stale = m_gpuTimers[m_gpuTimerActive];
        context->End(stale.copyStart.Get());
        context->End(stale.copyEnd.Get());
        context->End(stale.disjoint.Get());
        stale.pending = true;
        stale.valid = false;
        m_gpuTimerActive = -1;
    }
    GpuTimer& timer = m_gpuTimers[m_gpuTimerNext];
    if (timer.pending) {
        // Its results are not in yet; this frame goes untimed.
        return;
    }
    context->Begin(timer.disjoint.Get());
    context->End(timer.composeStart.Get());
    m_gpuTimerActive = m_gpuTimerNext;
    m_gpuTimerNext = (m_gpuTimerNext + 1) % kGpuTimerCount;
}

void VideoEncoderPyroWave::CollectGpuTimers() {
    ID3D11DeviceContext* context = m_d3dRender->GetContext();
    for (GpuTimer& timer : m_gpuTimers) {
        if (!timer.pending) {
            continue;
        }
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint;
        UINT64 composeStart = 0, copyStart = 0, copyEnd = 0;
        const UINT flags = D3D11_ASYNC_GETDATA_DONOTFLUSH;
        if (context->GetData(timer.disjoint.Get(), &disjoint, sizeof(disjoint), flags) != S_OK
            || context->GetData(timer.composeStart.Get(), &composeStart, sizeof(UINT64), flags)
                != S_OK
            || context->GetData(timer.copyStart.Get(), &copyStart, sizeof(UINT64), flags) != S_OK
            || context->GetData(timer.copyEnd.Get(), &copyEnd, sizeof(UINT64), flags) != S_OK) {
            continue;
        }
        timer.pending = false;
        if (!timer.valid || disjoint.Disjoint || disjoint.Frequency == 0 || copyStart < composeStart
            || copyEnd < copyStart) {
            continue;
        }
        const double toMs = 1000.0 / (double)disjoint.Frequency;
        const double composeMs = (double)(copyStart - composeStart) * toMs;
        m_statGpuTimed++;
        m_statComposeGpuMs += composeMs;
        m_statComposeGpuMaxMs = std::max(m_statComposeGpuMaxMs, composeMs);
        m_statCopyGpuMs += (double)(copyEnd - copyStart) * toMs;
    }
}

void VideoEncoderPyroWave::SendStreamConfig() {
    PyroWaveStripes::StreamConfig config = {};
    config.magic = PyroWaveStripes::StreamConfigMagic;
    config.version = PyroWaveStripes::StreamConfigVersion;
    config.width = (uint32_t)m_width;
    config.height = (uint32_t)m_height;
    config.chroma = (uint32_t)m_chroma;
    config.color = 0;
    config.stripe_height = (uint32_t)m_geometry.stripe_height;
    config.max_frame_bytes = (uint32_t)m_maxFrameBytes;
    SetVideoConfigNals(
        reinterpret_cast<const unsigned char*>(&config), sizeof(config), ALVR_CODEC_PYROWAVE
    );
}

bool VideoEncoderPyroWave::PlanPackets(
    const void* mappedBitstream, size_t bitstreamBytes, const void* mappedMeta, size_t metaBytes
) {
    const char* problem = PyroWaveStripes::plan_packets(
        m_geometry,
        m_stripeBlocks,
        static_cast<const uint32_t*>(mappedBitstream),
        bitstreamBytes / sizeof(uint32_t),
        static_cast<const PyroWaveStripes::BlockMeta*>(mappedMeta),
        metaBytes / sizeof(PyroWaveStripes::BlockMeta),
        m_packetBytes,
        m_packetPlan
    );
    if (problem) {
        Error("PyroWave: cannot packetize the frame: %s\n", problem);
        return false;
    }
    return true;
}

void VideoEncoderPyroWave::NoteSentFrame(uint64_t targetTimestampNs) {
    auto bucket = [](double ms) { return ms < 1 ? 0 : ms < 7 ? 1 : ms < 13 ? 2 : ms < 17 ? 3 : ms < 23 ? 4 : 5; };
    const auto now = std::chrono::steady_clock::now();
    if (m_diagLastTimestamp != 0) {
        if (targetTimestampNs < m_diagLastTimestamp) {
            ++m_diagBackwards;
        } else {
            ++m_diagStamp[bucket((targetTimestampNs - m_diagLastTimestamp) / 1e6)];
        }
        ++m_diagSend[bucket(std::chrono::duration<double, std::milli>(now - m_diagLastSend).count())];
    }
    m_diagLastTimestamp = targetTimestampNs;
    m_diagLastSend = now;
    static auto reportAt = now;
    if (now - reportAt >= std::chrono::seconds(5)) {
        reportAt = now;
        auto& a = m_diagStamp;
        auto& b = m_diagSend;
        Info(
            "Server frame interpolation timing: time stamp steps <1 ms %u, 1-7 %u, 7-13 %u, 13-17 %u, 17-23 %u, >23 %u, backwards %u | sent after <1 ms %u, 1-7 %u, 7-13 %u, 13-17 %u, 17-23 %u, >23 %u\n",
            a[0], a[1], a[2], a[3], a[4], a[5], m_diagBackwards, b[0], b[1], b[2], b[3], b[4], b[5]
        );
        std::memset(m_diagStamp, 0, sizeof(m_diagStamp));
        std::memset(m_diagSend, 0, sizeof(m_diagSend));
        m_diagBackwards = 0;
    }
}

void VideoEncoderPyroWave::CaptureForServerFrames(ID3D11DeviceContext* context, bool field) {
    if (!m_frameGen || !m_frameGen->Fast()) {
        return;
    }
    m_frameGen->CaptureFlow(context, m_motion.get(), field);
    m_context4->Signal(m_fence.Get(), ++m_fenceValue);
    context->Flush();
}

int VideoEncoderPyroWave::PollServerField(bool wait) {
    if (!m_fieldPending) {
        return -1;
    }
    const int r = m_motion->PollField((uint16_t)m_geometry.stripe_count(), m_packetBytes, wait);
    if (r == 0) {
        return 0;
    }
    m_fieldPending = false;
    if (r == 1) {
        ID3D11DeviceContext* context = m_d3dRender->GetContext();
        m_frameGen->CaptureFlow(context, m_motion.get(), true, m_fieldSlot, false);
        // The in-betweens' D3D12 work waits for this.
        m_context4->Signal(m_fence.Get(), ++m_fenceValue);
        context->Flush();
        ++m_statField;
    }
    return 1;
}

bool VideoEncoderPyroWave::SendServerFrame(bool generated, float t, uint64_t targetTimestampNs, double spanNs, int slot) {
    if (m_failed || !m_image || !m_frameGen || !m_frameGen->HaveNewest()) {
        return false;
    }
    // The headset finds the frame's pose only by its exact time stamp: the received pose's nearest
    // to this display's (without one it draws the frame fixed to the head); the moment the frame
    // shows moves with it.
    const uint64_t asked = targetTimestampNs;
    const uint32_t method = Settings::Instance().m_serverFrameGenerationMethod;
    // "In-betweens in the game frame's view": made in the newer game frame's view, exactly as the
    // headset's own interpolation makes them, and sent with that frame's time stamp minus 7 ns plus
    // 1 ns per in-between (in order, before the frame itself), so the headset reprojects them from
    // its pose (ClientCoreContext::report_compositor_start). Until 2026-12-15 in the older frame's
    // view: the picture outside the centre seemed bent sideways.
    bool gameView = false;
    if (generated && method == 0 && Settings::Instance().m_serverFrameGenerationGameView && m_frameGen->Fast()
        && m_frameGen->FieldReady(slot) && m_pairOlderNs != 0 && m_pairOlderNs < targetTimestampNs) {
        gameView = true;
        if (m_gameViewPair != m_pairOlderNs) {
            m_gameViewPair = m_pairOlderNs;
            m_gameViewCount = 0;
        }
        targetTimestampNs = m_pairNewerNs - 8 + (++m_gameViewCount);
        if (m_gameViewCount > 7 || m_pairNewerNs <= targetTimestampNs) {
            // (more in-betweens than the headset looks back for: never with 2x or 3x)
            gameView = false;
            targetTimestampNs = asked;
        }
    }
    if (generated && !gameView) {
        const auto pose = PyroWaveMotion::NearestPoseTimestampIfAny(targetTimestampNs, 6'000'000);
        if (!pose) {
            // No pose for it: the headset would draw it fixed to the head. Not sent (that display
            // shows the frame before once more). (Until 2026-12-14 a pose at exactly the asked
            // time was taken for none: no in-between went out once they came from the poses.)
            ++m_statNoPose;
            return false;
        }
        targetTimestampNs = *pose;
        if (spanNs > 0) {
            t += (float)((double(targetTimestampNs) - double(asked)) / spanNs);
        }
    }
    ID3D11DeviceContext* context = m_d3dRender->GetContext();
    if (m_frameGen->Fast()) {
        // On the D3D12 queue of high priority: after everything queued so far, then the encode.
        const uint64_t waitValue = m_fenceValue;
        const uint64_t copied = ++m_fenceValue;
        // Interpolation: the head rotation as far as the display's pose is (not the time's share).
        float rotationT = -1.0f;
        if (gameView) {
            rotationT = ServerFrameGen::kNewerView;
            ++m_statGameView;
        } else if (generated && method == 0 && m_pairOlderNs < targetTimestampNs && targetTimestampNs < m_pairNewerNs) {
            rotationT = PyroWaveMotion::RotationFraction(m_pairOlderNs, targetTimestampNs, m_pairNewerNs, t);
            ++m_statRotation;
            m_statRotationOff += std::abs(rotationT - t);
        }
        const int written = m_frameGen->MakeFast(generated, method == 0, t, waitValue, copied, slot, rotationT);
        if (written == 0) {
            // Nothing written: the texture holds an older picture, which must not go out.
            ++m_statNotWritten;
            return false;
        }
        if (generated) {
            ++(written >= 2 ? m_statMade : m_statFallback);
            if (written == 3) {
                ++m_statMadeClient;
            }
        }
        m_externalCopiedValue = copied;
    } else if (generated && (slot < 0 || slot == m_frameGen->Newest())
        && m_frameGen->Make(context, m_sharedTexture.Get(), m_motion.get(), method == 0, t)) {
        ++m_statMade;
    } else {
        if (generated) {
            ++m_statFallback;
        }
        m_frameGen->CopyNewest(context, m_sharedTexture.Get(), slot);
    }
    static auto reportAt = std::chrono::steady_clock::now();
    if (std::chrono::steady_clock::now() - reportAt > std::chrono::seconds(5)) {
        reportAt = std::chrono::steady_clock::now();
        Info(
            "Server frame interpolation: %llu frames made (%llu with the headset's field and choice), %llu as the game's frame again (no flow yet), %llu game frames held for their in-betweens (%llu with the field made), %llu not sent (no pose for their time), %llu not sent (the GPU queue behind)\n",
            (unsigned long long)m_statMade, (unsigned long long)m_statMadeClient, (unsigned long long)m_statFallback,
            (unsigned long long)m_statHeld, (unsigned long long)m_statField,
            (unsigned long long)m_statNoPose, (unsigned long long)m_statNotWritten
        );
        if (m_statGameView > 0) {
            Info("Server frame interpolation: %llu in-betweens in the game frame's view (reprojected by the headset from its pose)\n",
                 (unsigned long long)m_statGameView);
            m_statGameView = 0;
        }
        if (m_statRotation > 0) {
            Info("Server frame interpolation: head rotation from the poses for %llu in-betweens, on average %.1f %% of the pair's turn off the time's share\n",
                 (unsigned long long)m_statRotation, 100.0 * m_statRotationOff / double(m_statRotation));
            m_statRotation = 0;
            m_statRotationOff = 0;
        }
        double avgMs = 0, maxMs = 0;
        int count = 0;
        if (m_frameGen->TakeGpuTime(avgMs, maxMs, count)) {
            Info("Server frame interpolation: GPU time per frame in between %.2f ms avg, %.2f max (%d frames)\n", avgMs, maxMs, count);
        }
    }
    return TransmitGenerated(targetTimestampNs);
}

bool VideoEncoderPyroWave::TransmitGenerated(uint64_t targetTimestampNs) {
    if (m_failed || !m_image) {
        return false;
    }
    m_generatedFrame = true;
    Transmit(nullptr, 0, targetTimestampNs, false);
    m_generatedFrame = false;
    return true;
}

void VideoEncoderPyroWave::Transmit(
    ID3D11Texture2D* pTexture, uint64_t presentationTime, uint64_t targetTimestampNs, bool insertIDR
) {
    (void)presentationTime;
    if (m_failed) {
        return;
    }
    // Server frame interpolation's frame in between: the shared texture as the last Transmit left it.
    const bool generated = m_generatedFrame;
    if (generated && !m_image) {
        return;
    }
    // The HUD mask from DLSS for this frame (diagnostics, phase 1; only with its switch file).
    if (!generated) {
        HudMaskMonitor::Instance().OnStreamFrame(targetTimestampNs);
    }
    using Clock = std::chrono::steady_clock;
    const Clock::time_point start = Clock::now();
    const int gpuTimer = generated ? -1 : m_gpuTimerActive;
    if (!generated) {
        m_gpuTimerActive = -1;
    }
    // A frame whose composition time is unknown (or stale) counts from here.
    const Clock::time_point ready
        = !generated && m_frameReadyTime <= start && start - m_frameReadyTime < std::chrono::milliseconds(100)
        ? m_frameReadyTime
        : start;

    if (!m_image) {
        D3D11_TEXTURE2D_DESC inputDesc;
        pTexture->GetDesc(&inputDesc);
        try {
            CreateSharedTexture(inputDesc);
        } catch (Exception& e) {
            Error("%s\n", e.what());
            m_failed = true;
            return;
        }
        if (Settings::Instance().m_serverFrameGeneration > 1) {
            m_frameGen = std::make_unique<ServerFrameGen>();
            if (!m_frameGen->Initialize(m_device5.Get(), m_sharedTexture.Get(), m_fence.Get())) {
                m_frameGen.reset();
            }
        }
        if (Settings::Instance().m_pyroWaveMotionVectors) {
            D3D11_TEXTURE2D_DESC sharedDesc;
            m_sharedTexture->GetDesc(&sharedDesc);
            // Vectors every 16 pixels: finer ones measured no better for the in-between frame
            // (offline, 2026-10-07).
            m_motion = std::make_unique<PyroWaveMotion>();
            if (!m_motion->Initialize(
                    m_d3dRender->GetDevice(), m_d3dRender->GetContext(), sharedDesc.Format, m_width, m_height, 16
                )) {
                m_motion.reset();
            }
        }
    }

    // Results of earlier frames. The timers belong to the present thread again once the input
    // is released below, so they are read here.
    CollectGpuTimers();

    ID3D11DeviceContext* context = m_d3dRender->GetContext();
    if (gpuTimer >= 0) {
        context->End(m_gpuTimers[gpuTimer].copyStart.Get());
    }
    if (!generated) {
        context->CopyResource(m_sharedTexture.Get(), pTexture);
    }
    if (gpuTimer >= 0) {
        GpuTimer& timer = m_gpuTimers[gpuTimer];
        context->End(timer.copyEnd.Get());
        context->End(timer.disjoint.Get());
        timer.pending = true;
        timer.valid = true;
    }
    uint64_t copiedValue = 0;
    if (generated && m_externalCopiedValue) {
        // Server frame interpolation's fast path wrote the texture on its D3D12 queue and signals this.
        copiedValue = m_externalCopiedValue;
        m_externalCopiedValue = 0;
    } else {
        copiedValue = ++m_fenceValue;
        m_context4->Signal(m_fence.Get(), copiedValue);
        // Vulkan waits for the signal above, so it must reach the GPU now, not at some later flush.
        context->Flush();
    }
    if (m_frameGen && !generated) {
        // The last pair's field, if not taken yet: before this frame's flow replaces its own.
        if (m_fieldPending) {
            PollServerField(true);
        }
        // Server frame interpolation's history: the frame as it is sent.
        m_capturedSlot = m_frameGen->Capture(context, m_sharedTexture.Get());
    }
    // In front of the encode's submission: that takes this thread 0.7-0.9 ms, and the vectors are
    // what the headset waits for (an in-between needs them a display before the frame itself). The
    // other order (2026-12-25 to 27) had the picture out 0.4 ms earlier and the vectors that much
    // later.
    if (m_motion && !generated) {
        // Optical flow against the previous frame, on its own unit, while PyroWave encodes. Queued
        // after the signal: in front of it, the encode waited for the flow (its input conversion,
        // the flow and the read-back copies), 4-5 ms per frame at 7040x2496 (2026-10-09), and the
        // encoder thread then took longer than a 45 fps frame period.
        m_motion->Submit(pTexture, targetTimestampNs);
        // Collect polls without flushing.
        context->Flush();
    }
    if (m_holdFrame && !generated && m_frameGen) {
        // Interpolation: this frame goes out after its in-betweens (SendServerFrame). They follow
        // the headset's method: its field and choice made for this pair once the flow is done
        // (PollServerField, which CEncoder calls while it sends; waiting here held up the frames
        // due meanwhile, 2026-12-15).
        CaptureForServerFrames(context, false);
        m_fieldPending = m_motion && m_frameGen->Fast();
        m_fieldSlot = m_capturedSlot;
        context->Flush();
        ++m_statHeld;
        ReleaseInput();
        return;
    }
    if (m_frameGen) {
        NoteSentFrame(targetTimestampNs);
    }
    uint64_t readValue = ++m_fenceValue;
    const Clock::time_point copySubmitted = Clock::now();

    pyrowave_gpu_external_reference ref = { m_image, VK_QUEUE_FAMILY_EXTERNAL };
    VkSemaphore semaphore = m_api.sync_object_get_semaphore(m_sync);

    pyrowave_gpu_sync_operation acquire = {};
    acquire.images = &ref;
    acquire.num_images = 1;
    acquire.sync.semaphore = semaphore;
    acquire.sync.value = copiedValue;

    pyrowave_gpu_sync_operation release = {};
    release.images = &ref;
    release.num_images = 1;
    release.sync.semaphore = semaphore;
    release.sync.value = readValue;

    pyrowave_scaled_encode_info scaled = {};
    scaled.view = m_imageView;
    scaled.input_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    scaled.output_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    scaled.intermediate_plane_format = Settings::Instance().m_pyroWaveIntermediate16Bit
        ? VK_FORMAT_R16_UNORM
        : VK_FORMAT_R8_UNORM;
    scaled.ycbcr_chroma_midpoint = 0.5f;

    pyrowave_rate_control rateControl = {};
    rateControl.maximum_bitstream_size = m_maxFrameBytes;

    pyrowave_result res = m_api.encoder_encode_gpu_scaled_synchronous(
        m_encoder, &acquire, &release, &scaled, &rateControl
    );
    if (res != PYROWAVE_SUCCESS) {
        // Keep the timeline consistent: nothing will signal readValue now.
        m_context4->Signal(m_fence.Get(), readValue);
        Error("PyroWave: encode failed (error %d)\n", res);
        return;
    }
    // The next frame's copy must not overwrite the texture while Vulkan still reads it. This is
    // a GPU-side wait; the CPU does not block here.
    m_context4->Wait(m_fence.Get(), readValue);
    if (m_frameGen && !generated) {
        // (behind the wait: the fence value it signals comes after this frame's read)
        CaptureForServerFrames(context);
    }
    const Clock::time_point encodeSubmitted = Clock::now();
    // From here on this thread uses neither the composed texture nor the D3D11 context: the copy
    // is queued ahead of anything the present thread records next, and the Wait above keeps the
    // next copy off the shared texture until Vulkan is done. So SteamVR's Present can compose
    // the next frame now instead of waiting until this one is sent.
    ReleaseInput();

    // Only for the log: wait for the D3D11 part first, so the GPU time of each API is known. The
    // Vulkan encode waits for the same fence value on the GPU anyway, so this costs nothing but
    // one wake-up of this thread.
    if (SUCCEEDED(m_fence->SetEventOnCompletion(copiedValue, m_copyDoneEvent))) {
        WaitForSingleObject(m_copyDoneEvent, 100);
    }
    const Clock::time_point copyDone = Clock::now();

    // Waits for the Vulkan encode.
    const void* mappedBitstream = nullptr;
    const void* mappedMeta = nullptr;
    size_t bitstreamBytes = 0, metaBytes = 0;
    res = m_api.encoder_get_mapped_raw_bitstream(
        m_encoder, &mappedBitstream, &bitstreamBytes, &mappedMeta, &metaBytes
    );
    if (res != PYROWAVE_SUCCESS) {
        Error("PyroWave: get_mapped_raw_bitstream failed (error %d)\n", res);
        return;
    }
    const Clock::time_point encodeDone = Clock::now();

    if (!PlanPackets(mappedBitstream, bitstreamBytes, mappedMeta, metaBytes)) {
        return;
    }
    const size_t packetCount = m_packetPlan.packet_count();
    // Without the padding, for the log.
    size_t codedBytes = 0;
    for (size_t i = 0; i < packetCount; i++) {
        codedBytes += PyroWaveStripes::PacketPlan::overhead()
            + size_t(m_packetPlan.data_words[i]) * sizeof(uint32_t);
    }
    m_statCodedBytes += codedBytes;
    const Clock::time_point planned = Clock::now();

    // Like SPS/PPS for H.264, the config goes out ahead of each IDR the scheduler asks for.
    // Every PyroWave frame is intra coded, so each one is reported as an IDR.
    if (insertIDR || !m_configSent) {
        SendStreamConfig();
        m_configSent = true;
    }
    // Each packet becomes its own video packet with the frame's timestamp, so the headset can
    // start decoding a stripe as soon as its packets are in. The packets are written and queued
    // in pieces, so the first stripes are on the wire while the rest is still being written;
    // writing is several times faster than the link, so the link sets the pace.
    const bool pad = Settings::Instance().m_pyroWavePadPackets;
    size_t frameBytes = 0;
    Clock::time_point firstQueued = planned;
    // The motion packets go out between two pieces as soon as they are ready, so the frame itself
    // never waits for them.
    bool motionSent = m_motion == nullptr || generated;
    m_frameReadyForMotion = ready;
    // The motion choice follows the vectors (the GPU makes it right after them).
    bool choiceSent = m_motion == nullptr || generated;
    auto noteSent = [&](int what) {
        m_statMotionSentMs[what] += MsBetween(ready, Clock::now());
        m_statMotionSent[what]++;
    };
    auto noteVectors = [&] {
        m_statVectorsSentMaxMs = std::max(m_statVectorsSentMaxMs, MsBetween(ready, Clock::now()));
        noteSent(0);
    };
    if (!motionSent) {
        // Ready already: out before the frame's first piece.
        motionSent = SendMotionPackets(targetTimestampNs, false, 0.0, true);
        if (motionSent) {
            m_statVectorsAhead++;
            noteVectors();
        }
    }
    for (size_t first = 0; first < packetCount;) {
        if (!motionSent && first > 0) {
            motionSent = SendMotionPackets(targetTimestampNs, false);
            if (motionSent) {
                noteVectors();
            }
        } else if (!choiceSent && first > 0) {
            choiceSent = SendChoicePackets(targetTimestampNs, false);
            if (choiceSent) {
                noteSent(1);
            }
        }
        size_t end = first;
        size_t pieceBytes = 0;
        while (end < packetCount && (end == first || pieceBytes < kSendPieceBytes)) {
            pieceBytes += m_packetPlan.packet_size(end, m_packetBytes, pad);
            end++;
        }
        PyroWaveStripes::write_packets(
            m_packetPlan,
            static_cast<const uint32_t*>(mappedBitstream),
            static_cast<const PyroWaveStripes::BlockMeta*>(mappedMeta),
            m_packetBytes,
            pad,
            first,
            end,
            m_sendBuffer,
            m_packetSizes
        );
        VideoSendPackets(
            targetTimestampNs,
            m_sendBuffer.data(),
            m_packetSizes.data(),
            (unsigned int)m_packetSizes.size(),
            true,
            first == 0,
            end == packetCount
        );
        frameBytes += m_sendBuffer.size();
        if (first == 0) {
            firstQueued = Clock::now();
        }
        first = end;
    }

    if (m_motion && !generated) {
        noteSent(3);
        if (motionSent) {
            // With the picture out nothing waits for it any more, except a choice not ready yet.
            if (!choiceSent) {
                choiceSent = SendChoicePackets(targetTimestampNs, false);
                if (choiceSent) {
                    noteSent(1);
                }
            }
            SendHudPackets(targetTimestampNs);
        }
    }
    if (!motionSent || !choiceSent) {
        // Not ready while the frame went out: they still help the headset if they follow
        // closely (it holds the frame back up to a display period for them). The frame is out
        // already, so waiting here costs it no latency, only this thread's time until the next
        // frame: at 7040x2496 the flow takes 14-20 ms (2026-10-09), and the frame is out after
        // about 15, so the 4 ms of 90 Hz were too short at 45 fps.
        // The choice shares the budget.
        const int refreshRate = Settings::Instance().m_refreshRate;
        const double periodMs = 1000.0 / (refreshRate > 0 ? refreshRate : 90);
        auto budgetMs = [&] { return std::clamp(0.9 * periodMs - MsBetween(ready, Clock::now()), 4.0, 30.0); };
        if (!motionSent) {
            motionSent = SendMotionPackets(targetTimestampNs, true, budgetMs());
            if (motionSent) {
                noteVectors();
                SendHudPackets(targetTimestampNs);
            }
        }
        // The choice is ready about 0.5 ms after the vectors: it may take up to the frame period,
        // and at least 1 ms after late vectors (dropping it then lost most choices, 2026-10-10).
        // Waiting much past the period would hold up the next frame.
        const double choiceBudgetMs = std::max(periodMs - MsBetween(ready, Clock::now()), 1.0);
        if (motionSent && !choiceSent && SendChoicePackets(targetTimestampNs, true, choiceBudgetMs)) {
            noteSent(1);
        }
    }
    if (m_motion && !generated) {
        // Never sent with a later frame.
        m_motion->DiscardChoice();
        m_motion->ReportIfDue();
    }

    const Clock::time_point sent = Clock::now();

    const double phaseMs[kPhaseCount] = {
        MsBetween(ready, start),
        MsBetween(start, copySubmitted),
        MsBetween(copySubmitted, encodeSubmitted),
        MsBetween(encodeSubmitted, copyDone),
        MsBetween(copyDone, encodeDone),
        MsBetween(encodeDone, planned),
        MsBetween(planned, firstQueued),
        MsBetween(firstQueued, sent),
        MsBetween(ready, sent),
    };
    ReportTiming(phaseMs, frameBytes, packetCount);
}

// The HUD mask and its motion, read and packed here (almost 1 ms), so behind the vectors.
void VideoEncoderPyroWave::SendHudPackets(uint64_t targetTimestampNs) {
    m_motionBuffer.clear();
    m_motionSizes.clear();
    if (!m_motion->CollectHud((uint16_t)m_geometry.stripe_count(), m_packetBytes, m_motionBuffer, m_motionSizes)) {
        return;
    }
    VideoSendPackets(
        targetTimestampNs,
        m_motionBuffer.data(),
        m_motionSizes.data(),
        (unsigned int)m_motionSizes.size(),
        true,
        false,
        false
    );
    m_statMotionSentMs[2] += MsSince(m_frameReadyForMotion);
    m_statMotionSent[2]++;
}

// beforeFrame: ahead of the frame's first piece. Flagged as a first piece too, so a frame dropped
// before does not take these with it; the frame's own first piece starts its byte count again.
bool VideoEncoderPyroWave::SendMotionPackets(uint64_t targetTimestampNs, bool wait, double waitMs, bool beforeFrame) {
    m_motionBuffer.clear();
    m_motionSizes.clear();
    if (!m_motion->Collect(
            wait, waitMs, (uint16_t)m_geometry.stripe_count(), m_packetBytes, m_motionBuffer, m_motionSizes
        )) {
        return false;
    }
    VideoSendPackets(
        targetTimestampNs,
        m_motionBuffer.data(),
        m_motionSizes.data(),
        (unsigned int)m_motionSizes.size(),
        true,
        beforeFrame,
        false
    );
    m_motion->StartChoice();
    return true;
}

bool VideoEncoderPyroWave::SendChoicePackets(uint64_t targetTimestampNs, bool wait, double waitMs) {
    m_motionBuffer.clear();
    m_motionSizes.clear();
    if (!m_motion->CollectChoice(
            wait, waitMs, (uint16_t)m_geometry.stripe_count(), m_packetBytes, m_motionBuffer, m_motionSizes
        )) {
        return false;
    }
    VideoSendPackets(
        targetTimestampNs,
        m_motionBuffer.data(),
        m_motionSizes.data(),
        (unsigned int)m_motionSizes.size(),
        true,
        false,
        false
    );
    return true;
}

void VideoEncoderPyroWave::ReportTiming(
    const double (&phaseMs)[kPhaseCount], size_t frameBytes, size_t packetCount
) {
    m_statFrames++;
    m_statBytes += frameBytes;
    m_statPackets += packetCount;
    for (int i = 0; i < kPhaseCount; i++) {
        m_statPhaseSumMs[i] += phaseMs[i];
        m_statPhaseMaxMs[i] = std::max(m_statPhaseMaxMs[i], phaseMs[i]);
    }
    double sinceReportMs = MsSince(m_statStart);
    if (sinceReportMs < 5000.0) {
        return;
    }

    Info(
        "PyroWave: %.1f fps, %.0f Mbps, %.0f KB per frame (coded %.0f KB, the rest is padding; "
        "limit %zu KB), %.0f packets per frame\n",
        m_statFrames * 1000.0 / sinceReportMs,
        m_statBytes * 8.0 / sinceReportMs / 1000.0,
        m_statBytes / 1024.0 / m_statFrames,
        m_statCodedBytes / 1024.0 / m_statFrames,
        m_maxFrameBytes / 1024,
        (double)m_statPackets / m_statFrames
    );
    std::string split = "PyroWave timing, ms avg/max:";
    for (int i = 0; i < kPhaseCount; i++) {
        char part[64];
        snprintf(
            part,
            sizeof(part),
            " %s %.2f/%.2f%s",
            kPhaseNames[i],
            m_statPhaseSumMs[i] / m_statFrames,
            m_statPhaseMaxMs[i],
            i < kPhaseCount - 1 ? " |" : ""
        );
        split += part;
    }
    Info("%s\n", split.c_str());
    if (m_statMotionSent[0] > 0) {
        auto avg = [&](int i) { return m_statMotionSent[i] ? m_statMotionSentMs[i] / m_statMotionSent[i] : 0.0; };
        Info(
            "PyroWave motion sent, ms after the frame was ready: vectors %.2f avg %.2f max (%llu frames, %llu of "
            "them before the picture), choice %.2f (%llu), HUD %.2f (%llu), picture's last piece %.2f\n",
            avg(0),
            m_statVectorsSentMaxMs,
            (unsigned long long)m_statMotionSent[0],
            (unsigned long long)m_statVectorsAhead,
            avg(1),
            (unsigned long long)m_statMotionSent[1],
            avg(2),
            (unsigned long long)m_statMotionSent[2],
            avg(3)
        );
        for (int i = 0; i < 4; i++) {
            m_statMotionSentMs[i] = 0.0;
            m_statMotionSent[i] = 0;
        }
        m_statVectorsSentMaxMs = 0.0;
        m_statVectorsAhead = 0;
    }
    if (m_statGpuTimed > 0) {
        // The rest of "D3D11 GPU" is waiting: for the frame's own rendering (game and SteamVR's
        // compositor) to finish, and for other work on the graphics queue.
        Info(
            "PyroWave D3D11 GPU work: composition (FrameRender) %.2f ms avg %.2f max, copy %.2f ms "
            "(%llu frames timed)\n",
            m_statComposeGpuMs / m_statGpuTimed,
            m_statComposeGpuMaxMs,
            m_statCopyGpuMs / m_statGpuTimed,
            (unsigned long long)m_statGpuTimed
        );
    }

    // GPU timestamps of PyroWave's own passes, plus two intervals from pyrowave-patches/0002:
    // "encode total" (first command to end of the readback copy: the GPU time the encode occupies,
    // gaps between passes included) and "readback copy". With pyrowave-patches/0003 the copy runs
    // on a transfer queue of its own when the GPU has one: it is then reported as "readback copy
    // (transfer queue)", and "encode total" ends with the compute passes.
    struct GpuStats {
        std::string passes;
        double encodeTotalMs = -1.0;
        double transferReadbackMs = -1.0;
    } gpu;
    m_api.device_report_performance_stats(
        m_device,
        [](void* userdata, const char* msg) {
            GpuStats& out = *static_cast<GpuStats*>(userdata);
            // Memory heap lines are not what this log is for.
            if (strncmp(msg, "Memory Heap", 11) == 0) {
                return;
            }
            double ms = 0.0;
            if (sscanf(msg, "encode total: %lf", &ms) == 1) {
                out.encodeTotalMs = ms;
            }
            if (sscanf(msg, "readback copy (transfer queue): %lf", &ms) == 1) {
                out.transferReadbackMs = ms;
            }
            out.passes += out.passes.empty() ? " " : " | ";
            out.passes += msg;
        },
        &gpu,
        true
    );
    if (!gpu.passes.empty()) {
        Info("PyroWave GPU passes:%s\n", gpu.passes.c_str());
    }
    // Our share of the GPU: the D3D11 composition and copy plus the Vulkan encode, per frame and as
    // a share of wall time. The Vulkan phase's wall time minus its GPU time is the hand-over from
    // D3D11 (the queue noticing the fence) and the wake-up of this thread. A readback copy on the
    // transfer queue (the copy engine) is not part of the share: the queues the game uses are free
    // meanwhile. It is still part of the Vulkan phase's wall time.
    if (gpu.encodeTotalMs >= 0.0 && m_statGpuTimed > 0) {
        const double d3d11Ms = (m_statComposeGpuMs + m_statCopyGpuMs) / m_statGpuTimed;
        const double ourMs = d3d11Ms + gpu.encodeTotalMs;
        const double vulkanWallMs = m_statPhaseSumMs[4] / m_statFrames;
        const double transferMs = std::max(0.0, gpu.transferReadbackMs);
        char transfer[96] = "";
        if (gpu.transferReadbackMs >= 0.0) {
            snprintf(
                transfer,
                sizeof(transfer),
                " (readback copy %.2f ms on the transfer queue, not counted)",
                gpu.transferReadbackMs
            );
        }
        Info(
            "PyroWave GPU share: D3D11 %.2f + Vulkan %.2f = %.2f ms per frame, %.1f%% of the GPU's "
            "time at %.1f fps%s; Vulkan phase %.2f ms wall time, %.2f ms of it hand-over and "
            "wake-up\n",
            d3d11Ms,
            gpu.encodeTotalMs,
            ourMs,
            ourMs * m_statFrames / sinceReportMs * 100.0,
            m_statFrames * 1000.0 / sinceReportMs,
            transfer,
            vulkanWallMs,
            std::max(0.0, vulkanWallMs - gpu.encodeTotalMs - transferMs)
        );
    }

    m_statStart = std::chrono::steady_clock::now();
    m_statFrames = 0;
    m_statBytes = 0;
    m_statCodedBytes = 0;
    m_statPackets = 0;
    m_statGpuTimed = 0;
    m_statComposeGpuMs = 0.0;
    m_statComposeGpuMaxMs = 0.0;
    m_statCopyGpuMs = 0.0;
    for (int i = 0; i < kPhaseCount; i++) {
        m_statPhaseSumMs[i] = 0.0;
        m_statPhaseMaxMs[i] = 0.0;
    }
}

void VideoEncoderPyroWave::ReleaseResources() {
    m_motion.reset();
    // PyroWave waits for the GPU to be idle before destroying anything.
    if (m_encoder) {
        m_api.encoder_destroy(m_encoder);
        m_encoder = nullptr;
    }
    if (m_image) {
        m_api.image_destroy(m_image);
        m_image = nullptr;
    }
    if (m_sync) {
        m_api.sync_object_destroy(m_sync);
        m_sync = nullptr;
    }
    if (m_device) {
        m_api.device_destroy(m_device);
        m_device = nullptr;
    }
    m_sharedTexture.Reset();
    m_fence.Reset();
    for (GpuTimer& timer : m_gpuTimers) {
        timer = GpuTimer();
    }
    m_gpuTimerActive = -1;
    if (m_copyDoneEvent) {
        CloseHandle(m_copyDoneEvent);
        m_copyDoneEvent = nullptr;
    }
}

void VideoEncoderPyroWave::Shutdown() {
    ReleaseResources();
    if (m_api.module) {
        FreeLibrary(m_api.module);
        m_api = Api();
    }
}

#endif
