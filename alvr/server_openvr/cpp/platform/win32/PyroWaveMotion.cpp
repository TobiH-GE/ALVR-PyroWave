#ifdef ALVR_PYROWAVE

#include "PyroWaveMotion.h"

#include "FFR.h"
#include "PyroWaveStripes.h"
#include "alvr_server/Logger.h"
#include "alvr_server/PoseHistory.h"
#include "alvr_server/Settings.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>

using Microsoft::WRL::ComPtr;

namespace {

double NowMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// NVIDIA Optical Flow's own vector grid; the vectors sent are averages over cellPixels.
// The optical flow output grid is m_flowGrid (input texels per vector, normally 4).
// Cells whose luma varies less than this (standard deviation, 0..1) have no texture to match.
const float kFlatContrast = 2.5f / 255.0f;
// Check against the surroundings: cells up to 4 away each way, every second one (25 of 81, as
// good as all of them offline), at least 5 reliable ones, a cell more than 3 pixels (S10.5) off
// their median on either axis is unreliable.
const int kNeighbourhoodRadius = 4;
const int kNeighbourhoodStride = 2;
const int kNeighbourhoodMin = 5;
const int kNeighbourhoodLimit = 3 * 32;
// A cell at least 2 of whose 8 direct neighbours agree with it (within the same limit) stays: an
// object moving against its surroundings, a railing post 3 cells wide in front of a far city
// (Alyx, 2026-10-22), is a minority in the 9x9 window but agrees with itself.
const int kNeighbourhoodAgree = 2;
// Check repetitive patterns (kPatternCheck): the surroundings' median from the reliable cells up to
// 8 away (every second one), searched again +-6 pixels around it; the cell follows it when that
// matches within 2x (+1/255) of its own vector, an unreliable cell takes it when it matches within
// 8/255 per texel. Four passes. Tuned offline on Subnautica (2026-10-16, floortest).
const int kPatternRadius = 8;
const int kPatternStride = 4;
const int kPatternPasses = 4;
// A reliable cell only follows the prior when its own vector is a pattern period off: one period
// further on either side matches within 3x (+1/255) of its own vector too. A railing post moving
// against the city behind it (Alyx, 2026-10-22) matched the background prior within 2x where it is
// plain, and was dragged along with the background.
const char kPatternPeriodRatio[] = "3.0";
// A flat cell takes the motion of a reliable cell up to 2 away when that matches at least 20 %
// better than the prior: the plain inside of a post moves with its edges.
const int kPatternFlatRadius = 2;
const char kPatternFlatRatio[] = "0.8";
// A frame where fewer than 30 % of the vectors on cells with structure pass the forward-backward
// check (usually 60-70 %, 39 % at the fastest in Subnautica) is a cut and goes out with head
// rotation only; below 50 % it is logged, to tune this on real cuts. With under 5 % of the cells
// structured there is too little to tell.
const double kCutPassedShare = 0.30;
const double kCutLogShare = 0.50;
const uint64_t kCutMinCellsPercent = 5;

// Motion choice: what it needs from outside (SetPoseHistory, SetViewTangents).
std::mutex g_choiceMutex;
std::shared_ptr<PoseHistory> g_poseHistory;
float g_tangents[2][4] = {};
bool g_haveTangents = false;

// Entries per foveation table, as FrameExtrapolationGeometry.swift.
const int kLutSize = 2048;
// Dead zone of the scene motion in picture pixels, and the fixed point iterations inverting the
// field: the headset's FrameExtrapolation.deadzonePixels and warpIterations.
const float kDeadzone = 1.5f;
const int kWarpIterations = 3;
// Picture pixels per block of the choice (FX_SELECT_BLOCK in the headset's ShaderTypes.h).
const int kChoiceBlock = 8;

// FrameExtrapolationGeometry.compressedCoordinate: one axis of the headset renderer's
// decompressAxisAlignedCoord, an undistorted eye coordinate (0..1) to where the foveated frame
// holds it, before the eye size ratio.
float CompressedCoordinate(float e, float centerSize, float centerShift, float edgeRatio) {
    const float c0 = (1 - centerSize) * 0.5f;
    const float c1 = (edgeRatio - 1) * c0 * (centerShift + 1) / edgeRatio;
    const float c2 = (edgeRatio - 1) * centerSize + 1;
    const float loBound = c0 * (centerShift + 1);
    const float hiBound = c0 * (centerShift - 1) + 1;
    float value = 0;
    if (e < loBound) {
        const float loBoundC = c0 * (centerShift + 1) / c2;
        const float a = (c1 + c2 * loBoundC) / loBoundC;
        value = (-a + std::sqrt(a * a + 4 * c2 * (1 - edgeRatio) / (edgeRatio * loBoundC) * e))
            / (2 * c2 * (1 - edgeRatio)) * (edgeRatio * loBoundC);
    } else if (e > hiBound) {
        const float hiBoundC = c0 * (centerShift - 1) / c2 + 1;
        const float b = (c2 - edgeRatio * c1 - 2 * edgeRatio * c2 + c2 * edgeRatio * (1 - hiBoundC) + edgeRatio)
            / (edgeRatio * (1 - hiBoundC));
        const float k = (c2 * edgeRatio - c2) * (c1 - hiBoundC + hiBoundC * c2) / (edgeRatio * (1 - hiBoundC) * (1 - hiBoundC))
            - e * (c2 * edgeRatio - c2) / (edgeRatio * (1 - hiBoundC));
        value = (-b + std::sqrt(b * b - 4 * k)) / (2 * c2 * (edgeRatio - 1)) * (edgeRatio * (1 - hiBoundC));
    } else if (e > loBound && e < hiBound) {
        value = (e - c1) * edgeRatio / c2;
    }
    return std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 0.0f;
}

// FrameExtrapolationGeometry.foveationTables: x and y undistorted -> compressed, then x and y
// compressed -> undistorted, kLutSize floats each.
std::vector<float> FoveationTables(const float centerSize[2], const float centerShift[2], const float edgeRatio[2]) {
    const int n = kLutSize;
    std::vector<float> tables(4 * size_t(n));
    for (int axis = 0; axis < 2; axis++) {
        const int fine = 8 * n;
        std::vector<float> forward(fine + 1);
        for (int i = 0; i <= fine; i++) {
            forward[i] = CompressedCoordinate(float(i) / fine, centerSize[axis], centerShift[axis], edgeRatio[axis]);
        }
        for (int i = 0; i < n; i++) {
            tables[axis * n + i] = CompressedCoordinate(float(i) / (n - 1), centerSize[axis], centerShift[axis], edgeRatio[axis]);
        }
        int j = 0;
        for (int i = 0; i < n; i++) {
            const float c = float(i) / (n - 1);
            while (j < fine - 1 && forward[j + 1] < c) {
                j++;
            }
            const float span = forward[j + 1] - forward[j];
            const float f = span > 0 ? std::clamp((c - forward[j]) / span, 0.0f, 1.0f) : 0.0f;
            tables[(2 + axis) * n + i] = (float(j) + f) / fine;
        }
    }
    return tables;
}

// fx_lut (FrameExtrapolation.metal): linear lookup in one of the four tables.
float Lut(const std::vector<float>& lut, int table, float x) {
    const float f = std::clamp(x, 0.0f, 1.0f) * float(kLutSize - 1);
    const int i = std::min(int(f), kLutSize - 2);
    const float* t = lut.data() + size_t(table) * kLutSize;
    return t[i] + (t[i + 1] - t[i]) * (f - float(i));
}

// The rotation matrix of a unit quaternion (x, y, z, w), row major.
void QuatToMatrix(const float q[4], float m[9]) {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    m[0] = 1 - 2 * (y * y + z * z); m[1] = 2 * (x * y - z * w);     m[2] = 2 * (x * z + y * w);
    m[3] = 2 * (x * y + z * w);     m[4] = 1 - 2 * (x * x + z * z); m[5] = 2 * (y * z - x * w);
    m[6] = 2 * (x * z - y * w);     m[7] = 2 * (y * z + x * w);     m[8] = 1 - 2 * (x * x + y * y);
}

// --- Compact rows (MotionVersion 2, MotionChoiceVersion 2; format in PyroWaveStripes.h) ---

void PutVarint(std::vector<uint8_t>& out, int32_t value) {
    uint32_t zigzag = (uint32_t(value) << 1) ^ uint32_t(value >> 31);
    while (zigzag >= 0x80) {
        out.push_back(uint8_t(zigzag | 0x80));
        zigzag >>= 7;
    }
    out.push_back(uint8_t(zigzag));
}

// One row of vectors (int16 x, y per cell, already in steps of MotionStep).
void EncodeMotionRow(const int16_t* cells, int width, std::vector<uint8_t>& out) {
    int32_t px = 0, py = 0; // the last reliable vector of the row, in steps
    for (int x = 0; x < width;) {
        const int16_t* c = cells + 2 * x;
        if (c[0] == PyroWaveStripes::MotionUnreliable) {
            int n = 1;
            while (n < 64 && x + n < width && cells[2 * (x + n)] == PyroWaveStripes::MotionUnreliable) {
                n++;
            }
            out.push_back(uint8_t(n - 1));
            x += n;
            continue;
        }
        const int32_t vx = c[0] / PyroWaveStripes::MotionStep, vy = c[1] / PyroWaveStripes::MotionStep;
        if (vx == px && vy == py) {
            int n = 1;
            while (n < 64 && x + n < width && cells[2 * (x + n)] / PyroWaveStripes::MotionStep == px
                   && cells[2 * (x + n)] != PyroWaveStripes::MotionUnreliable
                   && cells[2 * (x + n) + 1] / PyroWaveStripes::MotionStep == py) {
                n++;
            }
            out.push_back(uint8_t(0x40 + n - 1));
            x += n;
            continue;
        }
        const int32_t dx = vx - px, dy = vy - py;
        if (dx >= -4 && dx <= 3 && dy >= -4 && dy <= 3) {
            out.push_back(uint8_t(0x80 | ((dx + 4) << 3) | (dy + 4)));
        } else {
            out.push_back(0xc0);
            PutVarint(out, dx);
            PutVarint(out, dy);
        }
        px = vx;
        py = vy;
        x++;
    }
}

// One row of the motion choice (one value 0-2 per block).
void EncodeChoiceRow(const uint8_t* values, int width, std::vector<uint8_t>& out) {
    for (int x = 0; x < width;) {
        int n = 1;
        while (n < 64 && x + n < width && values[x + n] == values[x]) {
            n++;
        }
        out.push_back(uint8_t((values[x] << 6) | (n - 1)));
        x += n;
    }
}

// Packs the encoded rows (rows[i] for grid row i) into packets of at most maxPacketBytes, whole
// rows each (a row longer than that alone), headed by prefix and header as given.
void PackRows(
    const std::vector<std::vector<uint8_t>>& rows,
    PyroWaveStripes::PacketPrefix prefix,
    PyroWaveStripes::MotionHeader header,
    size_t maxPacketBytes,
    std::vector<uint8_t>& buffer,
    std::vector<uint32_t>& sizes,
    uint64_t& statBytes
) {
    const size_t overhead = sizeof(PyroWaveStripes::PacketPrefix) + sizeof(PyroWaveStripes::MotionHeader);
    const size_t budget = maxPacketBytes > overhead ? maxPacketBytes - overhead : 1;
    // Rows per packet first, so packet_count is known before writing.
    std::vector<std::pair<int, int>> packets; // first row, row count
    for (int r = 0; r < (int)rows.size();) {
        int n = 0;
        size_t bytes = 0;
        while (r + n < (int)rows.size() && (n == 0 || bytes + rows[r + n].size() <= budget)) {
            bytes += rows[r + n].size();
            n++;
        }
        packets.push_back({ r, n });
        r += n;
    }
    for (size_t p = 0; p < packets.size(); p++) {
        size_t data = 0;
        for (int r = packets[p].first; r < packets[p].first + packets[p].second; r++) {
            data += rows[r].size();
        }
        prefix.packet_index = (uint32_t)p;
        prefix.packet_count = (uint32_t)packets.size();
        prefix.data_bytes = (uint32_t)(sizeof(header) + data);
        header.first_row = (uint16_t)packets[p].first;
        header.row_count = (uint16_t)packets[p].second;
        const size_t start = buffer.size();
        buffer.resize(start + overhead + data);
        memcpy(buffer.data() + start, &prefix, sizeof(prefix));
        memcpy(buffer.data() + start + sizeof(prefix), &header, sizeof(header));
        size_t at = start + overhead;
        for (int r = packets[p].first; r < packets[p].first + packets[p].second; r++) {
            memcpy(buffer.data() + at, rows[r].data(), rows[r].size());
            at += rows[r].size();
        }
        sizes.push_back((uint32_t)(overhead + data));
        statBytes += overhead + data;
    }
}

} // namespace


void PyroWaveMotion::SetPoseHistory(std::shared_ptr<PoseHistory> poseHistory) {
    std::lock_guard<std::mutex> lock(g_choiceMutex);
    g_poseHistory = std::move(poseHistory);
}

void PyroWaveMotion::SetViewTangents(const float left[4], const float right[4]) {
    std::lock_guard<std::mutex> lock(g_choiceMutex);
    std::memcpy(g_tangents[0], left, sizeof(g_tangents[0]));
    std::memcpy(g_tangents[1], right, sizeof(g_tangents[1]));
    g_haveTangents = true;
}

PyroWaveMotion::~PyroWaveMotion() { Release(); }

