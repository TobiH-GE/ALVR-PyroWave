#include "FrameRender.h"
#include "GameFoveation.h"
#ifdef ALVR_PYROWAVE
#include "PyroWaveMotion.h"
#endif
#include "upscale/FsrConstants.h"
#include "upscale/shader_fsr_easu.h"
#include "upscale/shader_fsr_rcas.h"
#include "upscale/CasConstants.h"
#include "upscale/shader_cas_sharpen.h"
#include "upscale/shader_cas_upscale.h"
#include "upscale/shader_nis_sharpen.h"
#include "upscale/shader_nis_upscale.h"
#include "upscale/nis/NIS_Config.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include "alvr_server/FoveatedRenderingShared.h"
#include "alvr_server/Logger.h"
#include "alvr_server/Settings.h"
#include "alvr_server/Utils.h"
#include "alvr_server/bindings.h"

extern uint64_t g_DriverTestMode;

using namespace d3d_render_utils;

static const DirectX::XMFLOAT4X4 _identityMat = DirectX::XMFLOAT4X4(
    1.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f
);

static DirectX::XMMATRIX HmdMatrix_AsDxMat(const vr::HmdMatrix34_t& m) {
    // I think the negative Y basis is a handedness thing?
    DirectX::XMFLOAT4X4 f = DirectX::XMFLOAT4X4(
        m.m[0][0],
        m.m[1][0],
        m.m[2][0],
        0.0f,
        -m.m[0][1],
        -m.m[1][1],
        -m.m[2][1],
        0.0f,
        m.m[0][2],
        m.m[1][2],
        m.m[2][2],
        0.0f,
        m.m[0][3],
        m.m[1][3],
        m.m[2][3],
        1.0f
    );
    return DirectX::XMLoadFloat4x4(&f);
}

static DirectX::XMMATRIX HmdMatrix_AsDxMatOrientOnly(vr::HmdMatrix34_t& m) {
    // I think the negative Y basis is a handedness thing?
    DirectX::XMFLOAT4X4 f = DirectX::XMFLOAT4X4(
        m.m[0][0],
        m.m[1][0],
        m.m[2][0],
        0.0f,
        -m.m[0][1],
        -m.m[1][1],
        -m.m[2][1],
        0.0f,
        m.m[0][2],
        m.m[1][2],
        m.m[2][2],
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        1.0f
    );
    return DirectX::XMLoadFloat4x4(&f);
}

static DirectX::XMMATRIX HmdMatrix_AsDxMatPosOnly(const vr::HmdMatrix34_t& m) {
    DirectX::XMFLOAT4X4 f = DirectX::XMFLOAT4X4(
        1.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        1.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        1.0f,
        0.0f,
        m.m[0][3],
        m.m[1][3],
        m.m[2][3],
        1.0f
    );
    return DirectX::XMLoadFloat4x4(&f);
}

FrameRender::FrameRender(std::shared_ptr<CD3DRender> pD3DRender)
    : m_pD3DRender(pD3DRender) {
    // Set safe defaults for tangents and eye-to-HMD
    HmdMatrix_SetIdentity(&m_eyeToHead[0]);
    HmdMatrix_SetIdentity(&m_eyeToHead[1]);
    m_viewProj[0] = { -1.0f, 1.0f, 1.0f, -1.0f };
    m_viewProj[1] = { -1.0f, 1.0f, 1.0f, -1.0f };

    FrameRender::SetGpuPriority(m_pD3DRender->GetDevice());
}

FrameRender::~FrameRender() { }

