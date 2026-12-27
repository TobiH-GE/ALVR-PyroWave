#pragma once

// The motion choice with edges (setting "Motion choice: compare edges", PyroWaveMotion.cpp): per
// 8x8 pixel block which motion its in-between follows, the field, head rotation only or none (a
// HUD fixed to the view). The first choice (kSelect in PyroWaveMotion.cpp) compares the two frames'
// brightness along each candidate on the optical flow's input, a quarter of the resolution, where
// the strokes of HUD text are mostly gone, and brightness fails where the scene behind a HUD
// changes. This one
//   - looks at half the resolution, 3x3 points per candidate as before;
//   - takes rotation or none also where the block's EDGES agree clearly better than along the
//     field: at most a quarter of its edge energy off, and a third of the field's;
//   - lets a candidate through with a smaller lead where two of the eight blocks around chose it,
//     or the block itself in the frame before.
// Offline on 29 Subnautica frame pairs with HUD text (C:\Temp\inbetween_dump, choice_rules.py,
// 2026-11-13), against the best candidate per block at full resolution: HUD blocks found 57 % ->
// 80 %, "none" where it is clearly wrong 0.08 % -> 0.18 % of those blocks, error of the chosen
// motion 6.49 -> 5.97 (the best possible 4.04, in 1/255). A majority vote among the neighbours
// instead of the support lost thin text (HUD found 33-51 %).
// Those dumps carry the vectors of 2026-10-13. With the vectors the streamer makes now (fast, 1/4,
// both directions, pattern check; tools/choicetest/flowtest, choice_gpu_compare3.py, 2026-11-14):
// HUD blocks found 48 % -> 73 %, "none" where clearly wrong 0.03 % -> 0.17 %, error 6.76 -> 6.16.
//
// The sources are here, apart from PyroWaveMotion.cpp, so that tools/choicetest runs the same
// code on the dumps.

namespace MotionChoiceShaders {

// cbuffer of kSelect and kRefine.
struct Params {
    float frameSize[2]; // picture pixels, both eyes
    float cellPixels;   // picture pixels per cell of the field
    int cellsPerEye;
    int gridRows;
    int iterations;     // fixed point iterations inverting the field (the headset's)
    int block;          // picture pixels per block of the choice
    int hasMemory;      // the choice of the frame before is bound (kRefine)
    float graySize[2];  // the packed inputs' size
    float grayPerPixel; // 0.5
    int rigidUnsure;    // setting "text with an unsure vector stays rigid": the vectors as uploaded and the surroundings are bound (kSelect)
    float between;      // the in-between's distance from the newer frame: 0.5 the middle; 2/3 and 1/3 for the two of frame generation 3x
    float pad[3];
};
static_assert(sizeof(Params) == 64, "MotionChoiceShaders::Params layout");

// The frame's luma at half resolution (the values as stored, as the optical flow's input).
static const char kGrayHalf[] = R"(
Texture2D<float4> frame : register(t0);
RWTexture2D<unorm float> gray : register(u0);
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    gray.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const uint2 p = id.xy * 2;
    const float3 rgb = (frame[p].rgb + frame[p + uint2(1, 0)].rgb + frame[p + uint2(0, 1)].rgb + frame[p + uint2(1, 1)].rgb) * 0.25;
    gray[id.xy] = dot(rgb, float3(0.2126, 0.7152, 0.0722));
}
)";

// Luma and its gradients (central differences, 0 on the border) in one texture, so that the
// choice reads brightness and edges with one sample.
static const char kPack[] = R"(
Texture2D<float> gray : register(t0);
RWTexture2D<float4> packed : register(u0);
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    packed.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const int2 p = int2(id.xy);
    const float gx = (p.x > 0 && p.x < int(w) - 1) ? gray[p + int2(1, 0)] - gray[p - int2(1, 0)] : 0.0;
    const float gy = (p.y > 0 && p.y < int(h) - 1) ? gray[p + int2(0, 1)] - gray[p - int2(0, 1)] : 0.0;
    packed[id.xy] = float4(gray[p], gx, gy, 0.0);
}
)";

#define ALVR_CHOICE_PARAMS R"(
cbuffer Params : register(b0) {
    float2 frameSize;
    float cellPixels;
    int cellsPerEye;
    int gridRows;
    int iterations;
    int block;
    int hasMemory;
    float2 graySize;
    float grayPerPixel;
    int rigidUnsure;
    float between;
    float3 padEnd;
};
)"

