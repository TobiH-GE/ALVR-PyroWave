// The NVAPI functions alvr_foveation.cpp uses, for the 32-bit DLL: third_party/nvapi has only the
// 64-bit library. Each asks the driver's nvapi.dll for the function by its interface ID, as the
// library does (the IDs are the same in both, read from nvapi64.lib).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>

#include "nvapi.h"

namespace {

template <typename T>
T Query(unsigned int id) {
    using QueryFn = void*(__cdecl*)(unsigned int);
    static const QueryFn query = [] {
        HMODULE nvapi = LoadLibraryW(L"nvapi.dll");
        return nvapi != nullptr ? reinterpret_cast<QueryFn>(GetProcAddress(nvapi, "nvapi_QueryInterface")) : nullptr;
    }();
    return query != nullptr ? reinterpret_cast<T>(query(id)) : nullptr;
}

} // namespace

NVAPI_INTERFACE NvAPI_Initialize() {
    static const auto f = Query<NvAPI_Status(__cdecl*)()>(0x0150E828);
    return f != nullptr ? f() : NVAPI_LIBRARY_NOT_FOUND;
}

NVAPI_INTERFACE NvAPI_D3D1x_GetGraphicsCapabilities(IUnknown* pDevice, NvU32 structVersion, NV_D3D1x_GRAPHICS_CAPS* pGraphicsCaps) {
    static const auto f = Query<NvAPI_Status(__cdecl*)(IUnknown*, NvU32, NV_D3D1x_GRAPHICS_CAPS*)>(0x52B1499A);
    return f != nullptr ? f(pDevice, structVersion, pGraphicsCaps) : NVAPI_NO_IMPLEMENTATION;
}

NVAPI_INTERFACE NvAPI_D3D11_RSSetViewportsPixelShadingRates(IUnknown* pContext, NV_D3D11_VIEWPORTS_SHADING_RATE_DESC* pShadingRateDesc) {
    static const auto f = Query<NvAPI_Status(__cdecl*)(IUnknown*, NV_D3D11_VIEWPORTS_SHADING_RATE_DESC*)>(0x34F7938F);
    return f != nullptr ? f(pContext, pShadingRateDesc) : NVAPI_NO_IMPLEMENTATION;
}

NVAPI_INTERFACE NvAPI_D3D11_CreateShadingRateResourceView(ID3D11Device* pDevice, ID3D11Resource* pShadingRateResource,
                                                          NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC* pShadingRateResourceViewDesc,
                                                          ID3D11NvShadingRateResourceView** ppShadingRateResourceView) {
    static const auto f = Query<NvAPI_Status(__cdecl*)(ID3D11Device*, ID3D11Resource*, NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC*,
                                                       ID3D11NvShadingRateResourceView**)>(0x99CA2DFF);
    return f != nullptr ? f(pDevice, pShadingRateResource, pShadingRateResourceViewDesc, ppShadingRateResourceView) : NVAPI_NO_IMPLEMENTATION;
}

NVAPI_INTERFACE NvAPI_D3D11_RSSetShadingRateResourceView(IUnknown* pContext, ID3D11NvShadingRateResourceView* pShadingRateResourceView) {
    static const auto f = Query<NvAPI_Status(__cdecl*)(IUnknown*, ID3D11NvShadingRateResourceView*)>(0x1B0C2F83);
    return f != nullptr ? f(pContext, pShadingRateResourceView) : NVAPI_NO_IMPLEMENTATION;
}