bool PyroWaveMotion::Initialize(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    DXGI_FORMAT frameFormat,
    int width,
    int height,
    int cellPixels
) {
    // The optical flow runs on the luma at half resolution (setting "quarter resolution": a quarter):
    // at full resolution it took ~17 ms per frame at 7040x2496 on an RTX 5090 (2026-10-07), longer
    // than the frame takes to send, and the vectors sent are 16 pixel averages anyway.
    m_scale = Settings::Instance().m_pyroWaveMotionQuarterResolution ? 4 : 2;
    if (m_flowGrid == 0) {
        const uint32_t grid = Settings::Instance().m_pyroWaveMotionGrid;
        m_flowGrid = grid == 1 || grid == 2 ? int(grid) : 4;
    }
    m_haveReference = false;
    m_current = 0;
    m_pending = false;
    // The contrast shader works on cells of 8 texels of the half resolution input.
    if (cellPixels % (m_flowGrid * m_scale) != 0 || cellPixels / m_scale > 8 || width % cellPixels != 0 || (width / 2) % cellPixels != 0) {
        Error(
            "PyroWave motion vectors: %dx%d does not split into %d pixel cells per eye, not sending "
            "them\n",
            width,
            height,
            cellPixels
        );
        return false;
    }
    m_library = LoadLibraryW(L"nvofapi64.dll");
    if (!m_library) {
        Error("PyroWave motion vectors: nvofapi64.dll not found (NVIDIA GPU and driver needed), not "
              "sending them\n");
        return false;
    }
    auto create = reinterpret_cast<NV_OF_STATUS(NVOFAPI*)(uint32_t, NV_OF_D3D11_API_FUNCTION_LIST*)>(
        GetProcAddress(m_library, "NvOFAPICreateInstanceD3D11")
    );
    if (!create || create(NV_OF_API_VERSION, &m_api) != NV_OF_SUCCESS
        || m_api.nvCreateOpticalFlowD3D11(device, context, &m_handle) != NV_OF_SUCCESS) {
        Error("PyroWave motion vectors: NVIDIA Optical Flow is not available, not sending them\n");
        Release();
        return false;
    }

    // The input is the frame's luma, 8 bit gray: under D3D11 the unit takes gray, NV12 or BGRA
    // (measured on an RTX 5090: 61, 103, 87), and SteamVR's frames are usually RGBA.
    uint32_t count = 0;
    m_api.nvOFGetSurfaceFormatCountD3D11(m_handle, NV_OF_BUFFER_USAGE_INPUT, NV_OF_MODE_OPTICALFLOW, &count);
    std::vector<DXGI_FORMAT> formats(count);
    if (count) {
        m_api.nvOFGetSurfaceFormatD3D11(
            m_handle, NV_OF_BUFFER_USAGE_INPUT, NV_OF_MODE_OPTICALFLOW, formats.data()
        );
    }
    if (std::find(formats.begin(), formats.end(), DXGI_FORMAT_R8_UNORM) == formats.end()) {
        std::string list;
        for (DXGI_FORMAT f : formats) {
            list += " " + std::to_string((int)f);
        }
        Error(
            "PyroWave motion vectors: the optical flow unit takes no gray input (takes%s), not "
            "sending them\n",
            list.c_str()
        );
        Release();
        return false;
    }

    // The luma conversion, compiled here so the build needs no shader compiler.
    static const char kToGray[] = R"(
Texture2D<float4> frame : register(t0);
RWTexture2D<unorm float> gray : register(u0);
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    const uint2 p = id.xy * SCALE;
    float3 rgb = float3(0, 0, 0);
    [unroll] for (uint y = 0; y < SCALE; y++) {
        [unroll] for (uint x = 0; x < SCALE; x++) {
            rgb += frame[p + uint2(x, y)].rgb;
        }
    }
    rgb /= SCALE * SCALE;
    gray[id.xy] = dot(rgb, float3(0.2126, 0.7152, 0.0722));
}
)";
    // The standard deviation of the gray input over each cell (kCell texels of the half resolution
    // input). Reads past the edge return 0 in D3D11, which only touches the last row and column.
    static const char kCellContrast[] = R"(
Texture2D<float> gray : register(t0);
RWTexture2D<float> contrast : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    const uint2 base = id.xy * CELL;
    float s = 0, s2 = 0;
    [unroll] for (uint y = 0; y < CELL; y++) {
        [unroll] for (uint x = 0; x < CELL; x++) {
            const float v = gray[base + uint2(x, y)];
            s += v;
            s2 += v * v;
        }
    }
    const float n = CELL * CELL;
    const float mean = s / n;
    contrast[id.xy] = sqrt(max(s2 / n - mean * mean, 0.0));
}
)";
    // The cells sent, made on the GPU from the optical flow output as Collect made them on the CPU
    // (2-4 ms of the encoder thread, which the frame waited for, 2026-10-13): per cell the
    // average of its FLOWK x FLOWK vectors that pass the forward-backward check, back to picture
    // pixels (integer division as on the CPU), flat cells unreliable, rounded to MotionStep.
    // xy the cell, z consistent vectors | checked vectors << 16, w 1 = none consistent, 2 = flat.
    static const char kCellVectors[] = R"(
cbuffer Params : register(b0) {
    int check;
    int scale;
    float flatContrast;
    int pad;
};
Texture2D<int2> forward : register(t0);
Texture2D<int2> backward : register(t1);
Texture2D<float> contrast : register(t2);
RWTexture2D<int4> cells : register(u0);
// lround: halves away from zero.
int RoundAway(float v) {
    return v >= 0 ? int(floor(v + 0.5)) : -int(floor(-v + 0.5));
}
int Quantize(int v) {
    const int steps = v >= 0 ? (v + STEP / 2) / STEP : -((-v + STEP / 2) / STEP);
    return clamp(steps * STEP, -32764, 32764);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint gw, gh, fw, fh;
    cells.GetDimensions(gw, gh);
    forward.GetDimensions(fw, fh);
    if (id.x >= gw || id.y >= gh) return;
    int2 v[FLOWK * FLOWK];
    int n = 0, checked = 0;
    const int y1 = min(int(id.y + 1) * FLOWK, int(fh));
    for (int y = int(id.y) * FLOWK; y < y1; y++) {
        for (int x = int(id.x) * FLOWK; x < int(id.x + 1) * FLOWK; x++) {
            const int2 f = forward.Load(int3(x, y, 0));
            if (check != 0) {
                const float fx = f.x / 32.0, fy = f.y / 32.0;
                const int bx = clamp(x + RoundAway(fx / FLOWGRID), 0, int(fw) - 1);
                const int by = clamp(y + RoundAway(fy / FLOWGRID), 0, int(fh) - 1);
                const int2 b = backward.Load(int3(bx, by, 0));
                const float ex = fx + b.x / 32.0, ey = fy + b.y / 32.0;
                checked++;
                if (sqrt(ex * ex + ey * ey) > max(1.0, 0.15 * sqrt(fx * fx + fy * fy))) continue;
            }
            v[n] = f;
            n++;
        }
    }
    // The largest group of vectors that agree within AGREE: a cell on the edge between two motions
    // has two groups, and their mean fits neither (seen as doubled edges with grid 2, 2026-10-16).
    int best = 0, bestCount = 0;
    for (int i = 0; i < n; i++) {
        int c = 0;
        for (int j = 0; j < n; j++) {
            c += abs(v[i].x - v[j].x) + abs(v[i].y - v[j].y) <= AGREE ? 1 : 0;
        }
        if (c > bestCount) {
            bestCount = c;
            best = i;
        }
    }
    int sx = 0, sy = 0, m = 0;
    for (int k = 0; k < n; k++) {
        if (abs(v[best].x - v[k].x) + abs(v[best].y - v[k].y) <= AGREE) {
            sx += v[k].x;
            sy += v[k].y;
            m++;
        }
    }
    // .z: the vectors that passed, 0x8000 on a flat cell, the vectors checked << 16.
    const bool flat = contrast[id.xy] < flatContrast;
    int4 o = int4(UNRELIABLE, 0, n | (flat ? 0x8000 : 0) | (checked << 16), 0);
    if (n == 0 || 2 * m <= n) {
        // None passed, or no group holds the majority.
        o.w = 1;
    } else if (flat) {
        o.w = 2;
    } else {
        o.x = Quantize(clamp(sx * scale / m, -32767, 32767));
        o.y = Quantize(clamp(sy * scale / m, -32767, 32767));
    }
    cells[id.xy] = o;
}
)";
    // Setting "check against the surroundings", after kCellVectors: a reliable cell more than NBL
    // (S10.5) off the median of the reliable cells around it (NBR cells each way, every NBS-th, the
    // same eye) is made unreliable (w 3), unless NBAGREE of its direct neighbours agree with it. On
    // repetitive patterns the flow often matches a period
    // off, and those cells disagree with the floor or wall they lie on (2026-10-16, Subnautica's
    // grated floors). As NeighbourhoodCheckOnCpu.
    static const char kNeighbourhoodCheck[] = R"(
Texture2D<int4> cellsIn : register(t0);
RWTexture2D<int4> cellsOut : register(u0);
#define NBSIDE (2 * (NBR / NBS) + 1)
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint gw, gh;
    cellsOut.GetDimensions(gw, gh);
    if (id.x >= gw || id.y >= gh) return;
    int4 c = cellsIn.Load(int3(id.xy, 0));
    if (c.x != UNRELIABLE) {
        const int half = int(gw) / 2;
        const int x0 = int(id.x) < half ? 0 : half, x1 = int(id.x) < half ? half : int(gw);
        int vx[NBSIDE * NBSIDE], vy[NBSIDE * NBSIDE];
        int n = 0;
        for (int dy = -NBR; dy <= NBR; dy += NBS) {
            for (int dx = -NBR; dx <= NBR; dx += NBS) {
                const int x = int(id.x) + dx, y = int(id.y) + dy;
                if (x < x0 || x >= x1 || y < 0 || y >= int(gh)) continue;
                const int4 o = cellsIn.Load(int3(x, y, 0));
                if (o.x == UNRELIABLE) continue;
                vx[n] = o.x;
                vy[n] = o.y;
                n++;
            }
        }
        if (n >= NBMIN) {
            // The values of rank n / 2, as std::nth_element finds them.
            const int r = n / 2;
            int mx = 0, my = 0;
            for (int i = 0; i < n; i++) {
                int lx = 0, ex = 0, ly = 0, ey = 0;
                for (int j = 0; j < n; j++) {
                    lx += vx[j] < vx[i] ? 1 : 0;
                    ex += vx[j] == vx[i] ? 1 : 0;
                    ly += vy[j] < vy[i] ? 1 : 0;
                    ey += vy[j] == vy[i] ? 1 : 0;
                }
                if (lx <= r && r < lx + ex) mx = vx[i];
                if (ly <= r && r < ly + ey) my = vy[i];
            }
            int agree = 0;
            for (int ay = -1; ay <= 1; ay++) {
                for (int ax = -1; ax <= 1; ax++) {
                    const int x = int(id.x) + ax, y = int(id.y) + ay;
                    if ((ax == 0 && ay == 0) || x < x0 || x >= x1 || y < 0 || y >= int(gh)) continue;
                    const int4 o = cellsIn.Load(int3(x, y, 0));
                    if (o.x != UNRELIABLE && abs(o.x - c.x) <= NBL && abs(o.y - c.y) <= NBL) agree++;
                }
            }
            if (agree < NBAGREE && (abs(c.x - mx) > NBL || abs(c.y - my) > NBL)) {
                c.x = UNRELIABLE;
                c.y = 0;
                c.w = 3;
            }
        }
    }
    cellsOut[id.xy] = c;
}
)";
    // The field the choice compares against, made on the GPU as the headset makes it from the
    // vectors (its fxRotationField, fxFillUnreliable and fxMedian): per cell the head rotation
    // motion, unreliable cells filled from their reliable neighbours, then a 3x3 median with the
    // rotation taken out and a dead zone. On the CPU this took 10-15 ms per frame on the encoder
    // thread (2026-10-10), enough to hold up the next frame.
#define ALVR_FIELD_PARAMS                                                                        \
    "cbuffer FieldParams : register(b0) {\n"                                                     \
    "    float4 rot0; float4 rot1; float4 rot2;\n"                                               \
    "    float4 tanL; float4 tanR;\n"                                                            \
    "    float2 frameSize; float2 eyeSizeRatio;\n"                                               \
    "    float cellPixels; int cellsPerEye; int lutSize; float deadzone;\n"                      \
    "};\n"
    static const char kRotation[] = ALVR_FIELD_PARAMS R"(