// Per block: the brightness cost of the three candidates (.rgb) and in .a the first choice (bits
// 0-1) with whether rotation (4) and none (8) have structure to compare, and (16, with
// rigidUnsure) whether the block has edges and a vector that is unsure: its cell has no reliable
// vector, or its motion is more than 1.5 pixels off the surface of its surroundings (kSurroundings
// in PyroWaveMotion.cpp). kRefine gives such a block the better rigid candidate without the lead
// over the field: text follows a wrong vector as torn letters, a rigid candidate at worst lags.
// Offline with the streamer's field of 2026-11-14 (fast, 1/4, both directions, 29 Subnautica
// pairs, choice_rules3.py): error 6.16 -> 5.86, on blocks with fine edges 7.56 -> 7.11, "none"
// where it is clearly wrong 0.17 % -> 0.26 %.
static const char kSelect[] = ALVR_CHOICE_PARAMS R"(
Texture2D<float4> cur : register(t0);
Texture2D<float4> prev : register(t1);
Texture2D<float4> field : register(t2);
// With rigidUnsure: the vectors as uploaded (.b: reliable) and the scene motion of each cell's
// surroundings (.rg).
Texture2D<float4> upload : register(t3);
Texture2D<float4> surround : register(t4);
SamplerState linearClamp : register(s0);
RWTexture2D<float4> costs : register(u0);
float2 CellUv(float2 p, int eye) {
    const float eyeWidth = frameSize.x * 0.5;
    const float2 grid = float2(2 * cellsPerEye, gridRows);
    const float gx = clamp((p.x - eye * eyeWidth) / cellPixels, 0.5, cellsPerEye - 0.5) + eye * cellsPerEye;
    const float gy = clamp(p.y / cellPixels, 0.5, grid.y - 0.5);
    return float2(gx, gy) / grid;
}
float4 Field(float2 p, int eye) {
    return field.SampleLevel(linearClamp, CellUv(p, eye), 0);
}
[numthreads(16, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    costs.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const float2 y = float2(id.xy) * block + block * 0.5;
    const float eyeWidth = frameSize.x * 0.5;
    const int eye = y.x >= eyeWidth ? 1 : 0;
    const float2 lo = float2(eye * eyeWidth + 0.5, 0.5);
    const float2 hi = float2((eye + 1) * eyeWidth - 0.5, frameSize.y - 0.5);
    const float a = between;
    const float2 rot = Field(y, eye).ba;
    float2 x = y;
    for (int i = 0; i < iterations; i++) x = y + a * Field(x, eye).rg;
    float2 cand[3];
    cand[0] = Field(x, eye).rg + rot;
    cand[1] = rot;
    cand[2] = float2(0, 0);
    float luma[3], miss[3];
    float edges = 0;
    bool structured[3], edged[3];
    [unroll] for (int k = 0; k < 3; k++) {
        const float2 t = cand[k];
        const float2 xc = clamp(y + a * (t - rot), lo, hi);
        const float2 pc = clamp(xc - t, lo, hi);
        float cost = 0, grad = 0, edge = 0, lmin = 1, lmax = 0;
        for (int oy = -4; oy <= 4; oy += 4) {
            for (int ox = -4; ox <= 4; ox += 4) {
                const float2 o = float2(ox, oy);
                const float3 c = cur.SampleLevel(linearClamp, (xc + o) * grayPerPixel / graySize, 0).rgb;
                const float3 p = prev.SampleLevel(linearClamp, (pc + o) * grayPerPixel / graySize, 0).rgb;
                cost += abs(c.r - p.r);
                grad += abs(c.g - p.g) + abs(c.b - p.b);
                edge += abs(c.g) + abs(c.b);
                lmin = min(lmin, c.r);
                lmax = max(lmax, c.r);
            }
        }
        luma[k] = cost;
        // The share of the block's edges that does not match along this candidate.
        miss[k] = grad / (edge + 1e-4);
        structured[k] = lmax - lmin >= 0.03;
        edged[k] = edge >= 0.15;
        if (k == 0) edges = edge;
    }
    // As kSelect in PyroWaveMotion.cpp: another candidate only where it fits clearly better than
    // the field, and only where the samples show structure. None must beat rotation the same way,
    // also where rotation itself was not chosen: where content is fixed in the world, rotation fits,
    // and none fitting a little better by chance (an edge moving along itself, a repeating pattern,
    // at 3x already ~20 px of head turn between frames) moved its block by up to the whole turn
    // against the blocks around: small squares of black in text and of text in black at the edges
    // (ALVR Home's test picture, 2026-12-07; offline 28.5 -> 19.4 such blocks per in-between).
    uint chosen = 0;
    if (structured[1] && luma[1] < luma[0] * 0.35 - 0.04) chosen = 1;
    if (structured[2] && luma[2] < min(luma[0], luma[1]) * 0.35 - 0.04) chosen = 2;
    // And where the edges say so.
    if (chosen == 0) {
        if (edged[1] && miss[1] <= 0.25 && miss[1] * 3.0 <= miss[0]) chosen = 1;
        if (edged[2] && miss[2] <= 0.25 && miss[2] * 3.0 <= min(miss[0], miss[1])) chosen = 2;
    }
    uint flags = chosen + (structured[1] ? 4u : 0u) + (structured[2] ? 8u : 0u);
    if (rigidUnsure != 0 && edges >= 0.6) {
        const bool reliable = upload.Load(int3(int2(y / cellPixels), 0)).b > 0.5;
        float2 xs = y;
        for (int j = 0; j < iterations; j++) xs = y + a * surround.SampleLevel(linearClamp, CellUv(xs, eye), 0).rg;
        const float2 off = abs(Field(x, eye).rg - surround.SampleLevel(linearClamp, CellUv(xs, eye), 0).rg);
        if (!reliable || max(off.x, off.y) > 1.5) flags += 16u;
    }
    costs[id.xy] = float4(luma[0], luma[1], luma[2], float(flags));
}
)";

