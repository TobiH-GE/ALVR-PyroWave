#ifdef ALVR_PYROWAVE

#include "HudMask.h"

#include "alvr_server/Logger.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <d3dcompiler.h>
#include <intrin.h>

using Microsoft::WRL::ComPtr;

namespace {
// At least this share of the picture without HUD, else the channel is not taken for a HUD's.
const double kMinClear = 0.70;
// The mask is sent (empty too) while there was a HUD within this time.
const uint64_t kHudSeenMs = 5000;
// After this many frames whose channel held something else, only every kProbeEvery-th is looked at.
const int kUnusableFrames = 90;
const int kProbeEvery = 45;
// The motion search: +- kRange picture pixels beside the head rotation, in steps of one.
const int kRange = 6;
const int kShifts = (2 * kRange + 1) * (2 * kRange + 1);

uint64_t NowMs() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

typedef HRESULT(WINAPI* CompileFn)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
                                   ID3DBlob**, ID3DBlob**);

#define HUD_PARAMS                                                                                 \
    "cbuffer Params : register(b0) {\n"                                                            \
    "    int2 halfSize; int tilesPerEye; int tilesY;\n"                                            \
    "    float2 frameSize; float cellPixels; int haveMotion;\n"                                    \
    "    int eyeHalfWidth; int pad0; int pad1; int pad2;\n"                                        \
    "};\n"                                                                                         \
    "#define TILE 32\n" /* half resolution texels per tile */                                      \
    "#define RANGE 6\n"                                                                            \
    "#define SIDE 13\n"                                                                            \
    "#define SHIFTS 169\n"

// One group: 16x16 half resolution texels, one word per row. HUD (2): any of the four pixels lets
// less than 253.5/255 of the picture through; next to HUD (1): a HUD texel touches it, or 254.
// The neighbours of the other eye do not count.
const char kMask[] = HUD_PARAMS R"(
Texture2D<float4> frame : register(t0);
RWTexture2D<uint> words : register(u0);
RWTexture2D<unorm float> alphaOut : register(u1);
groupshared float lowest[18 * 18];
groupshared uint row[16];
[numthreads(18, 18, 1)]
void main(uint3 group : SV_GroupID, uint3 lid : SV_GroupThreadID) {
    const int2 p = int2(group.xy * 16) + int2(lid.xy) - 1;
    const int2 origin = int2(group.xy * 16);
    const int eye = origin.x >= eyeHalfWidth ? 1 : 0;
    float low = 1.0, sum = 4.0;
    if (p.x >= 0 && p.y >= 0 && p.x < halfSize.x && p.y < halfSize.y) {
        const int2 q = p * 2;
        const float a0 = frame[q].a, a1 = frame[q + int2(1, 0)].a, a2 = frame[q + int2(0, 1)].a, a3 = frame[q + int2(1, 1)].a;
        low = min(min(a0, a1), min(a2, a3));
        sum = a0 + a1 + a2 + a3;
    }
    lowest[lid.y * 18 + lid.x] = low;
    if (lid.y < 16 && lid.x == 0) row[lid.y] = 0;
    GroupMemoryBarrierWithGroupSync();
    const bool inside = lid.x >= 1 && lid.x <= 16 && lid.y >= 1 && lid.y <= 16 && p.x < halfSize.x && p.y < halfSize.y;
    if (inside) {
        alphaOut[p] = sum * 0.25;
        uint value = 0;
        if (low < 253.5 / 255.0) {
            value = 2;
        } else {
            float around = low < 254.5 / 255.0 ? 0.0 : 1.0;
            [unroll] for (int dy = -1; dy <= 1; dy++) {
                [unroll] for (int dx = -1; dx <= 1; dx++) {
                    const bool sameEye = (p.x + dx >= eyeHalfWidth) == (p.x >= eyeHalfWidth);
                    if (sameEye) around = min(around, lowest[(int(lid.y) + dy) * 18 + int(lid.x) + dx]);
                }
            }
            value = around < 253.5 / 255.0 ? 1 : 0;
        }
        InterlockedOr(row[lid.y - 1], value << (2 * (lid.x - 1)));
    }
    GroupMemoryBarrierWithGroupSync();
    if (lid.x == 0 && lid.y < 16 && origin.y + int(lid.y) < halfSize.y) {
        words[uint2(group.x, origin.y + lid.y)] = row[lid.y];
    }
}
)";

