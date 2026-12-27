#pragma once

// Server frame interpolation (Video -> Server frame interpolation): the frames the streamer sends
// between the game's, made from the game's last two frames and the optical flow PyroWaveMotion
// measured between them (NVIDIA Optical Flow, from each block of the newer frame to where it was in
// the older one), with the head rotation between them from the poses as the fallback motion.
//  - Interpolation: a frame between the two (t from 0 = older to 1 = newer); the newer frame
//    itself goes out after its in-betweens (CEncoder holds it back).
//  - Extrapolation: the newer frame carried on along its motion (t in game frame intervals past
//    it); the newer frame goes out at once.
// Per pixel the measured motion is weighed against the head rotation alone by which explains both
// frames better (the approach of OFXR-Bridge and AMD's frame interpolation, written for this
// pipeline), and where the two frames disagree the newer one is taken alone (no double images).
//
// Where it runs: the copies of each game frame (history, flow, rotation) on the stream frame's
// D3D11 context, as part of that frame's own work. The frames in between on a Direct3D 12 queue of
// high priority (the fast path): on the D3D11 context they waited behind the game on a busy GPU,
// 4.5 ms avg and up to 20 ms (2026-12-13, GPU at 93-95 %), so they reached the headset together
// with the next frame, which then replaced them. The D3D12 queue writes straight into the texture
// PyroWave encodes and signals the encoder's fence. Without D3D12 (or a format it cannot write)
// the frames are made on the D3D11 context as before (deferred context, one command list).

#include <d3d11_4.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>

class PyroWaveMotion;

class ServerFrameGen {
public:
    // frame: the texture PyroWave encodes (its format and size; shared, render target). fence: the
    // encoder's fence, shared with Vulkan (the fast path signals it when a frame is written).
    bool Initialize(ID3D11Device5* device, ID3D11Texture2D* frame, ID3D11Fence* fence);
    // A game frame: kept as the newest in one of three slots (the two before stay, so
    // the in-betweens of the last pair can still go out while the next game frame is taken).
    // Returns its slot.
    static constexpr int kSlots = 3;
    int Capture(ID3D11DeviceContext* context, ID3D11Texture2D* frame);
    int Newest() const { return m_newest; }
    // After PyroWaveMotion::Submit of that frame: its flow and the head rotation (fast path: copied
    // for D3D12). The caller then signals the encoder's fence.
    // field: PyroWaveMotion::MakeFieldNow made the headset's field and choice for this pair (copied
    // too; the in-betweens then follow the headset's method).
    // flow: the flow and rotation of the frame just captured (its slot); field: the field and choice
    // of the pair whose newer frame is in fieldSlot (-1 the newest), made later (CEncoder polls).
    void CaptureFlow(ID3D11DeviceContext* context, PyroWaveMotion* motion, bool field = false, int fieldSlot = -1, bool flow = true);
    bool HaveNewest() const { return m_count > 0; }
    // Fast path: the D3D12 queue's GPU time per frame in between since the last call (ms), for the log.
    bool TakeGpuTime(double& avgMs, double& maxMs, int& count);
    bool Fast() const { return m_fast; }
    // Whether MakeFast makes an in-between of the pair whose newer frame is in newerSlot with the
    // headset's method (field and choice).
    bool FieldReady(int newerSlot) const;

    // D3D11 path. The newest game frame (or the one in slot) into target (a held frame going out).
    void CopyNewest(ID3D11DeviceContext* context, ID3D11Texture2D* target, int slot = -1);
    // D3D11 path. A frame in between into target. False without a usable flow.
    bool Make(ID3D11DeviceContext* context, ID3D11Texture2D* target, PyroWaveMotion* motion, bool interpolate, float t);

    // Fast path: after the fence reached waitValue, writes a frame in between (generated, with
    // motion) or the newest game frame into the encoder's texture on the D3D12
    // queue, then signals signalValue (always). Returns 2 made with motion, 1 the newest game
    // frame written, 0 nothing written (the texture holds something else: do not send it).
    // newerSlot: the pair's newer game frame (its older is the one captured just before); -1 the newest.
    // Returns 3 when made with the headset's field and choice.
    // rotationT: how far the display's head pose is from the older frame's to the newer's (0-1, from
    // the poses); below 0 t; kOlderView: in the older frame's view (the headset reprojects it from
    // that frame's pose).
    static constexpr float kOlderView = -2.0f;
    // kNewerView: in the newer frame's view, exactly as the headset's own interpolation makes its
    // in-betweens (Shaders.metal frameInterpolationSelectedFill).
    static constexpr float kNewerView = -3.0f;
    int MakeFast(bool generated, bool interpolate, float t, uint64_t waitValue, uint64_t signalValue, int newerSlot = -1,
                 float rotationT = -1.0f);

private:
    struct D3D12Path;
    bool InitializeFast(ID3D11Device5* device, ID3D11Texture2D* frame, ID3D11Fence* fence);

    Microsoft::WRL::ComPtr<ID3D11Device5> m_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_deferred;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_history[kSlots];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_historyView[kSlots];
    int m_newest = 0;
    int m_count = 0;
    // Per slot: the number of its game frame (pairs are two frames in a row).
    uint64_t m_sequence[kSlots] = {};
    uint64_t m_captured = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_targetTexture;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_targetView;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> m_vs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_ps;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> m_sampler;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_constants;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> m_rasterizer;
    UINT m_width = 0, m_height = 0;

    // Fast path
    bool m_fast = false;
    D3D12Path* m_d12 = nullptr;
    // Per history slot: the flow and rotation of the pair whose newer frame is in that slot (shared
    // copies, D3D11 side), and whether there were any.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_flowCopy[kSlots], m_rotationCopy[kSlots];
    bool m_flowOk[kSlots] = {}, m_rotationOk[kSlots] = {};
    float m_flowPixels = 0, m_grayScale = 0, m_cellPixels = 0;
    // Per slot: the headset's field and choices (PyroWaveMotion::MakeFieldNow) for its pair.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_fieldCopy[kSlots], m_choiceCopy[kSlots][2];
    bool m_fieldOk[kSlots] = {};
    int m_choices[kSlots] = {};
    int m_cellsPerEye[kSlots] = {}, m_gridRows[kSlots] = {};
    float m_fieldCellPixels[kSlots] = {};
    int m_choiceBlock[kSlots] = {};

public:
    ~ServerFrameGen();
};
