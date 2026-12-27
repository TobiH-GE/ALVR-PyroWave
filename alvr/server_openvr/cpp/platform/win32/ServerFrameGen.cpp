#include "ServerFrameGen.h"

#ifdef ALVR_PYROWAVE
#include "PyroWaveMotion.h"
#endif
#include "alvr_server/Logger.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>
#include <string>

using Microsoft::WRL::ComPtr;

namespace {

const char kVs[] = R"(
float4 main(uint id : SV_VertexID) : SV_Position {
    const float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
)";

// Older (t0), newer (t1) game frame, the flow from newer to older (t2: R16G16_SINT, S10.5 gray
// texels), all in the frame's own encoded values. Stereo side by side: reads stay in their eye.
const char kCore[] = R"(
Texture2D<float4> Older : register(t0);
Texture2D<float4> Newer : register(t1);
Texture2D<int2> Flow : register(t2);
Texture2D<float2> Rotation : register(t3); // newer minus older position per cell, from the poses
SamplerState Linear : register(s0);
cbuffer C : register(b0) {
    float2 FrameSize;
    float2 FlowSize;
    float FlowPixels;   // frame pixels per flow texel
    float GrayScale;    // frame pixels per gray texel (the flow's unit / 32)
    float T;
    uint Interpolate;
    float2 RotationSize;
    float CellPixels;
    uint HaveRotation;
};

// Where the content at q was in the older frame, relative to q, by the head rotation alone.
float2 CameraAt(float2 q) {
    if (HaveRotation == 0) return float2(0, 0);
    const float2 f = q / CellPixels - 0.5;
    const int2 i = int2(floor(f));
    const float2 w = f - float2(i);
    const int2 hi = int2(RotationSize) - 1;
    const float2 a = Rotation.Load(int3(clamp(i, 0, hi), 0));
    const float2 b = Rotation.Load(int3(clamp(i + int2(1, 0), 0, hi), 0));
    const float2 c = Rotation.Load(int3(clamp(i + int2(0, 1), 0, hi), 0));
    const float2 d = Rotation.Load(int3(clamp(i + int2(1, 1), 0, hi), 0));
    return -lerp(lerp(a, b, w.x), lerp(c, d, w.x), w.y);
}

float2 FlowAt(float2 q) {
    const float2 f = q / FlowPixels - 0.5;
    const int2 i = int2(floor(f));
    const float2 w = f - float2(i);
    const int2 hi = int2(FlowSize) - 1;
    const float2 a = float2(Flow.Load(int3(clamp(i, 0, hi), 0)));
    const float2 b = float2(Flow.Load(int3(clamp(i + int2(1, 0), 0, hi), 0)));
    const float2 c = float2(Flow.Load(int3(clamp(i + int2(0, 1), 0, hi), 0)));
    const float2 d = float2(Flow.Load(int3(clamp(i + int2(1, 1), 0, hi), 0)));
    return lerp(lerp(a, b, w.x), lerp(c, d, w.x), w.y) * (GrayScale / 32.0);
}

float3 Read(Texture2D<float4> tex, float2 p, float lo, float hi) {
    p = float2(clamp(p.x, lo + 0.5, hi - 0.5), clamp(p.y, 0.5, FrameSize.y - 0.5));
    return tex.SampleLevel(Linear, p / FrameSize, 0).rgb;
}

float Error(float3 a, float3 b) {
    const float3 d = abs(a - b);
    return max(d.x, max(d.y, d.z));
}

float3 CatmullRom(Texture2D<float4> tex, float2 p, float lo, float hi) {
    // 9 bilinear reads (the separable Catmull-Rom weights folded into the middle pair); positions
    // in pixels, kept inside their eye.
    const float2 texPos1 = floor(p - 0.5) + 0.5;
    const float2 f = p - texPos1;
    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    const float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    const float2 w3 = f * f * (-0.5 + 0.5 * f);
    const float2 w12 = w1 + w2;
    const float2 p12 = texPos1 + w2 / w12;
    const float2 p0 = texPos1 - 1.0;
    const float2 p3 = texPos1 + 2.0;
    const float xs[3] = { p0.x, p12.x, p3.x };
    const float ys[3] = { p0.y, p12.y, p3.y };
    const float wx[3] = { w0.x, w12.x, w3.x };
    const float wy[3] = { w0.y, w12.y, w3.y };
    float3 sum = 0;
    [unroll] for (int j = 0; j < 3; j++) {
        [unroll] for (int i = 0; i < 3; i++) {
            const float2 s = float2(clamp(xs[i], lo + 0.5, hi - 0.5), clamp(ys[j], 0.5, FrameSize.y - 0.5));
            sum += tex.SampleLevel(Linear, s / FrameSize, 0).rgb * (wx[i] * wy[j]);
        }
    }
    return saturate(sum);
}

float2 FlowTexel(int2 i) {
    const int2 hi = int2(FlowSize) - 1;
    return float2(Flow.Load(int3(clamp(i, 0, hi), 0))) * (GrayScale / 32.0);
}

// How well motion m (older position minus newer, per game frame interval) explains the two frames
// at the points around q. Interpolating: the two frames meet at the in-between; extrapolating: the
// newer frame at q against the older at q + m.
float CostAt(float2 p, float2 m, float lo, float hi) {
    if (Interpolate != 0) {
        return Error(Read(Older, p + T * m, lo, hi), Read(Newer, p - (1.0 - T) * m, lo, hi));
    }
    return Error(Read(Older, p + m, lo, hi), Read(Newer, p, lo, hi));
}

// Over five points of a 4x4 pixel block around q.
float BlockCost(float2 q, float2 m, float lo, float hi) {
    return (CostAt(q, m, lo, hi) + CostAt(q + float2(1.5, 1.5), m, lo, hi) + CostAt(q - float2(1.5, 1.5), m, lo, hi)
            + CostAt(q + float2(1.5, -1.5), m, lo, hi) + CostAt(q + float2(-1.5, 1.5), m, lo, hi)) / 5.0;
}

// The block choice (first pass, a 4x4 pixel block around q): candidate motions are the four nearest
// flow vectors as they are (sharp edges between objects that move differently), the smooth flow,
// the head rotation from the poses (where the flow fails: large even areas in a turn), and none
// (head-locked HUD and text stay where they are); the one that explains both frames best over
// three points of the block wins, small preferences keep it from hopping between equals.
float2 BlockChoice(float2 q, float lo, float hi) {
    const float2 f = q / FlowPixels - 0.5;
    const int2 i = int2(floor(f));
    float2 candidates[7];
    candidates[0] = FlowAt(q);
    candidates[1] = CameraAt(q);
    candidates[2] = float2(0, 0);
    candidates[3] = FlowTexel(i);
    candidates[4] = FlowTexel(i + int2(1, 0));
    candidates[5] = FlowTexel(i + int2(0, 1));
    candidates[6] = FlowTexel(i + int2(1, 1));
    const float bias[7] = { 0.0, 0.002, 0.0, 0.003, 0.003, 0.003, 0.003 };
    float2 best = candidates[0];
    float bestCost = 1e9;
    [unroll] for (int c = 0; c < 7; c++) {
        if (c == 1 && HaveRotation == 0) continue;
        if (c == 2) continue; // "none" is decided below
        const float cost = BlockCost(q, candidates[c], lo, hi) + bias[c];
        if (cost < bestCost) {
            bestCost = cost;
            best = candidates[c];
        }
    }
    // "None" (head-locked HUD and text) only where it matches both frames almost exactly over the
    // whole block and clearly better than the best motion. Text or a logo moving with the scene
    // matches itself where its two positions overlap: with "none" on equal terms those pixels
    // stayed behind while the ones around moved on - teeth pointing the way of a head turn, the
    // longer the faster (2026-12-14).
    const float stillCost = BlockCost(q, float2(0, 0), lo, hi);
    if (stillCost < 0.01 && stillCost + 0.02 < bestCost) {
        best = float2(0, 0);
    }
    return best;
}

// Over three points around a pixel (pass 2).
float PixelCost(float2 q, float2 m, float lo, float hi) {
    return (CostAt(q, m, lo, hi) + CostAt(q + float2(1, 1), m, lo, hi) + CostAt(q - float2(1, 1), m, lo, hi)) / 3.0;
}

// The picture for motion m at q, sharp (Catmull-Rom) everywhere: switched per pixel by an edge
// test, letters were sharp and soft in turns, splinters inside and between them (2026-12-14).
float3 Final(float2 q, float2 m, float lo, float hi) {
    const float2 pn = Interpolate != 0 ? q - (1.0 - T) * m : q + T * m;
    const float3 newer = CatmullRom(Newer, pn, lo, hi);
    if (Interpolate == 0) {
        return newer;
    }
    const float2 po = q + T * m;
    const float3 older = CatmullRom(Older, po, lo, hi);
    // The older frame only as far as it lies exactly on the newer one (over three points, not one,
    // and early): half a pixel off at the edge of a letter, a mix of both frames next to the newer
    // alone gave splinters. Elsewhere the newer alone: no double images.
    const float apart = PixelCost(q, m, lo, hi);
    return lerp(lerp(older, newer, T), newer, smoothstep(0.02, 0.08, apart));
}

// Single pass, for the Direct3D 11 fallback: the smooth flow against the head rotation per pixel.
float3 Synthesize(float2 q) {
    const float eye = FrameSize.x * 0.5;
    const float lo = q.x < eye ? 0.0 : eye;
    const float hi = lo + eye;
    const float2 d = FlowAt(q);
    const float2 camera = CameraAt(q);
    const float2 m = HaveRotation != 0 && CostAt(q, camera, lo, hi) + 0.002 < CostAt(q, d, lo, hi) ? camera : d;
    return Final(q, m, lo, hi);
}
)";
const char kPsMain[] = R"(
float4 main(float4 position : SV_Position) : SV_Target {
    return float4(Synthesize(position.xy), 1.0);
}
)";
const char kCsChoose[] = R"(
RWTexture2D<float4> Out : register(u0);
RWTexture2D<float4> Choice : register(u1);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    Choice.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const float2 q = float2(id.xy) * 4.0 + 2.0;
    const float eye = FrameSize.x * 0.5;
    const float lo = q.x < eye ? 0.0 : eye;
    Choice[id.xy] = float4(BlockChoice(q, lo, lo + eye), 0, 0);
}
)";
// Per pixel: its own block's motion or one of the four neighbouring blocks' (the one that explains
// the two frames best at this pixel: edges between blocks stay sharp), then the picture.
// The headset's method (Shaders.metal frameInterpolationSelectedFill, mode 6, its default: the
// streamer's choice, fill of covered areas), on the field and the choice PyroWaveMotion makes for it:
// per 8x8 block the newer frame moved back along the field (0), along the head rotation alone (1) or
// not at all (2); where the field's point does not settle (the newer frame covers what the in-between
// shows), the older frame along the background's motion. The headset leaves the head rotation to its
// reprojection (its in-betweens show the newer frame's pose); these carry their own display's pose,
// so the rotation is part of every motion here. Catmull-Rom reads as the other path.
const char kCsClient[] = R"(
Texture2D<float4> Older : register(t0);
Texture2D<float4> Newer : register(t1);
Texture2D<float4> Field : register(t2);
Texture2D<uint> Choice : register(t3);
RWTexture2D<float4> Out : register(u0);
SamplerState Linear : register(s0);
cbuffer C : register(b0) {
    float2 FrameSize;
    float CellPixels;
    int CellsPerEye;
    int GridRows;
    int Iterations;
    float A;      // how far back from the newer frame (1 - t), for the scene's motion
    int Block;
    float ARot;   // the same for the head rotation: from the poses (the display's pose is not
                  // the time's share of the way: 38-72 % at the middle in the test picture
                  // recording, text 10 px off and wobbling, 2026-12-14)
    int View;     // 0 the display's own view; 1 the older frame's, 2 the newer frame's (the headset
                  // reprojects it from that frame's pose)
};
float4 FieldAt(float2 p, int eye) {
    const float eyeWidth = FrameSize.x * 0.5;
    const float2 grid = float2(2 * CellsPerEye, GridRows);
    const float gx = clamp((p.x - eye * eyeWidth) / CellPixels, 0.5, CellsPerEye - 0.5) + eye * CellsPerEye;
    const float gy = clamp(p.y / CellPixels, 0.5, grid.y - 0.5);
    return Field.SampleLevel(Linear, float2(gx, gy) / grid, 0);
}
float3 Read(Texture2D<float4> tex, float2 p, float lo, float hi) {
    p = float2(clamp(p.x, lo + 0.5, hi - 0.5), clamp(p.y, 0.5, FrameSize.y - 0.5));
    return tex.SampleLevel(Linear, p / FrameSize, 0).rgb;
}
float3 CatmullRom(Texture2D<float4> tex, float2 p, float lo, float hi) {
    const float2 texPos1 = floor(p - 0.5) + 0.5;
    const float2 f = p - texPos1;
    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    const float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    const float2 w3 = f * f * (-0.5 + 0.5 * f);
    const float2 w12 = w1 + w2;
    const float2 p12 = texPos1 + w2 / w12;
    const float2 p0 = texPos1 - 1.0;
    const float2 p3 = texPos1 + 2.0;
    const float xs[3] = { p0.x, p12.x, p3.x };
    const float ys[3] = { p0.y, p12.y, p3.y };
    const float wx[3] = { w0.x, w12.x, w3.x };
    const float wy[3] = { w0.y, w12.y, w3.y };
    float3 sum = 0;
    [unroll] for (int j = 0; j < 3; j++) {
        [unroll] for (int i = 0; i < 3; i++) {
            const float2 s = float2(clamp(xs[i], lo + 0.5, hi - 0.5), clamp(ys[j], 0.5, FrameSize.y - 0.5));
            sum += tex.SampleLevel(Linear, s / FrameSize, 0).rgb * (wx[i] * wy[j]);
        }
    }
    return saturate(sum);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)FrameSize.x || id.y >= (uint)FrameSize.y) return;
    const float2 y = float2(id.xy) + 0.5;
    const float eyeWidth = FrameSize.x * 0.5;
    const int eye = y.x >= eyeWidth ? 1 : 0;
    const float lo = eye * eyeWidth, hi = lo + eyeWidth;
    uint cw, ch;
    Choice.GetDimensions(cw, ch);
    const uint2 cell = min(uint2(y / Block), uint2(cw - 1, ch - 1));
    uint chosen = Choice.Load(int3(cell, 0));
    if (chosen >= 3) chosen = 0;
    if (View == 1) {
        // In the older frame's view, what stands still there (head rotation only, or fixed to the
        // view: choices 1 and 2, and the field where it has no scene motion) is the older frame's
        // own pixel, untouched: the headset's reprojection moves it as exactly as the game's
        // frames (resampling the newer frame along the head rotation put text blocks far off when
        // a block's choice was wrong, 2026-12-15). Only scene motion is moved: from the older frame
        // forward (t under one half) or the newer frame back.
        const float t = 1.0 - A;
        float3 c = CatmullRom(Older, y, lo, hi);
        if (chosen == 0) {
            float2 x = y;
            for (int i = 0; i < Iterations; i++) {
                const float4 f = FieldAt(x, eye);
                x = y + A * f.rg + f.ba;
            }
            const float4 fp = FieldAt(x, eye);
            if (dot(fp.rg, fp.rg) > 0.25) {
                // (A per-pixel test of standing still against the motion was tried offline on the
                // test picture, 2026-12-15: fewer wrong pixels, but checkerboards became a mosaic.)
                c = t < 0.5 ? CatmullRom(Older, y - t * fp.rg, lo, hi) : CatmullRom(Newer, x, lo, hi);
            }
            // Where the moved content does not settle (a moving edge uncovers what the older frame
            // hid): the newer frame along the background's motion.
            const float off = length(x - A * fp.rg - fp.ba - y);
            if (off > 1.5) {
                const float4 fy = FieldAt(y, eye);
                const float2 background = dot(fy.rg, fy.rg) <= dot(fp.rg, fp.rg) ? fy.rg : fp.rg;
                c = lerp(c, CatmullRom(Newer, y + fy.ba + A * background, lo, hi), saturate((off - 1.5) / 3.0));
            }
        }
        Out[id.xy] = float4(c, 1.0);
        return;
    }
    float2 x = y;
    if (chosen == 0) {
        // Where the content seen at y is in the newer frame: y = x - A * (scene + rotation)(x).
        for (int i = 0; i < Iterations; i++) {
            const float4 f = FieldAt(x, eye);
            x = y + A * f.rg + ARot * f.ba;
        }
    } else if (chosen == 1) {
        x = y + ARot * FieldAt(y, eye).ba;
    } else if (View == 2) {
        // Fixed to the view (HUD) in the newer frame's view: against the head rotation the
        // headset's reprojection adds from the newer frame's pose to the display's, as the
        // headset's own interpolation does (frameInterpolationSelectedCoord, choice 2).
        x = y - A * FieldAt(y, eye).ba;
    }
    float3 c = CatmullRom(Newer, x, lo, hi);
    if (chosen == 0) {
        const float4 fp = FieldAt(x, eye);
        const float off = length(x - A * fp.rg - ARot * fp.ba - y);
        if (off > 1.5) {
            const float4 fy = FieldAt(y, eye);
            const float2 background = dot(fy.rg, fy.rg) <= dot(fp.rg, fp.rg) ? fy.rg : fp.rg;
            const float2 xPrev = y + A * background + ARot * fy.ba - background - fy.ba;
            c = lerp(c, CatmullRom(Older, xPrev, lo, hi), saturate((off - 1.5) / 3.0));
        }
    }
    Out[id.xy] = float4(c, 1.0);
}
)";