// Per tile the difference of the HUD's alpha here and in the frame before, there at the head
// rotation plus each shift; -1 in the first entry: no HUD in the tile.
const char kCost[] = HUD_PARAMS R"(
Texture2D<float> newer : register(t0);
Texture2D<float> older : register(t1);
Texture2D<float2> rotation : register(t2);
SamplerState linearClamp : register(s0);
RWStructuredBuffer<float> costs : register(u0);
groupshared uint hasHud;
groupshared float2 turn;
[numthreads(SHIFTS, 1, 1)]
void main(uint3 group : SV_GroupID, uint shift : SV_GroupIndex) {
    const int tile = int(group.y) * 2 * tilesPerEye + int(group.x);
    const int eye = int(group.x) >= tilesPerEye ? 1 : 0;
    const int2 base = int2(eye * eyeHalfWidth + (int(group.x) - eye * tilesPerEye) * TILE, int(group.y) * TILE);
    const int2 end = int2((eye + 1) * eyeHalfWidth, halfSize.y);
    if (shift == 0) hasHud = 0;
    if (shift == 0) {
        // The turn at the tile's centre; across 64 pixels it changes by a small part of a pixel.
        uint gw, gh;
        rotation.GetDimensions(gw, gh);
        const float2 c = (float2(base) + TILE * 0.5) * 2.0 / cellPixels;
        const float2 lo = float2(eye * (gw / 2) + 0.5, 0.5), hi = float2((eye + 1) * (gw / 2) - 0.5, gh - 0.5);
        turn = rotation.SampleLevel(linearClamp, clamp(c, lo, hi) / float2(gw, gh), 0);
    }
    GroupMemoryBarrierWithGroupSync();
    // Whether there is any HUD: the 1024 texels, shared among the threads.
    for (uint i = shift; i < TILE * TILE; i += SHIFTS) {
        const int2 p = base + int2(i % TILE, i / TILE);
        if (all(p < end) && newer[p] < 253.0 / 255.0) InterlockedOr(hasHud, 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (hasHud == 0) {
        costs[tile * SHIFTS + shift] = shift == 0 ? -1.0 : 0.0;
        return;
    }
    const float2 own = float2(int(shift % SIDE) - RANGE, int(shift / SIDE) - RANGE);
    const float2 lo = float2(eye * eyeHalfWidth + 0.5, 0.5), hi = float2(end) - 0.5;
    float sum = 0;
    for (int y = 0; y < TILE; y += 2) {
        for (int x = 0; x < TILE; x += 2) {
            // Every second texel of each direction, alternating.
            const int2 p = base + int2(x + ((y >> 1) & 1), y);
            if (any(p >= end)) continue;
            const float2 at = clamp(float2(p) + 0.5 - (turn + own) * 0.5, lo, hi);
            sum += abs(newer[p] - older.SampleLevel(linearClamp, at / float2(halfSize), 0));
        }
    }
    costs[tile * SHIFTS + shift] = sum;
}
)";

// Per tile the shift with the least difference over the tile and, with less and less weight, those up
// to three tiles around it in the same eye (along the straight edge of a panel the motion does not
// show, but the text inside decides it), refined below a pixel; none beside the rotation unless clearly better than none. Tiles
// without HUD take their neighbours', for the HUD that moves into them.
const char kPick[] = HUD_PARAMS R"(
StructuredBuffer<float> costs : register(t0);
RWTexture2D<int2> motion : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (int(id.x) >= 2 * tilesPerEye || int(id.y) >= tilesY) return;
    const int eye = int(id.x) >= tilesPerEye ? 1 : 0;
    float sum[SHIFTS];
    [unroll] for (int k = 0; k < SHIFTS; k++) sum[k] = 0;
    bool found = false;
    for (int dy = -3; dy <= 3; dy++) {
        for (int dx = -3; dx <= 3; dx++) {
            const int2 t = int2(id.xy) + int2(dx, dy);
            if (t.x < eye * tilesPerEye || t.x >= (eye + 1) * tilesPerEye || t.y < 0 || t.y >= tilesY) continue;
            const int at = (t.y * 2 * tilesPerEye + t.x) * SHIFTS;
            if (costs[at] < 0) continue;
            const int away = max(abs(dx), abs(dy));
            found = found || away <= 1;
            const float weight = away == 0 ? 1.0 : away == 1 ? 0.25 : away == 2 ? 0.06 : 0.015;
            for (int k = 0; k < SHIFTS; k++) sum[k] += weight * costs[at + k];
        }
    }
    if (!found) {
        motion[id.xy] = int2(-32768, 0);
        return;
    }
    const int still = RANGE * SIDE + RANGE;
    int best = still;
    for (int s = 0; s < SHIFTS; s++) {
        if (sum[s] < sum[best]) best = s;
    }
    if (haveMotion == 0) best = still;
    int2 result = int2(0, 0);
    const int bx = best % SIDE, by = best / SIDE;
    // At the rim of the search it may lie further out: not known.
    if (haveMotion != 0 && sum[still] > 0.5 && bx > 0 && bx < SIDE - 1 && by > 0 && by < SIDE - 1) {
        const float c = sum[best], l = sum[best - 1], r = sum[best + 1], u = sum[best - SIDE], d = sum[best + SIDE];
        // The difference falls and rises linearly around the minimum: the V fit.
        const float fx = 0.5 * (l - r) / max(max(l, r) - c, 1e-4), fy = 0.5 * (u - d) / max(max(u, d) - c, 1e-4);
        const float2 v = float2(bx - RANGE, by - RANGE) + clamp(float2(fx, fy), -0.5, 0.5);
        if (best == still ? max(abs(v.x), abs(v.y)) >= 0.25 : c < 0.8 * sum[still]) {
            result = int2(round(v * 8.0)) * 4;
        }
    }
    motion[id.xy] = result;
}
)";

