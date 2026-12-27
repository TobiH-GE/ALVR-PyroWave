#ifdef ALVR_PYROWAVE

#include "PlaneMotion.h"

#include "alvr_server/Logger.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

// The rectified grid: kRectifyScale pixels per tangent over at most this box of view tangents (the
// part of it both eyes see is taken per frame from the views' tangents).
const float kRectifyScale = 550.0f;
const float kRectMaxWidth = 2.4f;  // tangents
const float kRectMaxHeight = 2.6f; // tangents
const int kBlock = 8;
// Disparities from -4 rect pixels up to a point 0.4 m away at 63 mm eye distance (0.16 tangent).
const int kDisparityMin = -4;
const int kDisparities = 93;
const int kFillPasses = 12;
// Only content nearer than this (metres) takes the plane's motion: far landscape keeps the flow's
// vectors exactly as before (offline, the plane there was no better and cost 2 % on moving landscape).
const float kPlaneLimit = 8.0f;

struct PlaneParams {
    float tanL[4], tanR[4];
    float rot0[4], rot1[4], rot2[4];
    float transL[4], transR[4];
    float frameSize[2], eyeSizeRatio[2];
    float rectOrigin[2];
    float rectScale;
    int lutSize;
    int rectSize[2];
    int blockCount[2];
    int dmin, dcount;
    float ipd, limit;
    float cellPixels;
    int cellsPerEye;
    float graySize[2];
};
static_assert(sizeof(PlaneParams) == 192, "PlaneParams layout");

#define ALVR_PLANE_PARAMS                                                                         \
    "cbuffer PlaneParams : register(b0) {\n"                                                      \
    "    float4 tanL; float4 tanR;\n"                                                             \
    "    float4 rot0; float4 rot1; float4 rot2;\n"                                                \
    "    float4 transL; float4 transR;\n"                                                         \
    "    float2 frameSize; float2 eyeSizeRatio;\n"                                                \
    "    float2 rectOrigin; float rectScale; int lutSize;\n"                                      \
    "    int2 rectSize; int2 blockCount;\n"                                                       \
    "    int dmin; int dcount; float ipd; float limit;\n"                                         \
    "    float cellPixels; int cellsPerEye; float2 graySize;\n"                                   \
    "};\n"                                                                                        \
    "Buffer<float> lut : register(t0);\n"                                                         \
    "float Lut(int table, float x) {\n"                                                           \
    "    const float f = saturate(x) * (lutSize - 1);\n"                                          \
    "    const int i = min(int(f), lutSize - 2);\n"                                               \
    "    const float a = lut[table * lutSize + i], b = lut[table * lutSize + i + 1];\n"           \
    "    return lerp(a, b, f - i);\n"                                                             \
    "}\n"                                                                                         \
    "float2 TangentToStream(float2 t, int eye) {\n"                                               \
    "    const float4 tn = eye == 0 ? tanL : tanR;\n"                                             \
    "    const float u = (t.x + tn.x) / (tn.x + tn.y);\n"                                         \
    "    const float v = (tn.z - t.y) / (tn.z + tn.w);\n"                                         \
    "    const float2 e = float2(eye == 0 ? u : 1.0 - u, v);\n"                                   \
    "    float2 c = e;\n"                                                                         \
    "    if (lutSize > 0) c = float2(Lut(0, e.x), Lut(1, e.y)) * eyeSizeRatio;\n"                 \
    "    return float2(eye == 0 ? c.x * 0.5 : 1.0 - c.x * 0.5, c.y) * frameSize;\n"               \
    "}\n"                                                                                         \
    "float2 StreamToTangent(float2 p, int eye) {\n"                                               \
    "    const float2 t = p / frameSize;\n"                                                       \
    "    const float2 c = float2(eye == 0 ? t.x * 2.0 : (1.0 - t.x) * 2.0, t.y);\n"               \
    "    float2 e = c;\n"                                                                         \
    "    if (lutSize > 0) { const float2 cn = c / eyeSizeRatio; e = float2(Lut(2, cn.x), Lut(3, cn.y)); }\n" \
    "    const float4 tn = eye == 0 ? tanL : tanR;\n"                                             \
    "    const float u = eye == 0 ? e.x : 1.0 - e.x;\n"                                           \
    "    return float2(lerp(-tn.x, tn.y, u), lerp(tn.z, -tn.w, e.y));\n"                          \
    "}\n"

