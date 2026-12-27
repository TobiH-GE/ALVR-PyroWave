// The HUD analysis of a DLSS game (tools/choicetest/hud_reference/HudAnalysis.h), as Vulkan compute shaders for
// foveation_hud_capture.cpp: on the game's own queue right after its frame, on the quarter
// resolution capture (eye picture and upscaled color, halved twice by blits). The same passes as
// tools/choicetest/hud_reference/HudGpu.cpp (D3D11, checked against the Python reference), with what Vulkan needs without
// optional device features: storage images only rgba32f / r32f, parameters as push constants.
//
// One kernel per compile, chosen by a define (build_hud_shaders.bat):
//   PREPARE HALVE MOMENTS BOX(T, HORIZ) COEF APPLY WEIGHTS MASK MOTION MATCH CONSISTENT
// Bindings: t0-t3 sampled images (0-3), u0-u1 storage images (4-5: -fvk-u-shift 4).

// cmd splits "-DX=1" at "=": flags instead.
#if defined(HORIZ1)
#define HORIZ 1
#else
#define HORIZ 0
#endif
#if defined(RANGE12)
#define RANGE 12
#endif

struct Params {
    float P0;
    float P1;
    int P2;
    int P3;
};
[[vk::push_constant]] Params params;
#define P0 params.P0
#define P1 params.P1
#define P2 params.P2
#define P3 params.P3

float Luma(float3 c) { return 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b; }

#if defined(PREPARE)
// Eye luma and the guide (tone-mapped luma of the upscaled color): .x eye, .y guide.
Texture2D<float4> eyeTex : register(t0);
Texture2D<float4> upTex : register(t1);
[[vk::image_format("rgba32f")]] RWTexture2D<float4> outLG : register(u0);
[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint w, h; outLG.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const float e = Luma(eyeTex.Load(int3(id.xy, 0)).rgb);
    const float u = max(Luma(upTex.Load(int3(id.xy, 0)).rgb), 0.0);
    outLG[id.xy] = float4(e, pow(u / (1.0 + u), 1.0 / 2.2), 0, 0);
}
#endif

#if defined(HALVE)
// 2x2 means to the eighth: .x guide, .y eye.
Texture2D<float4> lg : register(t0);
[[vk::image_format("rgba32f")]] RWTexture2D<float4> outGE : register(u0);
[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint w, h; outGE.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const int2 p = int2(id.xy) * 2;
    const float2 s = lg.Load(int3(p, 0)).xy + lg.Load(int3(p + int2(1, 0), 0)).xy + lg.Load(int3(p + int2(0, 1), 0)).xy
        + lg.Load(int3(p + int2(1, 1), 0)).xy;
    outGE[id.xy] = float4(s.y, s.x, 0, 0) * 0.25;
}
#endif

#if defined(MOMENTS)
// The guided filter's weighted moments at the eighth (weights 1 when P2 is 0).
Texture2D<float4> ge : register(t0);
Texture2D<float4> wTex : register(t1);
[[vk::image_format("rgba32f")]] RWTexture2D<float4> outM1 : register(u0);
[[vk::image_format("r32f")]] RWTexture2D<float> outM2 : register(u1);
[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint w, h; outM2.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const float4 v = ge.Load(int3(id.xy, 0));
    const float I = v.x, p = v.y;
    const float wt = P2 != 0 ? wTex.Load(int3(id.xy, 0)).x : 1.0;
    outM1[id.xy] = float4(wt * I, wt * p, wt * I * p, wt * I * I);
    outM2[id.xy] = wt;
}
#endif

#if defined(BOX)
// Mean over 2 * P2 + 1 pixels along one axis, cut at the borders; one channel with SCALAR, else four.
Texture2D<float4> src : register(t0);
#if defined(SCALAR)
#define T float
[[vk::image_format("r32f")]] RWTexture2D<float> dst : register(u0);
#define PICK(v) (v).x
#define ZERO 0.0
#else
#define T float4
[[vk::image_format("rgba32f")]] RWTexture2D<float4> dst : register(u0);
#define PICK(v) (v)
#define ZERO float4(0, 0, 0, 0)
#endif
[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint w, h; dst.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    T s = ZERO;
    int n = 0;
    for (int k = -P2; k <= P2; k++) {
#if HORIZ
        const int2 q = int2(int(id.x) + k, id.y);
        if (q.x < 0 || q.x >= int(w)) continue;
#else
        const int2 q = int2(id.x, int(id.y) + k);
        if (q.y < 0 || q.y >= int(h)) continue;
#endif
        s += PICK(src.Load(int3(q, 0)));
        n++;
    }
    dst[id.xy] = s / float(n);
}
#endif

