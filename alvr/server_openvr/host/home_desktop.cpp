// ALVR Home's view of the PC's monitors (home_desktop.h).
//
// Desktop Duplication: IDXGIOutput(5)::DuplicateOutput(1) on the host's own device (the monitor
// must hang on its GPU), AcquireNextFrame without waiting once per Home frame; a new picture is
// copied into the top level of our texture and its mip levels made (text stays calm on the wall).
// The pointer comes apart: its position with each frame, its shape when it changes (colour,
// masked colour or monochrome), made into a premultiplied BGRA texture. Access is lost on mode
// changes, the lock screen and UAC prompts: duplicated again after a moment.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "home_desktop.h"
#include "home_text.h"

#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>

using Microsoft::WRL::ComPtr;

namespace {

int MonitorNumber(const wchar_t* deviceName) {
    const wchar_t* p = deviceName + wcslen(deviceName);
    while (p > deviceName && iswdigit(p[-1])) {
        p--;
    }
    return *p ? _wtoi(p) : 0;
}

} // namespace

struct HomeDesktop::Impl {
    std::vector<HomeMonitor> monitors;
    ULONGLONG lastEnumeration = 0;

    ID3D11Device* device = nullptr;
    HomeLogFn log = nullptr;
    int shown = 0;
    ComPtr<IDXGIOutputDuplication> duplication;
    ULONGLONG retryAt = 0; // duplicate again from then on (after access was lost)
    ComPtr<ID3D11Texture2D> picture;
    ComPtr<ID3D11ShaderResourceView> pictureView;
    uint32_t width = 0, height = 0;
    bool havePicture = false;
    std::wstring problem;

    bool pointerVisible = false;
    int pointerX = 0, pointerY = 0;
    std::vector<uint8_t> shapeBuffer;
    ComPtr<ID3D11Texture2D> pointer;
    ComPtr<ID3D11ShaderResourceView> pointerView;
    uint32_t pointerWidth = 0, pointerHeight = 0;