// 1. Both eyes onto the tangent grid (slice = eye); -1 where the eye does not see the point.
const char kRectify[] = ALVR_PLANE_PARAMS R"(
Texture2D<float4> packed : register(t1);
SamplerState linearClamp : register(s0);
RWTexture2DArray<float> rect : register(u0);
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (int(id.x) >= rectSize.x || int(id.y) >= rectSize.y) return;
    const int eye = int(id.z);
    const float2 t = float2(rectOrigin.x + (id.x + 0.5) / rectScale, rectOrigin.y - (id.y + 0.5) / rectScale);
    const float4 tn = eye == 0 ? tanL : tanR;
    const float u = (t.x + tn.x) / (tn.x + tn.y);
    const float v = (tn.z - t.y) / (tn.z + tn.w);
    if (u < 0.0 || u > 1.0 || v < 0.0 || v > 1.0) {
        rect[id] = -1.0;
        return;
    }
    const float2 p = TangentToStream(t, eye);
    const float ew = frameSize.x * 0.5;
    if (p.x < eye * ew + 0.5 || p.x > (eye + 1) * ew - 0.5) {
        rect[id] = -1.0;
        return;
    }
    rect[id] = packed.SampleLevel(linearClamp, p * 0.5 / graySize, 0).r;
}
)";

// 2. Per 8x8 block of one eye (group z) the disparity against the other eye: mean absolute
// difference over a 16x16 window for every disparity, the minimum with a parabola through its
// neighbours. Disparity d: left x against right x - d, right x against left x + d (larger =
// nearer). < -1000: no texture to tell. One group takes NB blocks side by side: the other eye's
// strip is loaded once for them, and the differences are summed per 8-column segment (each window
// is two segments, each segment serves two windows).
const char kMatch[] = ALVR_PLANE_PARAMS R"(
#define MAXD 96
#define NB 4
#define W (NB * 8 + 8)
Texture2DArray<float> rect : register(t1);
RWTexture2DArray<float> disp : register(u0);
groupshared float sRef[16][W + 2];
groupshared float sOth[16][W + MAXD];
groupshared float sSeg[NB + 1][MAXD];
groupshared float sSegN[NB + 1];
groupshared float sSegG[NB + 1];
groupshared float sSegGN[NB + 1];
[numthreads(128, 1, 1)]
void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    const int ref = int(gid.z), oth = 1 - ref;
    const int bx0 = int(gid.x) * NB;
    const int x0 = bx0 * 8 - 4, y0 = int(gid.y) * 8 - 4;
    const int dmax = dmin + dcount - 1;
    const int ow = W + dcount - 1;
    const int ox0 = ref == 0 ? x0 - dmax : x0 + dmin;
    for (int i = int(gi); i < 16 * (W + 2); i += 128) {
        const int r = i / (W + 2), c = i % (W + 2) - 1;
        const int2 q = int2(x0 + c, y0 + r);
        float v = -2.0;
        if (q.x >= 0 && q.y >= 0 && q.x < rectSize.x && q.y < rectSize.y) v = rect[int3(q, ref)];
        sRef[r][c + 1] = v;
    }
    for (int i = int(gi); i < 16 * ow; i += 128) {
        const int r = i / ow, j = i % ow;
        const int2 q = int2(ox0 + j, y0 + r);
        float v = -1.0;
        if (q.x >= 0 && q.y >= 0 && q.x < rectSize.x && q.y < rectSize.y) v = rect[int3(q, oth)];
        sOth[r][j] = v;
    }
    GroupMemoryBarrierWithGroupSync();
    for (int t = int(gi); t < (NB + 1) * dcount; t += 128) {
        const int seg = t / dcount, k = t - seg * dcount;
        const int shift = ref == 0 ? dcount - 1 - k : k;
        float sum = 0.0;
        for (int r = 0; r < 16; r++) {
            for (int c = 0; c < 8; c++) {
                const int col = seg * 8 + c;
                const float a = sRef[r][col + 1];
                if (a < -1.5) continue; // outside the grid
                const float b = sOth[r][col + shift];
                sum += (a < 0.0 || b < 0.0) ? 0.25 : abs(a - b);
            }
        }
        sSeg[seg][k] = sum;
    }
    if (int(gi) < NB + 1) {
        const int seg = int(gi);
        float n = 0.0, g = 0.0, gn = 0.0;
        for (int r = 0; r < 16; r++) {
            for (int c = 0; c < 8; c++) {
                const int col = seg * 8 + c;
                const float a = sRef[r][col + 1];
                if (a >= -1.5) n += 1.0;
                const float l = sRef[r][col], rr = sRef[r][col + 2];
                if (l >= 0.0 && rr >= 0.0) {
                    g += abs(rr - l);
                    gn += 1.0;
                }
            }
        }
        sSegN[seg] = n;
        sSegG[seg] = g;
        sSegGN[seg] = gn;
    }
    GroupMemoryBarrierWithGroupSync();
    if (int(gi) < NB) {
        const int i = int(gi);
        const int bx = bx0 + i;
        if (bx >= blockCount.x) return;
        const float n = sSegN[i] + sSegN[i + 1];
        const float gn = sSegGN[i] + sSegGN[i + 1];
        if (n <= 0.0) {
            disp[uint3(bx, gid.y, gid.z)] = -1e4;
            return;
        }
        int best = 0;
        float bestCost = sSeg[i][0] + sSeg[i + 1][0];
        for (int k = 1; k < dcount; k++) {
            const float s = sSeg[i][k] + sSeg[i + 1][k];
            if (s < bestCost) {
                bestCost = s;
                best = k;
            }
        }
        float off = 0.0;
        if (best > 0 && best < dcount - 1) {
            const float s0 = (sSeg[i][best - 1] + sSeg[i + 1][best - 1]) / n, s1 = bestCost / n;
            const float s2 = (sSeg[i][best + 1] + sSeg[i + 1][best + 1]) / n;
            const float den = s0 - 2.0 * s1 + s2;
            if (den > 1e-7) off = clamp(0.5 * (s0 - s2) / den, -0.5, 0.5);
        }
        const bool known = gn > 0.0 && (sSegG[i] + sSegG[i + 1]) / gn > 0.01;
        disp[uint3(bx, gid.y, gid.z)] = known ? float(best + dmin) + off : -1e4;
    }
}
)";

