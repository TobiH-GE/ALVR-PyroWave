#pragma once

// Motion vectors for the headset's frame interpolation (streamer setting "Send motion vectors").
//
// NVIDIA Optical Flow, the GPU's fixed function optical flow unit (not the shader cores the game
// renders with), compares each frame with the previous one. The vectors go to the headset as
// extra packets of the frame (PyroWaveStripes::MotionHeader), so it can build the in-between of
// the two frames from known motion instead of estimating it on its own GPU.
//
// Runs on the encoder thread: Submit right after the frame was copied for PyroWave (the optical
// flow then runs while PyroWave encodes), Collect between the frame's packet pieces, without
// waiting, and once more, waiting, after the last piece.

#ifdef ALVR_PYROWAVE

#include <d3d11.h>
#include <stdint.h>
#include <memory>
#include <optional>
#include <vector>
#include <wrl.h>

#include "nvof/nvOpticalFlowCommon.h"
#include "nvof/nvOpticalFlowD3D11.h"
#include "HudMask.h"
#include "PlaneMotion.h"

class PoseHistory;

class PyroWaveMotion {
public:
    ~PyroWaveMotion();

    // False (and logged why) when the GPU or driver cannot do it; the stream then runs as usual.
    bool Initialize(
        ID3D11Device* device,
        ID3D11DeviceContext* context,
        DXGI_FORMAT frameFormat,
        int width,
        int height,
        int cellPixels
    );

    // Queues the optical flow of this frame against the previous one on the GPU, and the readback
    // of its result. The first frame only becomes the reference.
    void Submit(ID3D11Texture2D* frame, uint64_t timestampNs);

    // Appends the motion packets of the last Submit to buffer and sizes (each at most
    // maxPacketBytes) once the GPU has them; false while they are not there yet (or there are
    // none). With wait, waits up to waitMs for them.
    bool Collect(
        bool wait,
        double waitMs,
        uint16_t stripeCount,
        size_t maxPacketBytes,
        std::vector<uint8_t>& buffer,
        std::vector<uint32_t>& sizes
    );

    // Queues the motion choice of the frame Collect gave vectors for on the GPU (CollectChoice reads
    // it). To be called once the vectors are sent: queueing it takes this thread 0.4 ms.
    void StartChoice();

    // Appends the HUD packets of the frame Collect gave vectors for (setting "HUD mask from the
    // game"); false when there are none. Not part of Collect: reading and packing the mask takes
    // this thread almost 1 ms, which the vectors and the choice waited for (2026-12-27).
    bool CollectHud(uint16_t stripeCount, size_t maxPacketBytes, std::vector<uint8_t>& buffer, std::vector<uint32_t>& sizes);

    // For the log every 5 s.
    void ReportIfDue();

    // The motion choice of the last frame Collect sent vectors for (PyroWaveStripes::
    // MotionChoiceMagic): the same choice as the headset's "Choose Motion per Pixel", made here on
    // the original frames, so the headset spends no GPU time on it. Like Collect: false while not
    // there yet; with wait, waits up to waitMs. Sent with the frame's own timestamp.
    bool CollectChoice(
        bool wait,
        double waitMs,
        uint16_t stripeCount,
        size_t maxPacketBytes,
        std::vector<uint8_t>& buffer,
        std::vector<uint32_t>& sizes
    );