    ComPtr<IDXGIOutput> FindOutput(int number, DXGI_OUTPUT_DESC* desc) {
        ComPtr<IDXGIDevice> dxgiDevice;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter))) {
            return nullptr;
        }
        ComPtr<IDXGIOutput> output;
        for (UINT i = 0; adapter->EnumOutputs(i, &output) != DXGI_ERROR_NOT_FOUND; i++) {
            if (SUCCEEDED(output->GetDesc(desc)) && desc->AttachedToDesktop && MonitorNumber(desc->DeviceName) == number) {
                return output;
            }
            output.Reset();
        }
        return nullptr;
    }

    void Release() {
        duplication.Reset();
        picture.Reset();
        pictureView.Reset();
        pointer.Reset();
        pointerView.Reset();
        havePicture = false;
        pointerVisible = false;
        width = height = 0;
        pointerWidth = pointerHeight = 0;
    }

    bool Duplicate() {
        duplication.Reset();
        DXGI_OUTPUT_DESC desc = {};
        ComPtr<IDXGIOutput> output = FindOutput(shown, &desc);
        if (!output) {
            problem = HomeF(TxMonitorNotOnGpu, { std::to_wstring(shown) });
            return false;
        }
        HRESULT hr = E_FAIL;
        // DuplicateOutput1 also takes HDR monitors (Windows turns them into 8-bit SDR for us).
        ComPtr<IDXGIOutput5> output5;
        if (SUCCEEDED(output.As(&output5))) {
            const DXGI_FORMAT formats[] = { DXGI_FORMAT_B8G8R8A8_UNORM };
            hr = output5->DuplicateOutput1(device, 0, 1, formats, &duplication);
        }
        if (FAILED(hr)) {
            ComPtr<IDXGIOutput1> output1;
            if (SUCCEEDED(output.As(&output1))) {
                hr = output1->DuplicateOutput(device, &duplication);
            }
        }
        if (FAILED(hr)) {
            problem = hr == E_ACCESSDENIED ? HomeT(TxMonitorDenied) : HomeF(TxMonitorCannotCapture, { std::to_wstring(shown) });
            log("home: desktop duplication of monitor %d failed (0x%08X)", shown, unsigned(hr));
            return false;
        }
        DXGI_OUTDUPL_DESC dd = {};
        duplication->GetDesc(&dd);
        if (dd.ModeDesc.Width != width || dd.ModeDesc.Height != height || !picture) {
            width = dd.ModeDesc.Width;
            height = dd.ModeDesc.Height;
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = width;
            td.Height = height;
            td.MipLevels = 0; // the whole chain
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
            picture.Reset();
            pictureView.Reset();
            if (FAILED(device->CreateTexture2D(&td, nullptr, &picture)) || FAILED(device->CreateShaderResourceView(picture.Get(), nullptr, &pictureView))) {
                problem = HomeT(TxMonitorNoMemory);
                duplication.Reset();
                return false;
            }
            havePicture = false;
        }
        problem.clear();
        log("home: showing monitor %d (%ls, %ux%u, %s)", shown, desc.DeviceName, width, height, output5 ? "DuplicateOutput1" : "DuplicateOutput");
        return true;
    }

    // The pointer's shape into a premultiplied BGRA texture.
    void MakePointer(const DXGI_OUTDUPL_POINTER_SHAPE_INFO& info) {
        const bool mono = info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME;
        const uint32_t w = info.Width, h = mono ? info.Height / 2 : info.Height;
        if (w == 0 || h == 0) {
            return;
        }
        std::vector<uint32_t> pixels(size_t(w) * h, 0);
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x < w; x++) {
                uint32_t out = 0;
                if (mono) {
                    // AND mask above the XOR mask, one bit per pixel.
                    const uint8_t bit = uint8_t(0x80 >> (x % 8));
                    const bool andBit = shapeBuffer[y * info.Pitch + x / 8] & bit;
                    const bool xorBit = shapeBuffer[(y + h) * info.Pitch + x / 8] & bit;
                    if (!andBit) {
                        out = xorBit ? 0xFFFFFFFF : 0xFF000000; // white or black
                    } else if (xorBit) {
                        out = 0xFF000000; // inverts the screen: black reads best
                    }
                } else {
                    const uint32_t c = *reinterpret_cast<const uint32_t*>(&shapeBuffer[y * info.Pitch + x * 4]);
                    if (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
                        // Alpha 0: the colour; 0xFF: XOR with the screen (shown where it is not black).
                        out = (c >> 24) == 0 ? (c | 0xFF000000) : ((c & 0x00FFFFFF) ? (c | 0xFF000000) : 0);
                    } else {
                        const uint32_t a = c >> 24;
                        const uint32_t r = ((c >> 16) & 0xFF) * a / 255, g = ((c >> 8) & 0xFF) * a / 255, b = (c & 0xFF) * a / 255;
                        out = (a << 24) | (r << 16) | (g << 8) | b;
                    }
                }
                pixels[size_t(y) * w + x] = out;
            }
        }
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const D3D11_SUBRESOURCE_DATA data = { pixels.data(), w * 4, 0 };
        pointer.Reset();
        pointerView.Reset();
        if (SUCCEEDED(device->CreateTexture2D(&td, &data, &pointer)) && SUCCEEDED(device->CreateShaderResourceView(pointer.Get(), nullptr, &pointerView))) {
            pointerWidth = w;
            pointerHeight = h;
        }
    }
};

HomeDesktop::HomeDesktop() : m(std::make_unique<Impl>()) {}
HomeDesktop::~HomeDesktop() = default;

bool HomeDesktop::UpdateMonitors(ID3D11Device* device) {
    if (m->lastEnumeration != 0 && GetTickCount64() - m->lastEnumeration < 2000) {
        return false;
    }
    m->lastEnumeration = GetTickCount64();
    std::vector<HomeMonitor> found;
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) && SUCCEEDED(dxgiDevice->GetAdapter(&adapter))) {
        ComPtr<IDXGIOutput> output;
        for (UINT i = 0; adapter->EnumOutputs(i, &output) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_OUTPUT_DESC desc = {};
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop) {
                HomeMonitor monitor;
                monitor.number = MonitorNumber(desc.DeviceName);
                monitor.device = desc.DeviceName;
                monitor.width = uint32_t(desc.DesktopCoordinates.right - desc.DesktopCoordinates.left);
                monitor.height = uint32_t(desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top);
                if (desc.Rotation == DXGI_MODE_ROTATION_ROTATE90 || desc.Rotation == DXGI_MODE_ROTATION_ROTATE270) {
                    std::swap(monitor.width, monitor.height);
                }
                found.push_back(monitor);
            }
            output.Reset();
        }
    }
    std::sort(found.begin(), found.end(), [](const HomeMonitor& a, const HomeMonitor& b) { return a.number < b.number; });
    const bool changed = found.size() != m->monitors.size()
        || !std::equal(found.begin(), found.end(), m->monitors.begin(), [](const HomeMonitor& a, const HomeMonitor& b) {
               return a.number == b.number && a.width == b.width && a.height == b.height;
           });
    m->monitors = std::move(found);
    return changed;
}