bool FrameRender::Startup() {
    if (m_pStagingTexture) {
        return true;
    }

    //
    // Create staging texture
    // This is input texture of Video Encoder and is render target of both eyes.
    //

    D3D11_TEXTURE2D_DESC compositionTextureDesc;
    ZeroMemory(&compositionTextureDesc, sizeof(compositionTextureDesc));
    compositionTextureDesc.Width = Settings::Instance().m_renderWidth;
    compositionTextureDesc.Height = Settings::Instance().m_renderHeight;
    compositionTextureDesc.Format = Settings::Instance().m_enableHdr
        ? DXGI_FORMAT_R16G16B16A16_FLOAT
        : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    compositionTextureDesc.MipLevels = 1;
    compositionTextureDesc.ArraySize = 1;
    compositionTextureDesc.SampleDesc.Count = 1;
    compositionTextureDesc.Usage = D3D11_USAGE_DEFAULT;
    compositionTextureDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

    ComPtr<ID3D11Texture2D> compositionTexture;

    if (FAILED(m_pD3DRender->GetDevice()->CreateTexture2D(
            &compositionTextureDesc, NULL, &compositionTexture
        ))) {
        Error("Failed to create staging texture!\n");
        return false;
    }

    HRESULT hr = m_pD3DRender->GetDevice()->CreateRenderTargetView(
        compositionTexture.Get(), NULL, &m_pRenderTargetView
    );
    if (FAILED(hr)) {
        Error("CreateRenderTargetView %p %ls\n", hr, GetErrorStr(hr).c_str());
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC depthStencilDesc;
    depthStencilDesc.DepthEnable = FALSE;
    depthStencilDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    depthStencilDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
    depthStencilDesc.StencilEnable = FALSE;
    depthStencilDesc.StencilReadMask = 0xFF;
    depthStencilDesc.StencilWriteMask = 0xFF;

    // Stencil operations if pixel is front-facing
    depthStencilDesc.FrontFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
    depthStencilDesc.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_INCR;
    depthStencilDesc.FrontFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
    depthStencilDesc.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;

    // Stencil operations if pixel is back-facing
    depthStencilDesc.BackFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
    depthStencilDesc.BackFace.StencilDepthFailOp = D3D11_STENCIL_OP_DECR;
    depthStencilDesc.BackFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
    depthStencilDesc.BackFace.StencilFunc = D3D11_COMPARISON_ALWAYS;

    m_pD3DRender->GetDevice()->CreateDepthStencilState(&depthStencilDesc, &m_depthStencilState);

    // Left eye viewport

    m_viewportL.Width = (float)Settings::Instance().m_renderWidth / 2.0;
    m_viewportL.Height = (float)Settings::Instance().m_renderHeight;
    m_viewportL.MinDepth = 0.0f;
    m_viewportL.MaxDepth = 1.0f;
    m_viewportL.TopLeftX = 0;
    m_viewportL.TopLeftY = 0;

    // Right eye viewport
    m_viewportR.Width = (float)Settings::Instance().m_renderWidth / 2.0;
    m_viewportR.Height = (float)Settings::Instance().m_renderHeight;
    m_viewportR.MinDepth = 0.0f;
    m_viewportR.MaxDepth = 1.0f;
    m_viewportR.TopLeftX = (float)Settings::Instance().m_renderWidth / 2.0;
    m_viewportR.TopLeftY = 0;

    // Final composition viewport
    m_viewport.Width = (float)Settings::Instance().m_renderWidth;
    m_viewport.Height = (float)Settings::Instance().m_renderHeight;
    m_viewport.MinDepth = 0.0f;
    m_viewport.MaxDepth = 1.0f;
    m_viewport.TopLeftX = 0;
    m_viewport.TopLeftY = 0;

    // Left eye scissor
    m_scissorL.bottom = 0.0f;
    m_scissorL.left = 0.0f;
    m_scissorL.right = (float)Settings::Instance().m_renderWidth / 2.0f;
    m_scissorL.top = (float)Settings::Instance().m_renderHeight;

    // Right eye scissor
    m_scissorR.bottom = 0.0f;
    m_scissorR.left = (float)Settings::Instance().m_renderWidth / 2.0f;
    m_scissorR.right = (float)Settings::Instance().m_renderWidth;
    m_scissorR.top = (float)Settings::Instance().m_renderHeight;

    // Final composition scissor
    m_scissor.bottom = 0.0f;
    m_scissor.left = 0.0f;
    m_scissor.right = (float)Settings::Instance().m_renderWidth;
    m_scissor.top = (float)Settings::Instance().m_renderHeight;

    //
    // Compile shaders
    //

    std::vector<uint8_t> vshader(
        FRAME_RENDER_VS_CSO_PTR, FRAME_RENDER_VS_CSO_PTR + FRAME_RENDER_VS_CSO_LEN
    );
    hr = m_pD3DRender->GetDevice()->CreateVertexShader(
        (const DWORD*)&vshader[0], vshader.size(), NULL, &m_pVertexShader
    );
    if (FAILED(hr)) {
        Error("CreateVertexShader %p %ls\n", hr, GetErrorStr(hr).c_str());
        return false;
    }

    std::vector<uint8_t> pshader(
        FRAME_RENDER_PS_CSO_PTR, FRAME_RENDER_PS_CSO_PTR + FRAME_RENDER_PS_CSO_LEN
    );
    hr = m_pD3DRender->GetDevice()->CreatePixelShader(
        (const DWORD*)&pshader[0], pshader.size(), NULL, &m_pPixelShader
    );
    if (FAILED(hr)) {
        Error("CreatePixelShader %p %ls\n", hr, GetErrorStr(hr).c_str());
        return false;
    }

    //
    // Create input layout
    //

    // Define the input layout
    D3D11_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "VIEW", 0, DXGI_FORMAT_R32_UINT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    UINT numElements = ARRAYSIZE(layout);

    // Create the input layout
    hr = m_pD3DRender->GetDevice()->CreateInputLayout(
        layout, numElements, &vshader[0], vshader.size(), &m_pVertexLayout
    );
    if (FAILED(hr)) {
        Error("CreateInputLayout %p %ls\n", hr, GetErrorStr(hr).c_str());
        return false;
    }

    // Set the input layout
    m_pD3DRender->GetContext()->IASetInputLayout(m_pVertexLayout.Get());

    //
    // Create frame render CBuffer
    //
    struct FrameRenderBuffer {
        float encodingGamma;
        float _align0;
        float _align1;
        float _align2;
    };
    FrameRenderBuffer frameRenderStruct
        = { (float)(1.0 / Settings::Instance().m_encodingGamma), 0.0f, 0.0f, 0.0f };
    m_pFrameRenderCBuffer = CreateBuffer(m_pD3DRender->GetDevice(), frameRenderStruct);

    //
    // Create vertex buffer
    //

    // Src texture has various geometry and we should use the part of the textures.
    // That part are defined by uv-coordinates of "bounds" passed to
    // IVRDriverDirectModeComponent::SubmitLayer. So we should update uv-coordinates for every
    // frames and layers.
    D3D11_BUFFER_DESC bd;
    ZeroMemory(&bd, sizeof(bd));
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.ByteWidth = sizeof(SimpleVertex) * 8;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    hr = m_pD3DRender->GetDevice()->CreateBuffer(&bd, NULL, &m_pVertexBuffer);
    if (FAILED(hr)) {
        Error("CreateBuffer 1 %p %ls\n", hr, GetErrorStr(hr).c_str());
        return false;
    }

    // Set vertex buffer
    UINT stride = sizeof(SimpleVertex);
    UINT offset = 0;
    m_pD3DRender->GetContext()->IASetVertexBuffers(
        0, 1, m_pVertexBuffer.GetAddressOf(), &stride, &offset
    );

    //
    // Create index buffer
    //

    WORD indices[] = { 0, 1, 2, 0, 3, 1,

                       4, 5, 6, 4, 7, 5 };

    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.ByteWidth = sizeof(indices);
    bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    bd.CPUAccessFlags = 0;

    D3D11_SUBRESOURCE_DATA InitData;
    ZeroMemory(&InitData, sizeof(InitData));
    InitData.pSysMem = indices;

    hr = m_pD3DRender->GetDevice()->CreateBuffer(&bd, &InitData, &m_pIndexBuffer);
    if (FAILED(hr)) {
        Error("CreateBuffer 2 %p %ls\n", hr, GetErrorStr(hr).c_str());
        return false;
    }

    // Set index buffer
    m_pD3DRender->GetContext()->IASetIndexBuffer(m_pIndexBuffer.Get(), DXGI_FORMAT_R16_UINT, 0);

    // Set primitive topology
    m_pD3DRender->GetContext()->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // Create the sample state
    D3D11_SAMPLER_DESC sampDesc;
    ZeroMemory(&sampDesc, sizeof(sampDesc));
    sampDesc.Filter = D3D11_FILTER_ANISOTROPIC;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    sampDesc.MaxAnisotropy = D3D11_REQ_MAXANISOTROPY;
    sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampDesc.MinLOD = 0;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    hr = m_pD3DRender->GetDevice()->CreateSamplerState(&sampDesc, &m_pSamplerLinear);
    if (FAILED(hr)) {
        Error("CreateSamplerState %p %ls\n", hr, GetErrorStr(hr).c_str());
        return false;
    }

    //
    // Create alpha blend state
    // We need alpha blending to support layer.
    //

    // BlendState for first layer.
    // Some VR apps (like SteamVR Home beta) submit the texture that alpha is zero on all pixels.
    // So we need to ignore alpha of first layer.
    D3D11_BLEND_DESC BlendDesc;
    ZeroMemory(&BlendDesc, sizeof(BlendDesc));
    BlendDesc.AlphaToCoverageEnable = FALSE;
    BlendDesc.IndependentBlendEnable = FALSE;
    for (int i = 0; i < 8; i++) {
        BlendDesc.RenderTarget[i].BlendEnable = TRUE;
        BlendDesc.RenderTarget[i].SrcBlend = D3D11_BLEND_ONE;
        BlendDesc.RenderTarget[i].DestBlend = D3D11_BLEND_ZERO;
        BlendDesc.RenderTarget[i].BlendOp = D3D11_BLEND_OP_ADD;
        BlendDesc.RenderTarget[i].SrcBlendAlpha = D3D11_BLEND_ONE;
        BlendDesc.RenderTarget[i].DestBlendAlpha = D3D11_BLEND_ZERO;
        BlendDesc.RenderTarget[i].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        // The alpha as well: a game's may hold where its HUD is (HudMask). Nothing else reads it.
        BlendDesc.RenderTarget[i].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    }

    hr = m_pD3DRender->GetDevice()->CreateBlendState(&BlendDesc, &m_pBlendStateFirst);
    if (FAILED(hr)) {
        Error("CreateBlendState %p %ls\n", hr, GetErrorStr(hr).c_str());
        return false;
    }

    // BleandState for other layers than first.
    BlendDesc.AlphaToCoverageEnable = FALSE;
    BlendDesc.IndependentBlendEnable = FALSE;
    for (int i = 0; i < 8; i++) {
        BlendDesc.RenderTarget[i].BlendEnable = TRUE;
        BlendDesc.RenderTarget[i].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        BlendDesc.RenderTarget[i].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        BlendDesc.RenderTarget[i].BlendOp = D3D11_BLEND_OP_ADD;
        BlendDesc.RenderTarget[i].SrcBlendAlpha = D3D11_BLEND_ONE;
        BlendDesc.RenderTarget[i].DestBlendAlpha = D3D11_BLEND_ZERO;
        BlendDesc.RenderTarget[i].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        // Their alpha is only for blending them; the picture's stays the game's (above).
        BlendDesc.RenderTarget[i].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED
            | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
    }

    hr = m_pD3DRender->GetDevice()->CreateBlendState(&BlendDesc, &m_pBlendState);
    if (FAILED(hr)) {
        Error("CreateBlendState %p %ls\n", hr, GetErrorStr(hr).c_str());
        return false;
    }

    m_pStagingTexture = compositionTexture;

    std::vector<uint8_t> quadShaderCSO(
        QUAD_SHADER_CSO_PTR, QUAD_SHADER_CSO_PTR + QUAD_SHADER_CSO_LEN
    );
    ComPtr<ID3D11VertexShader> quadVertexShader
        = CreateVertexShader(m_pD3DRender->GetDevice(), quadShaderCSO);

    enableColorCorrection = Settings::Instance().m_enableColorCorrection;
    if (enableColorCorrection) {
        std::vector<uint8_t> colorCorrectionShaderCSO(
            COLOR_CORRECTION_CSO_PTR, COLOR_CORRECTION_CSO_PTR + COLOR_CORRECTION_CSO_LEN
        );

        ComPtr<ID3D11Texture2D> colorCorrectedTexture = CreateTexture(
            m_pD3DRender->GetDevice(),
            Settings::Instance().m_renderWidth,
            Settings::Instance().m_renderHeight,
            Settings::Instance().m_enableHdr ? DXGI_FORMAT_R16G16B16A16_FLOAT
                                             : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
        );

        struct ColorCorrection {
            float renderWidth;
            float renderHeight;
            float brightness;
            float contrast;
            float saturation;
            float gamma;
            float sharpening;
            float _align;
        };
        ColorCorrection colorCorrectionStruct = {
            (float)Settings::Instance().m_renderWidth, (float)Settings::Instance().m_renderHeight,
            Settings::Instance().m_brightness,         Settings::Instance().m_contrast + 1.f,
            Settings::Instance().m_saturation + 1.f,   Settings::Instance().m_gamma,
            Settings::Instance().m_sharpening
        };
        ComPtr<ID3D11Buffer> colorCorrectionBuffer
            = CreateBuffer(m_pD3DRender->GetDevice(), colorCorrectionStruct);

        m_colorCorrectionPipeline = std::make_unique<RenderPipeline>(m_pD3DRender->GetDevice());
        m_colorCorrectionPipeline->Initialize(
            { m_pStagingTexture.Get() },
            quadVertexShader.Get(),
            colorCorrectionShaderCSO,
            colorCorrectedTexture.Get(),
            colorCorrectionBuffer.Get()
        );

        m_pStagingTexture = colorCorrectedTexture;
    }

    enableFFE = Settings::Instance().m_enableFoveatedEncoding;
    if (enableFFE) {
        m_ffr = std::make_unique<FFR>(m_pD3DRender->GetDevice());
        m_ffr->Initialize(m_pStagingTexture.Get());

        m_pStagingTexture = m_ffr->GetOutputTexture();
    }

    if (Settings::Instance().m_enableHdr) {
        std::vector<uint8_t> yuv420ShaderCSO(
            RGBTOYUV420_CSO_PTR, RGBTOYUV420_CSO_PTR + RGBTOYUV420_CSO_LEN
        );
        uint32_t texWidth, texHeight;
        GetEncodingResolution(&texWidth, &texHeight);

        ComPtr<ID3D11Texture2D> yuvTexture = CreateTexture(
            m_pD3DRender->GetDevice(),
            texWidth,
            texHeight,
            Settings::Instance().m_use10bitEncoder ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12
        );

        struct YUVParams {
            float offset[4];
            float yCoeff[4];
            float uCoeff[4];
            float vCoeff[4];

            float renderWidth;
            float renderHeight;
            float _padding0;
            float _padding1;
        };

        // Bless this page for ending my stint of plugging in random values
        // from other projects:
        // https://kdashg.github.io/misc/colors/from-coeffs.html
        YUVParams paramStruct_bt2020_8bit_full
            = { { 0.0000000f, 0.5019608f, 0.5019608f, 0.0f }, // offset
                { 0.2627000f, 0.6780000f, 0.0593000f, 0.0f }, // yCoeff
                { -0.1390825f, -0.3589567f, 0.4980392f, 0.0f }, // uCoeff
                { 0.4980392f, -0.4579826f, -0.0400566f, 0.0f }, // vCoeff
                (float)texWidth,
                (float)texHeight,
                0.0,
                0.0 };

        YUVParams paramStruct_bt2020_10bit_full
            = { { 0.0000000f, 0.5004888f, 0.5004888f, 0.0f }, // offset
                { 0.2627000f, 0.6780000f, 0.0593000f, 0.0f }, // yCoeff
                { -0.1394936f, -0.3600177f, 0.4995112f, 0.0f }, // uCoeff
                { 0.4995112f, -0.4593363f, -0.0401750f, 0.0f }, // vCoeff
                (float)texWidth,
                (float)texHeight,
                0.0,
                0.0 };

        YUVParams paramStruct_bt2020_8bit_limited
            = { { 0.0627451f, 0.5019608f, 0.5019608f, 0.0f }, // offset
                { 0.2256129f, 0.5822824f, 0.0509282f, 0.0f }, // yCoeff
                { -0.1226554f, -0.3165603f, 0.4392157f, 0.0f }, // uCoeff
                { 0.4392157f, -0.4038902f, -0.0353255f, 0.0f }, // vCoeff
                (float)texWidth,
                (float)texHeight,
                0.0,
                0.0 };

        YUVParams paramStruct_bt2020_10bit_limited
            = { { 0.0625611f, 0.5004888f, 0.5004888f, 0.0f }, // offset
                { 0.2249513f, 0.5805748f, 0.0507789f, 0.0f }, // yCoeff
                { -0.1222957f, -0.3156319f, 0.4379277f, 0.0f }, // uCoeff
                { 0.4379277f, -0.4027058f, -0.0352219f, 0.0f }, // vCoeff
                (float)texWidth,
                (float)texHeight,
                0.0,
                0.0 };

        YUVParams& paramStruct = paramStruct_bt2020_8bit_full;
        if (Settings::Instance().m_use10bitEncoder) {
            if (Settings::Instance().m_useFullRangeEncoding) {
                paramStruct = paramStruct_bt2020_10bit_full;
            } else {
                paramStruct = paramStruct_bt2020_10bit_limited;
            }
        } else {
            if (Settings::Instance().m_useFullRangeEncoding) {
                paramStruct = paramStruct_bt2020_8bit_full;
            } else {
                paramStruct = paramStruct_bt2020_8bit_limited;
            }
        }

        ComPtr<ID3D11Buffer> paramBuffer = CreateBuffer(m_pD3DRender->GetDevice(), paramStruct);

        m_yuvPipeline = std::make_unique<RenderPipelineYUV>(m_pD3DRender->GetDevice());
        m_yuvPipeline->Initialize(
            { m_pStagingTexture.Get() },
            quadVertexShader.Get(),
            yuv420ShaderCSO,
            yuvTexture.Get(),
            paramBuffer.Get()
        );

        m_pStagingTexture = yuvTexture;
    }

    Debug("Staging Texture created\n");

    return true;
}

void FrameRender::SetViewsConfig(
    vr::HmdRect2_t projLeft,
    vr::HmdMatrix34_t eyeToHeadLeft,
    vr::HmdRect2_t projRight,
    vr::HmdMatrix34_t eyeToHeadRight
) {
    m_viewProj[0] = projLeft;
    m_eyeToHead[0] = eyeToHeadLeft;
    m_viewProj[1] = projRight;
    m_eyeToHead[1] = eyeToHeadRight;
}

bool FrameRender::RenderFrame(
    ID3D11Texture2D* pTexture[][2],
    vr::VRTextureBounds_t bounds[][2],
    vr::HmdMatrix34_t poses[],
    int layerCount,
    bool recentering,
    const std::string& message,
    const std::string& debugText
) {
    // Set render target
    m_pD3DRender->GetContext()->OMSetRenderTargets(1, m_pRenderTargetView.GetAddressOf(), NULL);

    m_pD3DRender->GetContext()->OMSetDepthStencilState(m_depthStencilState.Get(), 0);

    // Clear the back buffer
    m_pD3DRender->GetContext()->ClearRenderTargetView(
        m_pRenderTargetView.Get(), DirectX::Colors::MidnightBlue
    );

    // Overlay recentering texture on top of all layers.
    int recenterLayer = -1;
    if (recentering) {
        recenterLayer = layerCount;
        layerCount++;
    }

    // Set up our projection, HMD, and HMD-to-eye transforms once
    const auto nearZ = 0.001f;
    const auto farZ = 1.0f;
    DirectX::XMMATRIX projectionMatL = DirectX::XMMatrixPerspectiveOffCenterRH(
        m_viewProj[0].vTopLeft.v[0] * nearZ,
        m_viewProj[0].vBottomRight.v[0] * nearZ,
        -m_viewProj[0].vTopLeft.v[1] * nearZ,
        -m_viewProj[0].vBottomRight.v[1] * nearZ,
        nearZ,
        farZ
    );
    DirectX::XMMATRIX projectionMatR = DirectX::XMMatrixPerspectiveOffCenterRH(
        m_viewProj[1].vTopLeft.v[0] * nearZ,
        m_viewProj[1].vBottomRight.v[0] * nearZ,
        -m_viewProj[1].vTopLeft.v[1] * nearZ,
        -m_viewProj[1].vBottomRight.v[1] * nearZ,
        nearZ,
        farZ
    );
    DirectX::XMMATRIX hmdToEyeMatL
        = DirectX::XMMatrixInverse(nullptr, HmdMatrix_AsDxMatPosOnly(m_eyeToHead[0]));
    DirectX::XMMATRIX hmdToEyeMatR
        = DirectX::XMMatrixInverse(nullptr, HmdMatrix_AsDxMatPosOnly(m_eyeToHead[1]));
    DirectX::XMMATRIX hmdPoseForTargetTs
        = HmdMatrix_AsDxMatOrientOnly(poses[0]); // Set to HmdMatrix_AsDxMat to debug the rendering

    // I think the negative Y basis is a handedness thing?
    DirectX::XMMATRIX identityMat = DirectX::XMLoadFloat4x4(&_identityMat);

    for (int i = 0; i < layerCount; i++) {
        ID3D11Texture2D* textures[2];
        vr::VRTextureBounds_t bound[2];

        if (i == recenterLayer) {
            textures[0] = (ID3D11Texture2D*)m_recenterTexture.Get();
            textures[1] = (ID3D11Texture2D*)m_recenterTexture.Get();
            bound[0].uMin = bound[0].vMin = bound[1].uMin = bound[1].vMin = 0.0f;
            bound[0].uMax = bound[0].vMax = bound[1].uMax = bound[1].vMax = 1.0f;
        } else {
            textures[0] = pTexture[i][0];
            textures[1] = pTexture[i][1];
            bound[0] = bounds[i][0];
            bound[1] = bounds[i][1];
        }
        if (textures[0] == NULL || textures[1] == NULL) {
            Debug(
                "Ignore NULL layer. layer=%d/%d%s%s\n",
                i,
                layerCount,
                recentering ? L" (recentering)" : L"",
                !message.empty() ? L" (message)" : L""
            );
            continue;
        }

        D3D11_TEXTURE2D_DESC srcDesc;
        textures[0]->GetDesc(&srcDesc);

        D3D11_SHADER_RESOURCE_VIEW_DESC SRVDesc = {};
        SRVDesc.Format = srcDesc.Format;
        SRVDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        SRVDesc.Texture2D.MostDetailedMip = 0;
        SRVDesc.Texture2D.MipLevels = 1;

        ComPtr<ID3D11ShaderResourceView> pShaderResourceView[2];

        HRESULT hr = m_pD3DRender->GetDevice()->CreateShaderResourceView(
            textures[0], &SRVDesc, pShaderResourceView[0].ReleaseAndGetAddressOf()
        );
        if (FAILED(hr)) {
            Error("CreateShaderResourceView %p %ls\n", hr, GetErrorStr(hr).c_str());
            return false;
        }
        hr = m_pD3DRender->GetDevice()->CreateShaderResourceView(
            textures[1], &SRVDesc, pShaderResourceView[1].ReleaseAndGetAddressOf()
        );
        if (FAILED(hr)) {
            Error("CreateShaderResourceView %p %ls\n", hr, GetErrorStr(hr).c_str());
            return false;
        }

        if (i == 0) {
            m_pD3DRender->GetContext()->OMSetBlendState(m_pBlendStateFirst.Get(), NULL, 0xffffffff);
        } else {
            m_pD3DRender->GetContext()->OMSetBlendState(m_pBlendState.Get(), NULL, 0xffffffff);
        }

        int inputColorAdjust = 0;
        if (Settings::Instance().m_enableHdr) {
            if (SRVDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                || SRVDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
                || SRVDesc.Format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) {
                inputColorAdjust = 1; // do sRGB manually
            }
            if (Settings::Instance().m_forceHdrSrgbCorrection) {
                inputColorAdjust = 1;
            }
            if (Settings::Instance().m_clampHdrExtendedRange) {
                inputColorAdjust |= 0x10; // Clamp values to 0.0 to 1.0
            }
        } else {
            if (SRVDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                && SRVDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
                && SRVDesc.Format != DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) {
                inputColorAdjust = 2; // undo sRGB?

                if (Settings::Instance().m_forceHdrSrgbCorrection) {
                    inputColorAdjust = 0;
                }
            }

            if (Settings::Instance().m_clampHdrExtendedRange) {
                inputColorAdjust |= 0x10; // Clamp values to 0.0 to 1.0
            }
        }

        // The game's layer, rendered smaller for upscaling: scaled up to the eyes' size first. The
        // color handling above stays as for the game's texture: the upscaled values are the ones
        // its view returns.
        if (i == 0 && recenterLayer != 0) {
            UpscaleEyes(textures, bound, pShaderResourceView);
#ifdef ALVR_PYROWAVE
            // For the game's own motion vectors: which part of its texture each eye is.
            const float layerBounds[2][4] = { { bound[0].uMin, bound[0].vMin, bound[0].uMax, bound[0].vMax },
                                              { bound[1].uMin, bound[1].vMin, bound[1].uMax, bound[1].vMax } };
            PyroWaveMotion::SetLayerBounds(layerBounds, srcDesc.Width, srcDesc.Height);
#endif
        }

        //
        // Update uv-coordinates in vertex buffer according to bounds.
        //

        DirectX::XMMATRIX framePose
            = (i == recenterLayer) ? identityMat : HmdMatrix_AsDxMatOrientOnly(poses[i]);
        DirectX::XMMATRIX framePoseInv = DirectX::XMMatrixInverse(nullptr, framePose);

        // framePose is the position of the layer in space, ie an identity matrix
        // would place the quad perpendicular in the floor at 0,0,0
        DirectX::XMMATRIX viewMatDiff
            = DirectX::XMMatrixInverse(nullptr, hmdPoseForTargetTs * framePoseInv);

        DirectX::XMMATRIX transformMatL = viewMatDiff * hmdToEyeMatL * projectionMatL;
        DirectX::XMMATRIX transformMatR = viewMatDiff * hmdToEyeMatR * projectionMatR;

        if (i == recenterLayer) {
            transformMatL = identityMat;
            transformMatR = identityMat;
        }

        const auto depth = 700.0f;
        const auto m = 1.0f;
        DirectX::XMFLOAT4 vertsL[4];
        DirectX::XMFLOAT4 vertsR[4];

        DirectX::XMVECTORF32 vertsL_VF32[4]
            = { { { { -1.0f * -m_viewProj[0].vTopLeft.v[0] * depth * m,
                      1.0f * -m_viewProj[0].vTopLeft.v[1] * depth * m,
                      -depth,
                      1.0f } } },
                { { { 1.0f * m_viewProj[0].vBottomRight.v[0] * depth * m,
                      -1.0f * m_viewProj[0].vBottomRight.v[1] * depth * m,
                      -depth,
                      1.0f } } },
                { { { 1.0f * m_viewProj[0].vBottomRight.v[0] * depth * m,
                      1.0f * -m_viewProj[0].vTopLeft.v[1] * depth * m,
                      -depth,
                      1.0f } } },
                { { { -1.0f * -m_viewProj[0].vTopLeft.v[0] * depth * m,
                      -1.0f * m_viewProj[0].vBottomRight.v[1] * depth * m,
                      -depth,
                      1.0f } } } };

        for (int i = 0; i < 4; i++) {
            DirectX::XMStoreFloat4(
                &vertsL[i], DirectX::XMVector3Transform(vertsL_VF32[i], transformMatL)
            );
        }

        DirectX::XMVECTORF32 vertsR_VF32[4]
            = { { { { -1.0f * -m_viewProj[1].vTopLeft.v[0] * depth * m,
                      1.0f * -m_viewProj[1].vTopLeft.v[1] * depth * m,
                      -depth,
                      1.0f } } },
                { { { 1.0f * m_viewProj[1].vBottomRight.v[0] * depth * m,
                      -1.0f * m_viewProj[1].vBottomRight.v[1] * depth * m,
                      -depth,
                      1.0f } } },
                { { { 1.0f * m_viewProj[1].vBottomRight.v[0] * depth * m,
                      1.0f * -m_viewProj[1].vTopLeft.v[1] * depth * m,
                      -depth,
                      1.0f } } },
                { { { -1.0f * -m_viewProj[1].vTopLeft.v[0] * depth * m,
                      -1.0f * m_viewProj[1].vBottomRight.v[1] * depth * m,
                      -depth,
                      1.0f } } } };

        for (int i = 0; i < 4; i++) {
            DirectX::XMStoreFloat4(
                &vertsR[i], DirectX::XMVector3Transform(vertsR_VF32[i], transformMatR)
            );
        }

        // We discard the z value because we never want any clipping,
        // but we do want the w value for perspective correction.
        SimpleVertex vertices[] = {
            // Left View
            { DirectX::XMFLOAT4(vertsL[0].x, vertsL[0].y, 0.5, vertsL[0].w),
              DirectX::XMFLOAT2(bound[0].uMin, bound[0].vMax),
              0 + (inputColorAdjust * 2) },
            { DirectX::XMFLOAT4(vertsL[1].x, vertsL[1].y, 0.5, vertsL[1].w),
              DirectX::XMFLOAT2(bound[0].uMax, bound[0].vMin),
              0 + (inputColorAdjust * 2) },
            { DirectX::XMFLOAT4(vertsL[2].x, vertsL[2].y, 0.5, vertsL[2].w),
              DirectX::XMFLOAT2(bound[0].uMax, bound[0].vMax),
              0 + (inputColorAdjust * 2) },
            { DirectX::XMFLOAT4(vertsL[3].x, vertsL[3].y, 0.5, vertsL[3].w),
              DirectX::XMFLOAT2(bound[0].uMin, bound[0].vMin),
              0 + (inputColorAdjust * 2) },
            // Right View
            { DirectX::XMFLOAT4(vertsR[0].x, vertsR[0].y, 0.5, vertsR[0].w),
              DirectX::XMFLOAT2(bound[1].uMin, bound[1].vMax),
              1 + (inputColorAdjust * 2) },
            { DirectX::XMFLOAT4(vertsR[1].x, vertsR[1].y, 0.5, vertsR[1].w),
              DirectX::XMFLOAT2(bound[1].uMax, bound[1].vMin),
              1 + (inputColorAdjust * 2) },
            { DirectX::XMFLOAT4(vertsR[2].x, vertsR[2].y, 0.5, vertsR[2].w),
              DirectX::XMFLOAT2(bound[1].uMax, bound[1].vMax),
              1 + (inputColorAdjust * 2) },
            { DirectX::XMFLOAT4(vertsR[3].x, vertsR[3].y, 0.5, vertsR[3].w),
              DirectX::XMFLOAT2(bound[1].uMin, bound[1].vMin),
              1 + (inputColorAdjust * 2) },
        };

        D3D11_MAPPED_SUBRESOURCE mapped = { 0 };
        hr = m_pD3DRender->GetContext()->Map(
            m_pVertexBuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped
        );
        if (FAILED(hr)) {
            Error("Map %p %ls\n", hr, GetErrorStr(hr).c_str());
            return false;
        }
        memcpy(mapped.pData, vertices, sizeof(vertices));

        m_pD3DRender->GetContext()->Unmap(m_pVertexBuffer.Get(), 0);

        // Set the input layout
        m_pD3DRender->GetContext()->IASetInputLayout(m_pVertexLayout.Get());

        //
        // Set buffers
        //

        UINT stride = sizeof(SimpleVertex);
        UINT offset = 0;
        m_pD3DRender->GetContext()->IASetVertexBuffers(
            0, 1, m_pVertexBuffer.GetAddressOf(), &stride, &offset
        );

        m_pD3DRender->GetContext()->IASetIndexBuffer(m_pIndexBuffer.Get(), DXGI_FORMAT_R16_UINT, 0);
        m_pD3DRender->GetContext()->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_pD3DRender->GetContext()->PSSetConstantBuffers(
            0, 1, m_pFrameRenderCBuffer.GetAddressOf()
        );

        //
        // Set shaders
        //

        m_pD3DRender->GetContext()->VSSetShader(m_pVertexShader.Get(), nullptr, 0);
        m_pD3DRender->GetContext()->PSSetShader(m_pPixelShader.Get(), nullptr, 0);

        ID3D11ShaderResourceView* shaderResourceView[2]
            = { pShaderResourceView[0].Get(), pShaderResourceView[1].Get() };
        m_pD3DRender->GetContext()->PSSetShaderResources(0, 2, shaderResourceView);

        m_pD3DRender->GetContext()->PSSetSamplers(0, 1, m_pSamplerLinear.GetAddressOf());

        //
        // Draw
        //

        // Left eye
        m_pD3DRender->GetContext()->RSSetViewports(1, &m_viewportL);
        m_pD3DRender->GetContext()->RSSetScissorRects(1, &m_scissorL);
        m_pD3DRender->GetContext()->DrawIndexed(VERTEX_INDEX_COUNT / 2, 0, 0);

        // Right eye
        m_pD3DRender->GetContext()->RSSetViewports(1, &m_viewportR);
        m_pD3DRender->GetContext()->RSSetScissorRects(1, &m_scissorR);
        m_pD3DRender->GetContext()->DrawIndexed(
            VERTEX_INDEX_COUNT / 2, (VERTEX_INDEX_COUNT / 2), 0
        );
    }

    DrawFoveationPreview();

    // Restore full viewport/scissor rect for the rest
    m_pD3DRender->GetContext()->RSSetViewports(1, &m_viewport);
    m_pD3DRender->GetContext()->RSSetScissorRects(1, &m_scissor);

    if (enableColorCorrection) {
        m_colorCorrectionPipeline->Render();
    }

    if (enableFFE) {
        m_ffr->Render();
    }

    if (Settings::Instance().m_enableHdr) {
        m_yuvPipeline->Render();
    }

    m_pD3DRender->GetContext()->Flush();

    return true;
}

ComPtr<ID3D11Texture2D> FrameRender::GetTexture() { return m_pStagingTexture; }

void FrameRender::GetEncodingResolution(uint32_t* width, uint32_t* height) {
    if (enableFFE) {
        m_ffr->GetOptimizedResolution(width, height);
    } else {
        *width = Settings::Instance().m_renderWidth;
        *height = Settings::Instance().m_renderHeight;
    }
}

// --- Foveated rendering in the game: the zones, darkened for a moment ---

namespace {
// A triangle covering the viewport.
const char kPreviewVs[] = R"(
float4 main(uint id : SV_VertexID) : SV_Position {
    const float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
}
)";
// The brightness the zone at this pixel keeps (the left eye's grid in the left half of the
// texture, the right eye's in the right half), as alpha: the blend multiplies the frame by it.
// 0 marks the hidden edges (not rendered at all): magenta there, not to be taken for a dark zone.
const char kPreviewPs[] = R"(
Texture2D<float> keep : register(t0);
SamplerState pointClamp : register(s0);
cbuffer PreviewParams : register(b0) {
    float4 viewport; // x, y, width, height
    float eye;
    float3 pad;
};
float4 main(float4 pos : SV_Position) : SV_Target {
    const float2 uv = saturate((pos.xy - viewport.xy) / viewport.zw);
    const float k = keep.SampleLevel(pointClamp, float2((eye + uv.x) * 0.5, uv.y), 0);
    return k < 0.5 / 255.0 ? float4(1, 0, 1, 0) : float4(0, 0, 0, k);
}
)";
struct PreviewParams {
    float viewport[4];
    float eye;
    float pad[3];
};
} // namespace