// 3. Blocks without texture: the median of their known neighbours (one pass; run kFillPasses times).
const char kFill[] = ALVR_PLANE_PARAMS R"(
Texture2DArray<float> inD : register(t1);
RWTexture2DArray<float> outD : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (int(id.x) >= blockCount.x || int(id.y) >= blockCount.y) return;
    const float own = inD[id];
    if (own > -1000.0) {
        outD[id] = own;
        return;
    }
    float v[8];
    int n = 0;
    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
            if (dx == 0 && dy == 0) continue;
            const int2 q = int2(id.xy) + int2(dx, dy);
            if (q.x < 0 || q.y < 0 || q.x >= blockCount.x || q.y >= blockCount.y) continue;
            const float d = inD[int3(q, id.z)];
            if (d > -1000.0) v[n++] = d;
        }
    }
    if (n == 0) {
        outD[id] = -1e4;
        return;
    }
    for (int i = 1; i < n; i++) {
        const float x = v[i];
        int j = i - 1;
        while (j >= 0 && v[j] > x) { v[j + 1] = v[j]; j--; }
        v[j + 1] = x;
    }
    outD[id] = (n & 1) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}
)";

// 4. Per cell of the stream: depth from the median disparity of 9 points, where the cell's centre
// was in the older frame, and the cell's vector replaced by that motion where it fits.
const char kPlane[] = ALVR_PLANE_PARAMS R"(
#define PLANECLASS 7
#define UNRELIABLE -32768
Texture2DArray<float> disp : register(t1);
Texture2D<int4> cellsIn : register(t2);
Texture2D<float4> newer : register(t3);
Texture2D<float4> older : register(t4);
SamplerState linearClamp : register(s0);
RWTexture2D<int4> cellsOut : register(u0);
float Gray(Texture2D<float4> tex, float2 p, int eye) {
    const float ew = frameSize.x * 0.5;
    p.x = clamp(p.x, eye * ew + 1.0, (eye + 1) * ew - 1.0);
    p.y = clamp(p.y, 1.0, frameSize.y - 1.0);
    return tex.SampleLevel(linearClamp, p * 0.5 / graySize, 0).r;
}
[numthreads(16, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    cellsOut.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const int4 cell = cellsIn[id.xy];
    cellsOut[id.xy] = cell;
    const int eye = int(id.x) / cellsPerEye;
    const int local = int(id.x) - eye * cellsPerEye;
    const float ew = frameSize.x * 0.5;
    const float2 p = float2(eye * ew + (local + 0.5) * cellPixels, (id.y + 0.5) * cellPixels);
    // Disparity: median of the blocks under 9 points of the cell.
    float v[9];
    int n = 0;
    for (int sy = -1; sy <= 1; sy++) {
        for (int sx = -1; sx <= 1; sx++) {
            const float2 t = StreamToTangent(p + float2(sx, sy) * (cellPixels * 0.3125), eye);
            const int bx = int(floor((t.x - rectOrigin.x) * rectScale / 8.0));
            const int by = int(floor((rectOrigin.y - t.y) * rectScale / 8.0));
            if (bx < 0 || by < 0 || bx >= blockCount.x || by >= blockCount.y) continue;
            const float d = disp[int3(bx, by, eye)];
            if (d > -1000.0) v[n++] = d;
        }
    }
    if (n < 5) return;
    for (int i = 1; i < n; i++) {
        const float x = v[i];
        int j = i - 1;
        while (j >= 0 && v[j] > x) { v[j + 1] = v[j]; j--; }
        v[j + 1] = x;
    }
    const float dRect = (n & 1) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
    const float dTan = dRect / rectScale;
    if (dTan < 1e-4) return;
    const float z = ipd / dTan;
    if (z > limit) return;
    // The centre's point, in the older frame.
    const float2 t = StreamToTangent(p, eye);
    const float3 pc = float3(t.x * z, t.y * z, -z);
    const float3 tr = eye == 0 ? transL.xyz : transR.xyz;
    const float3 o = float3(dot(rot0.xyz, pc), dot(rot1.xyz, pc), dot(rot2.xyz, pc)) + tr;
    if (o.z > -1e-3) return;
    const float2 pOld = TangentToStream(o.xy / -o.z, eye);
    const float2 motion = p - pOld;
    // Where the two frames agree better: along the plane's motion or the flow's vector (8x8 points).
    const bool flowReliable = cell.x != UNRELIABLE;
    const float2 flow = flowReliable ? float2(-cell.x, -cell.y) / 32.0 : float2(0, 0);
    float costPlane = 0.0, costFlow = 0.0;
    for (int yy = 0; yy < 8; yy++) {
        for (int xx = 0; xx < 8; xx++) {
            const float2 q = p + (float2(xx, yy) - 3.5) * (cellPixels / 8.0);
            const float g = Gray(newer, q, eye);
            costPlane += abs(g - Gray(older, q - motion, eye));
            costFlow += abs(g - Gray(older, q - flow, eye));
        }
    }
    if (flowReliable && costPlane > costFlow) return;
    const int2 m = int2(clamp(round(-32.0 * motion), -32767.0, 32767.0));
    cellsOut[id.xy] = int4(m, cell.z, PLANECLASS);
}
)";