#if defined(COEF)
// The coefficients a, b (.x, .y) from the boxed moments.
Texture2D<float4> m1 : register(t0);
Texture2D<float4> m2 : register(t1);
[[vk::image_format("rgba32f")]] RWTexture2D<float4> outAB : register(u0);
[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint w, h; outAB.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const float4 m = m1.Load(int3(id.xy, 0));
    const float sw = m2.Load(int3(id.xy, 0)).x + 1e-6;
    const float mI = m.x / sw, mp = m.y / sw;
    const float a = (m.z / sw - mI * mp) / (m.w / sw - mI * mI + 1e-4);
    outAB[id.xy] = float4(a, mp - a * mI, 0, 0);
}
#endif

#if defined(APPLY)
// The background at the quarter from the coefficients at the eighth (bilinear, edges clamped);
// P2 = 1: the HUD layer (eye - background) instead.
Texture2D<float4> ab : register(t0);
Texture2D<float4> lg : register(t1);
[[vk::image_format("r32f")]] RWTexture2D<float> outBg : register(u0);
float2 Up2(int x, int y, int hw, int hh) {
    const float fy = (y + 0.5) * 0.5 - 0.5, fx = (x + 0.5) * 0.5 - 0.5;
    int y0 = int(floor(fy)), x0 = int(floor(fx));
    const float ay = saturate(fy - max(y0, 0)), ax = saturate(fx - max(x0, 0));
    y0 = clamp(y0, 0, hh - 1); x0 = clamp(x0, 0, hw - 1);
    const int y1 = min(y0 + 1, hh - 1), x1 = min(x0 + 1, hw - 1);
    const float2 top = ab.Load(int3(x0, y0, 0)).xy * (1 - ax) + ab.Load(int3(x1, y0, 0)).xy * ax;
    const float2 bottom = ab.Load(int3(x0, y1, 0)).xy * (1 - ax) + ab.Load(int3(x1, y1, 0)).xy * ax;
    return top * (1 - ay) + bottom * ay;
}
[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint w, h; outBg.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    uint hw, hh, levels; ab.GetDimensions(0, hw, hh, levels);
    const float2 c = Up2(id.x, id.y, hw, hh);
    const float2 v = lg.Load(int3(id.xy, 0)).xy;
    const float bg = c.x * v.y + c.y;
    outBg[id.xy] = P2 != 0 ? v.x - bg : bg;
}
#endif

#if defined(WEIGHTS)
// The weights at the eighth: the share of its 2x2 quarter pixels not within P2 (4-neighbour steps)
// of one the background does not explain (|eye - background| > P0).
Texture2D<float4> lg : register(t0);
Texture2D<float4> bg : register(t1);
[[vk::image_format("r32f")]] RWTexture2D<float> outW : register(u0);
[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint w, h; outW.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    uint qw, qh, levels; bg.GetDimensions(0, qw, qh, levels);
    int good = 0;
    for (int j = 0; j < 4; j++) {
        const int2 p = int2(id.xy) * 2 + int2(j & 1, j >> 1);
        bool bad = false;
        for (int dy = -P2; dy <= P2 && !bad; dy++) {
            for (int dx = -P2; dx <= P2 && !bad; dx++) {
                if (abs(dx) + abs(dy) > P2) continue;
                const int2 q = p + int2(dx, dy);
                if (q.x < 0 || q.y < 0 || q.x >= int(qw) || q.y >= int(qh)) continue;
                bad = abs(lg.Load(int3(q, 0)).x - bg.Load(int3(q, 0)).x) > P0;
            }
        }
        good += bad ? 0 : 1;
    }
    outW[id.xy] = good * 0.25;
}
#endif

#if defined(MASK)
// The mask per 2x2 block: one of its pixels within one 4-neighbour step of |layer| > P0. 0 or 1.
Texture2D<float4> layer : register(t0);
[[vk::image_format("r32f")]] RWTexture2D<float> outMask : register(u0);
[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint w, h; outMask.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    uint qw, qh, levels; layer.GetDimensions(0, qw, qh, levels);
    bool hud = false;
    for (int j = 0; j < 4 && !hud; j++) {
        const int2 p = int2(id.xy) * 2 + int2(j & 1, j >> 1);
        const int2 n[5] = { p, p + int2(1, 0), p + int2(-1, 0), p + int2(0, 1), p + int2(0, -1) };
        for (int k = 0; k < 5 && !hud; k++) {
            if (n[k].x < 0 || n[k].y < 0 || n[k].x >= int(qw) || n[k].y >= int(qh)) continue;
            hud = abs(layer.Load(int3(n[k], 0)).x) > P0;
        }
    }
    outMask[id.xy] = hud ? 1.0 : 0.0;
}
#endif