bool FrameRender::CreateFoveationPreview() {
    using CompileFn = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**
    );
    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = compiler ? reinterpret_cast<CompileFn>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    if (compile == nullptr) {
        return false;
    }
    ID3D11Device* device = m_pD3DRender->GetDevice();
    ComPtr<ID3DBlob> vs, ps, errors;
    bool ok = SUCCEEDED(compile(kPreviewVs, sizeof(kPreviewVs) - 1, "PreviewVS", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, &errors))
        && SUCCEEDED(compile(kPreviewPs, sizeof(kPreviewPs) - 1, "PreviewPS", nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, &errors))
        && SUCCEEDED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &m_previewVs))
        && SUCCEEDED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &m_previewPs));
    // The blobs belong to the compiler DLL: released before it is unloaded.
    vs.Reset();
    ps.Reset();
    errors.Reset();
    FreeLibrary(compiler);
    if (!ok) {
        return false;
    }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 2 * ALVR_FOVEATION_GRID;
    td.Height = ALVR_FOVEATION_GRID;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(PreviewParams);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    // The frame times the zone's alpha, plus the color where alpha is 0 (the hidden edges); the
    // frame's alpha stays.
    D3D11_BLEND_DESC blend = {};
    blend.RenderTarget[0].BlendEnable = TRUE;
    blend.RenderTarget[0].SrcBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].DestBlend = D3D11_BLEND_SRC_ALPHA;
    blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    return SUCCEEDED(device->CreateTexture2D(&td, nullptr, &m_previewTexture))
        && SUCCEEDED(device->CreateShaderResourceView(m_previewTexture.Get(), nullptr, &m_previewView))
        && SUCCEEDED(device->CreateBuffer(&bd, nullptr, &m_previewParams))
        && SUCCEEDED(device->CreateBlendState(&blend, &m_previewBlend))
        && SUCCEEDED(device->CreateSamplerState(&sd, &m_previewSampler));
}