struct Params {
    int halfSize[2];
    int tilesPerEye, tilesY;
    float frameSize[2];
    float cellPixels;
    int haveMotion;
    int eyeHalfWidth;
    int pad[3];
};
static_assert(sizeof(Params) == 48, "Params layout");

// One run of the mask (PyroWaveStripes::HudMaskMagic).
void PutRun(std::vector<uint8_t>& out, uint32_t value, uint32_t length) {
    if (length < 64) {
        out.push_back(uint8_t((value << 6) | (length - 1)));
        return;
    }
    out.push_back(uint8_t((value << 6) | 0x3f));
    uint32_t extra = length - 64;
    while (extra >= 0x80) {
        out.push_back(uint8_t(extra | 0x80));
        extra >>= 7;
    }
    out.push_back(uint8_t(extra));
}
} // namespace

bool HudMask::Initialize(ID3D11Device* device, ID3D11DeviceContext* context, int width, int height, int cellPixels) {
    // The eye boundary has to fall between two half resolution texels.
    if (width % 4 != 0 || height % 2 != 0) {
        return false;
    }
    m_width = width;
    m_height = height;
    m_halfWidth = width / 2;
    m_halfHeight = height / 2;
    m_wordsWide = (m_halfWidth + 15) / 16;
    m_tilesPerEye = (width / 2 + kTile - 1) / kTile;
    m_tilesY = (height + kTile - 1) / kTile;

    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = compiler ? reinterpret_cast<CompileFn>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    auto build = [&](const char* source, size_t size, const char* name, ComPtr<ID3D11ComputeShader>& shader) {
        ComPtr<ID3DBlob> code, errors;
        const bool ok = compile && SUCCEEDED(compile(source, size, name, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors))
            && SUCCEEDED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader));
        if (!ok) {
            Warn("HUD mask: shader %s: %s\n", name, errors ? (const char*)errors->GetBufferPointer() : "cannot be made");
        }
        return ok;
    };
    const bool shaders = build(kMask, sizeof(kMask) - 1, "HudMask", m_maskCs) && build(kCost, sizeof(kCost) - 1, "HudCost", m_costCs)
        && build(kPick, sizeof(kPick) - 1, "HudPick", m_pickCs);
    if (compiler) {
        FreeLibrary(compiler);
    }
    if (!shaders) {
        return false;
    }

    auto texture = [&](DXGI_FORMAT format, int w, int h, ComPtr<ID3D11Texture2D>& t, ComPtr<ID3D11UnorderedAccessView>& uav,
                       ComPtr<ID3D11ShaderResourceView>* srv, ComPtr<ID3D11Texture2D>* staging) {
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = (UINT)w;
        d.Height = (UINT)h;
        d.MipLevels = d.ArraySize = 1;
        d.Format = format;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_UNORDERED_ACCESS | (srv ? D3D11_BIND_SHADER_RESOURCE : 0);
        bool ok = SUCCEEDED(device->CreateTexture2D(&d, nullptr, &t)) && SUCCEEDED(device->CreateUnorderedAccessView(t.Get(), nullptr, &uav))
            && (!srv || SUCCEEDED(device->CreateShaderResourceView(t.Get(), nullptr, srv->ReleaseAndGetAddressOf())));
        if (ok && staging) {
            d.BindFlags = 0;
            d.Usage = D3D11_USAGE_STAGING;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ok = SUCCEEDED(device->CreateTexture2D(&d, nullptr, staging->ReleaseAndGetAddressOf()));
        }
        return ok;
    };
    D3D11_BUFFER_DESC cb = {};
    cb.ByteWidth = sizeof(Params);
    cb.Usage = D3D11_USAGE_DYNAMIC;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    D3D11_BUFFER_DESC sb = {};
    sb.StructureByteStride = sizeof(float);
    sb.ByteWidth = UINT(2 * m_tilesPerEye * m_tilesY * kShifts * sizeof(float));
    sb.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    sb.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (!texture(DXGI_FORMAT_R32_UINT, m_wordsWide, m_halfHeight, m_words, m_wordsUav, nullptr, &m_wordsStaging)
        || !texture(DXGI_FORMAT_R8_UNORM, m_halfWidth, m_halfHeight, m_alpha[0], m_alphaUav[0], &m_alphaSrv[0], nullptr)
        || !texture(DXGI_FORMAT_R8_UNORM, m_halfWidth, m_halfHeight, m_alpha[1], m_alphaUav[1], &m_alphaSrv[1], nullptr)
        || !texture(DXGI_FORMAT_R16G16_SINT, 2 * m_tilesPerEye, m_tilesY, m_motion, m_motionUav, nullptr, &m_motionStaging)
        || FAILED(device->CreateBuffer(&cb, nullptr, &m_params)) || FAILED(device->CreateBuffer(&sb, nullptr, &m_costs))
        || FAILED(device->CreateShaderResourceView(m_costs.Get(), nullptr, &m_costsSrv))
        || FAILED(device->CreateUnorderedAccessView(m_costs.Get(), nullptr, &m_costsUav)) || FAILED(device->CreateSamplerState(&sd, &m_linear))) {
        return false;
    }
    Params p = {};
    p.halfSize[0] = m_halfWidth;
    p.halfSize[1] = m_halfHeight;
    p.tilesPerEye = m_tilesPerEye;
    p.tilesY = m_tilesY;
    p.frameSize[0] = float(width);
    p.frameSize[1] = float(height);
    p.cellPixels = float(cellPixels);
    p.haveMotion = 1;
    p.eyeHalfWidth = m_halfWidth / 2;
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(context->Map(m_params.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        return false;
    }
    std::memcpy(mapped.pData, &p, sizeof(p));
    context->Unmap(m_params.Get(), 0);
    m_context = context;
    m_havePrevious = m_dispatched = m_hudLast = false;
    m_skip = m_unusable = 0;
    m_hudSeenMs = 0;
    return true;
}