    // Server frame interpolation: the optical flow of the last Submit on the GPU (R16G16_SINT, S10.5
    // gray texels, from each block of the newer frame to where it was in the older one), frame
    // pixels per flow texel, and whether that Submit made one (not the first frame, not with the
    // head rotation taken out first).
    ID3D11ShaderResourceView* FlowView() const { return m_outputSrv.Get(); }
    int FlowFramePixels() const { return m_flowGrid * m_scale; }
    int FlowScale() const { return m_scale; }
    bool LastFlowUsable() const { return m_lastFlowUsable; }
    // The head rotation between the last Submit's two frames from their poses (float2 per cell of
    // CellPixels picture pixels: newer minus older position), when it was made.
    ID3D11ShaderResourceView* RotationView() const { return m_lastRotationUsable ? m_rotationView.Get() : nullptr; }
    int CellPixels() const { return m_cellPixels; }
    // Server frame interpolation with the headset's method: the field and the motion choice of the
    // frame just submitted, made now (Collect without sending, waits for the flow up to waitMs).
    // True when both were made; then FieldTexture (per cell: scene motion .rg, head rotation .ba,
    // as the headset's motion texture) and ChoiceTexture(n) (per ChoiceBlock pixels: 0 the field,
    // 1 head rotation only, 2 none, 3 a plane; n = 0 for two thirds back from the newer frame or the
    // middle, 1 for one third back) hold them until the next frame.
    bool MakeFieldNow(uint16_t stripeCount, size_t maxPacketBytes, double waitMs);
    // Without waiting: -1 no frame pending, 0 its flow not done yet, 1 field and choice made, 2 done
    // without them. wait: as MakeFieldNow (up to 30 ms).
    int PollField(uint16_t stripeCount, size_t maxPacketBytes, bool wait);
    ID3D11Texture2D* FieldTexture() const { return m_fieldTexture.Get(); }
    ID3D11Texture2D* ChoiceTexture(int n) const;
    int ChoiceCount() const { return m_choicePendingCount; }
    int CellsPerEye() const { return m_gridWidth / 2; }
    int GridRows() const { return m_gridHeight; }
    static int ChoiceBlock();
    // Drops a choice that was not ready while its frame was sent.
    void DiscardChoice();

    // What the choice needs besides the frames, as the headset has it: the tracking poses by
    // timestamp (the head rotation between two frames) and the views' tangents (left, right, up,
    // down, all positive) as the headset sent them.
    static void SetPoseHistory(std::shared_ptr<PoseHistory> poseHistory);
    // The received pose's time stamp nearest to timestampNs (within maxDistanceNs), else timestampNs.
    static uint64_t NearestPoseTimestamp(uint64_t timestampNs, uint64_t maxDistanceNs);
    static std::optional<uint64_t> NearestPoseTimestampIfAny(uint64_t timestampNs, uint64_t maxDistanceNs);
    // How far the head's orientation at atNs is along the turn from olderNs to newerNs (0-1, its
    // rotation projected onto that turn's axis); fallback without the poses or without a turn.
    static float RotationFraction(uint64_t olderNs, uint64_t atNs, uint64_t newerNs, float fallback);
    // PoseHistory::TimestampsBetween of the HMD's pose history; false without one.
    static bool PoseTimestampsBetween(uint64_t olderNs, uint64_t newerNs, std::vector<uint64_t>& out);
    static void SetViewTangents(const float left[4], const float right[4]);
    // The headset's eye distance (metres), for the planes from stereo depth (PlaneMotion).
    static void SetIpd(float ipd);
    // Both frames' poses for PlaneMotion (public: the offline harness times the passes with them).
    bool PlanePoses(uint64_t olderTimestamp, uint64_t newerTimestamp, PlaneMotion::Poses& out);
    // The game's layer as SteamVR hands it over: per eye uMin, vMin, uMax, vMax in its texture,
    // and the texture's size (for the game's own motion vectors, ApplyGameVectors).
    static void SetLayerBounds(const float bounds[2][4], uint32_t width, uint32_t height);

private:
    void Release();

    HMODULE m_library = nullptr;
    NV_OF_D3D11_API_FUNCTION_LIST m_api = {};
    NvOFHandle m_handle = nullptr;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;