// Over the eyes just drawn: each zone of the game's foveated rendering darker the coarser it shades,
// while GameFoveation::Preview says so (2 s after its values changed). The eye's view fills its
// viewport, as the grid's coordinates do.
void FrameRender::DrawFoveationPreview() {
    static uint8_t rates[2][ALVR_FOVEATION_GRID][ALVR_FOVEATION_GRID];
    if (m_previewFailed || !GameFoveation::Preview(rates)) {
        return;
    }
    if (!m_previewPs && !CreateFoveationPreview()) {
        m_previewFailed = true;
        Info("Foveated rendering in the game: the zones' preview is not available\n");
        return;
    }
    // Brightness kept by pixels per shading: 1, 2, 4, 8, 16.
    static uint8_t keep[ALVR_FOVEATION_GRID][2 * ALVR_FOVEATION_GRID];
    for (int eye = 0; eye < 2; eye++) {
        for (int y = 0; y < ALVR_FOVEATION_GRID; y++) {
            for (int x = 0; x < ALVR_FOVEATION_GRID; x++) {
                const uint8_t r = rates[eye][y][x];
                const int pixels = AlvrFoveationRateX(r) * AlvrFoveationRateY(r);
                // 0 (magenta): not rendered at all (the edges the lenses do not show).
                keep[y][eye * ALVR_FOVEATION_GRID + x] = r == ALVR_RATE_CULL ? 0
                    : pixels <= 1 ? 255 : pixels <= 2 ? 180 : pixels <= 4 ? 115 : pixels <= 8 ? 75 : 45;
            }
        }
    }
    // Once per preview: how much of the left eye shows as hidden.
    static ULONGLONG lastLog = 0;
    if (GetTickCount64() - lastLog > 3000) {
        int hidden = 0;
        for (int y = 0; y < ALVR_FOVEATION_GRID; y++) {
            for (int x = 0; x < ALVR_FOVEATION_GRID; x++) {
                hidden += rates[0][y][x] == ALVR_RATE_CULL;
            }
        }
        Info("Zone preview: %.0f %% of the left eye marked as hidden (magenta)\n",
             100.0 * hidden / (ALVR_FOVEATION_GRID * ALVR_FOVEATION_GRID));
    }
    lastLog = GetTickCount64();
    ID3D11DeviceContext* context = m_pD3DRender->GetContext();
    context->UpdateSubresource(m_previewTexture.Get(), 0, nullptr, keep, sizeof(keep[0]), 0);

    // The state the passes after this one may rely on.
    ComPtr<ID3D11BlendState> oldBlend;
    float oldFactor[4];
    UINT oldMask;
    context->OMGetBlendState(&oldBlend, oldFactor, &oldMask);
    ComPtr<ID3D11InputLayout> oldLayout;
    context->IAGetInputLayout(&oldLayout);
    D3D11_PRIMITIVE_TOPOLOGY oldTopology;
    context->IAGetPrimitiveTopology(&oldTopology);
    ComPtr<ID3D11VertexShader> oldVs;
    ComPtr<ID3D11PixelShader> oldPs;
    context->VSGetShader(&oldVs, nullptr, nullptr);
    context->PSGetShader(&oldPs, nullptr, nullptr);
    ComPtr<ID3D11ShaderResourceView> oldView;
    context->PSGetShaderResources(0, 1, &oldView);
    ComPtr<ID3D11SamplerState> oldSampler;
    context->PSGetSamplers(0, 1, &oldSampler);
    ComPtr<ID3D11Buffer> oldParams;
    context->PSGetConstantBuffers(0, 1, &oldParams);

    context->OMSetBlendState(m_previewBlend.Get(), nullptr, 0xffffffff);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(m_previewVs.Get(), nullptr, 0);
    context->PSSetShader(m_previewPs.Get(), nullptr, 0);
    context->PSSetShaderResources(0, 1, m_previewView.GetAddressOf());
    context->PSSetSamplers(0, 1, m_previewSampler.GetAddressOf());
    context->PSSetConstantBuffers(0, 1, m_previewParams.GetAddressOf());
    for (int eye = 0; eye < 2; eye++) {
        const D3D11_VIEWPORT& vp = eye == 0 ? m_viewportL : m_viewportR;
        const PreviewParams params = { { vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height }, float(eye), {} };
        context->UpdateSubresource(m_previewParams.Get(), 0, nullptr, &params, 0, 0);
        context->RSSetViewports(1, &vp);
        context->RSSetScissorRects(1, eye == 0 ? &m_scissorL : &m_scissorR);
        context->Draw(3, 0);
    }

    context->OMSetBlendState(oldBlend.Get(), oldFactor, oldMask);
    context->IASetInputLayout(oldLayout.Get());
    context->IASetPrimitiveTopology(oldTopology);
    context->VSSetShader(oldVs.Get(), nullptr, 0);
    context->PSSetShader(oldPs.Get(), nullptr, 0);
    context->PSSetShaderResources(0, 1, oldView.GetAddressOf());
    context->PSSetSamplers(0, 1, oldSampler.GetAddressOf());
    context->PSSetConstantBuffers(0, 1, oldParams.GetAddressOf());
}

