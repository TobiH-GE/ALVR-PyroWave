#pragma once

#ifdef ALVR_PYROWAVE

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <vector>

// The HUD of the game, exactly, from the alpha channel of its finished picture (2026-12-26).
//
// No Man's Sky draws its picture opaque and then, as the very last step, only the HUD (reticle and
// texts) over it, blended with alpha = alpha * (1 - HUD alpha): what is left in the alpha channel is
// how much of the picture shows through the HUD, 1 where there is none (recordings of the drawing
// order, foveation_passes.cpp). ALVR-Host and FrameRender hand that channel on to the stream frame,
// foveated like the picture. From it, per frame:
//   mask    per 2x2 picture pixels: HUD, next to HUD (what the codec may smear), or neither;
//   motion  per kTile x kTile picture pixels the HUD's own motion beside the head rotation. The
//           alpha holds the HUD's shape without the picture behind it, so comparing it between two
//           frames finds the HUD's motion alone (the reticle has none, the texts lag the head by 0-3 px).
//
// Other games may keep anything in that channel. The mask only counts when at least kMinClear of
// the picture has no HUD, and is only sent while there was a HUD within the last seconds; else the
// headset goes on as without it.
class HudMask {
public:
    static constexpr int kTile = 64;         // picture pixels per motion tile
    static constexpr int kUnreliable = -32768; // PyroWaveStripes::MotionUnreliable

    bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context, int width, int height, int cellPixels);

    // Records this frame's work: rgba the stream frame, rotation the head rotation per cell of
    // cellPixels since the frame given before (nullptr: not known, no motion then).
    void Dispatch(ID3D11ShaderResourceView* rgba, ID3D11ShaderResourceView* rotation);

    // The result of the last Dispatch, once the GPU is done with it. False: nothing to send.
    // Per row of the mask (Height() rows of Width() values, 0 none, 1 next to HUD, 2 HUD) the runs as
    // PyroWaveStripes::HudMaskMagic describes; motion: TilesX() x TilesY() x 2, 1/32 picture pixel.
    bool Read(std::vector<std::vector<uint8_t>>& rows, std::vector<int16_t>& motion);

    int Width() const { return m_halfWidth; }
    int Height() const { return m_halfHeight; }
    int TilesX() const { return 2 * m_tilesPerEye; }
    int TilesY() const { return m_tilesY; }

    // For the log every 5 s.
    void Report(double seconds);

private:
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_maskCs, m_costCs, m_pickCs;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> m_linear;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_params;
    // 16 mask values of 2 bits per texel, and the alpha at half resolution of the last two frames.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_words, m_wordsStaging;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_wordsUav;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_alpha[2];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_alphaSrv[2];
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_alphaUav[2];
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_costs;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_costsSrv;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_costsUav;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_motion, m_motionStaging;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_motionUav;

    int m_width = 0, m_height = 0;
    int m_halfWidth = 0, m_halfHeight = 0, m_wordsWide = 0;
    int m_tilesPerEye = 0, m_tilesY = 0;
    int m_current = 0;          // m_alpha written last
    bool m_havePrevious = false; // the other one is of the frame before
    bool m_dispatched = false;
    bool m_motionMade = false;
    bool m_hudLast = false;     // the frame read last had a HUD that counts
    int m_skip = 0;             // frames left without looking (the channel holds something else)
    int m_unusable = 0;         // frames in a row like that
    uint64_t m_hudSeenMs = 0;

    uint64_t m_statFrames = 0, m_statSent = 0, m_statUnusable = 0, m_statMoved = 0;
    double m_statShare = 0.0, m_statUnusableShare = 0.0, m_statMotion = 0.0, m_statReadMs = 0.0;
    float m_statMotionMax = 0.0f;
    bool m_logged = false;
};

#endif
