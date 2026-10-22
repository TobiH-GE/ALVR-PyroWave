// Offline check of alvr_foveation.dll without SteamVR: the parameters as the driver writes them,
// two eye textures handed to the DLL as a Submit would, then a draw into the left one with a pixel
// shader that gives every pixel its own value. Where the shading rate is coarse, whole blocks of
// pixels come out the same; the test counts that inside and outside the full-rate center.
//
// foveation_test.exe <path of alvr_foveation.dll>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../cpp/alvr_server/FoveatedRenderingShared.h"

using Microsoft::WRL::ComPtr;

static const char kShader[] = R"(
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    const float2 p = float2((id << 1) & 2, id & 2);
    V o;
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = p;
    return o;
}
float4 ps(V i) : SV_Target {
    // From the interpolated coordinate, not SV_Position: evaluated once per coarse pixel.
    const uint2 p = uint2(i.uv * float2(SIZE_X, SIZE_Y));
    const uint h = (p.x * 73856093u) ^ (p.y * 19349663u);
    return float4((h & 255) / 255.0, ((h >> 8) & 255) / 255.0, ((h >> 16) & 255) / 255.0, 1);
}
)";

int main(int argc, char** argv) {
    const char* dll = argc > 1 ? argv[1] : "alvr_foveation.dll";
    const UINT W = 2048, H = 1600;

    // The parameters, as the driver would write them: full rate 30-70 % of each eye, at most 2 up
    // to 20-80 %, 4x4 outside.
    // A block of its own (the DLL takes the name from the environment), so a running driver keeps its own.
    const wchar_t kTestMapping[] = L"Local\\ALVR_FoveatedRendering_Test";
    SetEnvironmentVariableW(L"ALVR_FOVEATION_MAPPING", kTestMapping);
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(AlvrFoveationShared), kTestMapping);
    auto* shared = static_cast<AlvrFoveationShared*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(AlvrFoveationShared)));
    *shared = {};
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

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context))) {
        printf("no D3D11 device\n");
        return 1;
    }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = W;
    td.Height = H;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    // FOV_MSAA=n: multisampled eye targets (as Alyx renders), resolved for the check.
    const UINT samples = getenv("FOV_MSAA") ? UINT(atoi(getenv("FOV_MSAA"))) : 1;
    td.SampleDesc.Count = samples;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | (samples == 1 ? D3D11_BIND_SHADER_RESOURCE : 0);
    // FOV_DEFERRED: the draws recorded on a deferred context, run on the immediate one.
    const bool deferred = getenv("FOV_DEFERRED") != nullptr;
    printf("%u samples%s\n", samples, deferred ? ", deferred context" : "");
    ComPtr<ID3D11Texture2D> eyes[2];
    device->CreateTexture2D(&td, nullptr, &eyes[0]);
    device->CreateTexture2D(&td, nullptr, &eyes[1]);

    HMODULE module = LoadLibraryA(dll);
    if (!module) {
        printf("cannot load %s (%lu)\n", dll, GetLastError());
        return 1;
    }
    auto submit = reinterpret_cast<void (*)(void*, void*)>(GetProcAddress(module, "AlvrFoveationTestSubmit"));
    if (!submit) {
        printf("no AlvrFoveationTestSubmit\n");
        return 1;
    }
    submit(eyes[0].Get(), eyes[1].Get());
    submit(eyes[0].Get(), eyes[1].Get());

    const D3D_SHADER_MACRO defines[] = { { "SIZE_X", "2048.0" }, { "SIZE_Y", "1600.0" }, { nullptr, nullptr } };
    ComPtr<ID3DBlob> vsCode, psCode, errors;
    if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "test", defines, nullptr, "vs", "vs_5_0", 0, 0, &vsCode, &errors))
        || FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "test", defines, nullptr, "ps", "ps_5_0", 0, 0, &psCode, &errors))) {
        printf("shader: %s\n", errors ? (const char*)errors->GetBufferPointer() : "?");
        return 1;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs);
    device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps);

    // With a deferred context, a first frame asks for the pattern, which the Submit after it makes.
    for (int run = deferred ? -1 : 0; run < 2; run++) {
        // Run 0 renders into the left eye (pattern expected), run 1 into a target of another size
        // (no pattern expected).
        ComPtr<ID3D11Texture2D> target = eyes[0];
        if (run == 1) {
            D3D11_TEXTURE2D_DESC other = td;
            other.Width = 1024;
            other.Height = 1024;
            device->CreateTexture2D(&other, nullptr, &target);
        }
        D3D11_TEXTURE2D_DESC desc;
        target->GetDesc(&desc);
        ComPtr<ID3D11RenderTargetView> rtv;
        device->CreateRenderTargetView(target.Get(), nullptr, &rtv);
        ID3D11RenderTargetView* views[1] = { rtv.Get() };
        D3D11_VIEWPORT vp = { 0, 0, float(desc.Width), float(desc.Height), 0, 1 };
        ComPtr<ID3D11DeviceContext> draw = context;
        if (deferred) {
            device->CreateDeferredContext(0, &draw);
        }
        if (getenv("FOV_VIEWPORT_FIRST")) {
            draw->RSSetViewports(1, &vp);
            draw->OMSetRenderTargets(1, views, nullptr);
        } else {
            draw->OMSetRenderTargets(1, views, nullptr);
            draw->RSSetViewports(1, &vp);
        }
        draw->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        draw->VSSetShader(vs.Get(), nullptr, 0);
        draw->PSSetShader(ps.Get(), nullptr, 0);
        draw->Draw(3, 0);
        if (deferred) {
            ComPtr<ID3D11CommandList> list;
            draw->FinishCommandList(FALSE, &list);
            context->ExecuteCommandList(list.Get(), FALSE);
        }

        if (run < 0) {
            submit(eyes[0].Get(), eyes[1].Get());
            continue;
        }
        // A multisampled target resolved first.
        ComPtr<ID3D11Texture2D> source = target;
        if (desc.SampleDesc.Count > 1) {
            D3D11_TEXTURE2D_DESC rd = desc;
            rd.SampleDesc.Count = 1;
            device->CreateTexture2D(&rd, nullptr, &source);
            context->ResolveSubresource(source.Get(), 0, target.Get(), 0, desc.Format);
        }
        D3D11_TEXTURE2D_DESC sd = desc;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        device->CreateTexture2D(&sd, nullptr, &staging);
        context->CopyResource(staging.Get(), source.Get());
        D3D11_MAPPED_SUBRESOURCE mapped;
        context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        auto pixel = [&](UINT x, UINT y) { return reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch)[x]; };
        // Share of 4x4 blocks whose 16 pixels are all the same, in a window of the target.
        auto uniformBlocks = [&](float u0, float v0, float u1, float v1) {
            int blocks = 0, same = 0;
            for (UINT y = UINT(v0 * desc.Height) & ~3u; y + 4 <= UINT(v1 * desc.Height); y += 4) {
                for (UINT x = UINT(u0 * desc.Width) & ~3u; x + 4 <= UINT(u1 * desc.Width); x += 4) {
                    const uint32_t first = pixel(x, y);
                    bool all = true;
                    for (UINT j = 0; j < 4 && all; j++)
                        for (UINT i = 0; i < 4 && all; i++) all = pixel(x + i, y + j) == first;
                    blocks++;
                    same += all;
                }
            }
            return blocks ? 100.0 * same / blocks : 0.0;
        };
        // Share of horizontal pixel pairs (even x) that are the same: 2 wide or more.
        auto pairs = [&](float u0, float v0, float u1, float v1) {
            int n = 0, same = 0;
            for (UINT y = UINT(v0 * desc.Height); y < UINT(v1 * desc.Height); y++) {
                for (UINT x = UINT(u0 * desc.Width) & ~1u; x + 2 <= UINT(u1 * desc.Width); x += 2) {
                    n++;
                    same += pixel(x, y) == pixel(x + 1, y);
                }
            }
            return n ? 100.0 * same / n : 0.0;
        };
        printf("%s %ux%u: 4x4 blocks all alike: center %.1f %%, corner %.1f %%, ring 2x2 %.1f %%; pairs alike: center %.1f %%, ring %.1f %%\n",
               run == 0 ? "eye target" : "other target", desc.Width, desc.Height, uniformBlocks(0.4f, 0.4f, 0.6f, 0.6f),
               uniformBlocks(0.0f, 0.0f, 0.15f, 0.15f), uniformBlocks(0.21f, 0.21f, 0.29f, 0.29f), pairs(0.4f, 0.4f, 0.6f, 0.6f),
               pairs(0.21f, 0.21f, 0.29f, 0.29f));
        context->Unmap(staging.Get(), 0);
    }
    return 0;
}