// --- Upscaling: the game's eyes, rendered smaller, scaled up to the frame's eyes ---

namespace {
// The shaders' constants (cbuffer b0 of each): the method's own, the eye's projection centre in its
// output pixels, and the squared radius of the area the method covers (bilinear, or a copy, beyond).
struct EasuParams {
    uint32_t con[16];
    uint32_t centre[2];
    uint32_t squaredRadius;
    uint32_t pad;
};
struct RcasParams {
    uint32_t con[4];
    uint32_t centre[2];
    uint32_t squaredRadius;
    uint32_t debugMode;
    int32_t loadShift[2]; // from the output position to the one read (fsr_rcas.hlsl)
    uint32_t pad[2];
};
// As cas/cas.hlsl's.
struct CasParams {
    uint32_t const0[4];
    uint32_t const1[4];
    uint32_t inputOffset[2];
    uint32_t outputOffset[2];
    uint32_t inputTextureSize[2];
    uint32_t outputTextureSize[2];
    uint32_t centre[2];
    uint32_t squaredRadius;
    uint32_t debugMode;
};
// NIS's NISConfig, the largest.
constexpr UINT kUpscaleParamsSize = 256;
static_assert(sizeof(NISConfig) <= kUpscaleParamsSize && sizeof(EasuParams) <= kUpscaleParamsSize, "the constant buffer holds every method's");

const char* UpscaleMethodName(int method) {
    return method == GameFoveation::UpscaleNis ? "NIS" : method == GameFoveation::UpscaleCas ? "CAS" : "FSR";
}
} // namespace