const char kCsSynthesize[] = R"(
RWTexture2D<float4> Out : register(u0);
RWTexture2D<float4> Choice : register(u1);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= uint(FrameSize.x) || id.y >= uint(FrameSize.y)) return;
    const float2 q = float2(id.xy) + 0.5;
    const float eye = FrameSize.x * 0.5;
    const float lo = q.x < eye ? 0.0 : eye;
    const float hi = lo + eye;
    uint w, h;
    Choice.GetDimensions(w, h);
    const int2 b = int2(id.xy) / 4;
    const int2 offsets[5] = { int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    // A neighbour's motion only where it is clearly better here (over three points: one point
    // alone flips from pixel to pixel along edges), and never "none" from a neighbour.
    float2 best = Choice[b].xy;
    float bestCost = PixelCost(q, best, lo, hi);
    [unroll] for (int k = 1; k < 5; k++) {
        const int2 n = clamp(b + offsets[k], int2(0, 0), int2(w, h) - 1);
        const float2 m = Choice[n].xy;
        if (all(m == float2(0, 0))) continue;
        // (a clear margin: thin letter strokes torn between two blocks' motions were splinters)
        const float cost = PixelCost(q, m, lo, hi) + 0.03;
        if (cost < bestCost) {
            bestCost = cost;
            best = m;
        }
    }
    Out[id.xy] = float4(Final(q, best, lo, hi), 1.0);
}
)";