Buffer<float> lut : register(t0);
RWTexture2D<float2> rotationOut : register(u0);
float Lut(int table, float x) {
    const float f = saturate(x) * (lutSize - 1);
    const int i = min(int(f), lutSize - 2);
    const float a = lut[table * lutSize + i], b = lut[table * lutSize + i + 1];
    return lerp(a, b, f - i);
}
[numthreads(16, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    rotationOut.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const int eye = int(id.x) / cellsPerEye;
    const int local = int(id.x) - eye * cellsPerEye;
    const float eyeWidth = frameSize.x * 0.5;
    const float2 p = float2(eye * eyeWidth + (local + 0.5) * cellPixels, (id.y + 0.5) * cellPixels);
    const float2 t = p / frameSize;
    // The headset renderer's TextureToEyeUV: the right eye's foveation is mirrored.
    const float2 c = float2(eye == 0 ? t.x * 2.0 : (1.0 - t.x) * 2.0, t.y);
    float2 e = c;
    if (lutSize > 0) {
        const float2 cn = c / eyeSizeRatio;
        e = float2(Lut(2, cn.x), Lut(3, cn.y));
    }
    const float4 tn = eye == 0 ? tanL : tanR;
    const float u = eye == 0 ? e.x : 1.0 - e.x;
    const float3 d = float3(lerp(-tn.x, tn.y, u), lerp(tn.z, -tn.w, e.y), -1.0);
    const float3 o = float3(dot(rot0.xyz, d), dot(rot1.xyz, d), dot(rot2.xyz, d));
    if (o.z > -1e-3) {
        rotationOut[id.xy] = float2(0, 0);
        return;
    }
    const float2 to = o.xy / -o.z;
    const float uOld = (to.x + tn.x) / (tn.x + tn.y);
    const float vOld = (tn.z - to.y) / (tn.z + tn.w);
    const float2 eo = float2(eye == 0 ? uOld : 1.0 - uOld, vOld);
    float2 co = eo;
    if (lutSize > 0) {
        // Outside the frame the tables clamp: the motion saturates at the frame edge.
        co = float2(Lut(0, eo.x), Lut(1, eo.y)) * eyeSizeRatio;
    }
    const float2 tOld = float2(eye == 0 ? co.x * 0.5 : 1.0 - co.x * 0.5, co.y);
    rotationOut[id.xy] = p - tOld * frameSize;
}
)";
    static const char kFill[] = ALVR_FIELD_PARAMS R"(
Texture2D<float4> motion : register(t0);
Texture2D<float2> rotation : register(t1);
RWTexture2D<float2> filled : register(u0);
[numthreads(16, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    filled.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const float4 own = motion[id.xy];
    if (own.b > 0.5) {
        filled[id.xy] = own.rg;
        return;
    }
    const int eye = int(id.x) / cellsPerEye;
    const int x0 = eye * cellsPerEye, x1 = x0 + cellsPerEye - 1;
    for (int r = 1; r <= 6; r++) {
        float2 sum = float2(0, 0);
        float n = 0;
        for (int dy = -r; dy <= r; dy++) {
            for (int dx = -r; dx <= r; dx++) {
                if (max(abs(dx), abs(dy)) != r) continue;
                const int2 q = int2(id.xy) + int2(dx, dy);
                if (q.x < x0 || q.x > x1 || q.y < 0 || q.y >= int(h)) continue;
                const float4 m = motion[q];
                if (m.b > 0.5) {
                    sum += m.rg - rotation[q];
                    n += 1;
                }
            }
        }
        if (n > 0) {
            filled[id.xy] = sum / n + rotation[id.xy];
            return;
        }
    }
    filled[id.xy] = rotation[id.xy];
}
)";
    static const char kMedian[] = ALVR_FIELD_PARAMS R"(
Texture2D<float2> filled : register(t0);
Texture2D<float2> rotation : register(t1);
RWTexture2D<float4> field : register(u0);
[numthreads(16, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    field.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const int eye = int(id.x) / cellsPerEye;
    const int x0 = eye * cellsPerEye, x1 = x0 + cellsPerEye - 1;
    float xs[9], ys[9];
    int n = 0;
    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
            const int2 q = int2(clamp(int(id.x) + dx, x0, x1), clamp(int(id.y) + dy, 0, int(h) - 1));
            const float2 m = filled[q];
            xs[n] = m.x;
            ys[n] = m.y;
            n++;
        }
    }
    // Partial selection sort up to the median.
    for (int i = 0; i <= 4; i++) {
        for (int j = i + 1; j < 9; j++) {
            if (xs[j] < xs[i]) { const float t = xs[i]; xs[i] = xs[j]; xs[j] = t; }
            if (ys[j] < ys[i]) { const float t = ys[i]; ys[i] = ys[j]; ys[j] = t; }
        }
    }
    const float2 rot = rotation[id.xy];
    float2 scene = float2(xs[4], ys[4]) - rot;
    if (length(scene) < deadzone) scene = float2(0, 0);
    field[id.xy] = float4(scene, rot);
}
)";
    // The motion choice, as fxSelectMotion (FrameExtrapolation.metal) makes it on the headset, on
    // the half resolution gray inputs of the two frames instead of the decoded frames' lowpass
    // level 0 (the same resolution), with the three candidates the headset uses: the field, head
    // rotation only, none. One thread per kChoiceBlock x kChoiceBlock picture pixels.
    static const char kSelect[] = R"(
cbuffer Params : register(b0) {
    float2 frameSize;
    float cellPixels;
    int cellsPerEye;
    int gridRows;
    int iterations;
    int samplesPerSide;
    int block;
    float2 graySize;
    float grayPerPixel;
    float pad;
};
Texture2D<float> cur : register(t0);
Texture2D<float> prev : register(t1);
Texture2D<float4> field : register(t2);
SamplerState linearClamp : register(s0);
RWTexture2D<uint> choice : register(u0);
float4 Field(float2 p, int eye) {
    const float eyeWidth = frameSize.x * 0.5;
    const float2 grid = float2(2 * cellsPerEye, gridRows);
    const float gx = clamp((p.x - eye * eyeWidth) / cellPixels, 0.5, cellsPerEye - 0.5) + eye * cellsPerEye;
    const float gy = clamp(p.y / cellPixels, 0.5, grid.y - 0.5);
    return field.SampleLevel(linearClamp, float2(gx, gy) / grid, 0);
}
[numthreads(16, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    choice.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const float2 y = float2(id.xy) * block + block * 0.5;
    const float eyeWidth = frameSize.x * 0.5;
    const int eye = y.x >= eyeWidth ? 1 : 0;
    const float2 lo = float2(eye * eyeWidth + 0.5, 0.5);
    const float2 hi = float2((eye + 1) * eyeWidth - 0.5, frameSize.y - 0.5);
    const float a = 0.5;
    const float2 rot = Field(y, eye).ba;
    float2 x = y;
    for (int i = 0; i < iterations; i++) x = y + a * Field(x, eye).rg;
    float2 cand[3];
    cand[0] = Field(x, eye).rg + rot;
    cand[1] = rot;
    cand[2] = float2(0, 0);
    float best = 0;
    uint chosen = 0;
    const int step = samplesPerSide >= 3 ? 4 : 8;
    [unroll] for (int k = 0; k < 3; k++) {
        const float2 t = cand[k];
        const float2 xc = clamp(y + a * (t - rot), lo, hi);
        const float2 pc = clamp(xc - t, lo, hi);
        float cost = 0, lmin = 1, lmax = 0;
        for (int oy = -4; oy <= 4; oy += step) {
            for (int ox = -4; ox <= 4; ox += step) {
                const float2 o = float2(ox, oy);
                const float lc = cur.SampleLevel(linearClamp, (xc + o) * grayPerPixel / graySize, 0);
                cost += abs(lc - prev.SampleLevel(linearClamp, (pc + o) * grayPerPixel / graySize, 0));
                lmin = min(lmin, lc);
                lmax = max(lmax, lc);
            }
        }
        // As on the headset: another candidate only where it fits clearly better than the field,
        // and only where the samples show structure.
        if (k == 0 || (lmax - lmin >= 0.03 && cost < best * 0.35 - 0.04)) {
            best = cost;
            chosen = k;
        }
    }
    choice[id.xy] = chosen;
}
)";
    // Setting "check repetitive patterns", after kNeighbourhoodCheck, kPatternPasses times. On grids
    // and perforated plates optical flow locks onto matches one or more periods off, in groups of
    // cells (Subnautica's floors, 2026-10-16: (16,16), (48,-12) px where the floor moved (-3,4)).
    // Per cell the median of the reliable cells around (PTR each way, every PTS-th, same eye) is
    // the prior; the frames are matched again around it (+-6 px in 2 px steps, then +-1 px: the
    // cell's gray texels and one around, the older frame sampled at the vector). A reliable cell
    // off the prior takes the match when it is within 2x (+1/255) of its own vector's, which a
    // repetitive pattern always is, and one period further matches as well (PTPERIOD, w 4); an
    // unreliable cell takes it within 8/255, a flat one the best of it and the reliable cells
    // around (PTFR, PTFRATIO) (w 5). Vectors:
    // the newer frame's texel p is the older frame's p + v (S10.5 picture pixels).
    static const char kPatternCheck[] = R"(
Texture2D<int4> cellsIn : register(t0);
Texture2D<float> newer : register(t1);
Texture2D<float> older : register(t2);
// The motion head rotation alone explains per cell (kRotation: newer minus older position, so the
// negative of a vector), valid with haveRotation.
Texture2D<float2> rotation : register(t3);
cbuffer PatternParams : register(b0) {
    int haveRotation;
    int3 patternPad;
};
SamplerState linearClamp : register(s0);
RWTexture2D<int4> cellsOut : register(u0);