bool FrameRender::CreateUpscaler() {
    ID3D11Device* device = m_pD3DRender->GetDevice();
    if (FAILED(device->CreateComputeShader(g_FsrEasuShader, sizeof(g_FsrEasuShader), nullptr, &m_easuCs))
        || FAILED(device->CreateComputeShader(g_FsrRcasShader, sizeof(g_FsrRcasShader), nullptr, &m_rcasCs))
        || FAILED(device->CreateComputeShader(g_NisUpscaleShader, sizeof(g_NisUpscaleShader), nullptr, &m_nisUpscaleCs))
        || FAILED(device->CreateComputeShader(g_NisSharpenShader, sizeof(g_NisSharpenShader), nullptr, &m_nisSharpenCs))
        || FAILED(device->CreateComputeShader(g_CasUpscaleShader, sizeof(g_CasUpscaleShader), nullptr, &m_casUpscaleCs))
        || FAILED(device->CreateComputeShader(g_CasSharpenShader, sizeof(g_CasSharpenShader), nullptr, &m_casSharpenCs))) {
        return false;
    }
    // NIS's coefficients: per phase (row) kFilterSize floats, as four-float texels.
    D3D11_TEXTURE2D_DESC cd = {};
    cd.Width = kFilterSize / 4;
    cd.Height = kPhaseCount;
    cd.MipLevels = 1;
    cd.ArraySize = 1;
    cd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    cd.SampleDesc.Count = 1;
    cd.Usage = D3D11_USAGE_IMMUTABLE;
    cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const float* coefficients[2] = { &coef_scale[0][0], &coef_usm[0][0] };
    for (int k = 0; k < 2; k++) {
        D3D11_SUBRESOURCE_DATA data = {};
        data.pSysMem = coefficients[k];
        data.SysMemPitch = UINT(kFilterSize * sizeof(float));
        if (FAILED(device->CreateTexture2D(&cd, &data, &m_nisCoef[k]))
            || FAILED(device->CreateShaderResourceView(m_nisCoef[k].Get(), nullptr, &m_nisCoefView[k]))) {
            return false;
        }
    }
    // Both eyes side by side, as the frame. Float: what the game's view returns (linear for an
    // sRGB texture, as stored otherwise), so the color handling stays the game texture's.
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = Settings::Instance().m_renderWidth;
    td.Height = Settings::Instance().m_renderHeight;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    for (int k = 0; k < 2; k++) {
        if (FAILED(device->CreateTexture2D(&td, nullptr, &m_upscaled[k]))
            || FAILED(device->CreateShaderResourceView(m_upscaled[k].Get(), nullptr, &m_upscaledView[k]))
            || FAILED(device->CreateUnorderedAccessView(m_upscaled[k].Get(), nullptr, &m_upscaledUav[k]))) {
            return false;
        }
    }
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = kUpscaleParamsSize;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    return SUCCEEDED(device->CreateBuffer(&bd, nullptr, &m_upscaleParams))
        && SUCCEEDED(device->CreateSamplerState(&sd, &m_upscaleSampler));
}