struct Constants {
    float frameSize[2];
    float flowSize[2];
    float flowPixels;
    float grayScale;
    float t;
    uint32_t interpolate;
    float rotationSize[2];
    float cellPixels;
    uint32_t haveRotation;
};

} // namespace

bool ServerFrameGen::Initialize(ID3D11Device5* device, ID3D11Texture2D* frame, ID3D11Fence* fence) {
    m_device = device;
    D3D11_TEXTURE2D_DESC fd;
    frame->GetDesc(&fd);
    m_width = fd.Width;
    m_height = fd.Height;
    D3D11_TEXTURE2D_DESC hd = {};
    hd.Width = fd.Width;
    hd.Height = fd.Height;
    hd.MipLevels = 1;
    hd.ArraySize = 1;
    hd.Format = fd.Format;
    hd.SampleDesc.Count = 1;
    hd.Usage = D3D11_USAGE_DEFAULT;
    hd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    // Shared: the fast path reads them on Direct3D 12.
    hd.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    for (int i = 0; i < kSlots; ++i) {
        if (FAILED(device->CreateTexture2D(&hd, nullptr, &m_history[i]))
            || FAILED(device->CreateShaderResourceView(m_history[i].Get(), nullptr, &m_historyView[i]))) {
            Warn("Server frame interpolation: no history textures (%ux%u)\n", fd.Width, fd.Height);
            return false;
        }
    }
    if (FAILED(device->CreateDeferredContext(0, &m_deferred))) {
        Warn("Server frame interpolation: no deferred context\n");
        return false;
    }
    using CompileFn = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**
    );
    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = compiler ? reinterpret_cast<CompileFn>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    bool ok = compile != nullptr;
    const std::string psSource = std::string(kCore) + kPsMain;
    if (ok) {
        ComPtr<ID3DBlob> vs, ps, errors;
        ok = SUCCEEDED(compile(kVs, sizeof(kVs) - 1, "SfgVs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, &errors))
            && SUCCEEDED(compile(psSource.data(), psSource.size(), "SfgPs", nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, &errors))
            && SUCCEEDED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &m_vs))
            && SUCCEEDED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &m_ps));
        if (!ok && errors) {
            Warn("Server frame interpolation: shader: %s\n", (const char*)errors->GetBufferPointer());
        }
    }
    if (compiler) {
        FreeLibrary(compiler);
    }
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_BUFFER_DESC bd = { sizeof(Constants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER };
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    ok = ok && SUCCEEDED(device->CreateSamplerState(&sd, &m_sampler)) && SUCCEEDED(device->CreateBuffer(&bd, nullptr, &m_constants))
        && SUCCEEDED(device->CreateRasterizerState(&rd, &m_rasterizer));
    if (!ok) {
        Warn("Server frame interpolation: shaders or states failed\n");
        return false;
    }
    m_fast = InitializeFast(device, frame, fence);
    Info(
        "Server frame interpolation: frames in between made here (%ux%u), %s\n", fd.Width, fd.Height,
        m_fast ? "on a Direct3D 12 queue of high priority" : "on the stream frame's Direct3D 11 context"
    );
    return true;
}