#if defined(MOTION)
// The layer the motion is measured on: kept within one 4-neighbour step of |layer| > 0.02.
Texture2D<float4> layer : register(t0);
[[vk::image_format("r32f")]] RWTexture2D<float> outMotion : register(u0);
[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint w, h; outMotion.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const int2 p = int2(id.xy);
    const int2 n[5] = { p, p + int2(1, 0), p + int2(-1, 0), p + int2(0, 1), p + int2(0, -1) };
    bool near = false;
    for (int k = 0; k < 5 && !near; k++) {
        if (n[k].x < 0 || n[k].y < 0 || n[k].x >= int(w) || n[k].y >= int(h)) continue;
        near = abs(layer.Load(int3(n[k], 0)).x) > 0.02;
    }
    outMotion[id.xy] = near ? layer.Load(int3(p, 0)).x : 0.0;
}
#endif

#if defined(MATCH)
// One group per tile: block matching of the 64 x 64 windows (see HudGpu.cpp's kMatch).
#define WIN 64
#define TILE 32
#define SHIFTS (2 * RANGE + 1)
Texture2D<float4> older : register(t0);
Texture2D<float4> newer : register(t1);
[[vk::image_format("rgba32f")]] RWTexture2D<float4> outTiles : register(u0);
groupshared uint gA[WIN * WIN / 2];
groupshared uint gB[WIN * WIN / 2];
groupshared float gHann[WIN];
groupshared float gRowB2[WIN];
groupshared float gSsd[SHIFTS * SHIFTS];
groupshared uint gContent;
float Get(uint i, bool fromA) {
    const uint word = fromA ? gA[i >> 1] : gB[i >> 1];
    return f16tof32((i & 1) ? (word >> 16) : (word & 0xffff));
}
[numthreads(256, 1, 1)] void main(uint3 gid : SV_GroupID, uint ti : SV_GroupIndex) {
    uint w, h, levels; older.GetDimensions(0, w, h, levels);
    const int halfW = int(w) / 2;
    const int eye = int(gid.x) * TILE < halfW ? 0 : 1;
    const int ex0 = eye * halfW, ex1 = (eye + 1) * halfW;
    const int x0 = int(gid.x) * TILE - (WIN - TILE) / 2, y0 = int(gid.y) * TILE - (WIN - TILE) / 2;
    if (ti < WIN) gHann[ti] = 0.5 - 0.5 * cos(2.0 * 3.14159265358979 * ti / (WIN - 1));
    if (ti == 0) gContent = 0;
    GroupMemoryBarrierWithGroupSync();
    uint content = 0;
    for (uint k = ti; k < WIN * WIN / 2; k += 256) {
        float a[2], b[2];
        for (uint j = 0; j < 2; j++) {
            const uint i = 2 * k + j;
            const int sy = y0 + int(i / WIN), sx = x0 + int(i % WIN);
            const bool inside = sy >= 0 && sy < int(h) && sx >= ex0 && sx < ex1;
            a[j] = inside ? older.Load(int3(sx, sy, 0)).x : 0.0;
            b[j] = inside ? newer.Load(int3(sx, sy, 0)).x : 0.0;
            content += abs(b[j]) > 0.02 ? 1 : 0;
        }
        gA[k] = f32tof16(a[0]) | (f32tof16(a[1]) << 16);
        gB[k] = f32tof16(b[0]) | (f32tof16(b[1]) << 16);
    }
    InterlockedAdd(gContent, content);
    GroupMemoryBarrierWithGroupSync();
    const bool skip = gContent * 50 <= WIN * WIN;
    if (ti < WIN && !skip) {
        float s = 0;
        for (int x = 0; x < WIN; x++) {
            const float b = Get(ti * WIN + x, false);
            s += gHann[ti] * gHann[x] * b * b;
        }
        gRowB2[ti] = s;
    }
    GroupMemoryBarrierWithGroupSync();
    const uint shiftEnd = skip ? 0 : SHIFTS * SHIFTS;
    for (uint s = ti; s < shiftEnd; s += 256) {
        const int dy = int(s / SHIFTS) - RANGE, dx = int(s % SHIFTS) - RANGE;
        float ssd = 0;
        for (int y = 0; y < WIN; y++) {
            const int ay = y - dy;
            if (ay < 0 || ay >= WIN) { ssd += gRowB2[y]; continue; }
            const float hy = gHann[y];
            float row = 0;
            for (int x = 0; x < WIN; x++) {
                const int ax = x - dx;
                const float av = (ax >= 0 && ax < WIN) ? Get(ay * WIN + ax, true) : 0.0;
                const float d = Get(y * WIN + x, false) - av;
                row += gHann[x] * d * d;
            }
            ssd += hy * row;
        }
        gSsd[s] = ssd;
    }
    GroupMemoryBarrierWithGroupSync();
    if (ti == 0 && skip) {
        outTiles[gid.xy] = float4(0, 0, 0, 0);
    } else if (ti == 0) {
        uint best = 0;
        for (uint s = 1; s < SHIFTS * SHIFTS; s++) {
            if (gSsd[s] < gSsd[best]) best = s;
        }
        const int ky = int(best / SHIFTS), kx = int(best % SHIFTS);
        float fx = 0, fy = 0;
        if (ky > 0 && ky < SHIFTS - 1) {
            const float l = gSsd[best - SHIFTS], m = gSsd[best], r = gSsd[best + SHIFTS], den = l - 2 * m + r;
            fy = den > 0 ? (l - r) / (2 * den) : 0;
        }
        if (kx > 0 && kx < SHIFTS - 1) {
            const float l = gSsd[best - 1], m = gSsd[best], r = gSsd[best + 1], den = l - 2 * m + r;
            fx = den > 0 ? (l - r) / (2 * den) : 0;
        }
        const float conf = 1.0 - gSsd[best] / max(gSsd[RANGE * SHIFTS + RANGE], 1e-12);
        outTiles[gid.xy] = float4(kx - RANGE + fx, ky - RANGE + fy, conf, conf > P0 ? 1 : 0);
    }
}
#endif