void HudMask::Dispatch(ID3D11ShaderResourceView* rgba, ID3D11ShaderResourceView* rotation) {
    m_dispatched = false;
    if (!m_context) {
        return;
    }
    if (m_skip > 0) {
        m_skip--;
        m_havePrevious = false;
        return;
    }
    m_current = 1 - m_current;
    ID3D11ShaderResourceView* none[3] = {};
    ID3D11UnorderedAccessView* noneUav[2] = {};
    ID3D11Buffer* cb = m_params.Get();
    ID3D11Buffer* noCb = nullptr;
    m_context->CSSetConstantBuffers(0, 1, &cb);
    {
        ID3D11UnorderedAccessView* uavs[2] = { m_wordsUav.Get(), m_alphaUav[m_current].Get() };
        m_context->CSSetShader(m_maskCs.Get(), nullptr, 0);
        m_context->CSSetShaderResources(0, 1, &rgba);
        m_context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        m_context->Dispatch(UINT(m_wordsWide), UINT((m_halfHeight + 15) / 16), 1);
        m_context->CSSetShaderResources(0, 1, none);
        m_context->CSSetUnorderedAccessViews(0, 2, noneUav, nullptr);
    }
    m_context->CopyResource(m_wordsStaging.Get(), m_words.Get());
    // The motion only where the frame before had a HUD as well.
    m_motionMade = m_havePrevious && m_hudLast && rotation;
    if (m_motionMade) {
        ID3D11ShaderResourceView* srvs[3] = { m_alphaSrv[m_current].Get(), m_alphaSrv[1 - m_current].Get(), rotation };
        ID3D11UnorderedAccessView* uav = m_costsUav.Get();
        ID3D11SamplerState* sampler = m_linear.Get();
        ID3D11SamplerState* noSampler = nullptr;
        m_context->CSSetShader(m_costCs.Get(), nullptr, 0);
        m_context->CSSetSamplers(0, 1, &sampler);
        m_context->CSSetShaderResources(0, 3, srvs);
        m_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        m_context->Dispatch(UINT(2 * m_tilesPerEye), UINT(m_tilesY), 1);
        m_context->CSSetShaderResources(0, 3, none);
        ID3D11ShaderResourceView* costs = m_costsSrv.Get();
        uav = m_motionUav.Get();
        m_context->CSSetShader(m_pickCs.Get(), nullptr, 0);
        m_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        m_context->CSSetShaderResources(0, 1, &costs);
        m_context->Dispatch(UINT((2 * m_tilesPerEye + 7) / 8), UINT((m_tilesY + 7) / 8), 1);
        m_context->CSSetShaderResources(0, 1, none);
        m_context->CSSetUnorderedAccessViews(0, 1, noneUav, nullptr);
        m_context->CSSetSamplers(0, 1, &noSampler);
        m_context->CopyResource(m_motionStaging.Get(), m_motion.Get());
    }
    m_context->CSSetConstantBuffers(0, 1, &noCb);
    m_context->CSSetShader(nullptr, nullptr, 0);
    m_havePrevious = true;
    m_dispatched = true;
}