int ServerFrameGen::Capture(ID3D11DeviceContext* context, ID3D11Texture2D* frame) {
    const int slot = m_count == 0 ? 0 : (m_newest + 1) % kSlots;
    context->CopyResource(m_history[slot].Get(), frame);
    m_newest = slot;
    m_count = m_count < kSlots ? m_count + 1 : kSlots;
    m_sequence[slot] = ++m_captured;
    m_flowOk[slot] = false;
    m_rotationOk[slot] = false;
    m_fieldOk[slot] = false;
    return slot;
}

void ServerFrameGen::CopyNewest(ID3D11DeviceContext* context, ID3D11Texture2D* target, int slot) {
    if (m_count > 0) {
        context->CopyResource(target, m_history[slot >= 0 && slot < kSlots ? slot : m_newest].Get());
    }
}

bool ServerFrameGen::Make(
    ID3D11DeviceContext* context, ID3D11Texture2D* target, PyroWaveMotion* motion, bool interpolate, float t
) {
#ifdef ALVR_PYROWAVE
    if (m_count < 2 || !motion || !motion->LastFlowUsable() || !motion->FlowView()) {
        return false;
    }
    if (m_targetTexture.Get() != target) {
        m_targetView.Reset();
        m_targetTexture = target;
        if (FAILED(m_device->CreateRenderTargetView(target, nullptr, &m_targetView))) {
            return false;
        }
    }
    ID3D11ShaderResourceView* flow = motion->FlowView();
    ComPtr<ID3D11Resource> flowResource;
    flow->GetResource(&flowResource);
    ComPtr<ID3D11Texture2D> flowTexture;
    D3D11_TEXTURE2D_DESC flowDesc = {};
    if (FAILED(flowResource.As(&flowTexture))) {
        return false;
    }
    flowTexture->GetDesc(&flowDesc);

    Constants c = {};
    c.frameSize[0] = (float)m_width;
    c.frameSize[1] = (float)m_height;
    c.flowSize[0] = (float)flowDesc.Width;
    c.flowSize[1] = (float)flowDesc.Height;
    c.flowPixels = (float)motion->FlowFramePixels();
    c.grayScale = (float)motion->FlowScale();
    c.t = t;
    c.interpolate = interpolate ? 1u : 0u;
    ID3D11ShaderResourceView* rotation = motion->RotationView();
    if (rotation) {
        ComPtr<ID3D11Resource> rotationResource;
        rotation->GetResource(&rotationResource);
        ComPtr<ID3D11Texture2D> rotationTexture;
        D3D11_TEXTURE2D_DESC rd = {};
        if (SUCCEEDED(rotationResource.As(&rotationTexture))) {
            rotationTexture->GetDesc(&rd);
            c.rotationSize[0] = (float)rd.Width;
            c.rotationSize[1] = (float)rd.Height;
            c.cellPixels = (float)motion->CellPixels();
            c.haveRotation = rd.Width > 0 && c.cellPixels > 0 ? 1u : 0u;
        }
    }
    if (!c.haveRotation) {
        rotation = nullptr;
    }

    ID3D11DeviceContext* d = m_deferred.Get();
    d->UpdateSubresource(m_constants.Get(), 0, nullptr, &c, 0, 0);
    ID3D11RenderTargetView* rtv = m_targetView.Get();
    d->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)m_width, (float)m_height, 0.0f, 1.0f };
    d->RSSetViewports(1, &vp);
    d->RSSetState(m_rasterizer.Get());
    d->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d->VSSetShader(m_vs.Get(), nullptr, 0);
    d->PSSetShader(m_ps.Get(), nullptr, 0);
    ID3D11ShaderResourceView* srvs[4] = { m_historyView[(m_newest + kSlots - 1) % kSlots].Get(), m_historyView[m_newest].Get(), flow, rotation };
    d->PSSetShaderResources(0, 4, srvs);
    ID3D11SamplerState* sampler = m_sampler.Get();
    d->PSSetSamplers(0, 1, &sampler);
    ID3D11Buffer* cb = m_constants.Get();
    d->PSSetConstantBuffers(0, 1, &cb);
    d->Draw(3, 0);
    ComPtr<ID3D11CommandList> list;
    if (FAILED(d->FinishCommandList(FALSE, &list))) {
        return false;
    }
    // One call on the immediate context, its state restored after.
    context->ExecuteCommandList(list.Get(), TRUE);
    return true;