    // The optical flow unit takes 8 bit gray (or BGRA) frames under D3D11, SteamVR's are usually
    // RGBA: the frame is copied to m_rgba and a compute shader writes its luma into the input.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_rgba;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_rgbaView;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_inputViews[2];
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_toGray;
    // Contrast (standard deviation of the luma) of every cell: flat cells are sent as unreliable.
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_inputSrvs[2];
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_cellContrast;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_contrast;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_contrastView;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_contrastStaging;
    // The cells made on the GPU (kCellVectors) and read back instead of the whole flow.
    bool m_gpuCells = false;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_cellsCs;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_cellsParams;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_outputSrv;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_backwardSrv;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_contrastSrv;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_cells;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_cellsUav;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_cellsStaging;
    // Setting "check against the surroundings" (kNeighbourhoodCheck, NeighbourhoodCheckOnCpu): cells
    // far off the median of the reliable cells around them become unreliable.
    bool m_neighbourhoodCheck = false;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_neighbourhoodCs;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_cellsSrv;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_cellsChecked;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_cellsCheckedUav;
    void NeighbourhoodCheckOnCpu(std::vector<int16_t>& grid, bool stats);
    // Setting "check repetitive patterns" (kPatternCheck, GPU only): kPatternPasses passes, ping-pong
    // between m_cells and m_cellsChecked, on the gray inputs of the two frames.
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_patternCs;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> m_patternSampler;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_cellsCheckedSrv;
    // haveRotation for kPatternCheck: the head rotation field (kRotation, from the choice's
    // resources) is a second prior when the poses of both frames are known.
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_patternParams;
    bool m_patternCheck = false;
    uint64_t m_statPatternRotationFrames = 0;
    uint64_t m_statCutFrames = 0;
    int WriteFieldParams(uint64_t olderTimestamp, uint64_t newerTimestamp);
    void DispatchChoicePasses();
    // The first frames are made on the CPU as well and compared (logged once).
    int m_validateFrames = 30;
    std::vector<int16_t> m_validateGrid;
    size_t m_validateCells = 0;
    size_t m_validateDiffer = 0;
    bool CellsOnCpu(std::vector<int16_t>& grid, bool stats);
    bool CellsOnGpu();

    // Input texels per optical flow vector (setting "optical flow grid": 4, 2 or 1).
    int m_flowGrid = 0; // 0 until Initialize takes the setting

    // The current and the previous frame, in turn.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_inputs[2];
    NvOFGPUBufferHandle m_inputHandles[2] = {};
    uint64_t m_inputTimestamps[2] = {};
    int m_current = 0;
    bool m_haveReference = false;
    bool m_lastFlowUsable = false;
    bool m_lastRotationUsable = false;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_output;
    NvOFGPUBufferHandle m_outputHandle = nullptr;
    // Backward flow (reference to input), for the forward-backward check.
    bool m_bidirectional = false;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_backward;
    NvOFGPUBufferHandle m_backwardHandle = nullptr;
    // Setting "take head rotation out first": the optical flow compares the frame with the one
    // before moved by the head rotation between them (m_warped, from the rotation field of the
    // motion choice) and finds what is left; the rotation is added to the cells again.
    bool m_compensate = false;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_warped;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_warpedUav;
    NvOFGPUBufferHandle m_warpedHandle = nullptr;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_warpCs;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_addRotationCs;
    // Setting "cells follow their surroundings' surface" (kSurroundings, after the pattern check):
    // the scene motion of each cell's surroundings (m_fit, also what the motion choice's setting
    // "text with an unsure vector stays rigid" compares the field with).
    bool m_fitPass = false;       // the pass runs
    bool m_surroundings = false;  // and replaces vectors
    bool m_rigidUnsure = false;   // the motion choice reads m_fit
    bool m_fitValid = false;      // m_fit is of the pending frame
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_surroundingsCs;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_surroundingsParams;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_fit;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_fitSrv;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_fitUav;
    // Setting "from the game when available": the game's own motion vectors (alvr_foveation.dll,
    // GameMotionShared.h), mapped into the stream frame and sent where they agree with the flow.
    bool ApplyGameVectors();
    // On the file alvr_game_vectors_dump in the temp directory: everything about this frame's
    // game vectors to alvr_game_vectors_dump\ there, for finding a wrong mapping offline.
    void DumpGameVectorsNow();
    double m_gameNextDumpCheckMs = 0.0;
    bool m_fromGame = false;
    const struct AlvrGameMotionShared* m_gameShared = nullptr;
    void* m_gameMapping = nullptr;
    double m_gameNextOpenMs = 0.0;
    std::vector<float> m_gameTables; // FoveationTables, empty without foveated encoding
    // Per stream cell: the eye (-1 outside) and where its centre is in the game's render, in render
    // pixels, for the render size it was made for.
    std::vector<int8_t> m_gameCellEye;
    std::vector<float> m_gameCellRender;
    // And the game's cells around that centre: the first of the four, and the weights.
    std::vector<uint32_t> m_gameCellIndex;
    std::vector<float> m_gameCellWeight;
    uint32_t m_gameRenderWidth = 0, m_gameRenderHeight = 0, m_gameCellsX = 0, m_gameCellsY = 0;
    // The last published game frames, copied (newest first is not kept: by frame number).
    struct GameFrame {
        uint64_t frame = 0;
        uint32_t cellsX = 0, cellsY = 0, cellPixels = 0, renderWidth = 0, renderHeight = 0;
        std::vector<float> vectors;
    };
    std::vector<GameFrame> m_gameFrames;
    std::vector<int16_t> m_gameCells, m_gameBest;
    uint64_t m_gameLastUsed = 0;
    uint64_t m_statGameUsed = 0, m_statGameNone = 0, m_statGameDisagree = 0, m_statGameCut = 0;
    uint64_t m_statGameOffset[5] = {};
    double m_statGameAgreeSum = 0.0, m_statGameMs = 0.0;
    uint64_t m_statGameWaits = 0, m_statGameWaitsNewer = 0, m_statGameWaitsUsed = 0;
    double m_statGameWaitMs = 0.0;
    void CopyGameSlots();
    bool ApplyGameVectorsCopied(double startMs);
    // Setting "head rotation as hint": the rotation field as the optical flow's external hints.
    bool m_hints = false;
    int m_hintGrid = 0; // gray texels per hint, 0: the session was made without hints
    int m_hintWidth = 0;
    int m_hintHeight = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_hint;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_hintUav;
    NvOFGPUBufferHandle m_hintHandle = nullptr;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_hintCs;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_backwardStaging;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_staging;
    Microsoft::WRL::ComPtr<ID3D11Query> m_done;
    // GPU timestamps of Submit's stages (2026-10-15, where the 13-15 ms until the vectors are ready
    // go): start, after the luma and contrast, after the optical flow, after the cells and readback.
    Microsoft::WRL::ComPtr<ID3D11Query> m_tsDisjoint;
    Microsoft::WRL::ComPtr<ID3D11Query> m_ts[4];
    bool m_tsPending = false;
    double m_pendingSubmitCpuMs = 0.0;
    uint64_t m_statTimed = 0;
    double m_statStageMs[3] = {};
    double m_statGpuSpanMs = 0.0;
    double m_statGpuSpanMaxMs = 0.0;
    double m_statWaitMs = 0.0;
    double m_statSubmitCpuMs = 0.0;