int Quantize(int v) {
    const int steps = v >= 0 ? (v + STEP / 2) / STEP : -((-v + STEP / 2) / STEP);
    return clamp(steps * STEP, -32764, 32764);
}
// Mean absolute difference over the cell's texels and one around, v in picture pixels.
float Cost(int2 cell, float2 v, uint tw, uint th) {
    const float2 off = v / SCALE;
    float sum = 0;
    for (int ty = -1; ty < CELL + 1; ty++) {
        for (int tx = -1; tx < CELL + 1; tx++) {
            const int2 t = clamp(cell * CELL + int2(tx, ty), int2(0, 0), int2(int(tw) - 1, int(th) - 1));
            const float2 uv = (float2(t) + 0.5 + off) / float2(tw, th);
            sum += abs(newer.Load(int3(t, 0)) - older.SampleLevel(linearClamp, uv, 0));
        }
    }
    return sum / ((CELL + 2) * (CELL + 2));
}
// The median of the reliable cells within r (every s-th, the same eye); false with fewer than 5.
// r / s is at most 2 (5x5 cells).
bool Prior(int2 cell, int gw, int gh, int r, int s, out int2 m) {
    const int half = gw / 2;
    const int x0 = cell.x < half ? 0 : half, x1 = cell.x < half ? half : gw;
    int vx[25], vy[25];
    int n = 0;
    for (int dy = -r; dy <= r; dy += s) {
        for (int dx = -r; dx <= r; dx += s) {
            const int x = cell.x + dx, y = cell.y + dy;
            if (x < x0 || x >= x1 || y < 0 || y >= gh) continue;
            const int4 o = cellsIn.Load(int3(x, y, 0));
            if (o.x == UNRELIABLE) continue;
            vx[n] = o.x;
            vy[n] = o.y;
            n++;
        }
    }
    m = int2(0, 0);
    if (n < 5) return false;
    // The values of rank n / 2, as std::nth_element finds them.
    const int k = n / 2;
    for (int i = 0; i < n; i++) {
        int lx = 0, ex = 0, ly = 0, ey = 0;
        for (int j = 0; j < n; j++) {
            lx += vx[j] < vx[i] ? 1 : 0;
            ex += vx[j] == vx[i] ? 1 : 0;
            ly += vy[j] < vy[i] ? 1 : 0;
            ey += vy[j] == vy[i] ? 1 : 0;
        }
        if (lx <= k && k < lx + ex) m.x = vx[i];
        if (ly <= k && k < ly + ey) m.y = vy[i];
    }
    return true;
}
// The best match within +-6 px of the prior (S10.5): 2 px steps, then +-1 px around the best.
float2 Search(int2 cell, int2 prior, uint tw, uint th, out float best) {
    const float2 p = float2(prior) / 32.0;
    best = 1e30;
    float2 bestV = p;
    for (int sy = -6; sy <= 6; sy += 2) {
        for (int sx = -6; sx <= 6; sx += 2) {
            const float2 v = p + float2(sx, sy);
            const float cost = Cost(cell, v, tw, th);
            if (cost < best) { best = cost; bestV = v; }
        }
    }
    const float2 centre = bestV;
    for (int fy = -1; fy <= 1; fy++) {
        for (int fx = -1; fx <= 1; fx++) {
            if (fx == 0 && fy == 0) continue;
            const float2 v = centre + float2(fx, fy);
            const float cost = Cost(cell, v, tw, th);
            if (cost < best) { best = cost; bestV = v; }
        }
    }
    return bestV;
}
bool Near(int2 a, int2 b) {
    return abs(a.x - b.x) <= 96 && abs(a.y - b.y) <= 96;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint gw, gh, tw, th;
    cellsOut.GetDimensions(gw, gh);
    newer.GetDimensions(tw, th);
    if (id.x >= gw || id.y >= gh) return;
    const int2 cell = int2(id.xy);
    int4 c = cellsIn.Load(int3(cell, 0));
    const bool reliable = c.x != UNRELIABLE;
    int2 local;
    const bool haveLocal = Prior(cell, int(gw), int(gh), PTR, PTS, local);
    // A pattern area bigger than the local window can be a period off as a whole (a Subnautica hex
    // floor, 16x26 cells 75 px off at a fast head turn, 2026-10-16), and then the local median is
    // off too. Head rotation explains most of such motion to a few pixels (parallax aside): the
    // motion it alone causes is a second prior, which wins ties.
    const int2 turn = int2(round(-rotation.Load(int3(cell, 0)) * 32.0));
    if (haveLocal) {
        if (c.w == 2) {
            // Flat: the surroundings' motion, or a reliable cell's around it that matches clearly
            // better (the cell's texels and one around, so the older frame at the vector shows
            // whether the plain area is still there). The median as it is: searching around it cost
            // most of this check's time and found nothing a plain area could show.
            float2 bestV = float2(local) / 32.0;
            float best = Cost(cell, bestV, tw, th);
            const int half = int(gw) / 2;
            const int x0 = cell.x < half ? 0 : half, x1 = cell.x < half ? half : int(gw);
            for (int dy = -PTFR; dy <= PTFR; dy++) {
                for (int dx = -PTFR; dx <= PTFR; dx++) {
                    const int x = cell.x + dx, y = cell.y + dy;
                    if (x < x0 || x >= x1 || y < 0 || y >= int(gh)) continue;
                    const int4 o = cellsIn.Load(int3(x, y, 0));
                    if (o.x == UNRELIABLE || Near(o.xy, int2(round(bestV * 32.0)))) continue;
                    const float cost = Cost(cell, float2(o.xy) / 32.0, tw, th);
                    if (cost < best * PTFRATIO) {
                        best = cost;
                        bestV = float2(o.xy) / 32.0;
                    }
                }
            }
            c.x = Quantize(int(round(bestV.x * 32.0)));
            c.y = Quantize(int(round(bestV.y * 32.0)));
            c.w = 5;
        } else {
            const bool checkLocal = !reliable || !Near(c.xy, local);
            const bool checkTurn = haveRotation != 0 && !Near(turn, local) && (!reliable || !Near(c.xy, turn));
            if (checkLocal || checkTurn) {
                float costLocal = 1e30, costTurn = 1e30;
                float2 vLocal = float2(0, 0), vTurn = float2(0, 0);
                if (checkLocal) vLocal = Search(cell, local, tw, th, costLocal);
                if (checkTurn) vTurn = Search(cell, turn, tw, th, costTurn);
                const bool useTurn = checkTurn && costTurn <= costLocal * 1.1 + 0.5 / 255.0;
                const float best = useTurn ? costTurn : costLocal;
                const float2 bestV = useTurn ? vTurn : vLocal;
                // Against the cell's own vector the rotation prior must match more closely (1.25x):
                // where the head also moved (parallax) it is a few pixels off, and in weak texture a
                // looser bound would take it.
                const float own = reliable ? Cost(cell, float2(c.xy) / 32.0, tw, th) : 0.0;
                bool take = reliable
                    ? best <= own * (useTurn ? 1.25 : 2.0) + 1.0 / 255.0
                    : best <= 8.0 / 255.0;
                if (take && reliable) {
                    // A pattern repeats: one period further on either side matches too. An object
                    // moving against its surroundings does not.
                    const float2 ownV = float2(c.xy) / 32.0;
                    const float2 d = ownV - bestV;
                    const float period = min(Cost(cell, bestV - d, tw, th), Cost(cell, ownV + d, tw, th));
                    take = period <= own * PTPERIOD + 1.0 / 255.0;
                }
                if (take) {
                    c.x = Quantize(int(round(bestV.x * 32.0)));
                    c.y = Quantize(int(round(bestV.y * 32.0)));
                    c.w = reliable ? 4 : 5;
                }
            }
        }
    }
    cellsOut[id.xy] = c;
}
)";
    using CompileFn = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**
    );
    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = compiler ? reinterpret_cast<CompileFn>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    // SCALE: picture pixels per gray texel; CELL: gray texels per cell.
    const std::string scaleText = std::to_string(m_scale), cellText = std::to_string(cellPixels / m_scale);
    // FLOWK: optical flow vectors per cell side; UNRELIABLE, STEP: as PyroWaveStripes.
    const std::string flowKText = std::to_string(cellPixels / (m_flowGrid * m_scale));
    const std::string flowGridText = std::to_string(m_flowGrid) + ".0";
    // AGREE: vectors of a cell within 1.5 picture pixels of each other (L1, S10.5 of the flow input).
    const std::string agreeText = std::to_string(48 / m_scale);
    const std::string unreliableText = std::to_string(int(PyroWaveStripes::MotionUnreliable));
    const std::string stepText = std::to_string(int(PyroWaveStripes::MotionStep));
    const std::string nbrText = std::to_string(kNeighbourhoodRadius), nbsText = std::to_string(kNeighbourhoodStride);
    const std::string nblText = std::to_string(kNeighbourhoodLimit), nbminText = std::to_string(kNeighbourhoodMin);
    const std::string ptrText = std::to_string(kPatternRadius), ptsText = std::to_string(kPatternStride);
    const std::string nbaText = std::to_string(kNeighbourhoodAgree), ptfrText = std::to_string(kPatternFlatRadius);
    struct Macro {
        const char* name;
        const char* definition;
    };
    const Macro macros[] = { { "SCALE", scaleText.c_str() },          { "CELL", cellText.c_str() },
                             { "FLOWK", flowKText.c_str() },          { "UNRELIABLE", unreliableText.c_str() },
                             { "STEP", stepText.c_str() },            { "FLOWGRID", flowGridText.c_str() },
                             { "AGREE", agreeText.c_str() },          { "NBR", nbrText.c_str() },
                             { "NBS", nbsText.c_str() },              { "NBL", nblText.c_str() },
                             { "NBMIN", nbminText.c_str() },          { "PTR", ptrText.c_str() },
                             { "PTS", ptsText.c_str() },              { "NBAGREE", nbaText.c_str() },
                             { "PTPERIOD", kPatternPeriodRatio },    { "PTFR", ptfrText.c_str() },
                             { "PTFRATIO", kPatternFlatRatio },
                             { nullptr, nullptr } };
    auto build = [&](const char* source, size_t size, const char* name, ComPtr<ID3D11ComputeShader>& shader) {
        ComPtr<ID3DBlob> code, errors;
        const bool ok = compile
            && SUCCEEDED(compile(source, size, name, macros, nullptr, "main", "cs_5_0", 0, 0, &code, &errors))
            && SUCCEEDED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader));
        // The blobs belong to the compiler DLL: they are released here, before it is unloaded.
        return ok;
    };
    const bool shadersOk = build(kToGray, sizeof(kToGray) - 1, "ToGray", m_toGray)
        && build(kCellContrast, sizeof(kCellContrast) - 1, "CellContrast", m_cellContrast);
    // Without it the cells are made on the CPU as before.
    const bool cellsShaderOk = build(kCellVectors, sizeof(kCellVectors) - 1, "CellVectors", m_cellsCs);
    const bool neighbourhoodShaderOk = Settings::Instance().m_pyroWaveMotionNeighbourhoodCheck
        && build(kNeighbourhoodCheck, sizeof(kNeighbourhoodCheck) - 1, "NeighbourhoodCheck", m_neighbourhoodCs);
    const bool patternShaderOk = Settings::Instance().m_pyroWaveMotionPatternCheck
        && build(kPatternCheck, sizeof(kPatternCheck) - 1, "PatternCheck", m_patternCs);
    // Without it the vectors still go out, only the choice does not.
    const bool selectOk = build(kSelect, sizeof(kSelect) - 1, "SelectMotion", m_select)
        && build(kRotation, sizeof(kRotation) - 1, "RotationField", m_rotationCs)
        && build(kFill, sizeof(kFill) - 1, "FillUnreliable", m_fillCs)
        && build(kMedian, sizeof(kMedian) - 1, "MedianField", m_medianCs);
    if (compiler) {
        FreeLibrary(compiler);
    }
    if (!shadersOk) {
        Error("PyroWave motion vectors: cannot build the luma shaders, not sending them\n");
        Release();
        return false;
    }
    m_api.nvOFGetSurfaceFormatCountD3D11(m_handle, NV_OF_BUFFER_USAGE_OUTPUT, NV_OF_MODE_OPTICALFLOW, &count);
    std::vector<DXGI_FORMAT> outputFormats(count);
    if (count) {
        m_api.nvOFGetSurfaceFormatD3D11(
            m_handle, NV_OF_BUFFER_USAGE_OUTPUT, NV_OF_MODE_OPTICALFLOW, outputFormats.data()
        );
    }
    if (outputFormats.empty()) {
        Error("PyroWave motion vectors: no optical flow output format, not sending them\n");
        Release();
        return false;
    }

    NV_OF_INIT_PARAMS init = {};
    init.width = (uint32_t)(width / m_scale);
    init.height = (uint32_t)(height / m_scale);
    init.outGridSize = m_flowGrid == 1 ? NV_OF_OUTPUT_VECTOR_GRID_SIZE_1
        : m_flowGrid == 2             ? NV_OF_OUTPUT_VECTOR_GRID_SIZE_2
                                      : NV_OF_OUTPUT_VECTOR_GRID_SIZE_4;
    init.hintGridSize = NV_OF_HINT_VECTOR_GRID_SIZE_UNDEFINED;
    init.mode = NV_OF_MODE_OPTICALFLOW;
    // Setting "optical flow level"; slow is the best quality.
    const uint32_t level = Settings::Instance().m_pyroWaveMotionLevel;
    init.perfLevel = level == NV_OF_PERF_LEVEL_FAST     ? NV_OF_PERF_LEVEL_FAST
        : level == NV_OF_PERF_LEVEL_MEDIUM              ? NV_OF_PERF_LEVEL_MEDIUM
                                                        : NV_OF_PERF_LEVEL_SLOW;
    // Both directions, for the forward-backward check in Collect: a vector counts only if the flow
    // back from where it points returns to its start. Repetitive texture such as a line of text
    // matches a few pixels off almost as well, and those vectors fail the check.
    // Setting "check both directions" off: forward only, about half the time.
    const bool bothWanted = Settings::Instance().m_pyroWaveMotionBothDirections;
    init.predDirection = bothWanted ? NV_OF_PRED_DIRECTION_BOTH : NV_OF_PRED_DIRECTION_FORWARD;
    init.inputBufferFormat = NV_OF_BUFFER_FORMAT_GRAYSCALE8;
    NV_OF_STATUS status = m_api.nvOFInit(m_handle, &init);
    m_bidirectional = bothWanted && status == NV_OF_SUCCESS;
    if (bothWanted && !m_bidirectional) {
        Info("PyroWave motion vectors: no backward flow (%d), sending forward vectors unchecked\n", (int)status);
        init.predDirection = NV_OF_PRED_DIRECTION_FORWARD;
        status = m_api.nvOFInit(m_handle, &init);
    }
    if (status != NV_OF_SUCCESS && m_flowGrid != 4) {
        // A finer grid the driver does not offer: the usual one instead of no vectors at all.
        Info("PyroWave motion vectors: optical flow grid %d not available (%d), using 4\n", m_flowGrid, (int)status);
        Release();
        m_flowGrid = 4;
        return Initialize(device, context, frameFormat, width, height, cellPixels);
    }
    if (status != NV_OF_SUCCESS) {
        Error("PyroWave motion vectors: optical flow init failed (%d), not sending them\n", (int)status);
        Release();
        return false;
    }

    m_width = width;
    m_height = height;
    m_flowWidth = (width / m_scale + m_flowGrid - 1) / m_flowGrid;
    m_flowHeight = (height / m_scale + m_flowGrid - 1) / m_flowGrid;
    m_cellPixels = cellPixels;
    m_gridWidth = width / cellPixels;
    m_gridHeight = (height + cellPixels - 1) / cellPixels;
    m_grid.resize(size_t(m_gridWidth) * m_gridHeight * 2);

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = (UINT)width;
    desc.Height = (UINT)height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = frameFormat;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &m_rgba))
        || FAILED(device->CreateShaderResourceView(m_rgba.Get(), nullptr, &m_rgbaView))) {
        Error("PyroWave motion vectors: cannot create the frame copy, not sending them\n");
        Release();
        return false;
    }
    desc.Width = (UINT)(width / m_scale);
    desc.Height = (UINT)(height / m_scale);
    desc.Format = DXGI_FORMAT_R8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    for (int i = 0; i < 2; i++) {
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &m_inputs[i]))
            || FAILED(device->CreateUnorderedAccessView(m_inputs[i].Get(), nullptr, &m_inputViews[i]))
            || FAILED(device->CreateShaderResourceView(m_inputs[i].Get(), nullptr, &m_inputSrvs[i]))
            || m_api.nvOFRegisterResourceD3D11(m_handle, m_inputs[i].Get(), &m_inputHandles[i])
                != NV_OF_SUCCESS) {
            Error("PyroWave motion vectors: cannot create the input textures, not sending them\n");
            Release();
            return false;
        }
    }
    desc.Width = (UINT)m_gridWidth;
    desc.Height = (UINT)m_gridHeight;
    desc.Format = DXGI_FORMAT_R32_FLOAT;
    desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &m_contrast))
        || FAILED(device->CreateUnorderedAccessView(m_contrast.Get(), nullptr, &m_contrastView))) {
        Error("PyroWave motion vectors: cannot create the contrast texture, not sending them\n");
        Release();
        return false;
    }
    {
        D3D11_TEXTURE2D_DESC staging = desc;
        staging.Usage = D3D11_USAGE_STAGING;
        staging.BindFlags = 0;
        staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device->CreateTexture2D(&staging, nullptr, &m_contrastStaging))) {
            Error("PyroWave motion vectors: cannot create the contrast readback, not sending them\n");
            Release();
            return false;
        }
    }
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    desc.Width = (UINT)m_flowWidth;
    desc.Height = (UINT)m_flowHeight;
    desc.Format = outputFormats[0];
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &m_output))
        || m_api.nvOFRegisterResourceD3D11(m_handle, m_output.Get(), &m_outputHandle) != NV_OF_SUCCESS
        || (m_bidirectional
            && (FAILED(device->CreateTexture2D(&desc, nullptr, &m_backward))
                || m_api.nvOFRegisterResourceD3D11(m_handle, m_backward.Get(), &m_backwardHandle)
                    != NV_OF_SUCCESS))) {
        Error("PyroWave motion vectors: cannot create the output texture, not sending them\n");
        Release();
        return false;
    }
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    D3D11_QUERY_DESC query = { D3D11_QUERY_EVENT, 0 };
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &m_staging))
        || (m_bidirectional && FAILED(device->CreateTexture2D(&desc, nullptr, &m_backwardStaging)))
        || FAILED(device->CreateQuery(&query, &m_done))) {
        Error("PyroWave motion vectors: cannot create the readback, not sending them\n");
        Release();
        return false;
    }
    {
        // Diagnosis only: without them Submit simply does not time its stages.
        D3D11_QUERY_DESC disjoint = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
        D3D11_QUERY_DESC stamp = { D3D11_QUERY_TIMESTAMP, 0 };
        bool ok = SUCCEEDED(device->CreateQuery(&disjoint, &m_tsDisjoint));
        for (auto& q : m_ts) {
            ok = ok && SUCCEEDED(device->CreateQuery(&stamp, &q));
        }
        if (!ok) {
            m_tsDisjoint.Reset();
        }
    }
    // The cells on the GPU (kCellVectors): views of the flow and the contrast, the cells and their
    // readback. Without them Collect makes the cells on the CPU from the flow readback.
    {
        D3D11_TEXTURE2D_DESC cd = {};
        cd.Width = (UINT)m_gridWidth;
        cd.Height = (UINT)m_gridHeight;
        cd.MipLevels = 1;
        cd.ArraySize = 1;
        cd.Format = DXGI_FORMAT_R32G32B32A32_SINT;
        cd.SampleDesc.Count = 1;
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        D3D11_TEXTURE2D_DESC sd = cd;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        D3D11_BUFFER_DESC pd = {};
        pd.ByteWidth = 16;
        pd.Usage = D3D11_USAGE_IMMUTABLE;
        pd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        struct CellParams {
            int check;
            int scale;
            float flatContrast;
            int pad;
        } params = { m_bidirectional ? 1 : 0, m_scale, kFlatContrast, 0 };
        D3D11_SUBRESOURCE_DATA pdData = { &params, 0, 0 };
        m_gpuCells = cellsShaderOk && outputFormats[0] == DXGI_FORMAT_R16G16_SINT
            && SUCCEEDED(device->CreateShaderResourceView(m_output.Get(), nullptr, &m_outputSrv))
            && (!m_bidirectional || SUCCEEDED(device->CreateShaderResourceView(m_backward.Get(), nullptr, &m_backwardSrv)))
            && SUCCEEDED(device->CreateShaderResourceView(m_contrast.Get(), nullptr, &m_contrastSrv))
            && SUCCEEDED(device->CreateTexture2D(&cd, nullptr, &m_cells))
            && SUCCEEDED(device->CreateUnorderedAccessView(m_cells.Get(), nullptr, &m_cellsUav))
            && SUCCEEDED(device->CreateTexture2D(&sd, nullptr, &m_cellsStaging))
            && SUCCEEDED(device->CreateBuffer(&pd, &pdData, &m_cellsParams));
        Info("PyroWave motion vectors: cells made on the %s\n", m_gpuCells ? "GPU" : "CPU");
        // The check against the surroundings writes the cells anew; on the CPU (after the readback)
        // when the GPU cannot.
        m_neighbourhoodCheck = Settings::Instance().m_pyroWaveMotionNeighbourhoodCheck;
        if (!m_gpuCells || !neighbourhoodShaderOk
            || FAILED(device->CreateShaderResourceView(m_cells.Get(), nullptr, &m_cellsSrv))
            || FAILED(device->CreateTexture2D(&cd, nullptr, &m_cellsChecked))
            || FAILED(device->CreateUnorderedAccessView(m_cellsChecked.Get(), nullptr, &m_cellsCheckedUav))) {
            m_neighbourhoodCs.Reset();
            m_cellsSrv.Reset();
            m_cellsChecked.Reset();
            m_cellsCheckedUav.Reset();
        }
        Info(
            "PyroWave motion vectors: check against the surroundings %s\n",
            !m_neighbourhoodCheck ? "off (setting)" : m_neighbourhoodCs ? "on the GPU" : "on the CPU"
        );
        // The pattern check ping-pongs between m_cells and m_cellsChecked (made above, or here when
        // the check against the surroundings is off). GPU only.
        D3D11_SAMPLER_DESC sampler = {};
        sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.MaxLOD = D3D11_FLOAT32_MAX;
        m_patternCheck = Settings::Instance().m_pyroWaveMotionPatternCheck && m_gpuCells && patternShaderOk
            && (m_cellsSrv || SUCCEEDED(device->CreateShaderResourceView(m_cells.Get(), nullptr, &m_cellsSrv)))
            && (m_cellsChecked || SUCCEEDED(device->CreateTexture2D(&cd, nullptr, &m_cellsChecked)))
            && (m_cellsCheckedUav || SUCCEEDED(device->CreateUnorderedAccessView(m_cellsChecked.Get(), nullptr, &m_cellsCheckedUav)))
            && SUCCEEDED(device->CreateShaderResourceView(m_cellsChecked.Get(), nullptr, &m_cellsCheckedSrv))
            && SUCCEEDED(device->CreateSamplerState(&sampler, &m_patternSampler));
        D3D11_BUFFER_DESC patternParams = {};
        patternParams.ByteWidth = 16;
        patternParams.Usage = D3D11_USAGE_DYNAMIC;
        patternParams.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        patternParams.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        m_patternCheck = m_patternCheck && SUCCEEDED(device->CreateBuffer(&patternParams, nullptr, &m_patternParams));
        if (m_patternCheck) {
            // The CPU makes the cells without it, so they would differ: not compared.
            m_validateFrames = 0;
        } else {
            m_patternCs.Reset();
        }
        Info(
            "PyroWave motion vectors: check of repetitive patterns %s\n",
            m_patternCheck ? "on the GPU, 4 passes"
                : Settings::Instance().m_pyroWaveMotionPatternCheck ? "unavailable (needs the GPU cells)" : "off (setting)"
        );
    }
    // Motion choice resources (setting "Send motion choice"): the vectors as uploaded, the field
    // the GPU makes from them, the choice per block and its readback.
    m_blockWidth = width / kChoiceBlock;
    m_blockHeight = height / kChoiceBlock;
    if (Settings::Instance().m_pyroWaveMotionChoice) {
        D3D11_TEXTURE2D_DESC fd = {};
        fd.Width = (UINT)m_gridWidth;
        fd.Height = (UINT)m_gridHeight;
        fd.MipLevels = 1;
        fd.ArraySize = 1;
        fd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        fd.SampleDesc.Count = 1;
        fd.Usage = D3D11_USAGE_DYNAMIC;
        fd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        fd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        // The vectors as uploaded (motion, reliable), then the GPU's rotation, filled and final field.
        D3D11_TEXTURE2D_DESC gd = fd;
        gd.Usage = D3D11_USAGE_DEFAULT;
        gd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        gd.CPUAccessFlags = 0;
        D3D11_TEXTURE2D_DESC g2 = gd;
        g2.Format = DXGI_FORMAT_R32G32_FLOAT;
        auto makeRw = [&](const D3D11_TEXTURE2D_DESC& desc, ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>& srv, ComPtr<ID3D11UnorderedAccessView>& uav) {
            return SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &tex))
                && SUCCEEDED(device->CreateShaderResourceView(tex.Get(), nullptr, &srv))
                && SUCCEEDED(device->CreateUnorderedAccessView(tex.Get(), nullptr, &uav));
        };
        float centerSize[2], centerShift[2], edgeRatio[2];
        std::vector<float> tables(1, 0.0f);
        m_lutSize = 0;
        if (FFR::GetFoveation(centerSize, centerShift, edgeRatio, m_eyeSizeRatio)) {
            tables = FoveationTables(centerSize, centerShift, edgeRatio);
            m_lutSize = kLutSize;
        }
        D3D11_BUFFER_DESC lutDesc = {};
        lutDesc.ByteWidth = UINT(tables.size() * sizeof(float));
        lutDesc.Usage = D3D11_USAGE_IMMUTABLE;
        lutDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA lutData = { tables.data(), 0, 0 };
        D3D11_SHADER_RESOURCE_VIEW_DESC lutView = {};
        lutView.Format = DXGI_FORMAT_R32_FLOAT;
        lutView.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        lutView.Buffer.NumElements = UINT(tables.size());
        D3D11_BUFFER_DESC paramsDesc = {};
        paramsDesc.ByteWidth = 112;
        paramsDesc.Usage = D3D11_USAGE_DYNAMIC;
        paramsDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        paramsDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        const bool fieldOk = SUCCEEDED(device->CreateTexture2D(&fd, nullptr, &m_motionUpload))
            && SUCCEEDED(device->CreateShaderResourceView(m_motionUpload.Get(), nullptr, &m_motionUploadView))
            && makeRw(g2, m_rotationTexture, m_rotationView, m_rotationUav)
            && makeRw(g2, m_filledTexture, m_filledView, m_filledUav)
            && makeRw(gd, m_fieldTexture, m_fieldView, m_fieldUav)
            && SUCCEEDED(device->CreateBuffer(&lutDesc, &lutData, &m_lutBuffer))
            && SUCCEEDED(device->CreateShaderResourceView(m_lutBuffer.Get(), &lutView, &m_lutView))
            && SUCCEEDED(device->CreateBuffer(&paramsDesc, nullptr, &m_fieldParams));
        D3D11_TEXTURE2D_DESC cd = fd;
        cd.Width = (UINT)m_blockWidth;
        cd.Height = (UINT)m_blockHeight;
        cd.Format = DXGI_FORMAT_R8_UINT;
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        cd.CPUAccessFlags = 0;
        D3D11_TEXTURE2D_DESC sd = cd;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        D3D11_SAMPLER_DESC sampler = {};
        sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.MaxLOD = D3D11_FLOAT32_MAX;
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = 48;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        D3D11_QUERY_DESC eventQuery = { D3D11_QUERY_EVENT, 0 };
        m_choiceReady = selectOk && fieldOk && width % kChoiceBlock == 0 && height % kChoiceBlock == 0
            && SUCCEEDED(device->CreateTexture2D(&cd, nullptr, &m_choice))
            && SUCCEEDED(device->CreateUnorderedAccessView(m_choice.Get(), nullptr, &m_choiceView))
            && SUCCEEDED(device->CreateTexture2D(&sd, nullptr, &m_choiceStaging))
            && SUCCEEDED(device->CreateSamplerState(&sampler, &m_linearSampler))
            && SUCCEEDED(device->CreateBuffer(&bd, nullptr, &m_selectParams))
            && SUCCEEDED(device->CreateQuery(&eventQuery, &m_choiceDone));
        m_choiceBits.assign(size_t(m_blockWidth), 0);
        if (!m_choiceReady) {
            Warn("PyroWave motion vectors: no motion choice (cannot build its shader or resources)\n");
        }
    } else {
        Info("PyroWave motion vectors: motion choice off (setting \"Send motion choice\"), sending the vectors only\n");
    }
    m_context = context;
    m_statStartMs = NowMs();
    Info(
        "PyroWave motion vectors: optical flow level %s, %s, on the luma at 1/%d resolution, grid %d\n",
        init.perfLevel == NV_OF_PERF_LEVEL_FAST ? "fast" : init.perfLevel == NV_OF_PERF_LEVEL_MEDIUM ? "medium" : "slow",
        m_bidirectional ? "both directions (checked)" : "forward only",
        m_scale,
        m_flowGrid
    );
    Info(
        "PyroWave motion vectors: NVIDIA Optical Flow ready, %dx%d, vectors every %d pixels (%dx%d, "
        "%zu bytes per frame)\n",
        width,
        height,
        cellPixels,
        m_gridWidth,
        m_gridHeight,
        m_grid.size() * sizeof(int16_t)
    );
    return true;
}

