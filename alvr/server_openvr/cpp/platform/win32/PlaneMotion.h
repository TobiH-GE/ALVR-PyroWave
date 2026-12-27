#pragma once

#ifdef ALVR_PYROWAVE

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <vector>

// The motion of content that stands still in the room (a panel, a wall with text, a cockpit), from
// the stereo depth of the frame and the head poses: setting "Motion vectors: planes from stereo depth"
// (2026-12-10). The optical flow's vectors are only as good as the texture they find; on a thin
// line or text on black they are often a pixel or more off, which the headset shows as the text
// jumping between the real frame and the in-between. A point at known depth moves exactly by the
// head's motion between the two frames, so where the frame's two eyes give its depth, the cell's
// vector is replaced by that motion.
//
// On the GPU, per frame, on the half resolution gray the motion choice already makes:
//   1. both eyes resampled onto one grid of view tangents (the foveation undone, the views are
//      parallel), kRectifyScale pixels per tangent;
//   2. per 8x8 block of that grid the disparity against the other eye (SAD over a 16x16 window,
//      kDisparities steps, parabola refinement), both eyes as reference; blocks without texture
//      take the median of their neighbours (kFillPasses passes);
//   3. per 16 px cell of the stream the median disparity of 9 points, the depth from it and the
//      eye distance, where the point was in the older frame (both frames' poses incl. position),
//      and the cell's vector replaced by that motion where the depth is nearer than kPlaneLimit and
//      the two frames agree along it at least as well as along the flow's vector. Such cells get the
//      class kPlaneClass (cells .w); the headset takes their vector as it is (no median, no dead zone).
//
// Offline (C:\Temp\inbetween_dump\planes, 2026-12-09/10, exact truth): edge error of the in-between
// on ALVR Home's test picture 36.1 -> 15.1 (-58 %), NMS cockpit 9.22 -> 7.57 (-18 %), the landscape
// unchanged with the depth limit.
class PlaneMotion {
public:
    static constexpr int kPlaneClass = 7;

    struct Poses {
        // older^-1 * newer (directions in the newer frame's eye space into the older frame's) and per
        // eye the newer eye's position in the older eye's space, in metres.
        float rotation[9];
        float translation[2][3];
        float tangents[2][4];
        float ipd;
    };

    ~PlaneMotion();

    bool Initialize(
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
    );

    // cellsOut = cellsIn with the plane's motion where it fits. packedNewer/packedOlder: the motion
    // choice's half resolution gray (.r luma) of the two frames.
    void Dispatch(
        ID3D11ShaderResourceView* packedNewer,
        ID3D11ShaderResourceView* packedOlder,
        ID3D11ShaderResourceView* cellsIn,
        ID3D11UnorderedAccessView* cellsOut,
        const Poses& poses
    );

    // GPU time of the passes, averaged since the last call (0 when not known); for the log.
    double TakeGpuMs();

    // For the offline harness: the block disparities of both eyes (rect pixels, < -1000 unknown).
    bool ReadBlockDisparity(std::vector<float>& out, int& blocksX, int& blocksY);
    // The rectified grid: origin (tangent x of the first column, tangent y of the first row) and
    // pixels per tangent.
    void RectGrid(float& tx0, float& ty0, float& scale) const;
    // Offline timing: which passes Dispatch runs (1 rectify, 2 match, 4 fill, 8 cells).
    int m_debugPasses = 15;
    // Offline: the depth limit in metres instead of kPlaneLimit (0: kPlaneLimit).
    float m_debugLimit = 0;

private:
    void PollTiming(bool wait);

    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_rectifyCs, m_matchCs, m_fillCs, m_planeCs;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_rect;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_rectSrv;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_rectUav;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_disp[2];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_dispSrv[2];
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_dispUav[2];
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_params;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_lut;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> m_sampler;
    int m_dispIndex = 0; // which of m_disp holds the filled result

    int m_width = 0, m_height = 0, m_gridWidth = 0, m_gridHeight = 0, m_cellPixels = 16, m_lutSize = 0;
    float m_eyeSizeRatio[2] = { 1, 1 };
    int m_rectWidth = 0, m_rectHeight = 0, m_blocksX = 0, m_blocksY = 0;
    float m_rectOrigin[2] = { 0, 0 };

    // GPU timing (timestamp queries, read without waiting).
    static constexpr int kTimingSlots = 4;
    Microsoft::WRL::ComPtr<ID3D11Query> m_tsDisjoint[kTimingSlots], m_tsBegin[kTimingSlots], m_tsEnd[kTimingSlots];
    bool m_tsPending[kTimingSlots] = {};
    int m_tsNext = 0;
    double m_gpuMsSum = 0;
    uint64_t m_gpuMsCount = 0;
};

#endif