bool HudMask::Read(std::vector<std::vector<uint8_t>>& rows, std::vector<int16_t>& motion) {
    if (!m_dispatched) {
        return false;
    }
    m_dispatched = false;
    m_statFrames++;
    const auto start = std::chrono::steady_clock::now();
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(m_context->Map(m_wordsStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return false;
    }
    // The share of HUD first: a channel holding something else would make runs without end.
    uint64_t hud = 0;
    for (int y = 0; y < m_halfHeight; y++) {
        const uint32_t* w = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch);
        for (int i = 0; i < m_wordsWide; i++) {
            if (w[i]) {
                hud += __popcnt(w[i] & 0xaaaaaaaau);
            }
        }
    }
    const double share = double(hud) / (double(m_halfWidth) * m_halfHeight);
    const uint64_t now = NowMs();
    const bool usable = share <= 1.0 - kMinClear;
    m_hudLast = usable && hud > 0;
    if (!usable) {
        m_context->Unmap(m_wordsStaging.Get(), 0);
        m_statUnusable++;
        m_statUnusableShare += share;
        if (++m_unusable >= kUnusableFrames) {
            m_skip = kProbeEvery - 1;
        }
        return false;
    }
    m_unusable = 0;
    if (hud > 0) {
        m_hudSeenMs = now;
    }
    if (m_hudSeenMs == 0 || now - m_hudSeenMs > kHudSeenMs) {
        m_context->Unmap(m_wordsStaging.Get(), 0);
        return false;
    }
    rows.resize(size_t(m_halfHeight));
    for (int y = 0; y < m_halfHeight; y++) {
        const uint32_t* w = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch);
        std::vector<uint8_t>& out = rows[y];
        out.clear();
        uint32_t value = 0, length = 0;
        for (int i = 0; i < m_wordsWide; i++) {
            const int texels = std::min(16, m_halfWidth - 16 * i);
            if (w[i] == value * 0x55555555u && texels == 16) {
                length += 16;
                continue;
            }
            for (int k = 0; k < texels; k++) {
                const uint32_t v = (w[i] >> (2 * k)) & 3u;
                if (v != value) {
                    if (length) {
                        PutRun(out, value, length);
                    }
                    value = v;
                    length = 0;
                }
                length++;
            }
        }
        PutRun(out, value, length);
    }
    m_context->Unmap(m_wordsStaging.Get(), 0);

    motion.assign(size_t(TilesX()) * TilesY() * 2, 0);
    if (m_motionMade && SUCCEEDED(m_context->Map(m_motionStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        float largest = 0.0f;
        for (int y = 0; y < TilesY(); y++) {
            const int16_t* row = reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch);
            std::memcpy(motion.data() + size_t(y) * TilesX() * 2, row, size_t(TilesX()) * 2 * sizeof(int16_t));
            for (int x = 0; x < TilesX(); x++) {
                if (row[2 * x] != kUnreliable) {
                    largest = std::max(largest, std::hypot(row[2 * x] / 32.0f, row[2 * x + 1] / 32.0f));
                }
            }
        }
        m_context->Unmap(m_motionStaging.Get(), 0);
        m_statMoved += largest > 0.0f;
        m_statMotion += largest;
        m_statMotionMax = std::max(m_statMotionMax, largest);
    }
    m_statSent++;
    m_statShare += share;
    m_statReadMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    return true;
}