void PyroWaveMotion::Submit(ID3D11Texture2D* frame, uint64_t timestampNs) {
    if (!m_handle) {
        return;
    }
    // A frame whose vectors were never collected is dropped: only the newest counts.
    m_pending = false;
    const double submitStartMs = NowMs();
    const bool timed = m_tsDisjoint != nullptr;
    bool executed = false;
    m_tsPending = false;
    if (timed) {
        m_context->Begin(m_tsDisjoint.Get());
        m_context->End(m_ts[0].Get());
    }
    m_context->CopyResource(m_rgba.Get(), frame);
    // Only compute state is touched, and unbound again, so SteamVR's and ALVR's rendering does not
    // see it.
    ID3D11ShaderResourceView* srv = m_rgbaView.Get();
    ID3D11UnorderedAccessView* uav = m_inputViews[m_current].Get();
    m_context->CSSetShader(m_toGray.Get(), nullptr, 0);
    m_context->CSSetShaderResources(0, 1, &srv);
    m_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    m_context->Dispatch((UINT)((m_width / m_scale + 15) / 16), (UINT)((m_height / m_scale + 15) / 16), 1);
    ID3D11ShaderResourceView* noSrv = nullptr;
    ID3D11UnorderedAccessView* noUav = nullptr;
    m_context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
    // Contrast of every cell of this frame.
    ID3D11ShaderResourceView* graySrv = m_inputSrvs[m_current].Get();
    ID3D11UnorderedAccessView* contrastUav = m_contrastView.Get();
    m_context->CSSetShader(m_cellContrast.Get(), nullptr, 0);
    m_context->CSSetShaderResources(0, 1, &graySrv);
    m_context->CSSetUnorderedAccessViews(0, 1, &contrastUav, nullptr);
    m_context->Dispatch((UINT)((m_gridWidth + 7) / 8), (UINT)((m_gridHeight + 7) / 8), 1);
    m_context->CSSetShaderResources(0, 1, &noSrv);
    m_context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
    m_context->CSSetShader(nullptr, nullptr, 0);
    if (timed) {
        m_context->End(m_ts[1].Get());
    }
    m_inputTimestamps[m_current] = timestampNs;
    const int reference = 1 - m_current;
    if (m_haveReference && m_inputTimestamps[reference] < timestampNs) {
        NV_OF_EXECUTE_INPUT_PARAMS in = {};
        in.inputFrame = m_inputHandles[m_current];
        in.referenceFrame = m_inputHandles[reference];
        in.disableTemporalHints = NV_OF_FALSE;
        NV_OF_EXECUTE_OUTPUT_PARAMS out = {};
        out.outputBuffer = m_outputHandle;
        out.bwdOutputBuffer = m_bidirectional ? m_backwardHandle : nullptr;
        const NV_OF_STATUS status = m_api.nvOFExecute(m_handle, &in, &out);
        static int failuresReported = 0;
        if (status != NV_OF_SUCCESS && failuresReported < 5) {
            failuresReported++;
            Warn("PyroWave motion vectors: nvOFExecute failed with status %d (grid %d)\n", (int)status, m_flowGrid);
        }
        if (status == NV_OF_SUCCESS) {
            if (timed) {
                m_context->End(m_ts[2].Get());
            }
            if (m_gpuCells) {
                // The cells on the GPU; only they are read back.
                ID3D11ShaderResourceView* srvs[3] = { m_outputSrv.Get(), m_backwardSrv.Get(), m_contrastSrv.Get() };
                ID3D11ShaderResourceView* noSrvs[3] = {};
                ID3D11UnorderedAccessView* cellsUav = m_cellsUav.Get();
                ID3D11Buffer* cb = m_cellsParams.Get();
                ID3D11Buffer* noCb = nullptr;
                m_context->CSSetShader(m_cellsCs.Get(), nullptr, 0);
                m_context->CSSetConstantBuffers(0, 1, &cb);
                m_context->CSSetShaderResources(0, 3, srvs);
                m_context->CSSetUnorderedAccessViews(0, 1, &cellsUav, nullptr);
                m_context->Dispatch((UINT)((m_gridWidth + 7) / 8), (UINT)((m_gridHeight + 7) / 8), 1);
                m_context->CSSetShaderResources(0, 3, noSrvs);
                m_context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
                m_context->CSSetConstantBuffers(0, 1, &noCb);
                if (m_neighbourhoodCs) {
                    ID3D11ShaderResourceView* cellsSrv = m_cellsSrv.Get();
                    ID3D11UnorderedAccessView* checkedUav = m_cellsCheckedUav.Get();
                    m_context->CSSetShader(m_neighbourhoodCs.Get(), nullptr, 0);
                    m_context->CSSetShaderResources(0, 1, &cellsSrv);
                    m_context->CSSetUnorderedAccessViews(0, 1, &checkedUav, nullptr);
                    m_context->Dispatch((UINT)((m_gridWidth + 7) / 8), (UINT)((m_gridHeight + 7) / 8), 1);
                    m_context->CSSetShaderResources(0, 1, &noSrv);
                    m_context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
                }
                // Where the cells are now; the pattern check passes go back and forth from there.
                bool inChecked = m_neighbourhoodCs != nullptr;
                if (m_patternCheck) {
                    // The head rotation field of the two frames as a second prior, when the motion
                    // choice's resources and both frames' poses are there.
                    int haveRotation = 0;
                    if (m_rotationCs && m_rotationUav && m_lutView
                        && WriteFieldParams(m_inputTimestamps[reference], timestampNs) == 2) {
                        ID3D11Buffer* fieldCb = m_fieldParams.Get();
                        ID3D11ShaderResourceView* lut = m_lutView.Get();
                        ID3D11UnorderedAccessView* rotationUav = m_rotationUav.Get();
                        m_context->CSSetShader(m_rotationCs.Get(), nullptr, 0);
                        m_context->CSSetConstantBuffers(0, 1, &fieldCb);
                        m_context->CSSetShaderResources(0, 1, &lut);
                        m_context->CSSetUnorderedAccessViews(0, 1, &rotationUav, nullptr);
                        m_context->Dispatch((UINT)((m_gridWidth + 15) / 16), (UINT)((m_gridHeight + 7) / 8), 1);
                        m_context->CSSetShaderResources(0, 1, &noSrv);
                        m_context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
                        haveRotation = 1;
                        m_statPatternRotationFrames++;
                    }
                    D3D11_MAPPED_SUBRESOURCE mappedParams = {};
                    if (SUCCEEDED(m_context->Map(m_patternParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedParams))) {
                        const int params[4] = { haveRotation, 0, 0, 0 };
                        std::memcpy(mappedParams.pData, params, sizeof(params));
                        m_context->Unmap(m_patternParams.Get(), 0);
                    }
                    ID3D11Buffer* patternCb = m_patternParams.Get();
                    ID3D11ShaderResourceView* grays[3] = {
                        m_inputSrvs[m_current].Get(), m_inputSrvs[1 - m_current].Get(), haveRotation ? m_rotationView.Get() : nullptr
                    };
                    ID3D11ShaderResourceView* noGrays[4] = {};
                    ID3D11SamplerState* sampler = m_patternSampler.Get();
                    m_context->CSSetShader(m_patternCs.Get(), nullptr, 0);
                    m_context->CSSetConstantBuffers(0, 1, &patternCb);
                    m_context->CSSetShaderResources(1, 3, grays);
                    m_context->CSSetSamplers(0, 1, &sampler);
                    for (int pass = 0; pass < kPatternPasses; pass++) {
                        ID3D11ShaderResourceView* in = inChecked ? m_cellsCheckedSrv.Get() : m_cellsSrv.Get();
                        ID3D11UnorderedAccessView* out = inChecked ? m_cellsUav.Get() : m_cellsCheckedUav.Get();
                        m_context->CSSetShaderResources(0, 1, &in);
                        m_context->CSSetUnorderedAccessViews(0, 1, &out, nullptr);
                        m_context->Dispatch((UINT)((m_gridWidth + 7) / 8), (UINT)((m_gridHeight + 7) / 8), 1);
                        m_context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
                        m_context->CSSetShaderResources(0, 1, &noSrv);
                        inChecked = !inChecked;
                    }
                    m_context->CSSetShaderResources(0, 4, noGrays);
                    ID3D11Buffer* noPatternCb = nullptr;
                    m_context->CSSetConstantBuffers(0, 1, &noPatternCb);
                }
                m_context->CSSetShader(nullptr, nullptr, 0);
                m_context->CopyResource(m_cellsStaging.Get(), inChecked ? m_cellsChecked.Get() : m_cells.Get());
            }
            if (!m_gpuCells || m_validateFrames > 0) {
                m_context->CopyResource(m_staging.Get(), m_output.Get());
                if (m_bidirectional) {
                    m_context->CopyResource(m_backwardStaging.Get(), m_backward.Get());
                }
                m_context->CopyResource(m_contrastStaging.Get(), m_contrast.Get());
            }
            if (timed) {
                m_context->End(m_ts[3].Get());
                m_context->End(m_tsDisjoint.Get());
                m_tsPending = true;
                executed = true;
            }
            m_context->End(m_done.Get());
            m_pending = true;
            m_pendingTimestamp = timestampNs;
            m_pendingInput = m_current;
            m_pendingReference = m_inputTimestamps[reference];
            m_pendingSubmitMs = NowMs();
            m_pendingSubmitCpuMs = m_pendingSubmitMs - submitStartMs;
        }
    }
    if (timed && !executed) {
        m_context->End(m_tsDisjoint.Get());
    }
    m_haveReference = true;
    m_current = reference;
}

