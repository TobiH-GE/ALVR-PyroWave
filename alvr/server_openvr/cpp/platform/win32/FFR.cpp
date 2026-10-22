#include "FFR.h"

#include "alvr_server/Settings.h"
#include "alvr_server/Utils.h"
#include "alvr_server/bindings.h"

#include <algorithm>

using Microsoft::WRL::ComPtr;
using namespace d3d_render_utils;

namespace {

struct FoveationVars {
    uint32_t targetEyeWidth;
    uint32_t targetEyeHeight;
    uint32_t optimizedEyeWidth;
    uint32_t optimizedEyeHeight;

    float eyeWidthRatio;
    float eyeHeightRatio;

    float centerSizeX;
    float centerSizeY;
    float centerShiftX;
    float centerShiftY;
    float edgeRatioX;
    float edgeRatioY;
};

FoveationVars CalculateFoveationVars() {
    float targetEyeWidth = (float)Settings::Instance().m_renderWidth / 2;
    float targetEyeHeight = (float)Settings::Instance().m_renderHeight;

    float centerSizeX = (float)Settings::Instance().m_foveationCenterSizeX;
    float centerSizeY = (float)Settings::Instance().m_foveationCenterSizeY;
    float centerShiftX = (float)Settings::Instance().m_foveationCenterShiftX;
    float centerShiftY = (float)Settings::Instance().m_foveationCenterShiftY;
    float edgeRatioX = (float)Settings::Instance().m_foveationEdgeRatioX;
    float edgeRatioY = (float)Settings::Instance().m_foveationEdgeRatioY;

    float edgeSizeX = targetEyeWidth - centerSizeX * targetEyeWidth;
    float edgeSizeY = targetEyeHeight - centerSizeY * targetEyeHeight;

    float centerSizeXAligned
        = 1. - ceil(edgeSizeX / (edgeRatioX * 2.)) * (edgeRatioX * 2.) / targetEyeWidth;
    float centerSizeYAligned
        = 1. - ceil(edgeSizeY / (edgeRatioY * 2.)) * (edgeRatioY * 2.) / targetEyeHeight;

    float edgeSizeXAligned = targetEyeWidth - centerSizeXAligned * targetEyeWidth;
    float edgeSizeYAligned = targetEyeHeight - centerSizeYAligned * targetEyeHeight;

    float centerShiftXAligned = ceil(centerShiftX * edgeSizeXAligned / (edgeRatioX * 2.))
        * (edgeRatioX * 2.) / edgeSizeXAligned;
    float centerShiftYAligned = ceil(centerShiftY * edgeSizeYAligned / (edgeRatioY * 2.))
        * (edgeRatioY * 2.) / edgeSizeYAligned;

    float foveationScaleX = (centerSizeXAligned + (1. - centerSizeXAligned) / edgeRatioX);
    float foveationScaleY = (centerSizeYAligned + (1. - centerSizeYAligned) / edgeRatioY);

    float optimizedEyeWidth = foveationScaleX * targetEyeWidth;
    float optimizedEyeHeight = foveationScaleY * targetEyeHeight;

    // round the frame dimensions to a number of pixel multiple of 32 for the encoder
    auto optimizedEyeWidthAligned = (uint32_t)ceil(optimizedEyeWidth / 32.f) * 32;
    auto optimizedEyeHeightAligned = (uint32_t)ceil(optimizedEyeHeight / 32.f) * 32;

    float eyeWidthRatioAligned = optimizedEyeWidth / optimizedEyeWidthAligned;
    float eyeHeightRatioAligned = optimizedEyeHeight / optimizedEyeHeightAligned;

    return { (uint32_t)targetEyeWidth,
             (uint32_t)targetEyeHeight,
             optimizedEyeWidthAligned,
             optimizedEyeHeightAligned,
             eyeWidthRatioAligned,
             eyeHeightRatioAligned,
             centerSizeXAligned,
             centerSizeYAligned,
             centerShiftXAligned,
             centerShiftYAligned,
             edgeRatioX,
             edgeRatioY };
}
}

void FFR::GetOptimizedResolution(uint32_t* width, uint32_t* height) {
    auto fovVars = CalculateFoveationVars();
    *width = fovVars.optimizedEyeWidth * 2;
    *height = fovVars.optimizedEyeHeight;
}

FFR::FFR(ID3D11Device* device)
    : mDevice(device) { }