const std::vector<HomeMonitor>& HomeDesktop::Monitors() const { return m->monitors; }

void HomeDesktop::Show(ID3D11Device* device, int number, HomeLogFn log) {
    if (number == m->shown && (number == 0 || m->duplication)) {
        return;
    }
    m->Release();
    m->device = device;
    m->log = log;
    m->shown = number;
    m->problem.clear();
    if (number != 0 && !m->Duplicate()) {
        m->retryAt = GetTickCount64() + 1000;
    }
}

int HomeDesktop::Shown() const { return m->shown; }

bool HomeDesktop::Update(ID3D11DeviceContext* context) {
    if (m->shown == 0) {
        return false;
    }
    if (!m->duplication) {
        if (GetTickCount64() < m->retryAt) {
            return false;
        }
        if (!m->Duplicate()) {
            m->retryAt = GetTickCount64() + 1000;
            return true; // the problem changed maybe
        }
    }
    bool changed = false;
    // Everything waiting (the picture keeps only the newest).
    for (int i = 0; i < 4; i++) {
        DXGI_OUTDUPL_FRAME_INFO info = {};
        ComPtr<IDXGIResource> resource;
        const HRESULT hr = m->duplication->AcquireNextFrame(0, &info, &resource);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            break;
        }
        if (FAILED(hr)) {
            // Mode change, lock screen, UAC prompt: duplicated again after a moment.
            m->log("home: monitor %d: the duplication ended (0x%08X), again in a moment", m->shown, unsigned(hr));
            m->duplication.Reset();
            m->retryAt = GetTickCount64() + 500;
            return changed;
        }
        if (info.LastPresentTime.QuadPart != 0) {
            ComPtr<ID3D11Texture2D> frame;
            if (SUCCEEDED(resource.As(&frame))) {
                context->CopySubresourceRegion(m->picture.Get(), 0, 0, 0, 0, frame.Get(), 0, nullptr);
                m->havePicture = true;
                changed = true;
            }
        }
        if (info.LastMouseUpdateTime.QuadPart != 0) {
            m->pointerVisible = info.PointerPosition.Visible != FALSE;
            m->pointerX = info.PointerPosition.Position.x;
            m->pointerY = info.PointerPosition.Position.y;
            changed = true;
        }
        if (info.PointerShapeBufferSize > 0) {
            m->shapeBuffer.resize(info.PointerShapeBufferSize);
            UINT size = 0;
            DXGI_OUTDUPL_POINTER_SHAPE_INFO shape = {};
            if (SUCCEEDED(m->duplication->GetFramePointerShape(UINT(m->shapeBuffer.size()), m->shapeBuffer.data(), &size, &shape))) {
                m->MakePointer(shape);
            }
        }
        m->duplication->ReleaseFrame();
    }
    if (changed && m->havePicture) {
        context->GenerateMips(m->pictureView.Get());
    }
    return changed;
}

ID3D11ShaderResourceView* HomeDesktop::Picture() const { return m->havePicture ? m->pictureView.Get() : nullptr; }
uint32_t HomeDesktop::Width() const { return m->width; }
uint32_t HomeDesktop::Height() const { return m->height; }
const std::wstring& HomeDesktop::Problem() const { return m->problem; }
bool HomeDesktop::PointerVisible() const { return m->pointerVisible && m->pointerView; }
int HomeDesktop::PointerX() const { return m->pointerX; }
int HomeDesktop::PointerY() const { return m->pointerY; }
ID3D11ShaderResourceView* HomeDesktop::Pointer() const { return m->pointerView.Get(); }
uint32_t HomeDesktop::PointerWidth() const { return m->pointerWidth; }
uint32_t HomeDesktop::PointerHeight() const { return m->pointerHeight; }