// The cells kCellVectors made, from their readback (the same values CellsOnCpu makes).
bool PyroWaveMotion::CellsOnGpu() {
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(m_context->Map(m_cellsStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return false;
    }
    for (int gy = 0; gy < m_gridHeight; gy++) {
        const int32_t* row = reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(mapped.pData) + size_t(gy) * mapped.RowPitch);
        for (int gx = 0; gx < m_gridWidth; gx++) {
            const int32_t* c = row + 4 * gx;
            const size_t i = 2 * (size_t(gy) * m_gridWidth + gx);
            m_grid[i] = int16_t(c[0]);
            m_grid[i + 1] = int16_t(c[1]);
            m_statConsistentVectors += c[2] & 0x7fff;
            m_statVectors += uint32_t(c[2]) >> 16;
            if ((c[2] & 0x8000) == 0) {
                m_cutConsistent += c[2] & 0x7fff;
                m_cutVectors += uint32_t(c[2]) >> 16;
                m_cutCells++;
            }
            m_statInconsistentCells += c[3] == 1;
            m_statFlatCells += c[3] == 2;
            m_statNeighbourhoodCells += c[3] == 3;
            m_statPatternCells += c[3] == 4 || c[3] == 5;
        }
    }
    m_context->Unmap(m_cellsStaging.Get(), 0);
    m_statCells += uint64_t(m_gridWidth) * m_gridHeight;
    if (m_neighbourhoodCheck && !m_neighbourhoodCs) {
        NeighbourhoodCheckOnCpu(m_grid, true);
    }
    return true;
}

// kNeighbourhoodCheck on the CPU, on the rounded cells (the same values the GPU checks).
void PyroWaveMotion::NeighbourhoodCheckOnCpu(std::vector<int16_t>& grid, bool stats) {
    const std::vector<int16_t> src = grid;
    const int half = m_gridWidth / 2;
    std::vector<int> vx, vy;
    for (int gy = 0; gy < m_gridHeight; gy++) {
        for (int gx = 0; gx < m_gridWidth; gx++) {
            const size_t i = 2 * (size_t(gy) * m_gridWidth + gx);
            if (src[i] == PyroWaveStripes::MotionUnreliable) {
                continue;
            }
            const int x0 = gx < half ? 0 : half, x1 = gx < half ? half : m_gridWidth;
            vx.clear();
            vy.clear();
            for (int dy = -kNeighbourhoodRadius; dy <= kNeighbourhoodRadius; dy += kNeighbourhoodStride) {
                for (int dx = -kNeighbourhoodRadius; dx <= kNeighbourhoodRadius; dx += kNeighbourhoodStride) {
                    const int x = gx + dx, y = gy + dy;
                    if (x < x0 || x >= x1 || y < 0 || y >= m_gridHeight) {
                        continue;
                    }
                    const size_t j = 2 * (size_t(y) * m_gridWidth + x);
                    if (src[j] == PyroWaveStripes::MotionUnreliable) {
                        continue;
                    }
                    vx.push_back(src[j]);
                    vy.push_back(src[j + 1]);
                }
            }
            if ((int)vx.size() < kNeighbourhoodMin) {
                continue;
            }
            std::nth_element(vx.begin(), vx.begin() + vx.size() / 2, vx.end());
            std::nth_element(vy.begin(), vy.begin() + vy.size() / 2, vy.end());
            int agree = 0;
            for (int ay = -1; ay <= 1; ay++) {
                for (int ax = -1; ax <= 1; ax++) {
                    const int x = gx + ax, y = gy + ay;
                    if ((ax == 0 && ay == 0) || x < x0 || x >= x1 || y < 0 || y >= m_gridHeight) {
                        continue;
                    }
                    const size_t j = 2 * (size_t(y) * m_gridWidth + x);
                    agree += src[j] != PyroWaveStripes::MotionUnreliable
                        && std::abs(src[j] - src[i]) <= kNeighbourhoodLimit
                        && std::abs(src[j + 1] - src[i + 1]) <= kNeighbourhoodLimit;
                }
            }
            if (agree < kNeighbourhoodAgree
                && (std::abs(src[i] - vx[vx.size() / 2]) > kNeighbourhoodLimit
                    || std::abs(src[i + 1] - vy[vy.size() / 2]) > kNeighbourhoodLimit)) {
                grid[i] = PyroWaveStripes::MotionUnreliable;
                grid[i + 1] = 0;
                if (stats) m_statNeighbourhoodCells++;
            }
        }
    }
}