#else
    (void)context; (void)target; (void)motion; (void)interpolate; (void)t;
    return false;
#endif
}

// ---------------------------------------------------------------------------------------------
// Fast path: Direct3D 12, queue priority high
// ---------------------------------------------------------------------------------------------

struct ServerFrameGen::D3D12Path {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    static constexpr int kRing = 8;
    HANDLE event = nullptr;
    ~D3D12Path() {
        if (event) CloseHandle(event);
    }
    ComPtr<ID3D12CommandAllocator> allocator[kRing];
    uint64_t allocatorValue[kRing] = {};
    int ring = 0;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence; // the encoder's
    ComPtr<ID3D12Resource> history[ServerFrameGen::kSlots], target, out, flow[ServerFrameGen::kSlots],
        rotation[ServerFrameGen::kSlots], noRotation;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT descriptorSize = 0;
    bool descriptorsMade[ServerFrameGen::kSlots] = {};
    ComPtr<ID3D12RootSignature> rootSignature;
    ComPtr<ID3D12PipelineState> pipeline, pipelineChoose;
    ComPtr<ID3D12Resource> choice; // the block choice (a motion per 4x4 pixels)
    UINT choiceWidth = 0, choiceHeight = 0;
    // The headset's method (kCsClient): its own root signature (8 constants; t0 older, t1 newer,
    // t2 field, t3 choice, u0 out) and descriptor sets per newer slot and choice.
    ComPtr<ID3D12RootSignature> rootClient;
    ComPtr<ID3D12PipelineState> pipelineClient;
    ComPtr<ID3D12DescriptorHeap> heapClient;
    ComPtr<ID3D12Resource> field[ServerFrameGen::kSlots], choiceIn[ServerFrameGen::kSlots][2];
    bool clientMade[ServerFrameGen::kSlots][2] = {};
    ComPtr<ID3D12QueryHeap> timestamps;
    ComPtr<ID3D12Resource> timestampReadback;
    bool timestampPending[kRing] = {};
    double ticksPerMs = 0, gpuMsSum = 0, gpuMsMax = 0;
    int gpuCount = 0;
    DXGI_FORMAT targetFormat = DXGI_FORMAT_UNKNOWN;
};

ServerFrameGen::~ServerFrameGen() { delete m_d12; }

namespace {
template <class T> ComPtr<T> OpenShared(ID3D12Device* device, ID3D11Texture2D* texture) {
    ComPtr<IDXGIResource1> dxgi;
    HANDLE handle = nullptr;
    ComPtr<T> out;
    if (SUCCEEDED(texture->QueryInterface(IID_PPV_ARGS(&dxgi)))
        && SUCCEEDED(dxgi->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle))) {
        device->OpenSharedHandle(handle, IID_PPV_ARGS(&out));
        CloseHandle(handle);
    }
    return out;
}
} // namespace