    bool m_pending = false;
    uint64_t m_pendingTimestamp = 0;
    uint64_t m_pendingReference = 0;
    double m_pendingSubmitMs = 0.0;

    int m_width = 0;
    int m_height = 0;
    // Picture pixels per texel of the optical flow input: 2, or 4 with "quarter resolution".
    int m_scale = 2;
    // NVIDIA Optical Flow's own grid (4x4 pixels) and the grid sent (cellPixels).
    int m_flowWidth = 0;
    int m_flowHeight = 0;
    int m_cellPixels = 0;
    int m_gridWidth = 0;
    int m_gridHeight = 0;
    std::vector<int16_t> m_grid;

    double m_statStartMs = 0.0;
    uint64_t m_statFrames = 0;
    uint64_t m_statLate = 0;
    double m_statReadyMs = 0.0;
    double m_statReadyMaxMs = 0.0;
    uint64_t m_statBytes = 0;
    uint64_t m_statCells = 0;
    uint64_t m_statFlatCells = 0;
    uint64_t m_statVectors = 0;
    uint64_t m_statConsistentVectors = 0;
    // This frame's vectors on cells with structure (not flat), for the cut check in Collect.
    uint64_t m_cutVectors = 0;
    uint64_t m_cutConsistent = 0;
    uint64_t m_cutCells = 0;
    std::vector<uint8_t> m_cellPassed;
    std::vector<uint8_t> m_cellChecked;
    uint64_t m_statInconsistentCells = 0;
    uint64_t m_statNeighbourhoodCells = 0;
    uint64_t m_statPatternCells = 0;
    // Setting "Motion vectors: planes from stereo depth" (PlaneMotion): cells whose vector is the
    // plane's motion (cells .w = PlaneMotion::kPlaneClass), marked for the choice and the field.
    std::unique_ptr<PlaneMotion> m_plane;
    std::vector<uint8_t> m_planeCells;
    uint64_t m_statPlaneCells = 0;
    uint64_t m_statPlaneFrames = 0;