// The choice sent: kSelect's, and where that is the field, a candidate with a smaller lead in
// brightness when two of the eight blocks around chose it (x0.6) or the block itself in the
// frame before (x0.7).
static const char kRefine[] = ALVR_CHOICE_PARAMS R"(
Texture2D<float4> costs : register(t0);
Texture2D<uint> memory : register(t1);
// The vectors as uploaded; .a: the cell's vector is a plane's motion (PlaneMotion).
Texture2D<float4> upload : register(t2);
RWTexture2D<uint> choice : register(u0);
[numthreads(16, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    choice.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const float4 c = costs[id.xy];
    const uint flags = uint(c.a + 0.5);
    uint res = flags & 3u;
    if (res != 0) {
        // Rotation or none alone among eight blocks that follow the field, and not so in the frame
        // before: a chance match, not a HUD, which spans blocks and stays (2026-12-07: the squares
        // 19.4 -> 9.9 per in-between; HUD blocks found on the Subnautica recordings 73.3 -> 71.5 %).
        uint same = 0;
        for (int dy = -1; dy <= 1; dy++) {
            for (int dx = -1; dx <= 1; dx++) {
                const int2 q = int2(id.xy) + int2(dx, dy);
                if ((dx == 0 && dy == 0) || q.x < 0 || q.y < 0 || q.x >= int(w) || q.y >= int(h)) continue;
                same += (uint(costs[q].a + 0.5) & 3u) == res ? 1u : 0u;
            }
        }
        if (same == 0 && !(hasMemory != 0 && memory[id.xy] == res)) res = 0;
    }
    if (res == 0) {
        uint around[3] = { 0, 0, 0 };
        for (int dy = -1; dy <= 1; dy++) {
            for (int dx = -1; dx <= 1; dx++) {
                const int2 q = int2(id.xy) + int2(dx, dy);
                if ((dx == 0 && dy == 0) || q.x < 0 || q.y < 0 || q.x >= int(w) || q.y >= int(h)) continue;
                around[uint(costs[q].a + 0.5) & 3u]++;
            }
        }
        if ((flags & 4u) != 0 && around[1] >= 2 && c.g < c.r * 0.6) res = 1;
        if ((flags & 8u) != 0 && around[2] >= 2 && c.b < min(c.r, c.g) * 0.6) res = 2;
        if (res == 0 && hasMemory != 0) {
            const uint before = memory[id.xy];
            if (before == 1 && (flags & 4u) != 0 && c.g < c.r * 0.7) res = 1;
            if (before == 2 && (flags & 8u) != 0 && c.b < min(c.r, c.g) * 0.7) res = 2;
        }
    }
    if (res == 0 && (flags & 16u) != 0) {
        float best = c.r;
        if ((flags & 4u) != 0 && c.g < best) {
            res = 1;
            best = c.g;
        }
        if ((flags & 8u) != 0 && c.b < best) res = 2;
    }
    // Where the block keeps the field and its cell's vector is a plane's motion (setting "Motion
    // vectors: planes from stereo depth"): 3, which tells the headset to take the vector as it is,
    // without its median and dead zone (the plane's motion is exact; a small one is real parallax).
    if (res == 0) {
        uint uw, uh;
        upload.GetDimensions(uw, uh);
        const uint2 cell = min(uint2(float2(id.xy) * block / cellPixels), uint2(uw - 1, uh - 1));
        if (upload[cell].a > 0.5) res = 3;
    }
    choice[id.xy] = res;
}
)";

} // namespace MotionChoiceShaders