bool ServerFrameGen::InitializeFast(ID3D11Device5* device, ID3D11Texture2D* frame, ID3D11Fence* fence) {
    auto d = std::make_unique<D3D12Path>();
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter))) {
        return false;
    }
    HMODULE d3d12 = LoadLibraryW(L"d3d12.dll");
    auto createDevice = d3d12 ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
    auto serialize = d3d12 ? reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
    if (!createDevice || !serialize || FAILED(createDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d->device)))) {
        Warn("Server frame interpolation: no Direct3D 12 device, frames made on Direct3D 11\n");
        return false;
    }
    ID3D12Device* dev = d->device.Get();
    D3D11_TEXTURE2D_DESC fd;
    frame->GetDesc(&fd);
    d->targetFormat = fd.Format;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support = { fd.Format };
    if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)))
        || !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) {
        Warn("Server frame interpolation: Direct3D 12 cannot write format %d, frames made on Direct3D 11\n", (int)fd.Format);
        return false;
    }
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&d->queue)))) {
        return false;
    }
    for (auto& a : d->allocator) {
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) {
            return false;
        }
    }
    if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, d->allocator[0].Get(), nullptr, IID_PPV_ARGS(&d->list)))) {
        return false;
    }
    d->list->Close();
    d->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    // The encoder's fence and texture, the history
    HANDLE fenceHandle = nullptr;
    if (FAILED(fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fenceHandle))) {
        return false;
    }
    const bool fenceOk = SUCCEEDED(dev->OpenSharedHandle(fenceHandle, IID_PPV_ARGS(&d->fence)));
    CloseHandle(fenceHandle);
    d->target = OpenShared<ID3D12Resource>(dev, frame);
    bool historyOk = true;
    for (int i = 0; i < kSlots; ++i) {
        d->history[i] = OpenShared<ID3D12Resource>(dev, m_history[i].Get());
        historyOk = historyOk && d->history[i];
    }
    if (!fenceOk || !d->target || !historyOk) {
        Warn("Server frame interpolation: the textures or the fence cannot be shared with Direct3D 12\n");
        return false;
    }
    // Output (the encoder's texture has no unordered access: written here, then copied over)
    D3D12_HEAP_PROPERTIES heapProps = { D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = fd.Width;
    rd.Height = fd.Height;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = fd.Format;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_RESOURCE_DESC zd = rd;
    zd.Width = 1;
    zd.Height = 1;
    zd.Format = DXGI_FORMAT_R32G32_FLOAT;
    zd.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (FAILED(dev->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&d->out)))
        || FAILED(dev->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &zd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&d->noRotation)))) {
        return false;
    }
    // The block choice
    d->choiceWidth = (fd.Width + 3) / 4;
    d->choiceHeight = (fd.Height + 3) / 4;
    D3D12_RESOURCE_DESC cd = rd;
    cd.Width = d->choiceWidth;
    cd.Height = d->choiceHeight;
    cd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    if (FAILED(dev->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&d->choice)))) {
        return false;
    }
    // GPU time per frame in between
    D3D12_QUERY_HEAP_DESC qh = { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2 * D3D12Path::kRing };
    D3D12_HEAP_PROPERTIES readbackProps = { D3D12_HEAP_TYPE_READBACK };
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 16 * D3D12Path::kRing;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    UINT64 frequency = 0;
    if (SUCCEEDED(dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&d->timestamps)))
        && SUCCEEDED(dev->CreateCommittedResource(&readbackProps, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&d->timestampReadback)))
        && SUCCEEDED(d->queue->GetTimestampFrequency(&frequency)) && frequency) {
        d->ticksPerMs = frequency / 1000.0;
    } else {
        d->timestamps.Reset();
    }
    // One descriptor set per history slot as the newer: t0 older, t1 newer, t2 flow, t3 rotation,
    // u0 out, u1 block choice
    D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 6 * kSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&d->heap)))) {
        return false;
    }
    d->descriptorSize = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    // Root signature: 12 constants (b0), the table, a linear clamp sampler (s0)
    D3D12_DESCRIPTOR_RANGE ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 4;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 2;
    ranges[1].OffsetInDescriptorsFromTableStart = 4;
    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 12;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 2;
    params[1].DescriptorTable.pDescriptorRanges = ranges;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_STATIC_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rs = { 2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ComPtr<ID3DBlob> rsBlob, rsErrors;
    if (FAILED(serialize(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErrors))
        || FAILED(dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&d->rootSignature)))) {
        return false;
    }
    using CompileFn = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**
    );
    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = compiler ? reinterpret_cast<CompileFn>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    bool ok = false;
    if (compile) {
        auto build = [&](const char* mainSource, const char* name, ComPtr<ID3D12PipelineState>& pso) {
            const std::string source = std::string(kCore) + mainSource;
            ComPtr<ID3DBlob> cs, errors;
            bool built = false;
            if (SUCCEEDED(compile(source.data(), source.size(), name, nullptr, nullptr, "main", "cs_5_0", 0, 0, &cs, &errors))) {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
                pd.pRootSignature = d->rootSignature.Get();
                pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
                built = SUCCEEDED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)));
            } else if (errors) {
                Warn("Server frame interpolation: compute shader %s: %s\n", name, (const char*)errors->GetBufferPointer());
            }
            return built;
        };
        ok = build(kCsChoose, "SfgChoose", d->pipelineChoose) && build(kCsSynthesize, "SfgSynthesize", d->pipeline);
        // The headset's method; without it the in-betweens stay on the path above.
        D3D12_DESCRIPTOR_RANGE cranges[2] = {};
        cranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        cranges[0].NumDescriptors = 4;
        cranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        cranges[1].NumDescriptors = 1;
        cranges[1].OffsetInDescriptorsFromTableStart = 4;
        D3D12_ROOT_PARAMETER cparams[2] = {};
        cparams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        cparams[0].Constants.Num32BitValues = 10;
        cparams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        cparams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        cparams[1].DescriptorTable.NumDescriptorRanges = 2;
        cparams[1].DescriptorTable.pDescriptorRanges = cranges;
        cparams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC crs = { 2, cparams, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        D3D12_DESCRIPTOR_HEAP_DESC chd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 5 * 2 * kSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
        ComPtr<ID3DBlob> crsBlob, crsErrors, ccs, cerrors;
        if (ok && SUCCEEDED(serialize(&crs, D3D_ROOT_SIGNATURE_VERSION_1, &crsBlob, &crsErrors))
            && SUCCEEDED(dev->CreateRootSignature(0, crsBlob->GetBufferPointer(), crsBlob->GetBufferSize(), IID_PPV_ARGS(&d->rootClient)))
            && SUCCEEDED(dev->CreateDescriptorHeap(&chd, IID_PPV_ARGS(&d->heapClient)))) {
            if (SUCCEEDED(compile(kCsClient, sizeof(kCsClient) - 1, "SfgClient", nullptr, nullptr, "main", "cs_5_0", 0, 0, &ccs, &cerrors))) {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
                pd.pRootSignature = d->rootClient.Get();
                pd.CS = { ccs->GetBufferPointer(), ccs->GetBufferSize() };
                if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&d->pipelineClient)))) {
                    d->pipelineClient.Reset();
                }
            } else if (cerrors) {
                Warn("Server frame interpolation: compute shader SfgClient: %s\n", (const char*)cerrors->GetBufferPointer());
            }
        }
        Info("Server frame interpolation: the headset's method (field and choice) %s\n",
             d->pipelineClient ? "ready" : "NOT available, the optical flow path instead");
    }
    if (compiler) {
        FreeLibrary(compiler);
    }
    if (!ok) {
        return false;
    }
    m_d12 = d.release();
    return true;
}