    // Setting "HUD mask from the game": the HUD in the frame's alpha channel (HudMask), sent after the
    // vectors.
    std::unique_ptr<HudMask> m_hudMask;
    std::vector<int16_t> m_hudMotion;
    bool m_choiceDue = false;   // Collect gave the vectors, StartChoice not called yet
    bool m_hudCollect = false;  // Collect gave the vectors, CollectHud not called yet
    uint64_t m_hudReference = 0;
    uint64_t m_statHudBytes = 0;

    // Motion choice, all on the GPU: the field as the headset makes it from the vectors (head
    // rotation per cell, unreliable cells filled, 3x3 median with the rotation taken out, dead
    // zone), then the choice per block.
    void DispatchChoice();
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_rotationCs;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_fillCs;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_medianCs;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_fieldParams;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_motionUpload;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_motionUploadView;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_rotationTexture;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_rotationView;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_rotationUav;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_filledTexture;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_filledView;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_filledUav;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_fieldUav;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_lutBuffer;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_lutView;
    int m_lutSize = 0; // 0 without foveated encoding
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_select;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_selectParams;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> m_linearSampler;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_fieldTexture;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_fieldView;
    // The choice per block, and the one made before it (the choice with edges remembers it).
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_choice[2];
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_choiceView[2];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_choiceSrv[2];
    int m_choiceIndex = 0;        // m_choice written last
    // Frame generation 3x with the setting "Motion choice: one per generated frame": two choices
    // per frame, m_choice for the in-between two thirds back from the newer frame (shown first)
    // and m_choiceB for the one a third back, each remembering its own of the frame before.
    int m_choiceCount = 1;        // choices made per frame
    int m_choicePendingCount = 1; // choices of the pending frame (CollectChoice)
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_choiceB[2];
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_choiceViewB[2];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_choiceSrvB[2];
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_choiceStagingB;
    // A frame with a smaller share of its vectors passing the forward-backward check is a cut
    // (setting "cut below", halved with frame generation 3x).
    double m_cutPassedShare = 0.30;
    uint64_t m_choiceMadeFor = 0; // timestamp of the frame it was made for, 0: none yet
    // The choice with edges (setting "Motion choice: compare edges", MotionChoiceShaders.h): luma
    // and its gradients of each frame at half resolution (indexed as m_inputs), the costs of its
    // first pass per block.
    bool m_edgeChoice = false;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_grayHalfCs;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_packCs;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_selectEdgesCs;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_refineCs;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_grayHalf;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_grayHalfSrv;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_grayHalfUav;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_packed[2];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_packedSrv[2];
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_packedUav[2];
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_costs;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_costsSrv;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_costsUav;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_edgeParams;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_choiceStaging;
    Microsoft::WRL::ComPtr<ID3D11Query> m_choiceDone;
    bool m_choiceReady = false; // the choice resources exist
    bool m_choicePending = false;
    uint64_t m_choiceTimestamp = 0;
    uint64_t m_choiceReference = 0;
    int m_pendingInput = 0; // m_inputs index of the pending frame (its reference is the other)
    int m_blockWidth = 0;
    int m_blockHeight = 0;
    float m_eyeSizeRatio[2] = { 1.0f, 1.0f };
    // One row of the choice, a value per block.
    std::vector<uint8_t> m_choiceBits;
    // The encoded rows of the vectors or the choice being packed (MotionVersion 2).
    std::vector<std::vector<uint8_t>> m_rowBuffers;

    // Diagnostics: the file I:\Temp\hud_rec_trigger records the next frames as luma with their
    // poses and motion vectors to I:\Temp\hud_rec (see LumaRecordFrame).
    struct LumaRecording;
    std::shared_ptr<LumaRecording> m_lumaRec;
    int m_lumaRecCheck = 0;
    void LumaRecordFrame(uint64_t timestampNs);
    void LumaRecordGrid(uint64_t timestampNs);
};

#endif