typedef HRESULT(WINAPI* CompileFn)(
    LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**
);

} // namespace

PlaneMotion::~PlaneMotion() {}

bool PlaneMotion::Initialize(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    int width,
    int height,
    int gridWidth,
    int gridHeight,
    int cellPixels,
    const float eyeSizeRatio[2],
    int lutSize,
    ID3D11ShaderResourceView* lut,
    ID3D11SamplerState* linearSampler
) {
    m_device = device;
    m_context = context;
    m_width = width;
    m_height = height;
    m_gridWidth = gridWidth;
    m_gridHeight = gridHeight;
    m_cellPixels = cellPixels;
    m_eyeSizeRatio[0] = eyeSizeRatio[0];
    m_eyeSizeRatio[1] = eyeSizeRatio[1];
    m_lutSize = lutSize;
    m_lut = lut;
    m_sampler = linearSampler;
    if (!lut || !linearSampler) {
        return false;
    }

    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = compiler ? reinterpret_cast<CompileFn>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    auto build = [&](const char* source, size_t size, const char* name, ComPtr<ID3D11ComputeShader>& shader) {
        ComPtr<ID3DBlob> code, errors;
        const bool ok = compile && SUCCEEDED(compile(source, size, name, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors))
            && SUCCEEDED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader));
        if (!ok && errors) {
            Warn("PyroWave motion vectors: plane shader %s: %s\n", name, (const char*)errors->GetBufferPointer());
        }
        return ok;
    };
    const bool shadersOk = build(kRectify, sizeof(kRectify) - 1, "PlaneRectify", m_rectifyCs)
        && build(kMatch, sizeof(kMatch) - 1, "PlaneMatch", m_matchCs) && build(kFill, sizeof(kFill) - 1, "PlaneFill", m_fillCs)
        && build(kPlane, sizeof(kPlane) - 1, "PlaneCells", m_planeCs);
    if (compiler) {
        FreeLibrary(compiler);
    }
    if (!shadersOk) {
        return false;
    }

    const int rectMaxW = int(std::ceil(kRectMaxWidth * kRectifyScale));
    const int rectMaxH = int(std::ceil(kRectMaxHeight * kRectifyScale));
    D3D11_TEXTURE2D_DESC rd = {};
    rd.Width = (UINT)rectMaxW;
    rd.Height = (UINT)rectMaxH;
    rd.MipLevels = 1;
    rd.ArraySize = 2;
    rd.Format = DXGI_FORMAT_R32_FLOAT;
    rd.SampleDesc.Count = 1;
    rd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    D3D11_TEXTURE2D_DESC dd = rd;
    dd.Width = (UINT)(rectMaxW / kBlock);
    dd.Height = (UINT)(rectMaxH / kBlock);
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(PlaneParams);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bool ok = SUCCEEDED(device->CreateTexture2D(&rd, nullptr, &m_rect))
        && SUCCEEDED(device->CreateShaderResourceView(m_rect.Get(), nullptr, &m_rectSrv))
        && SUCCEEDED(device->CreateUnorderedAccessView(m_rect.Get(), nullptr, &m_rectUav))
        && SUCCEEDED(device->CreateBuffer(&bd, nullptr, &m_params));
    for (int i = 0; i < 2 && ok; i++) {
        ok = SUCCEEDED(device->CreateTexture2D(&dd, nullptr, &m_disp[i]))
            && SUCCEEDED(device->CreateShaderResourceView(m_disp[i].Get(), nullptr, &m_dispSrv[i]))
            && SUCCEEDED(device->CreateUnorderedAccessView(m_disp[i].Get(), nullptr, &m_dispUav[i]));
    }
    D3D11_QUERY_DESC disjoint = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 }, stamp = { D3D11_QUERY_TIMESTAMP, 0 };
    for (int i = 0; i < kTimingSlots && ok; i++) {
        ok = SUCCEEDED(device->CreateQuery(&disjoint, &m_tsDisjoint[i])) && SUCCEEDED(device->CreateQuery(&stamp, &m_tsBegin[i]))
            && SUCCEEDED(device->CreateQuery(&stamp, &m_tsEnd[i]));
    }
    return ok;
}