void ServerFrameGen::CaptureFlow(ID3D11DeviceContext* context, PyroWaveMotion* motion, bool field, int fieldSlot, bool flow) {
#ifdef ALVR_PYROWAVE
    if (!m_fast || m_count == 0 || !motion) {
        return;
    }
    const int slot = m_newest;
    auto copyTexture = [&](ID3D11Texture2D* source, ComPtr<ID3D11Texture2D>& copy, ComPtr<ID3D12Resource>& opened) {
        if (!source) {
            return false;
        }
        D3D11_TEXTURE2D_DESC sd;
        source->GetDesc(&sd);
        if (copy) {
            D3D11_TEXTURE2D_DESC cd;
            copy->GetDesc(&cd);
            if (cd.Width != sd.Width || cd.Height != sd.Height || cd.Format != sd.Format) {
                copy.Reset();
                opened.Reset();
            }
        }
        if (!copy) {
            D3D11_TEXTURE2D_DESC cd = sd;
            cd.Usage = D3D11_USAGE_DEFAULT;
            cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            cd.CPUAccessFlags = 0;
            cd.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
            cd.MipLevels = 1;
            cd.ArraySize = 1;
            if (FAILED(m_device->CreateTexture2D(&cd, nullptr, &copy))) {
                return false;
            }
            opened = OpenShared<ID3D12Resource>(m_d12->device.Get(), copy.Get());
            for (bool& made : m_d12->descriptorsMade) {
                made = false;
            }
            for (auto& slotMade : m_d12->clientMade) {
                slotMade[0] = slotMade[1] = false;
            }
            if (!opened) {
                copy.Reset();
                return false;
            }
        }
        context->CopyResource(copy.Get(), source);
        return true;
    };
    auto copyShared = [&](ID3D11ShaderResourceView* view, ComPtr<ID3D11Texture2D>& copy, ComPtr<ID3D12Resource>& opened) {
        if (!view) {
            return false;
        }
        ComPtr<ID3D11Resource> resource;
        view->GetResource(&resource);
        ComPtr<ID3D11Texture2D> source;
        if (FAILED(resource.As(&source))) {
            return false;
        }
        return copyTexture(source.Get(), copy, opened);
    };
    if (flow) {
        m_flowOk[slot] = motion->LastFlowUsable() && copyShared(motion->FlowView(), m_flowCopy[slot], m_d12->flow[slot]);
        m_rotationOk[slot] = copyShared(motion->RotationView(), m_rotationCopy[slot], m_d12->rotation[slot]);
        m_flowPixels = (float)motion->FlowFramePixels();
        m_grayScale = (float)motion->FlowScale();
        m_cellPixels = (float)motion->CellPixels();
        m_fieldOk[slot] = false;
        m_choices[slot] = 0;
    }
    const int fs = fieldSlot >= 0 && fieldSlot < kSlots ? fieldSlot : slot;
    if (field && m_d12->pipelineClient && copyTexture(motion->FieldTexture(), m_fieldCopy[fs], m_d12->field[fs])) {
        int choices = 0;
        for (int n = 0; n < 2 && n < motion->ChoiceCount(); ++n) {
            if (copyTexture(motion->ChoiceTexture(n), m_choiceCopy[fs][n], m_d12->choiceIn[fs][n])) {
                choices = n + 1;
            } else {
                break;
            }
        }
        m_choices[fs] = choices;
        m_fieldOk[fs] = choices > 0;
        m_cellsPerEye[fs] = motion->CellsPerEye();
        m_gridRows[fs] = motion->GridRows();
        m_fieldCellPixels[fs] = (float)motion->CellPixels();
        m_choiceBlock[fs] = PyroWaveMotion::ChoiceBlock();
    }
#else
    (void)context; (void)motion; (void)field; (void)fieldSlot; (void)flow;
#endif
}

bool ServerFrameGen::FieldReady(int newerSlot) const {
    if (!m_fast || !m_d12 || !m_d12->pipelineClient) {
        return false;
    }
    const int newer = newerSlot >= 0 && newerSlot < kSlots ? newerSlot : m_newest, older = (newer + kSlots - 1) % kSlots;
    return m_count > 1 && m_sequence[newer] == m_sequence[older] + 1 && m_fieldOk[newer] && m_d12->field[newer];
}