#if defined(CONSISTENT)
// The mask again, after the block matching, keeping only what the HUD's motion explains (live NMS
// 2026-12-05: scene detail the guided filter cannot predict, vegetation, ground speckle, the lens
// mask's edge, was marked as HUD and moved with the HUD's motion, the picture jumped on fast head
// turns): a pixel counts where |layer| > P0, its tile found a motion d of its own (taken), and the
// layer there is the older frame's at p - d (within max(0.04, half of it)). Per 2x2 block, grown by
// one 4-neighbour step as MASK. Offline this kept the HUD's gain (shift-tolerant 14.5 -> 14.7).
Texture2D<float4> layer : register(t0);  // the newer frame's HUD layer
Texture2D<float4> older : register(t1);  // the older frame's motion layer
Texture2D<float4> tiles : register(t2);  // the block matching's result per tile
[[vk::image_format("r32f")]] RWTexture2D<float> outMask : register(u0);
float OlderAt(float x, float y, int qw, int qh) {
    const int x0 = int(floor(x)), y0 = int(floor(y));
    const float ax = x - x0, ay = y - y0;
    const int xa = clamp(x0, 0, qw - 1), xb = clamp(x0 + 1, 0, qw - 1), ya = clamp(y0, 0, qh - 1), yb = clamp(y0 + 1, 0, qh - 1);
    const float top = older.Load(int3(xa, ya, 0)).x * (1 - ax) + older.Load(int3(xb, ya, 0)).x * ax;
    const float bottom = older.Load(int3(xa, yb, 0)).x * (1 - ax) + older.Load(int3(xb, yb, 0)).x * ax;
    return top * (1 - ay) + bottom * ay;
}
[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint w, h; outMask.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    uint qw, qh, levels; layer.GetDimensions(0, qw, qh, levels);
    bool hud = false;
    for (int j = 0; j < 4 && !hud; j++) {
        const int2 p = int2(id.xy) * 2 + int2(j & 1, j >> 1);
        const int2 n[5] = { p, p + int2(1, 0), p + int2(-1, 0), p + int2(0, 1), p + int2(0, -1) };
        for (int k = 0; k < 5 && !hud; k++) {
            if (n[k].x < 0 || n[k].y < 0 || n[k].x >= int(qw) || n[k].y >= int(qh)) continue;
            const float v = layer.Load(int3(n[k], 0)).x;
            if (abs(v) <= P0) continue;
            const float4 t = tiles.Load(int3(n[k] / 32, 0));
            if (t.w < 0.5) continue;
            const float o = OlderAt(n[k].x - t.x, n[k].y - t.y, int(qw), int(qh));
            hud = abs(v - o) < max(0.04, 0.5 * abs(v));
        }
    }
    outMask[id.xy] = hud ? 1.0 : 0.0;
}
#endif