void PlaneMotion::RectGrid(float& tx0, float& ty0, float& scale) const {
    tx0 = m_rectOrigin[0];
    ty0 = m_rectOrigin[1];
    scale = kRectifyScale;
}

void PlaneMotion::Dispatch(
    ID3D11ShaderResourceView* packedNewer,
    ID3D11ShaderResourceView* packedOlder,
    ID3D11ShaderResourceView* cellsIn,
    ID3D11UnorderedAccessView* cellsOut,
    const Poses& poses
) {
    // The part of the view both eyes see (tangents: left, right, up, down, all positive), within
    // the grid's room.
    const float x0 = -std::min(poses.tangents[0][0], poses.tangents[1][0]);
    const float x1 = std::min(poses.tangents[0][1], poses.tangents[1][1]);
    const float y1 = std::min(poses.tangents[0][2], poses.tangents[1][2]);
    const float y0 = -std::min(poses.tangents[0][3], poses.tangents[1][3]);
    D3D11_TEXTURE2D_DESC rd = {};
    m_rect->GetDesc(&rd);
    m_rectWidth = std::min((int)rd.Width, std::max(16, int((x1 - x0) * kRectifyScale)));
    m_rectHeight = std::min((int)rd.Height, std::max(16, int((y1 - y0) * kRectifyScale)));
    m_blocksX = m_rectWidth / kBlock;
    m_blocksY = m_rectHeight / kBlock;

    PlaneParams pp = {};
    std::memcpy(pp.tanL, poses.tangents[0], sizeof(pp.tanL));
    std::memcpy(pp.tanR, poses.tangents[1], sizeof(pp.tanR));
    for (int i = 0; i < 3; i++) {
        float* row = i == 0 ? pp.rot0 : i == 1 ? pp.rot1 : pp.rot2;
        row[0] = poses.rotation[3 * i];
        row[1] = poses.rotation[3 * i + 1];
        row[2] = poses.rotation[3 * i + 2];
        pp.transL[i] = poses.translation[0][i];
        pp.transR[i] = poses.translation[1][i];
    }
    pp.frameSize[0] = float(m_width);
    pp.frameSize[1] = float(m_height);
    pp.eyeSizeRatio[0] = m_eyeSizeRatio[0];
    pp.eyeSizeRatio[1] = m_eyeSizeRatio[1];
    pp.rectOrigin[0] = x0;
    pp.rectOrigin[1] = y1;
    m_rectOrigin[0] = x0;
    m_rectOrigin[1] = y1;
    pp.rectScale = kRectifyScale;
    pp.lutSize = m_lutSize;
    pp.rectSize[0] = m_rectWidth;
    pp.rectSize[1] = m_rectHeight;
    pp.blockCount[0] = m_blocksX;
    pp.blockCount[1] = m_blocksY;
    pp.dmin = kDisparityMin;
    pp.dcount = kDisparities;
    pp.ipd = poses.ipd;
    pp.limit = m_debugLimit > 0 ? m_debugLimit : kPlaneLimit;
    pp.cellPixels = float(m_cellPixels);
    pp.cellsPerEye = m_gridWidth / 2;
    pp.graySize[0] = float(m_width / 2);
    pp.graySize[1] = float(m_height / 2);
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(m_context->Map(m_params.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        return;
    }
    std::memcpy(mapped.pData, &pp, sizeof(pp));
    m_context->Unmap(m_params.Get(), 0);

    PollTiming(false);
    const int slot = m_tsNext;
    const bool timed = !m_tsPending[slot];
    if (timed) {
        m_context->Begin(m_tsDisjoint[slot].Get());
        m_context->End(m_tsBegin[slot].Get());
    }

    ID3D11Buffer* cb = m_params.Get();
    ID3D11Buffer* noCb = nullptr;
    ID3D11SamplerState* sampler = m_sampler.Get();
    ID3D11SamplerState* noSampler = nullptr;
    ID3D11ShaderResourceView* noSrvs[5] = {};
    ID3D11UnorderedAccessView* noUav = nullptr;
    auto pass = [&](ID3D11ComputeShader* shader, std::initializer_list<ID3D11ShaderResourceView*> srvs, ID3D11UnorderedAccessView* uav,
                    UINT gx, UINT gy, UINT gz) {
        std::vector<ID3D11ShaderResourceView*> views(srvs);
        m_context->CSSetShader(shader, nullptr, 0);
        m_context->CSSetShaderResources(0, (UINT)views.size(), views.data());
        m_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        m_context->Dispatch(gx, gy, gz);
        m_context->CSSetShaderResources(0, 5, noSrvs);
        m_context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
    };
    m_context->CSSetConstantBuffers(0, 1, &cb);
    m_context->CSSetSamplers(0, 1, &sampler);
    ID3D11ShaderResourceView* lut = m_lut.Get();
    if (m_debugPasses & 1) pass(m_rectifyCs.Get(), { lut, packedNewer }, m_rectUav.Get(), (UINT)((m_rectWidth + 15) / 16), (UINT)((m_rectHeight + 15) / 16), 2);
    if (m_debugPasses & 2) pass(m_matchCs.Get(), { lut, m_rectSrv.Get() }, m_dispUav[0].Get(), (UINT)((m_blocksX + 3) / 4), (UINT)m_blocksY, 2);
    int in = 0;
    for (int i = 0; i < ((m_debugPasses & 4) ? kFillPasses : 0); i++) {
        pass(m_fillCs.Get(), { lut, m_dispSrv[in].Get() }, m_dispUav[1 - in].Get(), (UINT)((m_blocksX + 7) / 8), (UINT)((m_blocksY + 7) / 8), 2);
        in = 1 - in;
    }
    m_dispIndex = in;
    if (m_debugPasses & 8) pass(m_planeCs.Get(), { lut, m_dispSrv[in].Get(), cellsIn, packedNewer, packedOlder }, cellsOut,
         (UINT)((m_gridWidth + 15) / 16), (UINT)((m_gridHeight + 7) / 8), 1);
    m_context->CSSetShader(nullptr, nullptr, 0);
    m_context->CSSetConstantBuffers(0, 1, &noCb);
    m_context->CSSetSamplers(0, 1, &noSampler);

    if (timed) {
        m_context->End(m_tsEnd[slot].Get());
        m_context->End(m_tsDisjoint[slot].Get());
        m_tsPending[slot] = true;
        m_tsNext = (slot + 1) % kTimingSlots;
    }
}

void PlaneMotion::PollTiming(bool wait) {
    for (int i = 0; i < kTimingSlots; i++) {
        if (!m_tsPending[i]) {
            continue;
        }
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
        UINT64 a = 0, b = 0;
        const UINT flags = wait ? 0 : D3D11_ASYNC_GETDATA_DONOTFLUSH;
        HRESULT hr;
        while ((hr = m_context->GetData(m_tsDisjoint[i].Get(), &dj, sizeof(dj), flags)) == S_FALSE && wait) {
        }
        if (hr != S_OK) {
            continue;
        }
        if (m_context->GetData(m_tsBegin[i].Get(), &a, sizeof(a), flags) != S_OK
            || m_context->GetData(m_tsEnd[i].Get(), &b, sizeof(b), flags) != S_OK) {
            continue;
        }
        m_tsPending[i] = false;
        if (!dj.Disjoint && dj.Frequency > 0 && b > a) {
            m_gpuMsSum += double(b - a) * 1000.0 / double(dj.Frequency);
            m_gpuMsCount++;
        }
    }
}

double PlaneMotion::TakeGpuMs() {
    PollTiming(false);
    const double ms = m_gpuMsCount ? m_gpuMsSum / double(m_gpuMsCount) : 0.0;
    m_gpuMsSum = 0;
    m_gpuMsCount = 0;
    return ms;
}

bool PlaneMotion::ReadBlockDisparity(std::vector<float>& out, int& blocksX, int& blocksY) {
    D3D11_TEXTURE2D_DESC dd = {};
    m_disp[m_dispIndex]->GetDesc(&dd);
    dd.Usage = D3D11_USAGE_STAGING;
    dd.BindFlags = 0;
    dd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(m_device->CreateTexture2D(&dd, nullptr, &staging))) {
        return false;
    }
    m_context->CopyResource(staging.Get(), m_disp[m_dispIndex].Get());
    blocksX = m_blocksX;
    blocksY = m_blocksY;
    out.assign(size_t(2) * m_blocksX * m_blocksY, -1e4f);
    for (UINT slice = 0; slice < 2; slice++) {
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        const UINT sub = D3D11CalcSubresource(0, slice, 1);
        if (FAILED(m_context->Map(staging.Get(), sub, D3D11_MAP_READ, 0, &mapped))) {
            return false;
        }
        for (int y = 0; y < m_blocksY; y++) {
            std::memcpy(out.data() + (size_t(slice) * m_blocksY + y) * m_blocksX,
                        static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch, size_t(m_blocksX) * 4);
        }
        m_context->Unmap(staging.Get(), sub);
    }
    return true;
}

#endif