void FFR::Initialize(ID3D11Texture2D* compositionTexture) {
    auto fovVars = CalculateFoveationVars();
    ComPtr<ID3D11Buffer> foveatedRenderingBuffer = CreateBuffer(mDevice.Get(), fovVars);

    std::vector<uint8_t> quadShaderCSO(
        QUAD_SHADER_CSO_PTR, QUAD_SHADER_CSO_PTR + QUAD_SHADER_CSO_LEN
    );
    mQuadVertexShader = CreateVertexShader(mDevice.Get(), quadShaderCSO);

    mOptimizedTexture = CreateTexture(
        mDevice.Get(),
        fovVars.optimizedEyeWidth * 2,
        fovVars.optimizedEyeHeight,
        Settings::Instance().m_enableHdr ? DXGI_FORMAT_R16G16B16A16_FLOAT
                                         : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
    );

    if (Settings::Instance().m_enableFoveatedEncoding) {
        std::vector<uint8_t> compressAxisAlignedShaderCSO(
            COMPRESS_AXIS_ALIGNED_CSO_PTR,
            COMPRESS_AXIS_ALIGNED_CSO_PTR + COMPRESS_AXIS_ALIGNED_CSO_LEN
        );
        auto compressAxisAlignedPipeline = RenderPipeline(mDevice.Get());
        compressAxisAlignedPipeline.Initialize(
            { compositionTexture },
            mQuadVertexShader.Get(),
            compressAxisAlignedShaderCSO,
            mOptimizedTexture.Get(),
            foveatedRenderingBuffer.Get()
        );

        mPipelines.push_back(compressAxisAlignedPipeline);
    } else {
        mOptimizedTexture = compositionTexture;
    }
}

void FFR::Render() {
    for (auto& p : mPipelines) {
        p.Render();
    }
}

ID3D11Texture2D* FFR::GetOutputTexture() { return mOptimizedTexture.Get(); }

bool FFR::GetFoveation(float centerSize[2], float centerShift[2], float edgeRatio[2], float eyeSizeRatio[2]) {
    if (!Settings::Instance().m_enableFoveatedEncoding) {
        return false;
    }
    const auto v = CalculateFoveationVars();
    centerSize[0] = v.centerSizeX;
    centerSize[1] = v.centerSizeY;
    centerShift[0] = v.centerShiftX;
    centerShift[1] = v.centerShiftY;
    edgeRatio[0] = v.edgeRatioX;
    edgeRatio[1] = v.edgeRatioY;
    eyeSizeRatio[0] = v.eyeWidthRatio;
    eyeSizeRatio[1] = v.eyeHeightRatio;
    return true;
}

bool FFR::GetCenterSpan(float lo[2], float hi[2]) {
    float centerSize[2], centerShift[2], edgeRatio[2], eyeSizeRatio[2];
    if (!GetFoveation(centerSize, centerShift, edgeRatio, eyeSizeRatio)) {
        return false;
    }
    // The bounds of the center in CompressAxisAlignedPixelShader.hlsl, scaled to the aligned eye.
    for (int i = 0; i < 2; i++) {
        const float c0 = (1.f - centerSize[i]) / 2.f;
        const float c2 = (edgeRatio[i] - 1.f) * centerSize[i] + 1.f;
        lo[i] = c0 * (centerShift[i] + 1.f) / c2 * eyeSizeRatio[i];
        hi[i] = (c0 * (centerShift[i] - 1.f) / c2 + 1.f) * eyeSizeRatio[i];
    }
    return true;
}

bool FFR::GetShadingSpans(float fullLo[2], float fullHi[2], float halfLo[2], float halfHi[2]) {
    float centerSize[2], centerShift[2], edgeRatio[2], eyeSizeRatio[2];
    if (!GetFoveation(centerSize, centerShift, edgeRatio, eyeSizeRatio)) {
        return false;
    }
    for (int i = 0; i < 2; i++) {
        const float cs = centerSize[i], s = centerShift[i], e = edgeRatio[i];
        // CompressAxisAlignedPixelShader.hlsl along one axis: encoded eye UV -> source eye UV.
        const float c0 = (1.f - cs) / 2.f;
        const float c1 = (e - 1.f) * c0 * (s + 1.f) / e;
        const float c2 = (e - 1.f) * cs + 1.f;
        const float lo = c0 * (s + 1.f) / c2;
        const float hi = c0 * (s - 1.f) / c2 + 1.f;
        auto source = [&](float x) {
            const float center = x * c2 / e + c1;
            if (x < lo) {
                const float g1 = x / lo;
                return g1 * center + (1.f - g1) * x * c2;
            }
            if (x > hi) {
                const float g2 = (1.f - x) / (1.f - hi);
                return g2 * center + (1.f - g2) * ((x - 1.f) * c2 + 1.f);
            }
            return center;
        };
        // Source pixels per encoded pixel: the slope, over the eye's size ratio in the encoded
        // picture (cs + (1 - cs) / e; 1 in the center).
        const float scale = cs + (1.f - cs) / e;
        fullLo[i] = halfLo[i] = 1.f;
        fullHi[i] = halfHi[i] = 0.f;
        const int steps = 4096;
        for (int k = 0; k < steps; k++) {
            const float x0 = float(k) / steps, x1 = float(k + 1) / steps;
            const float u0 = source(x0), u1 = source(x1);
            const float ratio = (u1 - u0) / (x1 - x0) / scale;
            if (ratio < 2.f) {
                fullLo[i] = (std::min)(fullLo[i], u0);
                fullHi[i] = (std::max)(fullHi[i], u1);
            }
            if (ratio < 4.f) {
                halfLo[i] = (std::min)(halfLo[i], u0);
                halfHi[i] = (std::max)(halfHi[i], u1);
            }
        }
    }
    return true;
}