void HudMask::Report(double seconds) {
    if (m_statSent > 0 || m_statUnusable > 0 || !m_logged) {
        m_logged = true;
        const double sent = double(std::max<uint64_t>(m_statSent, 1));
        Info(
            "HUD mask from the game's alpha: %llu frames looked at in %.1f s, sent for %llu (HUD %.2f %% of the picture, own motion in "
            "%llu, %.2f px avg %.2f max, %.2f ms to read), %llu with something else in the channel (%.0f %% below 1)%s\n",
            (unsigned long long)m_statFrames, seconds, (unsigned long long)m_statSent, 100.0 * m_statShare / sent,
            (unsigned long long)m_statMoved, m_statMoved ? m_statMotion / double(m_statMoved) : 0.0, m_statMotionMax, m_statReadMs / sent,
            (unsigned long long)m_statUnusable, m_statUnusable ? 100.0 * m_statUnusableShare / double(m_statUnusable) : 0.0,
            m_statSent == 0 && m_statUnusable == 0 ? "; no HUD in it" : ""
        );
    }
    m_statFrames = m_statSent = m_statUnusable = m_statMoved = 0;
    m_statShare = m_statUnusableShare = m_statMotion = m_statReadMs = 0.0;
    m_statMotionMax = 0.0f;
}

#endif