int ServerFrameGen::MakeFast(bool generated, bool interpolate, float t, uint64_t waitValue, uint64_t signalValue, int newerSlot,
                             float rotationT) {
    D3D12Path& d = *m_d12;
    const int slot = d.ring;
    d.ring = (d.ring + 1) % D3D12Path::kRing;
    // The list of this slot is 8 frames old and normally long done; if not, it is waited for (up to
    // 50 ms). Until 2026-12-13 the frame then went without work and the encoder sent whatever the
    // texture held: a wrong frame flashed up now and then.
    if (d.fence->GetCompletedValue() < d.allocatorValue[slot] && d.event
        && SUCCEEDED(d.fence->SetEventOnCompletion(d.allocatorValue[slot], d.event))) {
        WaitForSingleObject(d.event, 50);
    }
    bool made = false;
    bool madeClient = false;
    bool recorded = false;
    if (d.timestampPending[slot] && d.fence->GetCompletedValue() >= d.allocatorValue[slot]) {
        d.timestampPending[slot] = false;
        uint64_t* ticks = nullptr;
        D3D12_RANGE range = { (SIZE_T)slot * 16, (SIZE_T)slot * 16 + 16 };
        if (SUCCEEDED(d.timestampReadback->Map(0, &range, (void**)&ticks))) {
            const double ms = (ticks[slot * 2 + 1] - ticks[slot * 2]) / d.ticksPerMs;
            D3D12_RANGE none = {};
            d.timestampReadback->Unmap(0, &none);
            if (ms >= 0 && ms < 1000) {
                d.gpuMsSum += ms;
                d.gpuMsMax = std::max(d.gpuMsMax, ms);
                ++d.gpuCount;
            }
        }
    }
    if (m_count > 0 && d.fence->GetCompletedValue() >= d.allocatorValue[slot]
        && SUCCEEDED(d.allocator[slot]->Reset()) && SUCCEEDED(d.list->Reset(d.allocator[slot].Get(), nullptr))) {
        recorded = true;
        ID3D12GraphicsCommandList* l = d.list.Get();
        auto barrier = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
            D3D12_RESOURCE_BARRIER x = {};
            x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            x.Transition.pResource = r;
            x.Transition.StateBefore = a;
            x.Transition.StateAfter = b;
            x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            l->ResourceBarrier(1, &x);
        };
        const int newer = newerSlot >= 0 && newerSlot < kSlots ? newerSlot : m_newest, older = (newer + kSlots - 1) % kSlots;
        const bool pair = m_count > 1 && m_sequence[newer] == m_sequence[older] + 1;
        const bool client = generated && interpolate && pair && m_fieldOk[newer] && d.pipelineClient && d.field[newer];
        const bool motion = !client && generated && pair && m_flowOk[newer] && d.flow[newer];
        if (client) {
            // The headset's method on its field and choice (kCsClient).
            const float a = 1.0f - t;
            const int n = m_choices[newer] == 2 && a < 0.5f ? 1 : 0;
            const int set = newer * 2 + n;
            if (!d.clientMade[newer][n]) {
                D3D12_CPU_DESCRIPTOR_HANDLE h = d.heapClient->GetCPUDescriptorHandleForHeapStart();
                h.ptr += SIZE_T(set) * 5 * d.descriptorSize;
                ID3D12Resource* srvs[4] = { d.history[older].Get(), d.history[newer].Get(), d.field[newer].Get(), d.choiceIn[newer][n].Get() };
                for (ID3D12Resource* r : srvs) {
                    d.device->CreateShaderResourceView(r, nullptr, h);
                    h.ptr += d.descriptorSize;
                }
                d.device->CreateUnorderedAccessView(d.out.Get(), nullptr, nullptr, h);
                d.clientMade[newer][n] = true;
            }
            madeClient = true;
            struct {
                float frameSize[2], cellPixels;
                int32_t cellsPerEye, gridRows, iterations;
                float a;
                int32_t block;
                float aRot;
                int32_t olderView;
            } c = { { (float)m_width, (float)m_height }, m_fieldCellPixels[newer], m_cellsPerEye[newer], m_gridRows[newer], 3, a,
                    m_choiceBlock[newer],
                    rotationT == kOlderView ? 1.0f : rotationT == kNewerView ? 0.0f : rotationT >= 0.0f ? 1.0f - rotationT : a,
                    rotationT == kOlderView ? 1 : rotationT == kNewerView ? 2 : 0 };
            for (int i : { older, newer }) {
                barrier(d.history[i].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            if (d.timestamps) {
                l->EndQuery(d.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);
            }
            ID3D12DescriptorHeap* heaps[] = { d.heapClient.Get() };
            l->SetDescriptorHeaps(1, heaps);
            l->SetComputeRootSignature(d.rootClient.Get());
            l->SetComputeRoot32BitConstants(0, 10, &c, 0);
            D3D12_GPU_DESCRIPTOR_HANDLE table = d.heapClient->GetGPUDescriptorHandleForHeapStart();
            table.ptr += UINT64(set) * 5 * d.descriptorSize;
            l->SetComputeRootDescriptorTable(1, table);
            l->SetPipelineState(d.pipelineClient.Get());
            l->Dispatch((m_width + 7) / 8, (m_height + 7) / 8, 1);
            for (int i : { older, newer }) {
                barrier(d.history[i].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            }
            barrier(d.out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            barrier(d.target.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            l->CopyResource(d.target.Get(), d.out.Get());
            barrier(d.target.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            barrier(d.out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if (d.timestamps) {
                l->EndQuery(d.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
                l->ResolveQueryData(d.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, d.timestampReadback.Get(), slot * 16);
                d.timestampPending[slot] = true;
            }
            made = true;
        } else if (motion) {
            if (!d.descriptorsMade[newer]) {
                D3D12_CPU_DESCRIPTOR_HANDLE h = d.heap->GetCPUDescriptorHandleForHeapStart();
                h.ptr += SIZE_T(newer) * 6 * d.descriptorSize;
                ID3D12Resource* srvs[4] = { d.history[older].Get(), d.history[newer].Get(), d.flow[newer].Get(),
                                            m_rotationOk[newer] && d.rotation[newer] ? d.rotation[newer].Get() : d.noRotation.Get() };
                for (ID3D12Resource* r : srvs) {
                    d.device->CreateShaderResourceView(r, nullptr, h);
                    h.ptr += d.descriptorSize;
                }
                d.device->CreateUnorderedAccessView(d.out.Get(), nullptr, nullptr, h);
                h.ptr += d.descriptorSize;
                d.device->CreateUnorderedAccessView(d.choice.Get(), nullptr, nullptr, h);
                d.descriptorsMade[newer] = true;
            }
            D3D12_RESOURCE_DESC flowDesc = d.flow[newer]->GetDesc();
            D3D12_RESOURCE_DESC rotationDesc = (m_rotationOk[newer] && d.rotation[newer] ? d.rotation[newer] : d.noRotation)->GetDesc();
            struct {
                float frameSize[2], flowSize[2], flowPixels, grayScale, t;
                uint32_t interpolate;
                float rotationSize[2], cellPixels;
                uint32_t haveRotation;
            } c = { { (float)m_width, (float)m_height }, { (float)flowDesc.Width, (float)flowDesc.Height }, m_flowPixels, m_grayScale, t,
                    interpolate ? 1u : 0u, { (float)rotationDesc.Width, (float)rotationDesc.Height }, m_cellPixels,
                    m_rotationOk[newer] && d.rotation[newer] ? 1u : 0u };
            for (int i : { older, newer }) {
                barrier(d.history[i].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            if (d.timestamps) {
                l->EndQuery(d.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);
            }
            ID3D12DescriptorHeap* heaps[] = { d.heap.Get() };
            l->SetDescriptorHeaps(1, heaps);
            l->SetComputeRootSignature(d.rootSignature.Get());
            l->SetComputeRoot32BitConstants(0, 12, &c, 0);
            D3D12_GPU_DESCRIPTOR_HANDLE table = d.heap->GetGPUDescriptorHandleForHeapStart();
            table.ptr += UINT64(newer) * 6 * d.descriptorSize;
            l->SetComputeRootDescriptorTable(1, table);
            // Pass 1: a motion per 4x4 pixel block; pass 2: per pixel among its block and the four
            // around, then the picture.
            l->SetPipelineState(d.pipelineChoose.Get());
            l->Dispatch((d.choiceWidth + 7) / 8, (d.choiceHeight + 7) / 8, 1);
            D3D12_RESOURCE_BARRIER uav = {};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav.UAV.pResource = d.choice.Get();
            l->ResourceBarrier(1, &uav);
            l->SetPipelineState(d.pipeline.Get());
            l->Dispatch((m_width + 7) / 8, (m_height + 7) / 8, 1);
            for (int i : { older, newer }) {
                barrier(d.history[i].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            }
            barrier(d.out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            barrier(d.target.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            l->CopyResource(d.target.Get(), d.out.Get());
            barrier(d.target.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            barrier(d.out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if (d.timestamps) {
                l->EndQuery(d.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
                l->ResolveQueryData(d.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, d.timestampReadback.Get(), slot * 16);
                d.timestampPending[slot] = true;
            }
            made = true;
        } else {
            // The newest game frame as it is (a held frame going out, or no flow)
            barrier(d.history[newer].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            barrier(d.target.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            l->CopyResource(d.target.Get(), d.history[newer].Get());
            barrier(d.target.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            barrier(d.history[newer].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        recorded = SUCCEEDED(l->Close());
    }
    d.queue->Wait(d.fence.Get(), waitValue);
    if (recorded) {
        ID3D12CommandList* lists[] = { d.list.Get() };
        d.queue->ExecuteCommandLists(1, lists);
    }
    // Always: the encoder (or the next frame) waits for it.
    d.queue->Signal(d.fence.Get(), signalValue);
    d.allocatorValue[slot] = signalValue;
    return !recorded ? 0 : made ? (madeClient ? 3 : 2) : 1;
}

bool ServerFrameGen::TakeGpuTime(double& avgMs, double& maxMs, int& count) {
    if (!m_d12 || m_d12->gpuCount == 0) {
        return false;
    }
    avgMs = m_d12->gpuMsSum / m_d12->gpuCount;
    maxMs = m_d12->gpuMsMax;
    count = m_d12->gpuCount;
    m_d12->gpuMsSum = m_d12->gpuMsMax = 0;
    m_d12->gpuCount = 0;
    return true;
}