// The cells from the flow readback, on the CPU (without the GPU cells, and to check them).
bool PyroWaveMotion::CellsOnCpu(std::vector<int16_t>& grid, bool stats) {
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(m_context->Map(m_staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return false;
    }
    D3D11_MAPPED_SUBRESOURCE backward = {};
    const bool check = m_bidirectional
        && SUCCEEDED(m_context->Map(m_backwardStaging.Get(), 0, D3D11_MAP_READ, 0, &backward));
    auto vectorAt = [](const D3D11_MAPPED_SUBRESOURCE& m, int x, int y) {
        return reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch)
            + 2 * x;
    };
    // Per cell the consistent vectors (S10.5 stays S10.5), and of them the mean of the largest
    // group that agrees within 1.5 picture pixels, if it is the majority (as kCellVectors). A
    // vector is consistent when the backward flow where it points comes back to within a pixel (or
    // 15 % of its length) of its start.
    const int k = m_cellPixels / (m_flowGrid * m_scale);
    const int agree = 48 / m_scale;
    std::vector<std::pair<int, int>> v;
    if (stats) {
        m_cellPassed.assign(size_t(m_gridWidth) * m_gridHeight, 0);
        m_cellChecked.assign(size_t(m_gridWidth) * m_gridHeight, 0);
    }
    for (int gy = 0; gy < m_gridHeight; gy++) {
        for (int gx = 0; gx < m_gridWidth; gx++) {
            int32_t n = 0, checked = 0;
            v.clear();
            for (int y = gy * k; y < std::min((gy + 1) * k, m_flowHeight); y++) {
                for (int x = gx * k; x < (gx + 1) * k; x++) {
                    const int16_t* f = vectorAt(mapped, x, y);
                    if (check) {
                        const float fx = f[0] / 32.0f, fy = f[1] / 32.0f;
                        const int bx = std::clamp(x + (int)std::lround(fx / m_flowGrid), 0, m_flowWidth - 1);
                        const int by = std::clamp(y + (int)std::lround(fy / m_flowGrid), 0, m_flowHeight - 1);
                        const int16_t* b = vectorAt(backward, bx, by);
                        const float ex = fx + b[0] / 32.0f, ey = fy + b[1] / 32.0f;
                        if (stats) m_statVectors++;
                        checked++;
                        if (std::sqrt(ex * ex + ey * ey) > std::max(1.0f, 0.15f * std::sqrt(fx * fx + fy * fy))) {
                            continue;
                        }
                    }
                    v.emplace_back(f[0], f[1]);
                    n++;
                }
            }
            auto agrees = [&](const std::pair<int, int>& a, const std::pair<int, int>& b) {
                return std::abs(a.first - b.first) + std::abs(a.second - b.second) <= agree;
            };
            int best = 0, bestCount = 0;
            for (int a = 0; a < n; a++) {
                int c = 0;
                for (int b = 0; b < n; b++) {
                    c += agrees(v[a], v[b]) ? 1 : 0;
                }
                if (c > bestCount) {
                    bestCount = c;
                    best = a;
                }
            }
            int32_t sx = 0, sy = 0, m = 0;
            for (int b = 0; b < n; b++) {
                if (agrees(v[best], v[b])) {
                    sx += v[b].first;
                    sy += v[b].second;
                    m++;
                }
            }
            if (stats) {
                m_statConsistentVectors += n;
                m_cellPassed[size_t(gy) * m_gridWidth + gx] = uint8_t(n);
                m_cellChecked[size_t(gy) * m_gridWidth + gx] = uint8_t(checked);
            }
            const size_t i = 2 * (size_t(gy) * m_gridWidth + gx);
            if (n == 0 || 2 * m <= n) {
                grid[i] = PyroWaveStripes::MotionUnreliable;
                grid[i + 1] = 0;
                if (stats) m_statInconsistentCells++;
                continue;
            }
            // Back to full resolution pixels, still S10.5 (x never reaches MotionUnreliable).
            grid[i] = int16_t(std::clamp(sx * m_scale / m, -32767, 32767));
            grid[i + 1] = int16_t(std::clamp(sy * m_scale / m, -32767, 32767));
        }
    }
    m_context->Unmap(m_staging.Get(), 0);
    if (check) {
        m_context->Unmap(m_backwardStaging.Get(), 0);
    }

    // Flat cells: optical flow finds no unique match there, and its vectors would drag the
    // picture around them (seen on SteamVR menu backgrounds, 2026-10-07).
    if (SUCCEEDED(m_context->Map(m_contrastStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        for (int gy = 0; gy < m_gridHeight; gy++) {
            const float* row = reinterpret_cast<const float*>(
                static_cast<const uint8_t*>(mapped.pData) + size_t(gy) * mapped.RowPitch
            );
            for (int gx = 0; gx < m_gridWidth; gx++) {
                int16_t* cell = &grid[2 * (size_t(gy) * m_gridWidth + gx)];
                if (stats && row[gx] >= kFlatContrast) {
                    m_cutConsistent += m_cellPassed[size_t(gy) * m_gridWidth + gx];
                    m_cutVectors += m_cellChecked[size_t(gy) * m_gridWidth + gx];
                    m_cutCells++;
                }
                if (row[gx] < kFlatContrast && cell[0] != PyroWaveStripes::MotionUnreliable) {
                    cell[0] = PyroWaveStripes::MotionUnreliable;
                    cell[1] = 0;
                    if (stats) m_statFlatCells++;
                }
            }
        }
        m_context->Unmap(m_contrastStaging.Get(), 0);
    }
    if (stats) m_statCells += uint64_t(m_gridWidth) * m_gridHeight;

    // Steps of 1/8 pixel (MotionStep): the in-between moves half a vector, so this is under 1/32
    // pixel there, and the coarser steps compress far better. The choice below works on the same
    // rounded vectors the headset gets.
    for (size_t i = 0; i < grid.size(); i += 2) {
        if (grid[i] != PyroWaveStripes::MotionUnreliable) {
            for (int c = 0; c < 2; c++) {
                const long steps = std::lround(grid[i + c] / double(PyroWaveStripes::MotionStep));
                grid[i + c] = int16_t(std::clamp<long>(steps * PyroWaveStripes::MotionStep, -32764, 32764));
            }
        }
    }
    if (m_neighbourhoodCheck) {
        NeighbourhoodCheckOnCpu(grid, stats);
    }
    return true;
}

bool PyroWaveMotion::Collect(
    bool wait,
    double waitMs,
    uint16_t stripeCount,
    size_t maxPacketBytes,
    std::vector<uint8_t>& buffer,
    std::vector<uint32_t>& sizes
) {
    if (!m_pending) {
        return false;
    }
    const double startMs = NowMs();
    // The device is multithread protected, so this thread may poll while the present thread
    // records the next frame.
    while (m_context->GetData(m_done.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
        if (!wait || NowMs() - startMs > waitMs) {
            if (wait) {
                m_statLate++;
                m_pending = false;
            }
            return false;
        }
        Sleep(0);
    }
    m_pending = false;
    const double readyMs = NowMs() - m_pendingSubmitMs;
    m_statReadyMs += readyMs;
    m_statReadyMaxMs = std::max(m_statReadyMaxMs, readyMs);
    if (m_tsPending) {
        // Done with the event above, so these are in as well; a disjoint interval is skipped.
        m_tsPending = false;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint = {};
        UINT64 t[4] = {};
        bool ok = m_context->GetData(m_tsDisjoint.Get(), &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK
            && !disjoint.Disjoint && disjoint.Frequency > 0;
        for (int i = 0; ok && i < 4; i++) {
            ok = m_context->GetData(m_ts[i].Get(), &t[i], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        }
        if (ok && t[3] >= t[0]) {
            const double toMs = 1000.0 / double(disjoint.Frequency);
            for (int i = 0; i < 3; i++) {
                m_statStageMs[i] += double(t[i + 1] - t[i]) * toMs;
            }
            const double span = double(t[3] - t[0]) * toMs;
            m_statGpuSpanMs += span;
            m_statGpuSpanMaxMs = std::max(m_statGpuSpanMaxMs, span);
            m_statWaitMs += std::max(0.0, readyMs + m_pendingSubmitCpuMs - span);
            m_statSubmitCpuMs += m_pendingSubmitCpuMs;
            m_statTimed++;
        }
    }

    m_cutVectors = m_cutConsistent = m_cutCells = 0;
    if (m_gpuCells) {
        if (!CellsOnGpu()) {
            return false;
        }
        if (m_validateFrames > 0) {
            // The first frames are made on the CPU as well and compared cell by cell.
            m_validateFrames--;
            m_validateGrid.resize(m_grid.size());
            if (CellsOnCpu(m_validateGrid, false)) {
                size_t differ = 0;
                for (size_t i = 0; i < m_grid.size(); i += 2) {
                    differ += m_grid[i] != m_validateGrid[i] || m_grid[i + 1] != m_validateGrid[i + 1];
                }
                m_validateCells += m_grid.size() / 2;
                m_validateDiffer += differ;
            }
            if (m_validateFrames == 0) {
                Info(
                    "PyroWave motion vectors: GPU cells checked against the CPU: %zu of %zu cells differ\n",
                    m_validateDiffer,
                    m_validateCells
                );
            }
        }
    } else if (!CellsOnCpu(m_grid, true)) {
        return false;
    }
    // A cut: the picture jumped between the two frames (a game's snap turn by 45 degrees, a
    // teleport), so few vectors pass the forward-backward check and the rest are guesses. The
    // in-between then showed pieces of the older view (Alyx, 2026-10-22). Only cells with structure
    // count: on flat black around a logo the flow finds nothing either way, and those frames were
    // taken as cuts. On a cut every cell goes out unreliable, which the headset fills with its head
    // rotation alone; zero vectors would mean content turning against the head (doubled logos).
    const uint64_t cellCount = uint64_t(m_gridWidth) * m_gridHeight;
    if (m_cutVectors > 0 && m_cutCells * 100 >= cellCount * kCutMinCellsPercent) {
        const double passed = double(m_cutConsistent) / double(m_cutVectors);
        if (passed < kCutPassedShare) {
            for (size_t i = 0; i < m_grid.size(); i += 2) {
                m_grid[i] = PyroWaveStripes::MotionUnreliable;
                m_grid[i + 1] = 0;
            }
            m_statCutFrames++;
        }
        if (passed < kCutLogShare) {
            Info(
                "PyroWave motion vectors: %.0f %% of the vectors on %.0f %% of the cells (not flat) passed the "
                "forward-backward check%s\n",
                100.0 * passed,
                100.0 * double(m_cutCells) / double(cellCount),
                passed < kCutPassedShare ? ", taken as a cut: head rotation only" : ""
            );
        }
    }
    m_rowBuffers.resize(m_gridHeight);
    for (int gy = 0; gy < m_gridHeight; gy++) {
        m_rowBuffers[gy].clear();
        EncodeMotionRow(m_grid.data() + size_t(gy) * m_gridWidth * 2, m_gridWidth, m_rowBuffers[gy]);
    }
    PyroWaveStripes::PacketPrefix prefix = {};
    prefix.stripe = PyroWaveStripes::MotionStripe;
    prefix.stripe_count = stripeCount;
    PyroWaveStripes::MotionHeader header = {};
    header.magic = PyroWaveStripes::MotionMagic;
    header.version = PyroWaveStripes::MotionVersion;
    header.reference_timestamp_ns = m_pendingReference;
    header.grid_width = (uint16_t)m_gridWidth;
    header.grid_height = (uint16_t)m_gridHeight;
    header.cell_pixels = (uint16_t)m_cellPixels;
    PackRows(m_rowBuffers, prefix, header, maxPacketBytes, buffer, sizes, m_statBytes);
    if (m_choiceReady) {
        DispatchChoice();
    }
    m_statFrames++;
    return true;
}

void PyroWaveMotion::DispatchChoice() {
    if (WriteFieldParams(m_pendingReference, m_pendingTimestamp) == 0) {
        return;
    }
    D3D11_MAPPED_SUBRESOURCE mapped = {};

    // The vectors as the headset reads them: motion is their negative, b = 1 where reliable.
    if (FAILED(m_context->Map(m_motionUpload.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        return;
    }
    for (int gy = 0; gy < m_gridHeight; gy++) {
        float* row = reinterpret_cast<float*>(static_cast<uint8_t*>(mapped.pData) + size_t(gy) * mapped.RowPitch);
        const int16_t* cells = m_grid.data() + 2 * size_t(gy) * m_gridWidth;
        for (int gx = 0; gx < m_gridWidth; gx++) {
            const bool reliable = cells[2 * gx] != PyroWaveStripes::MotionUnreliable;
            row[4 * gx] = reliable ? -cells[2 * gx] / 32.0f : 0.0f;
            row[4 * gx + 1] = reliable ? -cells[2 * gx + 1] / 32.0f : 0.0f;
            row[4 * gx + 2] = reliable ? 1.0f : 0.0f;
            row[4 * gx + 3] = 0.0f;
        }
    }
    m_context->Unmap(m_motionUpload.Get(), 0);
    DispatchChoicePasses();
}

// The field parameters for two frames (kRotation and the field passes): 0 without the view
// tangents (nothing to compute), 1 with the identity rotation (no poses for them), 2 with the head
// rotation between them.
int PyroWaveMotion::WriteFieldParams(uint64_t olderTimestamp, uint64_t newerTimestamp) {
    // Head rotation between the two frames, from the poses the headset sent for them (what its
    // FramePoseHistory holds): older^-1 * newer takes directions in the newer frame's eye space into
    // the older frame's. Identity without poses.
    std::shared_ptr<PoseHistory> poses;
    float tangents[2][4];
    bool haveTangents;
    {
        std::lock_guard<std::mutex> lock(g_choiceMutex);
        poses = g_poseHistory;
        std::memcpy(tangents, g_tangents, sizeof(tangents));
        haveTangents = g_haveTangents;
    }
    if (!haveTangents || !m_fieldParams) {
        return 0;
    }
    float r[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    const auto older = poses ? poses->GetPoseAt(olderTimestamp) : std::nullopt;
    const auto newer = poses ? poses->GetPoseAt(newerTimestamp) : std::nullopt;
    const bool rotated = older && newer;
    if (older && newer) {
        const FfiQuat& a = older->motion.orientation;
        const FfiQuat& b = newer->motion.orientation;
        const float ax = -a.x, ay = -a.y, az = -a.z, aw = a.w;
        const float q[4] = {
            aw * b.x + ax * b.w + ay * b.z - az * b.y,
            aw * b.y - ax * b.z + ay * b.w + az * b.x,
            aw * b.z + ax * b.y - ay * b.x + az * b.w,
            aw * b.w - ax * b.x - ay * b.y - az * b.z,
        };
        QuatToMatrix(q, r);
    }

    struct FieldParams {
        float rot0[4], rot1[4], rot2[4];
        float tanL[4], tanR[4];
        float frameSize[2], eyeSizeRatio[2];
        float cellPixels;
        int cellsPerEye;
        int lutSize;
        float deadzone;
    };
    static_assert(sizeof(FieldParams) == 112, "FieldParams layout");
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(m_context->Map(m_fieldParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        return 0;
    }
    FieldParams fp = {};
    for (int i = 0; i < 3; i++) {
        float* row = i == 0 ? fp.rot0 : i == 1 ? fp.rot1 : fp.rot2;
        row[0] = r[3 * i];
        row[1] = r[3 * i + 1];
        row[2] = r[3 * i + 2];
    }
    std::memcpy(fp.tanL, tangents[0], sizeof(fp.tanL));
    std::memcpy(fp.tanR, tangents[1], sizeof(fp.tanR));
    fp.frameSize[0] = float(m_width);
    fp.frameSize[1] = float(m_height);
    fp.eyeSizeRatio[0] = m_eyeSizeRatio[0];
    fp.eyeSizeRatio[1] = m_eyeSizeRatio[1];
    fp.cellPixels = float(m_cellPixels);
    fp.cellsPerEye = m_gridWidth / 2;
    fp.lutSize = m_lutSize;
    fp.deadzone = kDeadzone;
    std::memcpy(mapped.pData, &fp, sizeof(fp));
    m_context->Unmap(m_fieldParams.Get(), 0);
    return rotated ? 2 : 1;
}

// The choice's GPU passes, after WriteFieldParams and the upload of the vectors.
void PyroWaveMotion::DispatchChoicePasses() {
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    struct SelectParams {
        float frameSize[2];
        float cellPixels;
        int cellsPerEye;
        int gridRows;
        int iterations;
        int samplesPerSide;
        int block;
        float graySize[2];
        float pad[2];
    };
    static_assert(sizeof(SelectParams) == 48, "SelectParams layout");
    if (FAILED(m_context->Map(m_selectParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        return;
    }
    // 3x3 points per candidate, as the choice was tuned offline (the headset takes 2x2 to save GPU).
    const SelectParams sp = { { float(m_width), float(m_height) },
                              float(m_cellPixels),
                              m_gridWidth / 2,
                              m_gridHeight,
                              kWarpIterations,
                              3,
                              kChoiceBlock,
                              { float(m_width / m_scale), float(m_height / m_scale) },
                              { 1.0f / m_scale, 0 } };
    std::memcpy(mapped.pData, &sp, sizeof(sp));
    m_context->Unmap(m_selectParams.Get(), 0);

    // Only compute state is touched, and unbound after each pass (as in Submit), so SteamVR's and
    // ALVR's rendering does not see it and no resource is bound for reading and writing at once.
    ID3D11ShaderResourceView* noSrvs[3] = {};
    ID3D11UnorderedAccessView* noUav = nullptr;
    auto pass = [&](ID3D11ComputeShader* shader, ID3D11Buffer* cb, std::initializer_list<ID3D11ShaderResourceView*> srvs,
                    ID3D11UnorderedAccessView* uav, UINT groupsX, UINT groupsY) {
        std::vector<ID3D11ShaderResourceView*> views(srvs);
        m_context->CSSetShader(shader, nullptr, 0);
        m_context->CSSetConstantBuffers(0, 1, &cb);
        m_context->CSSetShaderResources(0, (UINT)views.size(), views.data());
        m_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        m_context->Dispatch(groupsX, groupsY, 1);
        m_context->CSSetShaderResources(0, 3, noSrvs);
        m_context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
    };
    const UINT cellGroupsX = (UINT)((m_gridWidth + 15) / 16), cellGroupsY = (UINT)((m_gridHeight + 7) / 8);
    pass(m_rotationCs.Get(), m_fieldParams.Get(), { m_lutView.Get() }, m_rotationUav.Get(), cellGroupsX, cellGroupsY);
    pass(m_fillCs.Get(), m_fieldParams.Get(), { m_motionUploadView.Get(), m_rotationView.Get() }, m_filledUav.Get(),
         cellGroupsX, cellGroupsY);
    pass(m_medianCs.Get(), m_fieldParams.Get(), { m_filledView.Get(), m_rotationView.Get() }, m_fieldUav.Get(),
         cellGroupsX, cellGroupsY);
    ID3D11SamplerState* sampler = m_linearSampler.Get();
    m_context->CSSetSamplers(0, 1, &sampler);
    pass(m_select.Get(), m_selectParams.Get(),
         { m_inputSrvs[m_pendingInput].Get(), m_inputSrvs[1 - m_pendingInput].Get(), m_fieldView.Get() },
         m_choiceView.Get(), (UINT)((m_blockWidth + 15) / 16), (UINT)((m_blockHeight + 7) / 8));
    ID3D11SamplerState* noSampler = nullptr;
    ID3D11Buffer* noCb = nullptr;
    m_context->CSSetSamplers(0, 1, &noSampler);
    m_context->CSSetConstantBuffers(0, 1, &noCb);
    m_context->CSSetShader(nullptr, nullptr, 0);
    m_context->CopyResource(m_choiceStaging.Get(), m_choice.Get());
    m_context->End(m_choiceDone.Get());
    // CollectChoice polls without flushing.
    m_context->Flush();
    m_choicePending = true;
    m_choiceTimestamp = m_pendingTimestamp;
    m_choiceReference = m_pendingReference;
}

void PyroWaveMotion::DiscardChoice() {
    if (m_choicePending) {
        m_choicePending = false;
    }
}

bool PyroWaveMotion::CollectChoice(
    bool wait,
    double waitMs,
    uint16_t stripeCount,
    size_t maxPacketBytes,
    std::vector<uint8_t>& buffer,
    std::vector<uint32_t>& sizes
) {
    if (!m_choicePending) {
        return false;
    }
    const double startMs = NowMs();
    while (m_context->GetData(m_choiceDone.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
        if (!wait || NowMs() - startMs > waitMs) {
            if (wait) {
                m_choicePending = false;
            }
            return false;
        }
        Sleep(0);
    }
    m_choicePending = false;

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(m_context->Map(m_choiceStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return false;
    }
    m_choiceBits.resize(size_t(m_blockWidth));
    m_rowBuffers.resize(m_blockHeight);
    for (int by = 0; by < m_blockHeight; by++) {
        const uint8_t* row = static_cast<const uint8_t*>(mapped.pData) + size_t(by) * mapped.RowPitch;
        for (int bx = 0; bx < m_blockWidth; bx++) {
            m_choiceBits[bx] = std::min<uint8_t>(row[bx], 2);
        }
        m_rowBuffers[by].clear();
        EncodeChoiceRow(m_choiceBits.data(), m_blockWidth, m_rowBuffers[by]);
    }
    m_context->Unmap(m_choiceStaging.Get(), 0);

    PyroWaveStripes::PacketPrefix prefix = {};
    prefix.stripe = PyroWaveStripes::MotionStripe;
    prefix.stripe_count = stripeCount;
    PyroWaveStripes::MotionHeader header = {};
    header.magic = PyroWaveStripes::MotionChoiceMagic;
    header.version = PyroWaveStripes::MotionChoiceVersion;
    header.reference_timestamp_ns = m_choiceReference;
    header.grid_width = (uint16_t)m_blockWidth;
    header.grid_height = (uint16_t)m_blockHeight;
    header.cell_pixels = (uint16_t)kChoiceBlock;
    PackRows(m_rowBuffers, prefix, header, maxPacketBytes, buffer, sizes, m_statBytes);
    return true;
}

void PyroWaveMotion::ReportIfDue() {
    if (!m_handle) {
        return;
    }
    const double now = NowMs();
    if (now - m_statStartMs < 5000.0) {
        return;
    }
    const double frames = (double)std::max<uint64_t>(m_statFrames, 1);
    Info(
        "PyroWave motion vectors: %llu frames in %.1f s, ready %.2f ms avg %.2f max after the copy, "
        "%llu too late, %.0f KB per frame; cells sent as unreliable: %.0f %% flat, %.0f %% without a "
        "vector passing the forward-backward check or without a majority among them (%.0f %% of all "
        "vectors passed), %.1f %% off their surroundings, %.1f %% set by the pattern check (head rotation known in %llu frames), %llu cuts sent with head rotation only\n",
        (unsigned long long)m_statFrames,
        (now - m_statStartMs) / 1000.0,
        m_statReadyMs / frames,
        m_statReadyMaxMs,
        (unsigned long long)m_statLate,
        m_statBytes / frames / 1024.0,
        m_statCells ? 100.0 * double(m_statFlatCells) / double(m_statCells) : 0.0,
        m_statCells ? 100.0 * double(m_statInconsistentCells) / double(m_statCells) : 0.0,
        m_statVectors ? 100.0 * double(m_statConsistentVectors) / double(m_statVectors) : 100.0,
        m_statCells ? 100.0 * double(m_statNeighbourhoodCells) / double(m_statCells) : 0.0,
        m_statCells ? 100.0 * double(m_statPatternCells) / double(m_statCells) : 0.0,
        (unsigned long long)m_statPatternRotationFrames,
        (unsigned long long)m_statCutFrames
    );
    if (m_statTimed > 0) {
        // Where "ready after the copy" goes: the stages' own GPU time, and the rest of the time from
        // recording the work to its result being read, which is waiting (for the GPU, behind
        // what the D3D11 queue holds before it).
        const double n = double(m_statTimed);
        Info(
            "PyroWave motion vectors, GPU (grid %d): %llu frames timed, copy+luma+contrast %.2f ms, "
            "optical flow %.2f ms, cells+readback %.2f ms, together %.2f ms avg %.2f max; recording %.2f ms "
            "on the CPU; waiting %.2f ms avg until the result was read\n",
            m_flowGrid,
            (unsigned long long)m_statTimed,
            m_statStageMs[0] / n,
            m_statStageMs[1] / n,
            m_statStageMs[2] / n,
            m_statGpuSpanMs / n,
            m_statGpuSpanMaxMs,
            m_statSubmitCpuMs / n,
            m_statWaitMs / n
        );
    }
    m_statTimed = 0;
    m_statStageMs[0] = m_statStageMs[1] = m_statStageMs[2] = 0.0;
    m_statGpuSpanMs = 0.0;
    m_statGpuSpanMaxMs = 0.0;
    m_statWaitMs = 0.0;
    m_statSubmitCpuMs = 0.0;
    m_statStartMs = now;
    m_statFrames = 0;
    m_statLate = 0;
    m_statReadyMs = 0.0;
    m_statReadyMaxMs = 0.0;
    m_statBytes = 0;
    m_statCells = 0;
    m_statFlatCells = 0;
    m_statVectors = 0;
    m_statConsistentVectors = 0;
    m_statInconsistentCells = 0;
    m_statNeighbourhoodCells = 0;
    m_statPatternCells = 0;
    m_statPatternRotationFrames = 0;
    m_statCutFrames = 0;
}

void PyroWaveMotion::Release() {
    if (m_handle) {
        for (auto& h : m_inputHandles) {
            if (h) {
                m_api.nvOFUnregisterResourceD3D11(h);
                h = nullptr;
            }
        }
        if (m_outputHandle) {
            m_api.nvOFUnregisterResourceD3D11(m_outputHandle);
            m_outputHandle = nullptr;
        }
        if (m_backwardHandle) {
            m_api.nvOFUnregisterResourceD3D11(m_backwardHandle);
            m_backwardHandle = nullptr;
        }
        m_api.nvOFDestroy(m_handle);
        m_handle = nullptr;
    }
    for (auto& t : m_inputs) {
        t.Reset();
    }
    for (auto& v : m_inputViews) {
        v.Reset();
    }
    m_rgbaView.Reset();
    m_rgba.Reset();
    m_toGray.Reset();
    m_select.Reset();
    m_selectParams.Reset();
    m_linearSampler.Reset();
    m_fieldView.Reset();
    m_fieldTexture.Reset();
    m_choiceView.Reset();
    m_choice.Reset();
    m_choiceStaging.Reset();
    m_choiceDone.Reset();
    m_rotationCs.Reset();
    m_fillCs.Reset();
    m_medianCs.Reset();
    m_motionUploadView.Reset();
    m_motionUpload.Reset();
    m_rotationUav.Reset();
    m_rotationView.Reset();
    m_rotationTexture.Reset();
    m_filledUav.Reset();
    m_filledView.Reset();
    m_filledTexture.Reset();
    m_fieldUav.Reset();
    m_lutView.Reset();
    m_lutBuffer.Reset();
    m_fieldParams.Reset();
    m_choiceReady = false;
    m_choicePending = false;
    m_cellContrast.Reset();
    m_contrastView.Reset();
    m_contrast.Reset();
    m_contrastStaging.Reset();
    m_cellsStaging.Reset();
    m_cellsCheckedUav.Reset();
    m_cellsChecked.Reset();
    m_cellsSrv.Reset();
    m_neighbourhoodCs.Reset();
    m_patternCs.Reset();
    m_patternSampler.Reset();
    m_patternParams.Reset();
    m_cellsCheckedSrv.Reset();
    m_cellsUav.Reset();
    m_cells.Reset();
    m_contrastSrv.Reset();
    m_backwardSrv.Reset();
    m_outputSrv.Reset();
    m_cellsParams.Reset();
    m_cellsCs.Reset();
    m_gpuCells = false;
    for (auto& v : m_inputSrvs) {
        v.Reset();
    }
    m_output.Reset();
    m_backward.Reset();
    m_backwardStaging.Reset();
    m_staging.Reset();
    m_done.Reset();
    m_tsDisjoint.Reset();
    for (auto& q : m_ts) {
        q.Reset();
    }
    m_tsPending = false;
    m_context.Reset();
    if (m_library) {
        FreeLibrary(m_library);
        m_library = nullptr;
    }
}

#endif