bool FrameRender::UpscaleEyes(ID3D11Texture2D* textures[2], vr::VRTextureBounds_t bound[2],
                              ComPtr<ID3D11ShaderResourceView> views[2]) {
    const GameFoveation::Upscaling upscaling = GameFoveation::CurrentUpscaling();
    if (!upscaling.enabled || m_upscaleFailed) {
        return false;
    }
    const float outWidth = m_viewportL.Width, outHeight = m_viewportL.Height;
    // The rectangle of each eye in its texture. Flipped bounds (OpenGL) are left to the plain
    // path, and so are eyes larger than the frame's. Eyes of the frame's size are sharpened alone.
    float inX[2], inY[2], inWidth[2], inHeight[2], texWidth[2], texHeight[2];
    bool sharpenOnly[2];
    for (int eye = 0; eye < 2; eye++) {
        D3D11_TEXTURE2D_DESC td;
        textures[eye]->GetDesc(&td);
        const auto& b = bound[eye];
        if (b.uMax <= b.uMin || b.vMax <= b.vMin) {
            return false;
        }
        texWidth[eye] = float(td.Width);
        texHeight[eye] = float(td.Height);
        inX[eye] = std::round(b.uMin * td.Width);
        inY[eye] = std::round(b.vMin * td.Height);
        inWidth[eye] = std::round((b.uMax - b.uMin) * td.Width);
        inHeight[eye] = std::round((b.vMax - b.vMin) * td.Height);
        if (inWidth[eye] > outWidth + 0.5f || inHeight[eye] > outHeight + 0.5f || inWidth[eye] < 0.5f * outWidth
            || inHeight[eye] < 0.5f * outHeight) {
            return false; // supersampled, or below what the methods scale up (half per axis)
        }
        sharpenOnly[eye] = inWidth[eye] > outWidth - 0.5f && inHeight[eye] > outHeight - 0.5f;
        if (sharpenOnly[eye] && upscaling.sharpness <= 0.f) {
            return false; // the game's own size, and nothing to sharpen
        }
    }
    if (!m_easuCs && !CreateUpscaler()) {
        m_upscaleFailed = true;
        Info("Upscaling: not available (resources)\n");
        return false;
    }
    const int method = upscaling.method;
    if (m_upscaleLogged++ % (90 * 60) == 0) {
        if (sharpenOnly[0]) {
            Info("Upscaling: the game's eyes come at the frame's size (%.0fx%.0f), sharpened with %s only, sharpness %.2f, radius %.2f\n",
                 inWidth[0], inHeight[0], UpscaleMethodName(method), upscaling.sharpness, upscaling.radius);
        } else {
            Info("Upscaling the game's eyes %.0fx%.0f -> %.0fx%.0f with %s, sharpness %.2f, radius %.2f\n", inWidth[0], inHeight[0], outWidth,
                 outHeight, UpscaleMethodName(method), upscaling.sharpness, upscaling.radius);
        }
    }

    ID3D11DeviceContext* context = m_pD3DRender->GetContext();
    auto setParams = [&](const void* params, size_t size) {
        uint8_t buffer[kUpscaleParamsSize] = {};
        std::memcpy(buffer, params, (std::min)(size, size_t(kUpscaleParamsSize)));
        context->UpdateSubresource(m_upscaleParams.Get(), 0, nullptr, buffer, 0, 0);
    };
    const float radius = 0.5f * upscaling.radius * outHeight;
    const uint32_t squaredRadius = uint32_t((std::min)(radius * radius, 4.0e9f));
    const UINT outW = UINT(outWidth), outH = UINT(outHeight);
    const UINT groupsX = (outW + 15) / 16, groupsY = (outH + 15) / 16;
    ID3D11ShaderResourceView* noViews[3] = {};
    ID3D11UnorderedAccessView* noUav = nullptr;
    context->CSSetSamplers(0, 1, m_upscaleSampler.GetAddressOf());
    context->CSSetConstantBuffers(0, 1, m_upscaleParams.GetAddressOf());
    for (int eye = 0; eye < 2; eye++) {
        // The eye's projection centre in its output pixels: the method's circle sits around it.
        const auto& proj = m_viewProj[eye];
        const float cu = -proj.vTopLeft.v[0] / (proj.vBottomRight.v[0] - proj.vTopLeft.v[0]);
        const float cv = -proj.vTopLeft.v[1] / (proj.vBottomRight.v[1] - proj.vTopLeft.v[1]);
        const uint32_t centre[2] = { uint32_t((std::clamp)(cu, 0.f, 1.f) * outWidth),
                                     uint32_t((std::clamp)(cv, 0.f, 1.f) * outHeight) };
        // Where the eye goes in the side-by-side textures.
        const uint32_t outX = eye * outW;

        if (method == GameFoveation::UpscaleNis) {
            NISConfig nis = {};
            if (!NVScalerUpdateConfig(nis, upscaling.sharpness, uint32_t(inX[eye]), uint32_t(inY[eye]), uint32_t(inWidth[eye]),
                                      uint32_t(inHeight[eye]), uint32_t(texWidth[eye]), uint32_t(texHeight[eye]), outX, 0, outW, outH,
                                      2 * outW, outH)) {
                return false;
            }
            nis.projCentre[0] = centre[0];
            nis.projCentre[1] = centre[1];
            nis.squaredRadius = squaredRadius;
            setParams(&nis, sizeof(nis));
            ID3D11ShaderResourceView* in[3] = { views[eye].Get(), m_nisCoefView[0].Get(), m_nisCoefView[1].Get() };
            context->CSSetShaderResources(0, sharpenOnly[eye] ? 1 : 3, in);
            context->CSSetUnorderedAccessViews(0, 1, m_upscaledUav[1].GetAddressOf(), nullptr);
            context->CSSetShader(sharpenOnly[eye] ? m_nisSharpenCs.Get() : m_nisUpscaleCs.Get(), nullptr, 0);
            // NIS's blocks: 32x24 pixels upscaling, 32x32 sharpening (nis_*.hlsl).
            context->Dispatch((outW + 31) / 32, sharpenOnly[eye] ? (outH + 31) / 32 : (outH + 23) / 24, 1);
        } else if (method == GameFoveation::UpscaleCas) {
            CasParams cas = {};
            AlvrCasConstants(cas.const0, cas.const1, upscaling.sharpness, inWidth[eye], inHeight[eye], outWidth, outHeight);
            cas.inputOffset[0] = uint32_t(inX[eye]);
            cas.inputOffset[1] = uint32_t(inY[eye]);
            cas.outputOffset[0] = outX;
            cas.inputTextureSize[0] = uint32_t(texWidth[eye]);
            cas.inputTextureSize[1] = uint32_t(texHeight[eye]);
            cas.outputTextureSize[0] = 2 * outW;
            cas.outputTextureSize[1] = outH;
            cas.centre[0] = centre[0];
            cas.centre[1] = centre[1];
            cas.squaredRadius = squaredRadius;
            setParams(&cas, sizeof(cas));
            context->CSSetShaderResources(0, 1, views[eye].GetAddressOf());
            context->CSSetUnorderedAccessViews(0, 1, m_upscaledUav[1].GetAddressOf(), nullptr);
            context->CSSetShader(sharpenOnly[eye] ? m_casSharpenCs.Get() : m_casUpscaleCs.Get(), nullptr, 0);
            context->Dispatch(groupsX, groupsY, 1);
        } else {
            // FSR: EASU, then RCAS on its result; RCAS alone on the game's eye of the frame's size.
            if (!sharpenOnly[eye]) {
                EasuParams easu = {};
                AlvrFsrEasuConstants(easu.con, inX[eye], inY[eye], inWidth[eye], inHeight[eye], texWidth[eye], texHeight[eye],
                                     outWidth, outHeight);
                easu.con[14] = outX;
                easu.con[15] = 0;
                easu.centre[0] = centre[0];
                easu.centre[1] = centre[1];
                easu.squaredRadius = squaredRadius;
                setParams(&easu, sizeof(easu));
                context->CSSetShaderResources(0, 1, views[eye].GetAddressOf());
                context->CSSetUnorderedAccessViews(0, 1, m_upscaledUav[0].GetAddressOf(), nullptr);
                context->CSSetShader(m_easuCs.Get(), nullptr, 0);
                context->Dispatch(groupsX, groupsY, 1);
                context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
            }
            RcasParams rcas = {};
            AlvrFsrRcasConstants(rcas.con, upscaling.sharpness);
            rcas.con[2] = outX;
            rcas.con[3] = 0;
            rcas.centre[0] = centre[0];
            rcas.centre[1] = centre[1];
            rcas.squaredRadius = squaredRadius;
            if (sharpenOnly[eye]) {
                rcas.loadShift[0] = int32_t(inX[eye]) - int32_t(outX);
                rcas.loadShift[1] = int32_t(inY[eye]);
            }
            setParams(&rcas, sizeof(rcas));
            context->CSSetShaderResources(0, 1, sharpenOnly[eye] ? views[eye].GetAddressOf() : m_upscaledView[0].GetAddressOf());
            context->CSSetUnorderedAccessViews(0, 1, m_upscaledUav[1].GetAddressOf(), nullptr);
            context->CSSetShader(m_rcasCs.Get(), nullptr, 0);
            context->Dispatch(groupsX, groupsY, 1);
        }
        context->CSSetShaderResources(0, 3, noViews);
        context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
    }
    context->CSSetShader(nullptr, nullptr, 0);

    for (int eye = 0; eye < 2; eye++) {
        views[eye] = m_upscaledView[1];
        bound[eye].uMin = eye * 0.5f;
        bound[eye].uMax = eye * 0.5f + 0.5f;
        bound[eye].vMin = 0.f;
        bound[eye].vMax = 1.f;
    }
    return true;
}
